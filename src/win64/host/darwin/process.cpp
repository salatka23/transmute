#include "win64/host/darwin/process.hpp"

#include "win64/runtime/files.hpp"
#include "win64/runtime/environment.hpp"
#include "win64/runtime/process.hpp"

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <signal.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <thread>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace transmute::win64 {
namespace {

constexpr int status_fd = 3, image_fd = 4, environment_fd = 5, identifiers_fd = 6, link_fd = 7;
struct LaunchInfo {
    std::uint32_t guest_id, parent_id, units, suspended;
    std::int32_t place;
    std::array<std::uint32_t,9> startup;
    std::array<std::uint64_t,3> standard;
    std::uint32_t title_units, desktop_units, runtime_bytes;
    std::uint32_t handles;
};
struct HandleInfo {
    std::uint64_t token;
    std::uint32_t kind, access, flags, bytes, descriptors;
};
std::atomic<std::uint32_t> current_id{1}, parent_id{0};
constexpr std::uint32_t status_magic = 0x32584554; // TEX2
constexpr std::uint32_t primary_magic = 0x31544554; // TET1
struct Status {
    std::uint32_t magic, code;
    ChildReport report;
};
static_assert(sizeof(Status) <= PIPE_BUF);

bool runner_child() {
    const char* marker = std::getenv("TRANSMUTE_WIN64_CHILD");
    return marker && !std::strcmp(marker, "1");
}

[[noreturn]] void fail(const char* operation, int err = errno) {
    unsigned code = 31;
    if (err == EPIPE || err == ECONNRESET || err == ENOTCONN) code = 109;
    else if (err == EACCES || err == EPERM) code = 5;
    else if (err == ENOENT) code = 2;
    else if (err == EBADF) code = 6;
    else if (err == EMFILE || err == ENFILE) code = 4;
    else if (err == EAGAIN || err == ENOMEM) code = 8;
    else if (err == E2BIG || err == ENAMETOOLONG) code = 206;
    else if (err == EINVAL) code = 87;
    throw FileError(code, operation);
}

// TRANSMUTE_MAX_PROCESSES bounds the runners alive in this process group. It
// protects the machine from a test that starts itself without end; without
// the variable there is no limit, as on Windows.
void check_process_limit() {
    const char* setting = std::getenv("TRANSMUTE_MAX_PROCESSES");
    const auto limit = setting ? std::strtoul(setting,nullptr,10) : 0;
    if (!limit) return;
    std::vector<pid_t> ids(8192);
    const int bytes = proc_listpids(PROC_PGRP_ONLY,static_cast<std::uint32_t>(getpgrp()),
                                    ids.data(),static_cast<int>(ids.size()*sizeof(pid_t)));
    if (bytes <= 0) fail("count processes");
    ids.resize(static_cast<std::size_t>(bytes)/sizeof(pid_t));
    std::array<char,PROC_PIDPATHINFO_MAXSIZE> mine{}, other{};
    if (proc_pidpath(getpid(),mine.data(),mine.size()) <= 0) fail("runner path");
    // A process that has ended but is not yet reaped has no path.
    const auto live = std::ranges::count_if(ids,[&](pid_t id) {
        return id > 0 && proc_pidpath(id,other.data(),other.size()) > 0 && !std::strcmp(mine.data(),other.data());
    });
    if (static_cast<unsigned long>(live) < limit) return;
    std::fprintf(stderr,"transmute-win64: CreateProcess refused: %ld processes are alive and "
                        "TRANSMUTE_MAX_PROCESSES is %lu\n",static_cast<long>(live),limit);
    throw FileError(1450,"process limit of this run"); // ERROR_NO_SYSTEM_RESOURCES
}

struct Fd {
    int value;
    explicit Fd(int fd) : value(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value(other.release()) {}
    ~Fd() { if (value >= 0) close(value); }
    int release() { return std::exchange(value, -1); }
};

std::array<Fd, 2> private_pipe() {
    int fds[2];
    if (pipe(fds)) fail("pipe");
    std::array<Fd, 2> pair{Fd(fds[0]), Fd(fds[1])};
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(fds[1], F_SETNOSIGPIPE, 1) < 0) fail("configure pipe");
    return pair;
}

ssize_t read_retry(int fd, void* data, std::size_t bytes) {
    ssize_t n;
    do { n = ::read(fd, data, bytes); } while (n < 0 && errno == EINTR);
    return n;
}

bool write_exact(int fd, const void* data, std::size_t length) {
    auto* bytes = static_cast<const std::byte*>(data);
    while (length) {
        const auto count = ::write(fd, bytes, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        bytes += count;
        length -= count;
    }
    return true;
}

std::size_t available(int fd) {
    int n{};
    if (ioctl(fd, FIONREAD, &n)) fail("pipe bytes available");
    return static_cast<std::size_t>(std::max(n, 0));
}

Fd duplicate(int fd) {
    // Keep every source above all spawn redirection targets.
    Fd copy(fcntl(fd, F_DUPFD_CLOEXEC, link_fd + 1));
    if (copy.value < 0) fail("duplicate descriptor");
    return copy;
}

struct SpawnActions {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
    SpawnActions() {
        if (auto err = posix_spawn_file_actions_init(&actions)) fail("spawn file actions", err);
        if (auto err = posix_spawnattr_init(&attributes)) {
            posix_spawn_file_actions_destroy(&actions);
            fail("spawn attributes", err);
        }
    }
    ~SpawnActions() {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
    }
    void redirect(int source, int target) {
        const auto err = source < 0
            ? posix_spawn_file_actions_addopen(&actions, target, "/dev/null", target ? O_WRONLY : O_RDONLY, 0)
            : posix_spawn_file_actions_adddup2(&actions, source, target);
        if (err) fail("redirect stream", err);
    }
};

} // namespace

std::filesystem::path child_image_source(const std::filesystem::path& fallback) {
    if (!runner_child()) return fallback;
    struct stat status{};
    if (fstat(image_fd, &status) || !S_ISREG(status.st_mode))
        throw std::runtime_error("missing child image descriptor");
    return "/dev/fd/4";
}

static void send_status(const Status& status) noexcept {
    if (!runner_child()) return;
    struct stat st{};
    if (fstat(status_fd, &st) || !S_ISFIFO(st.st_mode)) return;
    // One pipe-atomic write. Host exit status alone is only eight bits.
    while (::write(status_fd, &status, sizeof(status)) < 0 && errno == EINTR) {}
    if (status.magic == status_magic) close(status_fd);
}

void report_primary_exit(std::uint32_t code) noexcept {
    send_status({primary_magic,code,{}});
}

void report_child_exit(std::uint32_t code, const ChildReport& report) noexcept {
    send_status({status_magic,code,report});
}

namespace darwin {

int inherited_image_descriptor() { return runner_child() ? image_fd : -1; }
std::uint32_t guest_process_id() { return current_id.load(); }
std::uint32_t guest_parent_id() { return parent_id.load(); }
void begin_launch_tree(std::uint32_t id) {
    // Programs keep process IDs in lock files and temporary names, and take
    // a lock file with their own ID for a live owner. So the first process
    // of a tree gets a new ID each time: a multiple of four, as on Windows,
    // and unrelated to the host's ID.
    if (!runner_child()) current_id = id ? id : 4*(256+arc4random_uniform(16128));
}

Link::~Link() { ::close(fd_); }
void Link::close() noexcept { shutdown(fd_,SHUT_RDWR); }

constexpr std::size_t most_descriptors = 8;

bool Link::send(std::span<const std::uint8_t> data, std::span<const int> fds) {
    if (fds.size() > most_descriptors) return false;
    std::array<std::uint32_t,2> head{static_cast<std::uint32_t>(data.size()),static_cast<std::uint32_t>(fds.size())};
    if (fds.empty()) return write_exact(fd_,head.data(),sizeof head) && write_exact(fd_,data.data(),data.size());
    iovec part{head.data(),sizeof head};
    alignas(cmsghdr) std::array<char,CMSG_SPACE(most_descriptors*sizeof(int))> control{};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = static_cast<socklen_t>(CMSG_SPACE(fds.size_bytes()));
    auto* rights = CMSG_FIRSTHDR(&message);
    rights->cmsg_level = SOL_SOCKET;
    rights->cmsg_type = SCM_RIGHTS;
    rights->cmsg_len = static_cast<socklen_t>(CMSG_LEN(fds.size_bytes()));
    std::memcpy(CMSG_DATA(rights),fds.data(),fds.size_bytes());
    ssize_t sent;
    do { sent = sendmsg(fd_,&message,0); } while (sent < 0 && errno == EINTR);
    if (sent <= 0) return false;
    const auto done = static_cast<std::size_t>(sent);
    return write_exact(fd_,reinterpret_cast<const char*>(head.data())+done,sizeof head-done) &&
           write_exact(fd_,data.data(),data.size());
}

bool Link::answer(const Message& message) {
    if (!send(message.data,message.fds.all())) return false;
    char taken{};
    return !message.fds.size() || read_retry(fd_,&taken,1) == 1;
}

Link::Message Link::receive() {
    std::array<std::uint32_t,2> head{};
    Descriptors fds;
    const auto fill = [&](void* to, std::size_t bytes) {
        auto* out = static_cast<std::uint8_t*>(to);
        while (bytes) {
            const auto count = read_retry(fd_,out,bytes);
            if (count <= 0) return false;
            out += count;
            bytes -= static_cast<std::size_t>(count);
        }
        return true;
    };
    {
        iovec part{head.data(),sizeof head};
        alignas(cmsghdr) std::array<char,CMSG_SPACE(most_descriptors*sizeof(int))> control{};
        msghdr message{};
        message.msg_iov = &part;
        message.msg_iovlen = 1;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        ssize_t count;
        do { count = recvmsg(fd_,&message,0); } while (count < 0 && errno == EINTR);
        if (count <= 0) return {};
        for (auto* item = CMSG_FIRSTHDR(&message); item; item = CMSG_NXTHDR(&message,item)) {
            if (item->cmsg_level != SOL_SOCKET || item->cmsg_type != SCM_RIGHTS) continue;
            for (std::size_t at = CMSG_LEN(0); at+sizeof(int) <= item->cmsg_len; at += sizeof(int)) {
                int fd{};
                std::memcpy(&fd,reinterpret_cast<const char*>(item)+at,sizeof fd);
                fcntl(fd,F_SETFD,FD_CLOEXEC);
                fds.add(fd);
            }
        }
        const auto done = static_cast<std::size_t>(count);
        if (!fill(reinterpret_cast<char*>(head.data())+done,sizeof head-done)) return {};
    }
    Bytes data(head[0]);
    if (!fill(data.data(),data.size())) return {};
    return {std::move(data),std::move(fds)};
}

Link::Message Link::exchange(std::span<const std::uint8_t> data, std::span<const int> fds) {
    std::lock_guard lock(exchange_);
    if (!send(data,fds)) return {};
    auto result = receive();
    if (result.fds.size()) {
        const char taken{};
        write_exact(fd_,&taken,1);
    }
    return result;
}

namespace {
// The process ends with these: no destructors to register at launch.
[[clang::no_destroy]] std::shared_ptr<Link> own_link;
int own_place = -1;
[[clang::no_destroy]] std::vector<Inherited> own_handles;
bool own_suspended{};
[[clang::no_destroy]] std::optional<StartupFields> own_startup;
}
const std::optional<StartupFields>& inherited_startup() { return own_startup; }
std::shared_ptr<Link> parent_link() { return own_link; }
int inherited_place() { return own_place; }
std::vector<Inherited> inherited_handles() { return std::exchange(own_handles,{}); }
bool launched_suspended() { return own_suspended; }

std::optional<std::u16string> inherited_environment() {
    if (!runner_child()) return std::nullopt;
    Fd input(environment_fd);
    struct stat status{};
    if (fstat(input.value, &status) || !S_ISFIFO(status.st_mode))
        throw FileError(6, "missing child environment descriptor");
    // The launch record is length-prefixed. Buffer small consecutive fields
    // without waiting for pipe EOF or buffering large handle payloads twice.
    std::array<std::byte,4096> buffer;
    std::size_t pos = 0, end = 0;
    auto take = [&](void* dst, std::size_t length) {
        auto* out = static_cast<std::byte*>(dst);
        while (length) {
            if (pos == end) {
                const bool direct = length >= buffer.size();
                const auto n = direct ? read_retry(input.value,out,length)
                                      : read_retry(input.value,buffer.data(),buffer.size());
                if (n < 0) fail("read child environment");
                if (!n) throw FileError(13, "truncated child environment");
                if (direct) {
                    out += n;
                    length -= n;
                    continue;
                }
                pos = 0;
                end = static_cast<std::size_t>(n);
            }
            const auto n = std::min(length,end-pos);
            std::memcpy(out,buffer.data()+pos,n);
            pos += n;
            out += n;
            length -= n;
        }
    };
    LaunchInfo info{};
    take(&info, sizeof(info));
    if (info.guest_id <= 2 || info.guest_id >= UINT32_MAX-1 || !info.parent_id || info.parent_id >= info.guest_id ||
        info.units < 2 || info.units > Environment::max_block_units ||
        info.title_units > 32767 || info.desktop_units > 32767 || info.runtime_bytes > 65535 || info.handles > 65536)
        throw FileError(13, "invalid guest launch information");
    std::u16string block(info.units, 0);
    take(block.data(), block.size() * sizeof(char16_t));
    auto& startup = own_startup.emplace(StartupFields{info.startup,std::u16string(info.title_units,0),
                                                      std::u16string(info.desktop_units,0)});
    for (auto* text : {&startup.title,&startup.desktop})
        take(text->data(),text->size()*sizeof(char16_t));
    startup.standard = info.standard;
    startup.runtime_data.resize(info.runtime_bytes);
    take(startup.runtime_data.data(),info.runtime_bytes);
    for (auto count = info.handles; count; --count) {
        HandleInfo head{};
        take(&head,sizeof head);
        if (head.bytes > 1u << 20 || head.descriptors > most_descriptors) throw FileError(13,"invalid inherited handle");
        auto& item = own_handles.emplace_back();
        item.token = head.token;
        item.handle.kind = static_cast<Transfer::Kind>(head.kind);
        item.handle.access = head.access;
        item.handle.flags = head.flags;
        item.handle.data.resize(head.bytes);
        take(item.handle.data.data(),head.bytes);
        for (auto left = head.descriptors; left; --left) {
            int fd{};
            take(&fd,sizeof fd);
            if (fd <= link_fd || fcntl(fd,F_SETFD,FD_CLOEXEC) < 0) throw FileError(13,"invalid inherited descriptor");
            item.handle.fds.add(fd);
        }
    }
    if (fstat(link_fd,&status) || !S_ISSOCK(status.st_mode) || fcntl(link_fd,F_SETFD,FD_CLOEXEC) < 0)
        throw FileError(6,"missing child link");
    own_link = std::make_shared<Link>(link_fd);
    own_suspended = info.suspended;
    own_place = info.place;
    current_id = info.guest_id;
    parent_id = info.parent_id;
    return block;
}

Identifiers::Identifiers() {
    if (!runner_child()) {
        next_ = current_id+2; // the root's own ID and its primary thread's
        return;
    }
    struct stat status{};
    if (fstat(identifiers_fd,&status) || !S_ISREG(status.st_mode) ||
        status.st_nlink != 0 || status.st_size != 0 || status.st_uid != geteuid() ||
        fcntl(identifiers_fd,F_SETFD,FD_CLOEXEC) < 0)
        throw FileError(6,"missing launch-tree identifier descriptor");
    fd_ = identifiers_fd;
}

Identifiers::~Identifiers() {
    if (fd_ >= 0) close(fd_);
}

std::uint32_t Identifiers::reserve(unsigned count) {
    // All inherited descriptors refer to the same open file description.
    // SEEK_CUR reserves a contiguous range in a single atomic operation,
    // with no file content and no host PID or thread ID exposed to guests.
    if (fd_ >= 0) {
        const auto end = lseek(fd_,count,SEEK_CUR);
        if (end < 0 || end > UINT32_MAX || end <= count) return 0;
        return static_cast<std::uint32_t>(end-count);
    }
    if (next_ > UINT32_MAX-count) return 0;
    const auto id = next_;
    next_ += count;
    return id;
}

std::uint32_t Identifiers::thread() {
    std::lock_guard lock(mutex_);
    return reserve(1);
}

std::pair<std::uint32_t,int> Identifiers::process(Files& files) {
    std::lock_guard lock(mutex_);
    if (fd_ < 0) {
        // Stay entirely in memory in single-process programs. An unlinked
        // descriptor is automatically reclaimed with the last descendant.
        Fd dir(files.state_directory());
        const auto name = "launch-ids-" + std::to_string(arc4random());
        Fd file(openat(dir.value,name.c_str(),O_CREAT|O_EXCL|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600));
        if (file.value < 0) fail("create launch identifier descriptor");
        if (unlinkat(dir.value,name.c_str(),0)) fail("unlink launch identifier descriptor");
        if (lseek(file.value,next_,SEEK_SET) < 0) fail("initialize launch identifiers");
        fd_ = file.release();
    }
    const auto id = reserve(2); // Reserve the primary TID together with the PID.
    if (!id) throw FileError(1816,"guest identifier space exhausted");
    return {id,fd_};
}

// The requested size is a hint. Keep both socket endpoints consistent and
// report the actual Darwin quota, bounded independently of guest input.
static void pipe_quota(unsigned requested, int from, int to) {
    if (!requested) return;
    const int size=static_cast<int>(std::clamp(requested,4096u,262144u));
    if (setsockopt(from,SOL_SOCKET,SO_SNDBUF,&size,sizeof size) ||
        setsockopt(to,SOL_SOCKET,SO_RCVBUF,&size,sizeof size)) fail("set pipe quota");
}

std::array<Pipe::Ptr, 2> Pipe::create(unsigned capacity_hint) {
    // A one-way local stream provides a real non-consuming MSG_PEEK. Keeping
    // prefetched bytes in this process would hide them from inherited readers.
    int raw[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, raw)) fail("create pipe");
    std::array<Fd, 2> fds{Fd(raw[0]), Fd(raw[1])};
    const int enabled = 1;
    if (fcntl(raw[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(raw[1], F_SETFD, FD_CLOEXEC) < 0 ||
        shutdown(raw[0], SHUT_WR) ||
        setsockopt(raw[1], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled))) fail("configure pipe");
    pipe_quota(capacity_hint,raw[1],raw[0]);
    return {Ptr(new Pipe(fds[0].release(), true)), Ptr(new Pipe(fds[1].release(), false))};
}

std::array<Pipe::Ptr, 2> Pipe::duplex(unsigned inbound, unsigned outbound) {
    // This pair has no filesystem name, listener or externally reachable
    // endpoint. Only an explicit child stdio redirect receives a descriptor.
    int raw[2];
    if (socketpair(AF_UNIX,SOCK_STREAM,0,raw)) fail("create duplex pipe");
    std::array<Fd,2> fds{Fd(raw[0]),Fd(raw[1])};
    const int enabled = 1;
    for (int fd : raw) {
        if (fcntl(fd,F_SETFD,FD_CLOEXEC) < 0 ||
            setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&enabled,sizeof enabled)) fail("configure duplex pipe");
    }
    // A pending write is in the socket too, beyond the quota that it waits
    // for. The caller watches the quotas themselves.
    const auto room = [](unsigned quota) { return std::clamp(quota,8192u,122880u)*2+16384; };
    pipe_quota(room(inbound),raw[1],raw[0]);
    pipe_quota(room(outbound),raw[0],raw[1]);
    const auto meter = PipeMeter::create();
    std::array<Ptr,2> ends{Ptr(new Pipe(fds[0].release(),true,true)),Ptr(new Pipe(fds[1].release(),true,true))};
    for (unsigned side : {0u,1u}) {
        ends[side]->meter_ = meter;
        ends[side]->side_ = side;
    }
    return ends;
}

std::shared_ptr<PipeMeter> PipeMeter::adopt(int fd) {
    if (fd < 0) return nullptr;
    fcntl(fd,F_SETFD,FD_CLOEXEC);
    void* page = mmap(nullptr,sizeof(Page),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    if (page == MAP_FAILED) { close(fd); return nullptr; }
    return std::shared_ptr<PipeMeter>(new PipeMeter(fd,static_cast<Page*>(page)));
}

std::shared_ptr<PipeMeter> PipeMeter::create() {
    // The name exists only until the next line.
    char name[32];
    std::snprintf(name,sizeof name,"/tmw-%08x%08x",arc4random(),arc4random());
    const int fd = shm_open(name,O_RDWR|O_CREAT|O_EXCL,0600);
    if (fd < 0) fail("create pipe state");
    shm_unlink(name);
    if (ftruncate(fd,sizeof(Page))) { close(fd); fail("size pipe state"); }
    auto meter = adopt(fd);
    if (!meter) fail("map pipe state");
    return meter;
}

PipeMeter::~PipeMeter() {
    munmap(page_,sizeof(Page));
    close(fd_);
}

Pipe::Ptr Pipe::adopt(int fd, int meter, unsigned side) {
    auto pipe = Ptr(new Pipe(fd,true,true));
    pipe->meter_ = PipeMeter::adopt(meter);
    pipe->side_ = side & 1;
    return pipe;
}

int Pipe::copy_meter() const { return meter_ ? duplicate(meter_->descriptor()).release() : -1; }

void Pipe::mark(bool sent, std::size_t bytes) {
    if (!meter_) return;
    if (sent) meter_->page().flows[side_].marks_sent += bytes;
    else meter_->page().flows[side_^1].marks_taken += bytes;
}

std::uint64_t Pipe::payload_sent() const {
    if (!meter_) return 0;
    const auto& flow = meter_->page().flows[side_];
    return flow.sent-flow.marks_sent;
}

std::uint64_t Pipe::payload_taken() const {
    if (!meter_) return 0;
    const auto& flow = meter_->page().flows[side_];
    return flow.taken-flow.marks_taken;
}

void Pipe::drop() noexcept {
    if (meter_) meter_->page().dropped = 1;
    disconnect();
}

unsigned Pipe::capacity() const {
    int bytes{};
    socklen_t length=sizeof bytes;
    if (getsockopt(fd_,SOL_SOCKET,writable_ ? SO_SNDBUF : SO_RCVBUF,&bytes,&length)) fail("pipe buffer capacity");
    return static_cast<unsigned>(std::max(bytes,0));
}

void Pipe::disconnect() noexcept { shutdown(fd_,SHUT_RDWR); }

bool Pipe::peer_closed() const noexcept {
    // The host refuses even an empty message once the other end has gone.
    char nothing{};
    return send(fd_,&nothing,0,MSG_DONTWAIT) < 0 && errno == EPIPE;
}

std::size_t Pipe::queued() const {
    if (meter_) {
        // The reader may count a byte before its writer does.
        const auto& flow = meter_->page().flows[side_];
        const auto taken = flow.taken.load(), sent = flow.sent.load();
        return sent > taken ? static_cast<std::size_t>(sent-taken) : 0;
    }
    int bytes{};
    socklen_t length = sizeof bytes;
    if (getsockopt(fd_,SOL_SOCKET,SO_NWRITE,&bytes,&length)) fail("pipe bytes pending");
    return static_cast<std::size_t>(std::max(bytes,0));
}

std::optional<std::size_t> Pipe::try_read(void* data, std::size_t bytes) {
    // A zero-byte read on a byte pipe waits for readability without consuming
    // the queued byte. Use an actual peek so peer closure is also observable.
    std::byte probe{};
    ssize_t n;
    do {
        n = recv(fd_,bytes ? data : &probe,bytes ? bytes : 1,MSG_DONTWAIT | (bytes ? 0 : MSG_PEEK));
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) return std::nullopt;
    if (n < 0) fail("receive duplex pipe");
    if (!n) throw FileError(109,"pipe closed");
    if (bytes && meter_) meter_->page().flows[side_^1].taken += static_cast<std::uint64_t>(n);
    return bytes ? static_cast<std::size_t>(n) : 0;
}

std::size_t Pipe::try_write(const void* data, std::size_t bytes) {
    if (!bytes) return 0;
    // MSG_DONTWAIT alone can block on a saturated Unix socket on Darwin.
    // Restore the mode before this private endpoint can be inherited.
    const auto flags = fcntl(fd_,F_GETFL);
    if (flags < 0 || fcntl(fd_,F_SETFL,flags | O_NONBLOCK)) fail("set duplex pipe nonblocking");
    ssize_t n;
    do { n = send(fd_,data,bytes,MSG_DONTWAIT); } while (n < 0 && errno == EINTR);
    const auto error = errno;
    if (fcntl(fd_,F_SETFL,flags)) fail("restore duplex pipe mode");
    if (n < 0 && (error == EWOULDBLOCK || error == EAGAIN)) return 0;
    if (n < 0) fail("send duplex pipe",error);
    if (meter_) meter_->page().flows[side_].sent += static_cast<std::uint64_t>(n);
    return static_cast<std::size_t>(n);
}

unsigned Pipe::standard_type(unsigned index) {
    if (index >= 3) return 0;
    struct stat st{};
    if (fstat(static_cast<int>(index), &st)) return 0;
    if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) return 3;
    if (S_ISCHR(st.st_mode)) return 2;
    return S_ISREG(st.st_mode) ? 1 : 0;
}

Pipe::Ptr Pipe::inherited_stream(unsigned index) {
    const bool child = runner_child();
    if (index >= 3 || (index != 0 && !child)) return {};
    struct stat status{};
    if (fstat(static_cast<int>(index),&status)) return {};
    if (index == 0 && (!child || S_ISREG(status.st_mode))) {
        // A top-level runner forwards redirected host input (a pipe, socket
        // or regular file), and a child forwards an inherited file.
        // Terminals and devices remain an empty stream, so an unattended
        // launch never waits for interactive input.
        if (!(S_ISFIFO(status.st_mode) || S_ISSOCK(status.st_mode) || S_ISREG(status.st_mode))) return {};
        const int source = fcntl(0,F_DUPFD_CLOEXEC,3);
        if (source < 0) return {};
        auto ends = create();
        const int sink = fcntl(ends[1]->fd_,F_DUPFD_CLOEXEC,3);
        ends[1].reset();
        if (sink < 0) { close(source); return {}; }
        std::thread([source,sink] {
            char buffer[65536];
            for (;;) {
                ssize_t n;
                do { n = ::read(source,buffer,sizeof buffer); } while (n < 0 && errno == EINTR);
                if (n <= 0) break;
                for (ssize_t done = 0; done < n;) {
                    ssize_t sent;
                    do { sent = send(sink,buffer+done,static_cast<std::size_t>(n-done),0); }
                    while (sent < 0 && errno == EINTR);
                    if (sent <= 0) { done = -1; break; }
                    done += sent;
                }
            }
            close(source);
            close(sink);
        }).detach();
        return std::move(ends[0]);
    }
    if (!S_ISSOCK(status.st_mode)) return {};
    return Ptr(new Pipe(duplicate(static_cast<int>(index)).release(), !index));
}

Pipe::~Pipe() { close(fd_); }

int Pipe::copy_descriptor() const { return duplicate(fd_).release(); }

void Pipe::nowait(bool mode) {
    // All socket attempts are nonblocking. Only the local guest policy
    // controls whether readiness is awaited after an EWOULDBLOCK result.
    nowait_.store(mode);
}

namespace {

// Cache the runner binary path once per process instead of calling
// _NSGetExecutablePath twice and allocating a buffer on every CreateProcess.
const std::string& runner_path() {
    static const std::string* const path = [] {
        std::uint32_t length{};
        _NSGetExecutablePath(nullptr, &length);
        auto* buf = new std::string(length, '\0');
        if (_NSGetExecutablePath(buf->data(), &length)) {
            delete buf;
            throw FileError(2, "cannot locate native runner");
        }
        const auto nul = buf->find('\0');
        if (nul != std::string::npos) buf->resize(nul);
        return buf;
    }();
    return *path;
}

// Per-thread reusable non-blocking wakeup pipe for synchronous pipe waits.
// Avoids pipe() + 3x fcntl() + 2x close() syscalls on every blocking transfer.
struct ThreadWakePipe {
    int read_fd{-1};
    int write_fd{-1};
    ~ThreadWakePipe() {
        if (read_fd >= 0) close(read_fd);
        if (write_fd >= 0) close(write_fd);
    }
    bool ensure() noexcept {
        if (read_fd >= 0) return true;
        int fds[2];
        if (pipe(fds)) return false;
        if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(fds[1], F_SETFL, O_NONBLOCK) < 0 ||
            fcntl(fds[1], F_SETNOSIGPIPE, 1) < 0) {
            close(fds[0]);
            close(fds[1]);
            return false;
        }
        read_fd = fds[0];
        write_fd = fds[1];
        return true;
    }
    void drain() noexcept {
        char scratch[64];
        for (;;) {
            const auto n = ::read(read_fd, scratch, sizeof scratch);
            if (n > 0) continue;
            if (n < 0 && errno == EINTR) continue;
            break;
        }
    }
};

// Allocate a wakeup fd lazily once per thread when a synchronous transfer
// would block. A shutdown() would also close endpoints inherited by another
// guest process.
void wait_pipe(int descriptor, short events, Cancellation& stop) {
    thread_local ThreadWakePipe wake;
    if (!wake.ensure()) fail("pipe");
    std::atomic<bool> signaled{false};
    pollfd polls[]{{descriptor, events, 0}, {wake.read_fd, POLLIN, 0}};
    int ready{};
    {
        Cancellation::Wake interrupt(stop, [&] {
            signaled.store(true, std::memory_order_relaxed);
            const char byte{};
            while (::write(wake.write_fd, &byte, 1) < 0 && errno == EINTR) {}
        });
        do { ready = poll(polls, 2, -1); } while (ready < 0 && errno == EINTR);
    }
    if (signaled.load(std::memory_order_relaxed) || polls[1].revents) wake.drain();
    if (ready < 0) fail("wait for synchronous pipe transfer");
    if (stop.stop_requested() || polls[1].revents) throw FileError(995, "pipe operation interrupted");
}

} // namespace

std::size_t Pipe::read(void* data, std::size_t size, Cancellation& stop) {
    if (!readable_) throw FileError(5,"not a pipe reader");
    if (!size) return 0;
    for (;;) {
        if (stop.stop_requested()) throw FileError(995,"pipe read interrupted");
        if (const auto received = try_read(data,size)) return *received;
        if (nowait()) throw FileError(232,"empty pipe");
        wait_pipe(fd_,POLLIN,stop);
    }
}

std::size_t Pipe::write(const void* data, std::size_t size, Cancellation& stop) {
    if (!writable_) throw FileError(5,"not a pipe writer");
    std::lock_guard lock(mutex_);
    auto* bytes = static_cast<const std::byte*>(data);
    for (std::size_t pos=0; pos<size;) {
        if (stop.stop_requested()) throw FileError(995,"pipe write interrupted");
        const auto sent = try_write(bytes+pos,size-pos);
        pos += sent;
        if (nowait()) return pos;
        if (!sent) wait_pipe(fd_,POLLOUT,stop);
    }
    return size;
}

std::pair<std::size_t, std::size_t> Pipe::peek(void* data, std::size_t size) {
    if (!readable_) throw FileError(5, "not a pipe reader");
    std::lock_guard lock(mutex_);
    // Probe a single byte for size-only requests so EOF remains distinguishable
    // from an empty pipe whose writer is still open.
    std::byte probe{};
    ssize_t n;
    do {
        n = recv(fd_, size ? data : &probe, size ? size : 1, MSG_PEEK | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return {0, 0};
    if (n < 0) fail("peek pipe");
    if (!n) throw FileError(109, "pipe closed");
    const auto count = static_cast<std::size_t>(n);
    return {size ? count : 0, std::max(count, available(fd_))};
}

std::shared_ptr<Child> Child::spawn(const File& image, std::vector<std::string> arguments,
                                    const std::array<Redirect, 3>& redirects,
                                    std::u16string environment, StartupFields startup,
                                    std::uint32_t guest_id, int identifiers, bool suspended,
                                    std::shared_ptr<Shared> arena, Shared::Ref place,
                                    std::vector<Inherited> handles) {
    check_process_limit();
    const auto& host = runner_path();
    std::vector<Fd> sources;
    auto above_targets = [&](int fd) -> int {
        if (fd > link_fd) return fd;
        return sources.emplace_back(duplicate(fd)).value;
    };
    const int executable_fd = above_targets(image.descriptor());
    std::array<char, MAXPATHLEN> path{};
    if (fcntl(executable_fd, F_GETPATH, path.data())) fail("child image path");

    // Spawn only this executable. No shell, PATH search, arbitrary dylib
    // environment or unrelated open descriptors are inherited. The time zone
    // and the limits chosen for a run hold for its whole process tree.
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 3);
    argv.push_back(const_cast<char*>(host.c_str()));
    for (auto& arg : arguments) argv.push_back(arg.data());
    argv.push_back(path.data());
    argv.push_back(nullptr);
    char marker[] = "TRANSMUTE_WIN64_CHILD=1";
    std::vector<std::string> settings;
    settings.reserve(3);
    for (const char* name : {"TRANSMUTE_TIME_ZONE","TRANSMUTE_MAX_PROCESSES","TRANSMUTE_COMMIT_LIMIT"})
        if (const char* value = std::getenv(name)) settings.push_back(std::string(name)+"="+value);
    std::vector<char*> env;
    env.reserve(settings.size() + 2);
    env.push_back(marker);
    for (auto& setting : settings) env.push_back(setting.data());
    env.push_back(nullptr);
    auto status = private_pipe();
    auto channel = private_pipe();
    SpawnActions launch;
    if (auto err = posix_spawnattr_setflags(&launch.attributes, POSIX_SPAWN_CLOEXEC_DEFAULT))
        fail("close unrelated descriptors", err);
    std::size_t extra_fds = 8;
    std::size_t passed_bytes = 0;
    for (const auto& item : handles) {
        extra_fds += item.handle.fds.size();
        passed_bytes += sizeof(HandleInfo) + item.handle.data.size() + item.handle.fds.size() * sizeof(int);
    }
    sources.reserve(extra_fds);
    for (int i = 0; i < 3; ++i) {
        const auto& redirect = redirects[i];
        const int from = redirect.pipe ? redirect.pipe->fd_
            : redirect.file ? redirect.file->descriptor() : redirect.standard;
        if (from < 0) launch.redirect(-1, i);
        else launch.redirect(above_targets(from), i);
    }
    launch.redirect(above_targets(status[1].value), status_fd);
    launch.redirect(executable_fd, image_fd);
    launch.redirect(above_targets(channel[0].value), environment_fd);
    launch.redirect(above_targets(identifiers), identifiers_fd);
    int ends[2];
    if (socketpair(AF_UNIX,SOCK_STREAM,0,ends)) fail("child link");
    Fd near(ends[0]), far(ends[1]);
    const int quiet = 1;
    for (const int end : ends)
        if (fcntl(end,F_SETFD,FD_CLOEXEC) < 0 || setsockopt(end,SOL_SOCKET,SO_NOSIGPIPE,&quiet,sizeof quiet))
            fail("configure child link");
    launch.redirect(above_targets(far.value),link_fd);
    // Descriptors of inherited handles keep their numbers.
    std::vector<std::uint8_t> passed;
    passed.reserve(passed_bytes);
    const auto pass = [&](const auto& value) {
        const auto* from = reinterpret_cast<const std::uint8_t*>(&value);
        passed.insert(passed.end(),from,from+sizeof value);
    };
    for (const auto& item : handles) {
        const auto& handle = item.handle;
        pass(HandleInfo{item.token,static_cast<std::uint32_t>(handle.kind),handle.access,handle.flags,
                        static_cast<std::uint32_t>(handle.data.size()),static_cast<std::uint32_t>(handle.fds.size())});
        passed.insert(passed.end(),handle.data.begin(),handle.data.end());
        for (const int fd : handle.fds.all()) {
            const auto& copy = sources.emplace_back(duplicate(fd));
            if (auto err = posix_spawn_file_actions_addinherit_np(&launch.actions,copy.value)) fail("inherit handle",err);
            pass(copy.value);
        }
    }

    // Event-driven reaper using GCD read + proc sources on USER_INITIATED QoS:
    // zero blocked worker threads per live child process.
    struct Reaper {
        std::shared_ptr<Child> child;
        int status_fd{-1};
        pid_t pid{};
        dispatch_source_t read_source{};
        dispatch_source_t proc_source{};
        std::array<std::byte, sizeof(Status)> buf{};
        std::size_t filled{0};
        Status final_status{};
        bool has_final{false};
        bool primary_published{false};
        bool read_done{false};
        std::atomic<bool> reaped{false};

        ~Reaper() {
            if (status_fd >= 0) ::close(status_fd);
        }

        void finish_reap() {
            if (reaped.exchange(true, std::memory_order_acq_rel)) return;
            // Observe death without freeing the pid. Reap and publish under
            // the same mutex used by terminate(), so it can only signal this
            // exact, unreaped child of our own posix_spawn.
            siginfo_t info{};
            while (waitid(P_PID, pid, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR) {}
            std::unique_lock lock(child->mutex_);
            int state{};
            pid_t waited;
            do { waited = waitpid(pid, &state, 0); } while (waited < 0 && errno == EINTR);
            std::uint32_t exit_code = 0xc0000001u;
            ChildReport report{.count = 1, .missing = 1};
            if (waited == pid && WIFEXITED(state)) {
                if (has_final && final_status.magic == status_magic) {
                    exit_code = final_status.code;
                    report = final_status.report;
                } else exit_code = static_cast<std::uint32_t>(WEXITSTATUS(state));
            }
            if (waited == pid && WIFSIGNALED(state)) {
                if (child->termination_) exit_code = *child->termination_;
                else if (child->place_) {
                    // Another process or a job may have ended it.
                    child->arena_->ended(child->place_);
                    if (const auto st = child->arena_->status(child->place_); st && st->code)
                        exit_code = *st->code;
                }
            }
            child->link_->close();
            if (child->place_) child->arena_->ended(child->place_, exit_code);
            child->started_ = true;
            child->report_ = report;
            child->code_ = exit_code;
            if (!child->primary_code_) child->primary_code_ = exit_code;
            auto wake = std::move(child->wake_);
            auto observers = std::move(child->observers_);
            lock.unlock();
            child->changed_.notify_all();
            if (wake) wake();
            for (auto& observer : observers) observer(exit_code);
            if (dispatch_source_t src = std::exchange(proc_source, nullptr)) {
                dispatch_source_cancel(src);
                dispatch_release(src);
            }
        }

        void begin_wait_exit(const std::shared_ptr<Reaper>& self) {
            siginfo_t info{};
            int res;
            do { res = waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT); } while (res < 0 && errno == EINTR);
            if ((res == 0 && info.si_pid == pid) || (res < 0 && errno == ECHILD)) {
                finish_reap();
                return;
            }
            dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
            dispatch_source_t src = dispatch_source_create(
                DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid), DISPATCH_PROC_EXIT, queue);
            if (!src) {
                dispatch_async_f(queue, new std::shared_ptr<Reaper>(self), [](void* ctx) {
                    const std::unique_ptr<std::shared_ptr<Reaper>> holder(static_cast<std::shared_ptr<Reaper>*>(ctx));
                    (*holder)->finish_reap();
                });
                return;
            }
            proc_source = src;
            dispatch_set_context(src, new std::shared_ptr<Reaper>(self));
            dispatch_source_set_event_handler_f(src, [](void* ctx) {
                const auto& r = *static_cast<std::shared_ptr<Reaper>*>(ctx);
                r->finish_reap();
            });
            dispatch_set_finalizer_f(src, [](void* ctx) {
                delete static_cast<std::shared_ptr<Reaper>*>(ctx);
            });
            dispatch_activate(src);
            if (reaped.load(std::memory_order_acquire)) return;
            info = {};
            do { res = waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT); } while (res < 0 && errno == EINTR);
            if ((res == 0 && info.si_pid == pid) || (res < 0 && errno == ECHILD)) {
                finish_reap();
            }
        }

        void on_readable(const std::shared_ptr<Reaper>& self) {
            if (read_done) return;
            for (;;) {
                const auto n = read_retry(status_fd, buf.data() + filled, buf.size() - filled);
                if (n > 0) {
                    filled += static_cast<std::size_t>(n);
                    if (filled == buf.size()) {
                        Status msg{};
                        std::memcpy(&msg, buf.data(), sizeof msg);
                        filled = 0;
                        // A primary thread can exit long before its process. Publish
                        // that status immediately so the parent can release a surviving
                        // worker (e.g. by writing its inherited input pipe).
                        if (msg.magic == primary_magic && !primary_published) {
                            primary_published = true;
                            std::unique_lock lock(child->mutex_);
                            child->primary_code_ = msg.code;
                            // Keep the process wake registered for wait-all on both.
                            auto wake = child->wake_;
                            lock.unlock();
                            child->changed_.notify_all();
                            if (wake) wake();
                        } else if (msg.magic == status_magic) {
                            final_status = msg;
                            has_final = true;
                        }
                    }
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
                read_done = true;
                if (dispatch_source_t src = std::exchange(read_source, nullptr)) {
                    dispatch_source_cancel(src);
                    dispatch_release(src);
                }
                begin_wait_exit(self);
                return;
            }
        }

        void run_blocking() {
            for (;;) {
                const auto n = read_retry(status_fd, buf.data() + filled, buf.size() - filled);
                if (n <= 0) break;
                filled += static_cast<std::size_t>(n);
                if (filled == buf.size()) {
                    Status msg{};
                    std::memcpy(&msg, buf.data(), sizeof msg);
                    filled = 0;
                    if (msg.magic == primary_magic && !primary_published) {
                        primary_published = true;
                        std::unique_lock lock(child->mutex_);
                        child->primary_code_ = msg.code;
                        auto wake = child->wake_;
                        lock.unlock();
                        child->changed_.notify_all();
                        if (wake) wake();
                    } else if (msg.magic == status_magic) {
                        final_status = msg;
                        has_final = true;
                    }
                }
            }
            if (status_fd >= 0) ::close(std::exchange(status_fd, -1));
            finish_reap();
        }
    };

    auto child = std::make_shared<Child>();
    child->arena_ = std::move(arena);
    child->place_ = place;
    pid_t pid{};
    if (auto err = posix_spawn(&pid, host.c_str(), &launch.actions, &launch.attributes, argv.data(), env.data()))
        fail("spawn native runner", err);
    if (place) child->arena_->launched(place, pid);
    child->link_ = std::make_shared<Link>(near.release());
    child->started_ = !suspended;
    child->id_ = guest_id;
    child->host_pid_ = static_cast<std::uint32_t>(pid);
    sources.clear();
    close(status[1].release());

    // Pass a snapshot on an anonymous private fd. Guest PATH and other
    // variables must never influence Darwin startup or appear in argv. It is
    // complete before CreateProcess returns: this process may end right then.
    {
        close(channel[0].release()); // so that a dead child ends the write
        const LaunchInfo info{guest_id,guest_process_id(),static_cast<std::uint32_t>(environment.size()),suspended,
                              place ? static_cast<int>(place.index) : -1,startup.values,startup.standard,
                              static_cast<std::uint32_t>(startup.title.size()),
                              static_cast<std::uint32_t>(startup.desktop.size()),
                              static_cast<std::uint32_t>(startup.runtime_data.size()),
                              static_cast<std::uint32_t>(handles.size())};
        std::vector<std::uint8_t> message;
        message.reserve(sizeof info +
                        (environment.size() + startup.title.size() + startup.desktop.size()) * sizeof(char16_t) +
                        startup.runtime_data.size() + passed.size());
        const auto add = [&](const void* data, std::size_t size) {
            const auto* from = static_cast<const std::uint8_t*>(data);
            message.insert(message.end(),from,from+size);
        };
        add(&info,sizeof info);
        for (const auto* text : {&environment,&startup.title,&startup.desktop}) add(text->data(),text->size()*sizeof(char16_t));
        add(startup.runtime_data.data(),startup.runtime_data.size());
        add(passed.data(),passed.size());
        // A child that has ended already reports so by its status.
        write_exact(channel[1].value,message.data(),message.size());
        close(channel[1].release());
    }

    // Independent event-driven reaping avoids zombies even when the guest
    // immediately closes both handles, without dedicating a blocked GCD
    // worker thread per live child.
    auto reaper = std::make_shared<Reaper>();
    reaper->child = child;
    reaper->status_fd = status[0].release();
    reaper->pid = pid;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    const bool nonblock = fcntl(reaper->status_fd, F_SETFL, O_NONBLOCK) == 0;
    dispatch_source_t read_src = nonblock
        ? dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, static_cast<uintptr_t>(reaper->status_fd), 0, queue)
        : nullptr;
    if (read_src) {
        reaper->read_source = read_src;
        dispatch_set_context(read_src, new std::shared_ptr<Reaper>(reaper));
        dispatch_source_set_event_handler_f(read_src, [](void* ctx) {
            const auto r = *static_cast<std::shared_ptr<Reaper>*>(ctx);
            r->on_readable(r);
        });
        dispatch_source_set_cancel_handler_f(read_src, [](void* ctx) {
            const auto& r = *static_cast<std::shared_ptr<Reaper>*>(ctx);
            if (r->status_fd >= 0) ::close(std::exchange(r->status_fd, -1));
        });
        dispatch_set_finalizer_f(read_src, [](void* ctx) {
            delete static_cast<std::shared_ptr<Reaper>*>(ctx);
        });
        dispatch_activate(read_src);
    } else {
        if (nonblock) fcntl(reaper->status_fd, F_SETFL, 0);
        dispatch_async_f(queue, new std::shared_ptr<Reaper>(reaper), [](void* ctx) {
            const std::unique_ptr<std::shared_ptr<Reaper>> holder(static_cast<std::shared_ptr<Reaper>*>(ctx));
            (*holder)->run_blocking();
        });
    }
    return child;
}

Child::~Child() = default;

std::shared_ptr<Child> Child::attach(std::shared_ptr<Shared> arena, Shared::Ref place, std::uint32_t id) {
    auto child = std::make_shared<Child>();
    child->id_ = id;
    child->arena_ = arena;
    child->place_ = place;
    child->foreign_ = child->started_ = true;
    arena->on_end(place,[weak = std::weak_ptr(child)] {
        const auto child = weak.lock();
        if (!child) return;
        const auto status = child->arena_->status(child->place_);
        const auto code = status && status->code ? *status->code : 0xc0000001u;
        std::unique_lock lock(child->mutex_);
        child->code_ = code;
        if (child->link_) child->link_->close();
        auto wake = std::move(child->wake_);
        auto observers = std::move(child->observers_);
        lock.unlock();
        child->changed_.notify_all();
        if (wake) wake();
        for (auto& observer : observers) observer(code);
    });
    return child;
}

Link::Message Child::exchange(std::span<const std::uint8_t> data, std::span<const int> fds) {
    std::shared_ptr<Link> link;
    {
        std::lock_guard lock(mutex_);
        link = link_;
    }
    if (!link) {
        const int fd = arena_->connect(place_);
        if (fd < 0) return {};
        link = std::make_shared<Link>(fd);
        std::lock_guard lock(mutex_);
        if (link_) link = link_;
        else link_ = link;
    }
    return link->exchange(data,fds);
}

std::optional<unsigned> Child::hold_primary() {
    std::lock_guard lock(mutex_);
    if (started_ || primary_code_) return std::nullopt;
    return ++holds_;
}

bool Child::started() {
    std::lock_guard lock(mutex_);
    return started_;
}

void Child::start_with(std::function<Link::Bytes()> order) {
    std::lock_guard lock(mutex_);
    order_ = std::move(order);
}

unsigned Child::resume_primary() {
    std::lock_guard lock(mutex_);
    if (primary_code_ || termination_) throw FileError(31,"child thread has exited");
    if (started_) return 0;
    if (holds_) return 1+holds_--;
    started_ = true;
    // The child sends no answer: its runtime may still be starting up.
    const auto order = order_ ? std::exchange(order_,{})() : Link::Bytes{start_child};
    if (!link_->send(order)) throw FileError(31,"failed to resume child");
    return 1;
}

void Child::cancel_start() {
    // All guest threads in the launch owner are done. No remaining caller
    // can release this startup gate. Let the child exit without a PE entry.
    std::lock_guard lock(mutex_);
    if (!started_ && link_) link_->close();
}

void Child::notify_exit(std::function<void()> wake) {
    std::lock_guard lock(mutex_);
    // One monitor serves all registered waits in the parent. A child
    // already reaped is immediately ready when the monitor first checks.
    if (!code_) wake_ = std::move(wake);
}

void Child::on_exit(std::function<void(std::uint32_t)> observer) {
    std::unique_lock lock(mutex_);
    if (!code_) {
        observers_.push_back(std::move(observer));
        return;
    }
    const auto code = *code_;
    lock.unlock();
    observer(code);
}

bool Child::terminate(std::uint32_t exit_code) {
    if (foreign_) return arena_->terminate(place_,exit_code);
    std::lock_guard lock(mutex_);
    if (code_ || termination_ || !host_pid_) return false;
    siginfo_t info{};
    int result;
    do { result = waitid(P_PID, host_pid_, &info, WEXITED | WNOHANG | WNOWAIT); } while (result < 0 && errno == EINTR);
    if (result != 0 || info.si_pid) return false;
    // Another process may notice the end before this one does.
    if (place_) arena_->condemn(place_,exit_code);
    if (kill(static_cast<pid_t>(host_pid_), SIGKILL)) return false;
    termination_ = exit_code;
    return true;
}

bool Child::wait(std::uint32_t milliseconds, Cancellation& stop, bool primary) {
    Cancellation::Wake interrupt(stop,[this] {
        std::lock_guard lock(mutex_);
        changed_.notify_all();
    });
    std::unique_lock lock(mutex_);
    const auto& status = primary && !foreign_ ? primary_code_ : code_;
    const auto finished = [&] { return status.has_value() || stop.stop_requested(); };
    if (milliseconds == UINT32_MAX) changed_.wait(lock,finished);
    else changed_.wait_for(lock,std::chrono::milliseconds(milliseconds),finished);
    if (!status && stop.stop_requested()) throw FileError(995,"child wait interrupted");
    return status.has_value();
}

ChildReport Child::join() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock,[&] { return code_.has_value(); });
    return report_;
}

std::optional<std::uint32_t> Child::exit_code(bool primary) {
    std::unique_lock lock(mutex_);
    if (foreign_ && primary && !code_) {
        lock.unlock();
        const auto status = arena_->status(place_);
        return status ? status->primary : std::nullopt;
    }
    return primary && !foreign_ ? primary_code_ : code_;
}

} // namespace darwin
} // namespace transmute::win64
