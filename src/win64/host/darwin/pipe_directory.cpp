#include "win64/host/darwin/pipe_directory.hpp"

#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

// The working directory of the calling thread; -1 returns to the process's.
// Exported by libSystem since macOS 10.12. A socket address holds only 104
// bytes, so sockets are bound and connected by their name in a directory.
extern "C" int pthread_fchdir_np(int fd);

namespace transmute::win64::darwin {
namespace {

using Word = std::uint32_t;
constexpr Word request_magic = 0x31515054, reply_magic = 0x31525054;
constexpr std::size_t name_limit = 256;
constexpr char prefix[] = "pipe-"; // then the process and a random part, in hex

// Whether the process that a socket's name gives has ended.
bool orphan(const std::string& name) {
    const auto process = static_cast<pid_t>(std::strtoul(name.c_str()+sizeof prefix-1,nullptr,16));
    return process <= 0 || (kill(process,0) && errno == ESRCH);
}

struct RequestHeader { Word magic, kind, access, process, units; };
struct ReplyHeader { Word magic, error, direction, instances, inbound, outbound, timeout, process, message, side; };

struct Fd {
    int value{-1};
    explicit Fd(int value) : value(value) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

} // namespace

int local_socket(int directory, const std::string& name, bool listening) {
    const int fd = socket(AF_UNIX,SOCK_STREAM,0);
    if (fd < 0) return -1;
    const int enabled = 1;
    const timeval patience{5,0};
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::snprintf(address.sun_path,sizeof address.sun_path,"%s",name.c_str());
    bool good = !fcntl(fd,F_SETFD,FD_CLOEXEC) &&
        !setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&enabled,sizeof enabled) &&
        !setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&patience,sizeof patience) &&
        !setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&patience,sizeof patience) && !pthread_fchdir_np(directory);
    if (good) {
        const auto* where = reinterpret_cast<const sockaddr*>(&address);
        good = listening ? !bind(fd,where,sizeof address) && !listen(fd,64) : !connect(fd,where,sizeof address);
        const auto error = errno;
        pthread_fchdir_np(-1);
        errno = error;
    }
    if (good) return fd;
    const auto error = errno;
    close(fd);
    errno = error;
    return -1;
}

namespace {

int socket_at(int directory, const std::string& name, bool listening) { return local_socket(directory,name,listening); }

bool same_user(int connection) {
    uid_t user{};
    gid_t group{};
    return !getpeereid(connection,&user,&group) && user == geteuid();
}

bool receive(int fd, void* data, std::size_t size) {
    auto* p = static_cast<char*>(data);
    while (size) {
        const auto n = recv(fd,p,size,0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}
bool transmit(int fd, const void* data, std::size_t size) {
    auto* p = static_cast<const char*>(data);
    while (size) {
        const auto n = send(fd,p,size,0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

PipeDirectory::PipeDirectory(Files& files, Answer answer) : files_(files), answer_(std::move(answer)) {}
PipeDirectory::~PipeDirectory() {
    stop();
    if (directory_ >= 0) close(directory_);
}

int PipeDirectory::directory() {
    std::lock_guard lock(mutex_);
    if (directory_ < 0) directory_ = files_.state_directory();
    return directory_;
}

void PipeDirectory::serve() {
    const int where = directory();
    std::lock_guard lock(mutex_);
    if (thread_.joinable()) return;
    if (pipe(wake_)) throw FileError(4,"create pipe directory wakeup");
    for (int fd : wake_) fcntl(fd,F_SETFD,FD_CLOEXEC);
    char name[32];
    std::snprintf(name,sizeof name,"%s%x-%08x%08x",prefix,static_cast<unsigned>(getpid()),arc4random(),arc4random());
    // Others see the name only once the socket listens: until then it refuses
    // connections, as the socket of a process that has ended does.
    const auto unready = std::string("new-") + name;
    listener_ = socket_at(where,unready,true);
    if (listener_ >= 0 && renameat(where,unready.c_str(),where,name)) {
        unlinkat(where,unready.c_str(),0);
        close(listener_);
        listener_ = -1;
    }
    if (listener_ < 0) {
        for (int& fd : wake_) { close(fd); fd = -1; }
        throw FileError(31,"publish named pipes");
    }
    name_ = name;
    thread_ = std::thread([this] { run(); });
}

void PipeDirectory::stop() {
    {
        std::lock_guard lock(mutex_);
        if (!thread_.joinable()) return;
        unlinkat(directory_,name_.c_str(),0);
        const char byte{};
        while (::write(wake_[1],&byte,1) < 0 && errno == EINTR) {}
    }
    thread_.join();
    for (int fd : {listener_,wake_[0],wake_[1]}) close(fd);
    listener_ = wake_[0] = wake_[1] = -1;
}

void PipeDirectory::run() {
    for (;;) {
        pollfd polls[]{{listener_,POLLIN,0},{wake_[0],POLLIN,0}};
        if (poll(polls,2,-1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (polls[1].revents) return;
        const Fd connection(accept(listener_,nullptr,nullptr));
        if (connection.value < 0) continue;
        fcntl(connection.value,F_SETFD,FD_CLOEXEC);
        const int enabled = 1;
        const timeval patience{1,0}; // a stalled client must not hold up others
        setsockopt(connection.value,SOL_SOCKET,SO_NOSIGPIPE,&enabled,sizeof enabled);
        setsockopt(connection.value,SOL_SOCKET,SO_RCVTIMEO,&patience,sizeof patience);
        setsockopt(connection.value,SOL_SOCKET,SO_SNDTIMEO,&patience,sizeof patience);
        if (same_user(connection.value)) reply(connection.value);
    }
}

void PipeDirectory::reply(int connection) {
    RequestHeader header{};
    if (!receive(connection,&header,sizeof header) || header.magic != request_magic || !header.units ||
        header.units > name_limit) return;
    Request request{std::u16string(header.units,u'\0'),header.kind,header.access,header.process};
    if (!receive(connection,request.name.data(),header.units*sizeof(char16_t))) return;
    const auto offer = answer_(request);
    ReplyHeader out{reply_magic,offer.error,offer.direction,offer.instances,offer.inbound,offer.outbound,
                    offer.timeout,offer.process,offer.message,offer.end ? offer.end->side() : 0};
    iovec data{&out,sizeof out};
    alignas(cmsghdr) std::array<char,CMSG_SPACE(2*sizeof(int))> control{};
    msghdr message{};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    if (offer.end) {
        const std::array<int,2> ends{offer.end->fd_,offer.end->meter_->descriptor()};
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        auto* rights = CMSG_FIRSTHDR(&message);
        rights->cmsg_level = SOL_SOCKET;
        rights->cmsg_type = SCM_RIGHTS;
        rights->cmsg_len = CMSG_LEN(sizeof ends);
        std::memcpy(CMSG_DATA(rights),ends.data(),sizeof ends);
    }
    while (sendmsg(connection,&message,0) < 0 && errno == EINTR) {}
    // A descriptor that exists only inside a message is garbage to the
    // kernel, which may then shut the socket down. Keep this copy until the
    // receiver has its own.
    char taken{};
    if (offer.end) (void)receive(connection,&taken,sizeof taken);
}

PipeDirectory::Offer PipeDirectory::ask(const Request& request) {
    Offer best;
    if (request.name.empty() || request.name.size() > name_limit) return best;
    const int where = directory();
    std::vector<std::string> names;
    {
        const int copy = openat(where,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
        if (copy < 0) return best;
        auto* entries = fdopendir(copy);
        if (!entries) { close(copy); return best; }
        while (const auto* entry = readdir(entries))
            if (!std::strncmp(entry->d_name,prefix,sizeof prefix-1)) names.emplace_back(entry->d_name);
        closedir(entries);
    }
    if (names.empty()) return best;
    {
        std::lock_guard lock(mutex_);
        std::erase(names,name_);
    }
    for (const auto& name : names) {
        int opened = socket_at(where,name,false);
        // A live process refuses only while its queue is full.
        for (int i = 0; opened < 0 && errno == ECONNREFUSED && i < 200; ++i) {
            if (orphan(name)) {
                unlinkat(where,name.c_str(),0); // it ended without cleaning up
                break;
            }
            usleep(i < 10 ? 200 : 2000);
            opened = socket_at(where,name,false);
        }
        const Fd connection(opened);
        if (connection.value < 0) continue;
        if (!same_user(connection.value)) continue;
        const RequestHeader header{request_magic,request.kind,request.access,request.process,Word(request.name.size())};
        if (!transmit(connection.value,&header,sizeof header) ||
            !transmit(connection.value,request.name.data(),request.name.size()*sizeof(char16_t))) continue;
        ReplyHeader in{};
        iovec data{&in,sizeof in};
        alignas(cmsghdr) std::array<char,CMSG_SPACE(2*sizeof(int))> control{};
        msghdr message{};
        message.msg_iov = &data;
        message.msg_iovlen = 1;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        ssize_t n;
        do { n = recvmsg(connection.value,&message,MSG_WAITALL); } while (n < 0 && errno == EINTR);
        Pipe::Ptr end;
        std::array<int,2> ends{-1,-1};
        if (n > 0)
            if (const auto* rights = CMSG_FIRSTHDR(&message);
                rights && rights->cmsg_level == SOL_SOCKET && rights->cmsg_type == SCM_RIGHTS &&
                rights->cmsg_len == CMSG_LEN(sizeof ends)) {
                std::memcpy(ends.data(),CMSG_DATA(rights),sizeof ends);
                fcntl(ends[0],F_SETFD,FD_CLOEXEC);
                end = Pipe::adopt(ends[0],ends[1],in.side);
                const char taken{};
                (void)transmit(connection.value,&taken,sizeof taken);
            }
        if (n != sizeof in || in.magic != reply_magic) continue;
        if (in.error == 2 || (best.error != 2 && in.error)) continue;
        best = {in.error,in.direction,in.instances,in.inbound,in.outbound,in.timeout,in.process,in.message,std::move(end)};
        if (!in.error) return best;
    }
    return best;
}

} // namespace transmute::win64::darwin
