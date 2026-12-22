#include "win64/runtime/loopback_group.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace transmute::win64 {
namespace {

std::string new_path() {
    char folder[1024]{};
    const auto size = confstr(_CS_DARWIN_USER_TEMP_DIR,folder,sizeof folder);
    std::string path = size && size <= sizeof folder ? folder : "/tmp/";
    if (path.back() != '/') path += '/';
    std::uint64_t id;
    arc4random_buf(&id,sizeof id);
    char name[32];
    std::snprintf(name,sizeof name,"tw-%016llx",static_cast<unsigned long long>(id));
    return path + name;
}

std::optional<sockaddr_un> address(const std::string& file) {
    sockaddr_un a{};
    if (file.size() >= sizeof a.sun_path) return std::nullopt;
    a.sun_family = AF_UNIX;
    std::memcpy(a.sun_path,file.c_str(),file.size() + 1);
    a.sun_len = static_cast<unsigned char>(SUN_LEN(&a));
    return a;
}

HostFd open_stream() {
    HostFd fd(socket(AF_UNIX,SOCK_STREAM,0));
    if (!fd) return fd;
    fcntl(fd.get(),F_SETFD,FD_CLOEXEC);
    fcntl(fd.get(),F_SETFL,O_NONBLOCK);
    const int on = 1, room = 64 * 1024;
    setsockopt(fd.get(),SOL_SOCKET,SO_NOSIGPIPE,&on,sizeof on);
    setsockopt(fd.get(),SOL_SOCKET,SO_SNDBUF,&room,sizeof room);
    setsockopt(fd.get(),SOL_SOCKET,SO_RCVBUF,&room,sizeof room);
    return fd;
}

// A Unix-domain connection completes or fails at once.
HostFd reach(const std::string& file) {
    const auto a = address(file);
    if (!a) return {};
    auto fd = open_stream();
    if (fd && ::connect(fd.get(),reinterpret_cast<const sockaddr*>(&*a),sizeof *a)) return {};
    return fd;
}

// The directory must be ours and closed to everyone else.
bool open_directory(const std::string& path) {
    if (mkdir(path.c_str(),0700) && errno != EEXIST) return false;
    struct stat info{};
    return !lstat(path.c_str(),&info) && S_ISDIR(info.st_mode) && info.st_uid == geteuid() &&
           !(info.st_mode & 077);
}

} // namespace

HostFd::~HostFd() { if (fd_ >= 0) ::close(fd_); }

LoopbackGroup::LoopbackGroup(std::string path) : path_(path.empty() ? new_path() : std::move(path)) {}

std::string LoopbackGroup::file(std::uint16_t port) const { return path_ + "/" + std::to_string(port); }

HostFd LoopbackGroup::publish(std::uint16_t port) {
    const auto name = file(port);
    const auto a = address(name);
    if (!a) return {};
    // Another process can remove the empty directory or a stale file between
    // two steps, so try again a few times.
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (!open_directory(path_)) continue;
        // One process at a time decides whether a port is free.
        HostFd turn(::open(path_.c_str(),O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!turn || flock(turn.get(),LOCK_EX)) continue;
        auto fd = open_stream();
        if (!fd) return {};
        if (!::bind(fd.get(),reinterpret_cast<const sockaddr*>(&*a),sizeof *a))
            return ::listen(fd.get(),128) ? HostFd{} : std::move(fd);
        if (errno != EADDRINUSE) continue;
        if (live(port)) return {};
        unlink(name.c_str()); // its process has gone
    }
    return {};
}

void LoopbackGroup::withdraw(std::uint16_t port) {
    unlink(file(port).c_str());
    rmdir(path_.c_str()); // succeeds only for the last port of the group
}

bool LoopbackGroup::taken(std::uint16_t port) const { return !access(file(port).c_str(),F_OK); }

bool LoopbackGroup::live(std::uint16_t port) const { return bool(reach(file(port))); }

HostFd LoopbackGroup::dial(std::uint16_t port, std::uint16_t source) const {
    auto fd = reach(file(port));
    if (!fd || ::send(fd.get(),&source,sizeof source,0) != sizeof source) return {};
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) return {};
        pollfd wait{fd.get(),POLLIN,0};
        const int n = ::poll(&wait,1,static_cast<int>(left));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return {};
        char reply{};
        const auto got = ::recv(fd.get(),&reply,1,0);
        if (got < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (got != 1 || reply != accepted) return {};
        return fd;
    }
}

} // namespace transmute::win64
