#include "win64/runtime/host_sockets.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/completion.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/network.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <set>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace transmute::win64 {
namespace {

using namespace net;
using Name = std::string_view;
using Lock = std::unique_lock<std::mutex>;
using Int = std::int32_t;
using Clock = std::chrono::steady_clock;
struct Failure { unsigned code; };

constexpr Dword fd_read = 1, fd_write = 2, fd_oob = 4, fd_accept = 8, fd_connect = 16, fd_close = 32;
constexpr Dword fd_valid = 0x3ff;
constexpr Dword msg_oob = 1, msg_peek = 2, msg_dontroute = 4, msg_waitall = 8, msg_push_immediate = 0x20,
    msg_partial = 0x8000;
constexpr std::size_t transfer_limit = 1 << 20, datagram_limit = 65536 + 4096;
constexpr std::size_t set_limit = 1024;
constexpr Dword pending_status = 0x103;
constexpr Va handle_first = 0x1e0000; // distinct from the private namespace

// Win64 WSABUF.
struct Span { Dword length, padding; Va data; };
static_assert(sizeof(Span) == 16);

struct Spans {
    std::vector<Span> list;
    std::size_t total{};

    void single(Va data, Dword length) {
        list.assign(1,Span{length,0,data});
        total = length;
        if (length && !data) throw Failure{wsa_fault};
    }
    void load(Memory& m, Va array, Dword count) {
        if (!count || count > 1024) throw Failure{wsa_invalid};
        if (!array) throw Failure{wsa_fault};
        list.resize(count);
        m.read(array,list.data(),count * sizeof(Span));
        total = 0;
        for (const auto& s : list) {
            if (s.length && !s.data) throw Failure{wsa_fault};
            total += s.length;
        }
    }
    template<class F> void visit(std::size_t size, F f) const {
        std::size_t offset{};
        for (const auto& s : list) {
            if (offset >= size) break;
            const auto n = std::min<std::size_t>(s.length,size - offset);
            if (n) f(s.data,offset,n);
            offset += n;
        }
    }
    void check_write(Memory& m, std::size_t size) const {
        visit(size,[&](Va a, std::size_t, std::size_t n) { m.check_write(a,n); });
    }
    void scatter(Memory& m, const std::byte* src, std::size_t size) const {
        visit(size,[&](Va a, std::size_t o, std::size_t n) { m.write(a,src + o,n); });
    }
    // Copy guest bytes [start, start+size) of the logical buffer.
    void gather(Memory& m, std::byte* dst, std::size_t start, std::size_t size) const {
        std::size_t offset{};
        for (const auto& s : list) {
            if (size == 0) break;
            if (offset + s.length <= start) { offset += s.length; continue; }
            const auto skip = start > offset ? start - offset : 0;
            const auto n = std::min<std::size_t>(s.length - skip,size);
            m.read(s.data + skip,dst,n);
            dst += n;
            size -= n;
            start += n;
            offset += s.length;
        }
    }
};

// One wake pipe per host thread that waits in poll(2).
struct WakePipe {
    int read_end{-1}, write_end{-1};
    WakePipe() {
        int fds[2];
        if (::pipe(fds) == 0) {
            read_end = fds[0];
            write_end = fds[1];
            for (int fd : fds) {
                ::fcntl(fd,F_SETFL,::fcntl(fd,F_GETFL) | O_NONBLOCK);
                ::fcntl(fd,F_SETFD,FD_CLOEXEC);
            }
        }
    }
    ~WakePipe() {
        if (read_end >= 0) ::close(read_end);
        if (write_end >= 0) ::close(write_end);
    }
    void drain() const {
        char bytes[64];
        while (::read(read_end,bytes,sizeof bytes) > 0) {}
    }
};

WakePipe& thread_pipe() {
    thread_local WakePipe pipe;
    return pipe;
}

void poke(int fd) {
    const char byte = 1;
    [[maybe_unused]] const auto n = ::write(fd,&byte,1);
}

enum class Op { Receive, Send, Accept, Connect, Disconnect };

struct Socket;

// One overlapped request. Guest pointers stay guest addresses until the
// request completes. Completion writes OVERLAPPED.Internal and InternalHigh.
struct Request {
    Op op{};
    Va overlapped{}, flags_out{}, from{}, from_length{};
    int host_flags{};
    Spans spans;
    HostAddress to;
    bool has_to{}, datagram{};
    std::size_t done{};
    // AcceptEx: the listening socket owns the completion.
    std::shared_ptr<Socket> owner, target;
    Va accept_buffer{};
    Dword receive_bytes{}, local_bytes{}, remote_bytes{};
    bool accepted{};
    std::string local, remote;
    std::function<void()> signal;
    std::function<void(unsigned,unsigned)> apc;
};

struct Socket {
    int fd{-1};
    int family{}, type{}, protocol{};
    bool nonblocking{}, listening{}, connecting{}, connected{}, bound{}, closed{};
    bool shut_send{}, shut_receive{}, oob_inline{}, exclusive{}, reuse{}, stalled{}, eof_seen{};
    unsigned pending_error{};
    Dword receive_timeout{}, send_timeout{};
    Clock::time_point connected_at{};
    // WSAEventSelect
    Va event{};
    std::function<void()> signal;
    std::function<void(Dword,unsigned)> post; // WSAAsyncSelect: one window message per event
    Dword mask{}, recorded{}, reported{};
    std::array<Int,10> codes{};
    // Overlapped requests by direction.
    std::deque<std::shared_ptr<Request>> reads, writes, accepts;
    std::shared_ptr<Request> connect_request;
    CompletionPorts::Binding completion;

    bool datagram() const { return type != 1; }
    ~Socket() { if (fd >= 0) ::close(fd); }
};
using Shared = std::shared_ptr<Socket>;

int host_family(int family) {
    if (family == af_inet) return AF_INET;
    if (family == af_inet6) return AF_INET6;
    return -1;
}

int host_receive_flags(Dword flags) {
    int host = 0;
    if (flags & msg_oob) host |= MSG_OOB;
    if (flags & msg_peek) host |= MSG_PEEK;
    if (flags & msg_waitall) host |= MSG_WAITALL;
    return host;
}

int host_send_flags(Dword flags) {
    int host = 0;
    if (flags & msg_oob) host |= MSG_OOB;
    if (flags & msg_dontroute) host |= MSG_DONTROUTE;
    return host;
}

void prepare(int fd, int family) {
    ::fcntl(fd,F_SETFL,::fcntl(fd,F_GETFL) | O_NONBLOCK);
    ::fcntl(fd,F_SETFD,FD_CLOEXEC);
    const int one = 1;
    ::setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof one);
    // Windows IPv6 sockets default to IPV6_V6ONLY.
    if (family == AF_INET6) ::setsockopt(fd,IPPROTO_IPV6,IPV6_V6ONLY,&one,sizeof one);
}

// Fixed values of the documented WSAPROTOCOL_INFOW layout (628 bytes).
std::array<std::byte,628> protocol_info(const Socket& s, bool wide) {
    std::array<std::byte,628> info{};
    const auto put = [&](std::size_t offset, Dword value) { std::memcpy(info.data() + offset,&value,4); };
    const bool stream = !s.datagram();
    put(0,stream ? 0x20066u : 0x20609u); // XP1_* service flags, IFS handles
    put(16,8);                           // PFL_MATCHES_PROTOCOL_ZERO
    put(36,stream ? 1001u : 1002u);      // catalog entry
    put(40,1);                           // BASE_PROTOCOL chain length
    put(72,2);
    put(76,Dword(s.family));
    put(80,s.family == af_inet6 ? 28u : 16u);
    put(84,s.family == af_inet6 ? 28u : 16u);
    put(88,Dword(s.type));
    put(92,Dword(s.protocol ? s.protocol : stream ? 6 : 17));
    put(108,stream ? 0u : 65527u);
    const std::string name = std::string(stream ? "MSAFD Tcpip [TCP/IP" : "MSAFD Tcpip [UDP/IP") +
                             (s.family == af_inet6 ? "v6]" : "]");
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (wide) info[116 + 2*i] = std::byte(name[i]);
        else info[116 + i] = std::byte(name[i]);
    }
    return info;
}

// Documented GUIDs of the Microsoft Winsock extension functions.
struct Extension { std::array<std::uint8_t,16> guid; Name name; };
constexpr std::array<std::uint8_t,16> guid(Dword a, Word b, Word c, std::array<std::uint8_t,8> d) {
    return {std::uint8_t(a),std::uint8_t(a >> 8),std::uint8_t(a >> 16),std::uint8_t(a >> 24),
            std::uint8_t(b),std::uint8_t(b >> 8),std::uint8_t(c),std::uint8_t(c >> 8),
            d[0],d[1],d[2],d[3],d[4],d[5],d[6],d[7]};
}
const Extension extensions[]{
    {guid(0xb5367df1,0xcbac,0x11cf,{0x95,0xca,0x00,0x80,0x5f,0x48,0xa1,0x92}),"AcceptEx"},
    {guid(0xb5367df2,0xcbac,0x11cf,{0x95,0xca,0x00,0x80,0x5f,0x48,0xa1,0x92}),"GetAcceptExSockaddrs"},
    {guid(0x25a207b9,0xddf3,0x4660,{0x8e,0xe9,0x76,0xe5,0x8c,0x74,0x06,0x3e}),"ConnectEx"},
    {guid(0x7fda2e11,0x8630,0x436f,{0xa0,0x31,0xf5,0x36,0xa6,0xee,0xc1,0x57}),"DisconnectEx"},
    {guid(0xf689d7c8,0x6f1f,0x436b,{0x8a,0x53,0xe5,0x4f,0xe3,0x51,0xc3,0x22}),"WSARecvMsg"},
    {guid(0xa441e712,0x754f,0x43ca,{0x84,0xa7,0x0d,0xee,0x44,0xcf,0x60,0x6d}),"WSASendMsg"},
    {guid(0x18c76f85,0xdc66,0x4964,{0x97,0x2e,0x23,0xc2,0x72,0x38,0x31,0x2b}),"WSAPoll"},
};

} // namespace

struct HostSockets::Impl {
    Memory& memory;
    Hooks hooks;
    std::mutex mutex;
    std::condition_variable completed; // WSAGetOverlappedResult waits
    std::map<Va,Shared> sockets;
    std::set<int> waiters;             // write ends of thread wake pipes
    std::map<Name,Va> services;
    Va next{handle_first};
    bool stopping{};
    std::thread watcher;
    int watch_read{-1}, watch_write{-1};

    // Both the watcher and callers hold mutex while gathering, sending,
    // receiving and scattering. No scratch data crosses a wait or callback.
    // Keep at most one transfer_limit buffer across all guest threads.
    std::unique_ptr<std::byte[]> transfer;
    std::size_t transfer_capacity{};
    std::byte* scratch(std::size_t size) {
        if (transfer_capacity < size) {
            const auto next = std::bit_ceil(size);
            transfer = std::make_unique_for_overwrite<std::byte[]>(next);
            transfer_capacity = next;
        }
        return transfer.get();
    }
    void release_transfer() {
        transfer.reset();
        transfer_capacity = 0;
    }

    explicit Impl(Memory& m) : memory(m) {}

    ~Impl() {
        {
            Lock lock(mutex);
            stopping = true;
            wake_all();
        }
        if (watcher.joinable()) watcher.join();
        if (watch_read >= 0) ::close(watch_read);
        if (watch_write >= 0) ::close(watch_write);
    }

    void wake_all() {
        for (int fd : waiters) poke(fd);
        if (watch_write >= 0) poke(watch_write);
        completed.notify_all();
    }

    void wake_watcher() {
        if (watch_write >= 0) poke(watch_write);
        else start_watcher();
    }

    void start_watcher() {
        if (watcher.joinable() || stopping) return;
        int fds[2];
        if (::pipe(fds)) throw Failure{wsa_no_buffers};
        for (int fd : fds) {
            ::fcntl(fd,F_SETFL,::fcntl(fd,F_GETFL) | O_NONBLOCK);
            ::fcntl(fd,F_SETFD,FD_CLOEXEC);
        }
        watch_read = fds[0];
        watch_write = fds[1];
        watcher = std::thread([this] { watch(); });
    }

    Shared get(Va token) {
        const auto it = sockets.find(token);
        if (it == sockets.end()) throw Failure{wsa_not_socket};
        return it->second;
    }

    Va allocate(Shared s) {
        if (sockets.size() >= 16384) throw Failure{wsa_too_many};
        for (;;) {
            const auto token = next;
            next += 4;
            if ((next & 0xfffff) >= 0xf0000) next = (next & ~Va{0xfffff}) + 0x100000 + 0xe0000;
            if (sockets.try_emplace(token,s).second) return token;
        }
    }

    // ---- waiting ---------------------------------------------------------

    // Wait until one of `fds` is ready, the deadline passes (false), an APC
    // has run, or a close/stop wakes this thread. The caller re-checks state
    // afterwards, since an APC can use or close any socket.
    bool wait(Lock& lock, Call& c, std::vector<pollfd>& fds, std::optional<Clock::time_point> deadline) {
        if (stopping) throw Failure{wsa_interrupted};
        auto& pipe = thread_pipe();
        if (pipe.read_end < 0) throw Failure{wsa_no_buffers};
        int timeout = -1;
        if (deadline) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - Clock::now()).count();
            if (left <= 0) return false;
            timeout = int(std::min<long long>(left,INT32_MAX));
        }
        const auto& alerts = hooks.alerts;
        const bool alertable = alerts.pending && alerts.run && alerts.wake;
        if (alertable) {
            // Register first: an APC queued from here on leaves a byte in the pipe.
            alerts.wake([fd=pipe.write_end] { poke(fd); });
            if (alerts.pending()) {
                alerts.wake({});
                lock.unlock();
                struct Relock { Lock& lock; ~Relock() { lock.lock(); } } relock{lock};
                alerts.run(c);
                return true;
            }
        }
        fds.push_back({pipe.read_end,POLLIN,0});
        waiters.insert(pipe.write_end);
        lock.unlock();
        const int n = ::poll(fds.data(),nfds_t(fds.size()),timeout);
        lock.lock();
        waiters.erase(pipe.write_end);
        if (alertable) alerts.wake({});
        pipe.drain();
        fds.pop_back();
        if (stopping) throw Failure{wsa_interrupted};
        return n != 0;
    }

    void wait_one(Lock& lock, Call& c, const Shared& s, short events, Dword timeout_ms) {
        std::optional<Clock::time_point> deadline;
        if (timeout_ms) deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        std::vector<pollfd> fds{{s->fd,events,0}};
        do {
            fds[0].revents = 0;
            if (!wait(lock,c,fds,deadline)) throw Failure{wsa_timed_out};
            if (s->closed) throw Failure{wsa_interrupted};
        } while (!fds[0].revents); // an APC ran; the time limit still counts from the start
    }

    // ---- event select ----------------------------------------------------

    void record(Socket& s, Dword bit, unsigned code = 0) {
        if (!(s.mask & bit) || (s.reported & bit)) return;
        s.reported |= bit;
        if (s.post) { s.post(bit,code); return; } // a message, not a recorded event
        s.recorded |= bit;
        s.codes[std::countr_zero(bit)] = Int(code);
        if (s.signal) s.signal();
    }

    // A guest call that re-enables a network event.
    void reenable(Socket& s, Dword bits) {
        s.stalled = false;
        if (s.mask & s.reported & bits) {
            s.reported &= ~bits;
            wake_watcher();
        }
    }

    // ---- connection state --------------------------------------------------

    void settle_connect(Socket& s) {
        if (!s.connecting) return;
        int error = 0;
        socklen_t length = sizeof error;
        ::getsockopt(s.fd,SOL_SOCKET,SO_ERROR,&error,&length);
        if (!error) {
            sockaddr_storage peer{};
            socklen_t size = sizeof peer;
            if (::getpeername(s.fd,reinterpret_cast<sockaddr*>(&peer),&size) != 0) return; // still in progress
        }
        s.connecting = false;
        if (error) {
            s.pending_error = wsa_error(error);
            record(s,fd_connect,s.pending_error);
        } else {
            s.connected = true;
            s.connected_at = Clock::now();
            record(s,fd_connect);
        }
    }

    // ---- data transfer -------------------------------------------------------

    // Non-blocking receive into the guest spans. Returns nullopt when no
    // data is available; throws on error.
    std::optional<std::size_t> try_receive(Socket& s, const Spans& spans, int flags, Va from, Va from_length,
                                           bool& truncated) {
        truncated = false;
        const auto capacity = s.datagram() ? std::min(spans.total,datagram_limit)
                                           : std::min(spans.total,transfer_limit);
        spans.check_write(memory,capacity);
        auto* buffer = scratch(std::max<std::size_t>(capacity,1));
        sockaddr_storage peer{};
        iovec io{buffer,capacity};
        msghdr message{};
        message.msg_name = &peer;
        message.msg_namelen = sizeof peer;
        message.msg_iov = &io;
        message.msg_iovlen = 1;
        const auto n = ::recvmsg(s.fd,&message,flags & ~MSG_WAITALL);
        if (n < 0) {
            if (errno == EAGAIN) return std::nullopt;
            if (errno == EINVAL && s.shut_receive) throw Failure{wsa_shut_down};
            throw Failure{wsa_error(errno)};
        }
        if (s.datagram() && (message.msg_flags & MSG_TRUNC)) truncated = true;
        if (from && message.msg_namelen) {
            const auto bytes = guest_address(reinterpret_cast<sockaddr*>(&peer));
            if (!bytes.empty()) {
                if (const auto error = write_address(memory,from,from_length,bytes)) throw Failure{error};
            }
        }
        spans.scatter(memory,buffer,std::size_t(n));
        if (!n && !s.datagram() && capacity) s.eof_seen = true;
        return std::size_t(n);
    }

    std::optional<std::size_t> try_send(Socket& s, const std::byte* data, std::size_t size, int flags,
                                        const HostAddress* to) {
        const auto n = to ? ::sendto(s.fd,data,size,flags,to->get(),to->size)
                          : ::send(s.fd,data,size,flags);
        if (n < 0) {
            if (errno == EAGAIN || errno == ENOBUFS) return std::nullopt;
            if (errno == EPIPE && s.shut_send) throw Failure{wsa_shut_down};
            if (errno == EPIPE || errno == ENOTCONN) {
                if (!s.datagram() && !s.connected) throw Failure{wsa_not_connected};
                throw Failure{wsa_reset};
            }
            if (errno == EISCONN && to) throw Failure{wsa_connected};
            throw Failure{wsa_error(errno)};
        }
        if (to && !s.bound) s.bound = true;
        return std::size_t(n);
    }

    // ---- overlapped completion ---------------------------------------------

    void finish(Socket& s, Request& r, unsigned error, std::size_t bytes, bool deferred) {
        const auto status = nt_status(error);
        try {
            memory.write<Va>(r.overlapped,status);
            memory.write<Va>(r.overlapped + 8,bytes);
        } catch (const MemoryFault&) {}
        // A pending request always notifies. An immediate success honours
        // FILE_SKIP_COMPLETION_PORT_ON_SUCCESS; an immediate failure is
        // reported only through the return value.
        if (deferred || !error) {
            if (r.signal) r.signal();
            bool port = s.completion.port != nullptr;
            try {
                if (memory.read<Va>(r.overlapped + 24) & 1) port = false; // hEvent low bit
            } catch (const MemoryFault&) {}
            if (port && hooks.ports) hooks.ports->complete(s.completion,r.overlapped,Dword(bytes),status,deferred);
            if (r.apc) r.apc(error,unsigned(bytes));
        }
        completed.notify_all();
    }

    // Attempt a queued request. True when it has completed.
    bool advance(Socket& s, Request& r) {
        try {
            switch (r.op) {
            case Op::Receive: {
                if (!r.spans.total && !s.datagram()) {
                    // A zero-byte read completes when data or EOF is available.
                    char probe;
                    const auto n = ::recv(s.fd,&probe,1,MSG_PEEK);
                    if (n < 0 && errno == EAGAIN) return false;
                    if (n < 0) throw Failure{wsa_error(errno)};
                    finish(s,r,0,0,true);
                    return true;
                }
                bool truncated;
                const auto n = try_receive(s,r.spans,r.host_flags,r.from,r.from_length,truncated);
                if (!n) return false;
                if (r.host_flags & MSG_WAITALL && !s.datagram() && *n && r.done + *n < r.spans.total) {
                    // Simplification: MSG_WAITALL overlapped reads complete with what arrived.
                }
                if (r.flags_out) memory.write<Dword>(r.flags_out,0);
                finish(s,r,truncated ? wsa_message_size : 0,*n,true);
                return true;
            }
            case Op::Send: {
                const auto remaining = r.spans.total - r.done;
                const auto size = std::min(remaining,transfer_limit);
                auto* buffer = scratch(std::max<std::size_t>(size,1));
                r.spans.gather(memory,buffer,r.done,size);
                const auto n = try_send(s,buffer,size,r.host_flags,r.has_to ? &r.to : nullptr);
                if (!n) return false;
                r.done += *n;
                if (r.done < r.spans.total && !s.datagram()) return false;
                finish(s,r,0,r.done,true);
                return true;
            }
            case Op::Connect: {
                settle_connect(s);
                if (s.connecting) return false;
                if (s.pending_error) {
                    const auto error = s.pending_error;
                    finish(s,r,error,0,true);
                    return true;
                }
                if (r.spans.total) {
                    // ConnectEx sends its first buffer after the connection.
                    r.op = Op::Send;
                    return advance(s,r);
                }
                finish(s,r,0,0,true);
                return true;
            }
            case Op::Accept: return r.accepted ? advance_accept_data(*r.owner,r) : advance_accept(s,r);
            case Op::Disconnect:
                finish(s,r,0,0,true);
                return true;
            }
        } catch (Failure f) {
            finish(r.owner ? *r.owner : s,r,f.code,0,true);
            return true;
        } catch (const MemoryFault&) {
            finish(r.owner ? *r.owner : s,r,wsa_fault,0,true);
            return true;
        }
        return false;
    }

    // Accept into the AcceptEx target socket. The address block format is
    // private to this runtime's GetAcceptExSockaddrs: each block holds the
    // guest SOCKADDR at its start.
    bool advance_accept(Socket& listener, Request& r, bool deferred = true) {
        sockaddr_storage peer{};
        socklen_t size = sizeof peer;
        const int fd = ::accept(listener.fd,reinterpret_cast<sockaddr*>(&peer),&size);
        if (fd < 0) {
            if (errno == EAGAIN || errno == ECONNABORTED) return false;
            throw Failure{wsa_error(errno)};
        }
        prepare(fd,peer.ss_family);
        auto& target = *r.target;
        if (target.fd >= 0) ::close(target.fd);
        target.fd = fd;
        target.connected = target.bound = true;
        target.connected_at = Clock::now();
        target.nonblocking = listener.nonblocking;
        sockaddr_storage local{};
        socklen_t local_size = sizeof local;
        ::getsockname(fd,reinterpret_cast<sockaddr*>(&local),&local_size);
        r.local = guest_address(reinterpret_cast<sockaddr*>(&local));
        r.remote = guest_address(reinterpret_cast<sockaddr*>(&peer));
        write_accept_addresses(r);
        listener.stalled = false;
        if (!r.receive_bytes) {
            finish(listener,r,0,0,deferred);
            return true;
        }
        // Wait for the first data block on the accepted connection. The
        // completion still belongs to the listening socket.
        r.accepted = true;
        return false;
    }

    bool advance_accept_data(Socket& listener, Request& r) {
        bool truncated;
        Spans spans;
        spans.single(r.accept_buffer,r.receive_bytes);
        const auto n = try_receive(*r.target,spans,0,0,0,truncated);
        if (!n) return false;
        finish(listener,r,0,*n,true);
        return true;
    }

    void write_accept_addresses(Request& r) {
        const auto base = r.accept_buffer + r.receive_bytes;
        auto put = [&](Va at, Dword capacity, const std::string& bytes) {
            std::vector<std::byte> block(capacity);
            std::memcpy(block.data(),bytes.data(),std::min<std::size_t>(bytes.size(),capacity));
            memory.write(at,block.data(),block.size());
        };
        put(base,r.local_bytes,r.local);
        put(base + r.local_bytes,r.remote_bytes,r.remote);
    }

    // ---- watcher -----------------------------------------------------------

    short interest(const Socket& s) const {
        if (s.closed || s.fd < 0) return 0;
        short events = 0;
        if (!s.reads.empty()) events |= POLLIN;
        if (!s.accepts.empty()) events |= POLLIN;
        if (!s.writes.empty() || s.connect_request) events |= POLLOUT;
        if (s.mask && !s.stalled) {
            const auto open = s.mask & ~s.reported;
            if (s.connecting && (open & fd_connect)) events |= POLLOUT;
            if (s.listening) {
                if (open & fd_accept) events |= POLLIN;
            } else if (!s.connecting) {
                if (open & fd_read) events |= POLLIN;
                if ((open & fd_close) && !(s.mask & s.reported & fd_read)) events |= POLLIN;
                if ((open & fd_write) && (s.connected || s.datagram())) events |= POLLOUT;
                if (open & fd_oob) events |= POLLPRI;
            }
        }
        return events;
    }

    void progress(const Shared& owner, short revents) {
        auto& s = *owner;
        if (s.closed) return;
        bool moved = false;
        const auto before = s.recorded;
        if (s.connecting && (revents & (POLLOUT | POLLERR | POLLHUP))) {
            settle_connect(s);
            moved = !s.connecting;
        }
        if (s.connect_request && !s.connecting) {
            auto r = s.connect_request;
            if (advance(s,*r)) s.connect_request.reset();
            else if (r->op == Op::Send) {
                s.connect_request.reset();
                s.writes.push_front(r);
            }
            moved = true;
        }
        if (revents & (POLLIN | POLLERR | POLLHUP)) {
            while (!s.accepts.empty()) {
                auto r = s.accepts.front();
                const bool done = advance(s,*r);
                if (!done && !r->accepted) break;
                s.accepts.pop_front();
                moved = true;
                // The first data block arrives on the accepted socket.
                if (!done) {
                    r->target->reads.push_back(r);
                    r->target->stalled = false;
                }
            }
            while (!s.reads.empty()) {
                auto r = s.reads.front();
                if (!advance(s,*r)) break;
                s.reads.pop_front();
                moved = true;
            }
        }
        if (revents & (POLLOUT | POLLERR | POLLHUP)) {
            while (!s.writes.empty()) {
                auto r = s.writes.front();
                if (!advance(s,*r)) break;
                s.writes.pop_front();
                moved = true;
            }
        }
        if (s.mask) events(s,revents);
        if (!moved && s.recorded == before) s.stalled = true;
    }

    void events(Socket& s, short revents) {
        if (s.listening) {
            if (revents & POLLIN) record(s,fd_accept);
            return;
        }
        if (s.connecting) return;
        if (revents & POLLPRI) record(s,fd_oob);
        if ((revents & POLLOUT) && (s.connected || s.datagram())) record(s,fd_write);
        if (!(revents & (POLLIN | POLLHUP | POLLERR))) return;
        if (s.datagram()) {
            record(s,fd_read);
            return;
        }
        int available = 0;
        ::ioctl(s.fd,FIONREAD,&available);
        if (available > 0) {
            record(s,fd_read);
            return;
        }
        // No queued bytes: either EOF or a reset.
        char probe;
        const auto n = ::recv(s.fd,&probe,1,MSG_PEEK);
        if (n > 0) { record(s,fd_read); return; }
        if (n < 0 && errno == EAGAIN) return;
        const unsigned code = n == 0 ? 0 : wsa_error(errno);
        if (s.connected || s.eof_seen) record(s,fd_close,code);
    }

    void watch() {
        Lock lock(mutex);
        std::vector<pollfd> fds;
        std::vector<Shared> owners;
        while (!stopping) {
            fds.clear();
            owners.clear();
            for (auto& [_,s] : sockets) {
                if (const auto events = interest(*s)) {
                    fds.push_back({s->fd,events,0});
                    owners.push_back(s);
                }
            }
            fds.push_back({watch_read,POLLIN,0});
            lock.unlock();
            const int n = ::poll(fds.data(),nfds_t(fds.size()),-1);
            lock.lock();
            char bytes[64];
            while (::read(watch_read,bytes,sizeof bytes) > 0) {}
            if (stopping) break;
            if (n <= 0) continue;
            for (std::size_t i = 0; i + 1 < fds.size(); ++i)
                if (fds[i].revents) progress(owners[i],fds[i].revents);
        }
    }

    // Complete every pending request (or the one at `overlapped`) with `error`.
    bool cancel(Socket& s, Va overlapped, unsigned error) {
        bool found = false;
        auto sweep = [&](std::deque<std::shared_ptr<Request>>& queue) {
            for (auto it = queue.begin(); it != queue.end();) {
                if (!overlapped || (*it)->overlapped == overlapped) {
                    auto r = *it;
                    it = queue.erase(it);
                    finish(s,*r,error,0,true);
                    found = true;
                } else ++it;
            }
        };
        sweep(s.reads);
        sweep(s.writes);
        sweep(s.accepts);
        if (s.connect_request && (!overlapped || s.connect_request->overlapped == overlapped)) {
            auto r = s.connect_request;
            s.connect_request.reset();
            finish(s,*r,error,0,true);
            found = true;
        }
        return found;
    }

    // ---- request setup -----------------------------------------------------

    std::shared_ptr<Request> request(Call& c, Socket& s, Op op, Va overlapped, Va routine) {
        auto r = std::make_shared<Request>();
        r->op = op;
        r->overlapped = overlapped;
        r->datagram = s.datagram();
        memory.check_write(overlapped,32);
        memory.write<Va>(overlapped,pending_status);
        memory.write<Va>(overlapped + 8,0);
        const auto event = memory.read<Va>(overlapped + 24);
        if (event && !routine && hooks.event) {
            // Overlapped I/O resets its event when the request starts.
            if (hooks.reset_event) hooks.reset_event(event & ~Va{1});
            r->signal = hooks.event(event & ~Va{1});
        }
        if (routine && hooks.apc) r->apc = hooks.apc(routine,overlapped);
        (void)c;
        return r;
    }

    // Run a new overlapped request: immediate completion when possible,
    // otherwise WSA_IO_PENDING with the watcher taking over.
    Va submit(Socket& s, std::shared_ptr<Request> r, std::deque<std::shared_ptr<Request>>* queue, Va bytes_out) {
        const bool idle = !queue || queue->empty();
        if (idle) {
            bool done = false;
            unsigned error = 0;
            std::size_t bytes = 0;
            // Attempt synchronously without notifying yet.
            try {
                done = attempt(s,*r,error,bytes);
            } catch (Failure f) { done = true; error = f.code; }
              catch (const MemoryFault&) { done = true; error = wsa_fault; }
            if (done) {
                if (error && error != wsa_message_size) {
                    memory.write<Va>(r->overlapped,nt_status(error));
                    throw Failure{error};
                }
                if (bytes_out) memory.write<Dword>(bytes_out,Dword(bytes));
                finish(s,*r,error,bytes,false);
                if (error) throw Failure{error};
                return 0;
            }
        }
        if (queue) queue->push_back(r);
        else s.connect_request = r;
        s.stalled = false;
        wake_watcher();
        throw Failure{wsa_io_pending};
    }

    // The immediate part of advance(), without completion side effects.
    bool attempt(Socket& s, Request& r, unsigned& error, std::size_t& bytes) {
        switch (r.op) {
        case Op::Receive: {
            if (!r.spans.total && !s.datagram()) {
                char probe;
                const auto n = ::recv(s.fd,&probe,1,MSG_PEEK);
                if (n < 0 && errno == EAGAIN) return false;
                if (n < 0) throw Failure{wsa_error(errno)};
                bytes = 0;
                return true;
            }
            bool truncated;
            const auto n = try_receive(s,r.spans,r.host_flags,r.from,r.from_length,truncated);
            if (!n) return false;
            if (r.flags_out) memory.write<Dword>(r.flags_out,0);
            bytes = *n;
            error = truncated ? wsa_message_size : 0;
            return true;
        }
        case Op::Send: {
            const auto size = std::min(r.spans.total,transfer_limit);
            auto* buffer = scratch(std::max<std::size_t>(size,1));
            r.spans.gather(memory,buffer,0,size);
            const auto n = try_send(s,buffer,size,r.host_flags,r.has_to ? &r.to : nullptr);
            if (!n) return false;
            r.done = *n;
            if (r.done < r.spans.total && !s.datagram()) return false;
            bytes = r.done;
            return true;
        }
        default: return false;
        }
    }

    // ---- API -----------------------------------------------------------------

    Va create(Name name, Call& c) {
        int family = int(Dword(c.arg(0))), type = int(Dword(c.arg(1))), protocol = int(Dword(c.arg(2)));
        Dword flags = 0;
        if (name != "socket") {
            if (const auto info = c.arg(3)) {
                family = memory.read<Int>(info + 76);
                type = memory.read<Int>(info + 88);
                protocol = memory.read<Int>(info + 92);
            }
            flags = Dword(c.arg(5));
            if (Dword(c.arg(4))) throw Failure{wsa_invalid}; // socket groups
        }
        const int host = host_family(family);
        if (host < 0) throw Failure{family == 1 ? wsa_no_family : wsa_no_family};
        if (type != 1 && type != 2 && type != 3) throw Failure{wsa_no_type};
        if (type == 1 && protocol && protocol != 6) throw Failure{protocol == 17 ? wsa_wrong_type : wsa_no_protocol};
        if (type == 2 && protocol && protocol != 17 && protocol != 1 && protocol != 58)
            throw Failure{protocol == 6 ? wsa_wrong_type : wsa_no_protocol};
        const int fd = ::socket(host,type,protocol);
        if (fd < 0) throw Failure{wsa_error(errno)};
        auto s = std::make_shared<Socket>();
        s->fd = fd;
        s->family = family;
        s->type = type;
        s->protocol = protocol;
        // socket() handles are overlapped-capable, as are WSA_FLAG_OVERLAPPED ones.
        s->completion.overlapped = name == "socket" || (flags & 1);
        prepare(fd,host);
        return allocate(s);
    }

    Va bind_socket(Socket& s, Call& c) {
        HostAddress address;
        if (const auto error = read_address(memory,c.arg(1),Int(c.arg(2)),address)) throw Failure{error};
        if (int(address.get()->sa_family) != host_family(s.family)) throw Failure{wsa_fault};
        if (s.bound) throw Failure{wsa_invalid};
        if (!s.datagram() && !s.exclusive) {
            const int one = 1;
            ::setsockopt(s.fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one);
        }
        if (::bind(s.fd,address.get(),address.size)) throw Failure{wsa_error(errno)};
        s.bound = true;
        return 0;
    }

    Va listen_socket(Socket& s, Call& c) {
        if (s.datagram()) throw Failure{wsa_unsupported};
        if (s.connected || s.connecting) throw Failure{wsa_connected};
        if (!s.bound) throw Failure{wsa_invalid};
        const auto backlog = Int(c.arg(1));
        if (::listen(s.fd,backlog < 0 || backlog > 4096 ? 4096 : std::max(backlog,1))) throw Failure{wsa_error(errno)};
        s.listening = true;
        s.stalled = false;
        wake_watcher();
        return 0;
    }

    Va connect_socket(Lock& lock, Va token, Call& c) {
        auto s = get(token);
        HostAddress address;
        if (const auto error = read_address(memory,c.arg(1),Int(c.arg(2)),address)) throw Failure{error};
        if (s->datagram()) {
            // An unspecified address dissolves the default peer.
            bool empty = true;
            if (address.get()->sa_family == AF_INET)
                empty = !reinterpret_cast<const sockaddr_in*>(address.get())->sin_addr.s_addr;
            else if (address.get()->sa_family == AF_INET6)
                empty = IN6_IS_ADDR_UNSPECIFIED(&reinterpret_cast<const sockaddr_in6*>(address.get())->sin6_addr);
            if (empty) {
                sockaddr none{};
                none.sa_len = sizeof none;
                none.sa_family = AF_UNSPEC;
                ::connect(s->fd,&none,sizeof none);
                s->connected = false;
                return 0;
            }
            if (::connect(s->fd,address.get(),address.size)) throw Failure{wsa_error(errno)};
            s->connected = s->bound = true;
            wake_watcher();
            return 0;
        }
        if (s->listening) throw Failure{wsa_invalid};
        if (s->connected) throw Failure{wsa_connected};
        if (s->connecting) {
            settle_connect(*s);
            if (s->connecting) throw Failure{wsa_already};
            if (s->connected) throw Failure{wsa_connected};
        }
        s->pending_error = 0;
        if (::connect(s->fd,address.get(),address.size) == 0) {
            s->connected = s->bound = true;
            s->connected_at = Clock::now();
            record(*s,fd_connect);
            wake_watcher();
            return 0;
        }
        if (errno != EINPROGRESS) {
            const auto error = wsa_error(errno);
            if (s->nonblocking && s->mask) {
                // The failure is reported through FD_CONNECT, as on Windows.
                s->pending_error = error;
                record(*s,fd_connect,error);
                throw Failure{wsa_would_block};
            }
            throw Failure{error};
        }
        s->connecting = s->bound = true;
        s->stalled = false;
        wake_watcher();
        if (s->nonblocking) throw Failure{wsa_would_block};
        for (;;) {
            wait_one(lock,c,s,POLLOUT,0);
            settle_connect(*s);
            if (!s->connecting) break;
        }
        if (s->pending_error) {
            const auto error = s->pending_error;
            s->pending_error = 0;
            throw Failure{error};
        }
        return 0;
    }

    Va accept_socket(Lock& lock, Va token, Call& c) {
        auto listener = get(token);
        if (!listener->listening) throw Failure{wsa_invalid};
        const auto address = c.arg(1), length = c.arg(2);
        if (address) {
            if (!length) throw Failure{wsa_fault};
            const auto capacity = memory.read<Int>(length);
            if (capacity < Int(listener->family == af_inet6 ? sockaddr_in6_size : sockaddr_in_size))
                throw Failure{wsa_fault};
            memory.check_write(address,std::size_t(capacity));
        }
        for (;;) {
            sockaddr_storage peer{};
            socklen_t size = sizeof peer;
            const int fd = ::accept(listener->fd,reinterpret_cast<sockaddr*>(&peer),&size);
            if (fd >= 0) {
                prepare(fd,peer.ss_family);
                auto s = std::make_shared<Socket>();
                s->fd = fd;
                s->family = listener->family;
                s->type = listener->type;
                s->protocol = listener->protocol;
                s->connected = s->bound = true;
                s->connected_at = Clock::now();
                s->nonblocking = listener->nonblocking;
                s->completion.overlapped = listener->completion.overlapped;
                s->receive_timeout = listener->receive_timeout;
                s->send_timeout = listener->send_timeout;
                // The accepted socket inherits WSAEventSelect registration.
                if (listener->mask) {
                    s->event = listener->event;
                    s->mask = listener->mask;
                    if (hooks.event && s->event) s->signal = hooks.event(s->event);
                }
                reenable(*listener,fd_accept);
                const auto child = allocate(s);
                if (address) {
                    const auto bytes = guest_address(reinterpret_cast<sockaddr*>(&peer));
                    try {
                        if (const auto error = write_address(memory,address,length,bytes)) throw Failure{error};
                    } catch (...) {
                        sockets.erase(child);
                        throw;
                    }
                }
                if (s->mask) wake_watcher();
                return child;
            }
            if (errno == ECONNABORTED) continue;
            if (errno != EAGAIN) throw Failure{wsa_error(errno)};
            reenable(*listener,fd_accept);
            if (listener->nonblocking) throw Failure{wsa_would_block};
            wait_one(lock,c,listener,POLLIN,0);
        }
    }

    Va close_socket(Va token) {
        auto s = get(token);
        sockets.erase(token);
        if (sockets.empty() && transfer_capacity > 65536) release_transfer();
        s->closed = true;
        cancel(*s,0,wsa_operation_aborted);
        // Wake every blocked caller; each re-checks its socket. The host
        // descriptor closes once the last waiter releases it.
        if (s->fd >= 0) ::shutdown(s->fd,SHUT_RDWR);
        wake_all();
        return 0;
    }

    Va shutdown_socket(Socket& s, Dword how) {
        if (how > 2) throw Failure{wsa_invalid};
        if (!s.datagram() && !s.connected) throw Failure{wsa_not_connected};
        const int host = how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR;
        if (::shutdown(s.fd,host) && errno != ENOTCONN) throw Failure{wsa_error(errno)};
        if (how != 0) s.shut_send = true;
        if (how != 1) s.shut_receive = true;
        s.stalled = false;
        wake_watcher();
        return 0;
    }

    struct Transfer {
        Spans spans;
        Dword flags{};
        Va bytes_out{}, flags_out{}, overlapped{}, routine{}, address{}, address_length{};
        bool vectored{};
    };

    Transfer parse(Name name, Call& c, bool receiving) {
        Transfer t;
        if (name.starts_with("WSA")) {
            t.vectored = true;
            const bool addressed = name == "WSASendTo" || name == "WSARecvFrom";
            t.spans.load(memory,c.arg(1),Dword(c.arg(2)));
            t.bytes_out = c.arg(3);
            if (receiving) {
                t.flags_out = c.arg(4);
                if (!t.flags_out) throw Failure{wsa_fault};
                t.flags = memory.read<Dword>(t.flags_out);
            } else t.flags = Dword(c.arg(4));
            if (addressed) {
                t.address = c.arg(5);
                t.address_length = c.arg(6);
            }
            t.overlapped = c.arg(addressed ? 7 : 5);
            t.routine = c.arg(addressed ? 8 : 6);
            if (!t.overlapped && !t.bytes_out) throw Failure{wsa_fault};
        } else {
            if (Int(c.arg(2)) < 0) throw Failure{wsa_invalid};
            t.spans.single(c.arg(1),Dword(c.arg(2)));
            t.flags = Dword(c.arg(3));
            if (name == "sendto" || name == "recvfrom") {
                t.address = c.arg(4);
                t.address_length = c.arg(5);
            }
        }
        return t;
    }

    Va complete_sync(const Transfer& t, std::size_t n) {
        if (!t.vectored) return n;
        memory.write<Dword>(t.bytes_out,Dword(n));
        if (t.flags_out) memory.write<Dword>(t.flags_out,0);
        return 0;
    }

    Va receive(Lock& lock, Name name, Va token, Call& c) {
        auto s = get(token);
        if (s->connecting) settle_connect(*s);
        auto t = parse(name,c,true);
        if (t.flags & ~(msg_oob | msg_peek | msg_waitall | msg_partial | msg_push_immediate)) throw Failure{wsa_invalid};
        if (t.flags & msg_partial) throw Failure{wsa_unsupported};
        if (s->listening) throw Failure{wsa_not_connected};
        if (!s->datagram() && !s->connected) throw Failure{wsa_not_connected};
        if (s->datagram() && !s->bound) throw Failure{wsa_invalid};
        if (s->shut_receive) throw Failure{wsa_shut_down};
        const Va from = name == "WSARecvFrom" || name == "recvfrom" ? t.address : 0;
        const Va from_length = from ? t.address_length : 0;
        if (from && !from_length) throw Failure{wsa_fault};
        const int flags = host_receive_flags(t.flags);
        reenable(*s,fd_read | fd_oob | fd_close);
        if (t.overlapped) {
            auto r = request(c,*s,Op::Receive,t.overlapped,t.routine);
            r->spans = t.spans;
            r->host_flags = flags;
            r->from = from;
            r->from_length = from_length;
            r->flags_out = t.flags_out;
            return submit(*s,r,&s->reads,t.bytes_out);
        }
        if (!s->datagram() && !t.spans.total) return complete_sync(t,0);
        std::size_t total = 0;
        for (;;) {
            bool truncated;
            Spans rest = t.spans;
            if (total) {
                // MSG_WAITALL continues into the remaining span space.
                rest.list.clear();
                std::size_t offset = 0;
                for (const auto& span : t.spans.list) {
                    if (offset + span.length > total) {
                        const auto skip = total > offset ? total - offset : 0;
                        rest.list.push_back({Dword(span.length - skip),0,span.data + skip});
                    }
                    offset += span.length;
                }
                rest.total = t.spans.total - total;
            }
            const auto n = try_receive(*s,rest,flags,from,from_length,truncated);
            if (n) {
                total += *n;
                if (truncated) {
                    complete_sync(t,total);
                    throw Failure{wsa_message_size};
                }
                if (!(flags & MSG_WAITALL) || s->datagram() || !*n || total >= t.spans.total)
                    return complete_sync(t,total);
                continue;
            }
            if (s->nonblocking) {
                if (total) return complete_sync(t,total);
                throw Failure{wsa_would_block};
            }
            wait_one(lock,c,s,(flags & MSG_OOB) ? POLLPRI : POLLIN,s->receive_timeout);
        }
    }

    Va send(Lock& lock, Name name, Va token, Call& c) {
        auto s = get(token);
        if (s->connecting) settle_connect(*s);
        auto t = parse(name,c,false);
        if (t.flags & ~(msg_oob | msg_dontroute | msg_partial | msg_push_immediate)) throw Failure{wsa_invalid};
        if (t.flags & msg_partial) throw Failure{wsa_unsupported};
        HostAddress to;
        const HostAddress* target = nullptr;
        if (t.address && s->datagram()) {
            if (const auto error = read_address(memory,t.address,Int(t.address_length),to)) throw Failure{error};
            if (int(to.get()->sa_family) != host_family(s->family)) throw Failure{wsa_fault};
            target = &to;
        }
        if (s->shut_send) throw Failure{wsa_shut_down};
        if (!s->datagram() && !s->connected) throw Failure{wsa_not_connected};
        if (s->datagram() && !target && !s->connected) throw Failure{t.address ? wsa_fault : wsa_not_connected};
        const int flags = host_send_flags(t.flags);
        if (t.overlapped) {
            auto r = request(c,*s,Op::Send,t.overlapped,t.routine);
            r->spans = t.spans;
            r->host_flags = flags;
            if (target) { r->to = to; r->has_to = true; }
            return submit(*s,r,&s->writes,t.bytes_out);
        }
        if (s->datagram() && t.spans.total > 65507) throw Failure{wsa_message_size};
        std::size_t sent = 0;
        for (;;) {
            const auto size = std::min(t.spans.total - sent,transfer_limit);
            auto* buffer = scratch(std::max<std::size_t>(size,1));
            t.spans.gather(memory,buffer,sent,size);
            const auto n = try_send(*s,buffer,size,flags,target);
            if (n) {
                sent += *n;
                if (s->datagram() || sent >= t.spans.total) return complete_sync(t,sent);
                if (s->nonblocking && *n < size) return complete_sync(t,sent);
                continue;
            }
            if (s->nonblocking) {
                if (sent) return complete_sync(t,sent);
                reenable(*s,fd_write);
                throw Failure{wsa_would_block};
            }
            wait_one(lock,c,s,POLLOUT,s->send_timeout);
        }
    }

    // ---- select and WSAPoll ------------------------------------------------

    // Readiness of one socket for select's read (0), write (1), except (2).
    bool ready(Socket& s, unsigned kind, short revents) {
        if (s.connecting && (revents & (POLLOUT | POLLERR | POLLHUP))) settle_connect(s);
        switch (kind) {
        case 0:
            if (s.connecting) return false;
            if (s.listening) return revents & POLLIN;
            return revents & (POLLIN | POLLHUP | POLLERR);
        case 1:
            if (s.connecting || s.listening) return false;
            if (!s.connected && !s.datagram()) return false;
            return revents & POLLOUT;
        default:
            if (s.pending_error && !s.connecting && !s.connected && !s.datagram()) return true;
            return (revents & POLLPRI) && !s.oob_inline;
        }
    }

    struct Set {
        Va address{};
        Dword count{};
        std::vector<Va> handles;
        void load(Memory& m, Va pointer) {
            address = pointer;
            if (!pointer) return;
            count = m.read<Dword>(pointer);
            if (count > set_limit) throw Failure{wsa_invalid};
            m.check_write(pointer,4);
            handles.resize(count);
            if (count) {
                m.read(pointer + 8,handles.data(),count * sizeof(Va));
                m.check_write(pointer + 8,count * sizeof(Va));
            }
        }
    };

    Va select(Lock& lock, Call& c) {
        std::array<Set,3> sets;
        std::size_t requested = 0;
        for (unsigned i = 0; i < 3; ++i) {
            sets[i].load(memory,c.arg(i + 1));
            requested += sets[i].count;
        }
        if (!requested) throw Failure{wsa_invalid};
        std::optional<Clock::time_point> deadline;
        if (const auto timeout = c.arg(4)) {
            const auto seconds = memory.read<Int>(timeout), micros = memory.read<Int>(timeout + 4);
            if (seconds < 0 || micros < 0) throw Failure{wsa_invalid};
            deadline = Clock::now() + std::chrono::seconds(seconds) + std::chrono::microseconds(micros);
        }
        // One pollfd per distinct socket with the union of requested events.
        std::map<Va,std::pair<Shared,short>> wanted;
        for (unsigned i = 0; i < 3; ++i) {
            for (const auto token : sets[i].handles) {
                auto& entry = wanted[token];
                if (!entry.first) entry.first = get(token);
                entry.second |= i == 0 ? POLLIN : i == 1 ? POLLOUT : POLLPRI;
            }
        }
        for (;;) {
            std::vector<pollfd> fds;
            std::vector<Va> order;
            for (auto& [token,entry] : wanted) {
                if (entry.first->closed) throw Failure{wsa_not_socket};
                fds.push_back({entry.first->fd,short(entry.second | (entry.first->connecting ? POLLOUT : 0)),0});
                order.push_back(token);
            }
            const int n = ::poll(fds.data(),nfds_t(fds.size()),0);
            if (n < 0 && errno != EINTR) throw Failure{wsa_error(errno)};
            std::map<Va,short> revents;
            for (std::size_t i = 0; i < fds.size(); ++i) revents[order[i]] = fds[i].revents;
            Va total = 0;
            std::array<std::vector<Va>,3> results;
            for (unsigned i = 0; i < 3; ++i) {
                for (const auto token : sets[i].handles) {
                    auto& s = *wanted[token].first;
                    if (ready(s,i,revents[token]) &&
                        std::find(results[i].begin(),results[i].end(),token) == results[i].end())
                        results[i].push_back(token);
                }
                total += results[i].size();
            }
            if (total || (deadline && Clock::now() >= *deadline)) {
                for (unsigned i = 0; i < 3; ++i) {
                    if (!sets[i].address) continue;
                    if (!results[i].empty())
                        memory.write(sets[i].address + 8,results[i].data(),results[i].size() * sizeof(Va));
                    memory.write<Dword>(sets[i].address,Dword(results[i].size()));
                }
                return total;
            }
            for (auto& fd : fds) fd.revents = 0;
            wait(lock,c,fds,deadline);
        }
    }

    Va poll_sockets(Lock& lock, Call& c) {
        const auto array = c.arg(0);
        const auto count = Dword(c.arg(1));
        const auto timeout = Int(c.arg(2));
        if (!array) throw Failure{wsa_fault};
        if (!count || count > set_limit) throw Failure{wsa_invalid};
        struct Entry { Va fd; std::int16_t events, revents; std::uint32_t padding; };
        static_assert(sizeof(Entry) == 16);
        std::vector<Entry> entries(count);
        memory.read(array,entries.data(),count * sizeof(Entry));
        memory.check_write(array,count * sizeof(Entry));
        constexpr std::int16_t rdnorm = 0x100, rdband = 0x200, pri = 0x400, wrnorm = 0x10, wrband = 0x20,
            err = 1, hup = 2, nval = 4;
        for (const auto& e : entries)
            if (e.events & ~(rdnorm | rdband | pri | wrnorm | wrband)) throw Failure{wsa_invalid};
        std::optional<Clock::time_point> deadline;
        if (timeout >= 0) deadline = Clock::now() + std::chrono::milliseconds(timeout);
        for (;;) {
            std::vector<pollfd> fds;
            std::vector<Shared> owners;
            for (const auto& e : entries) {
                const auto it = sockets.find(e.fd);
                Shared s = it == sockets.end() ? nullptr : it->second;
                short events = 0;
                if (e.events & (rdnorm | rdband)) events |= POLLIN;
                if (e.events & pri) events |= POLLPRI;
                if (e.events & (wrnorm | wrband)) events |= POLLOUT;
                if (s && s->connecting) events |= POLLOUT;
                fds.push_back({s ? s->fd : -1,events,0});
                owners.push_back(s);
            }
            if (::poll(fds.data(),nfds_t(fds.size()),0) < 0 && errno != EINTR) throw Failure{wsa_error(errno)};
            Va ready_count = 0;
            for (std::size_t i = 0; i < entries.size(); ++i) {
                auto& e = entries[i];
                e.revents = 0;
                auto& s = owners[i];
                if (!s) { e.revents = nval; ++ready_count; continue; }
                const auto r = fds[i].revents;
                if (s->connecting && (r & (POLLOUT | POLLERR | POLLHUP))) settle_connect(*s);
                if (!s->connecting && s->pending_error && !s->connected && !s->datagram()) {
                    e.revents = err | hup;
                } else if (!s->connecting) {
                    if ((r & POLLIN) && (s->listening || s->datagram() || s->connected))
                        e.revents |= std::int16_t(e.events & rdnorm);
                    if (r & POLLPRI) e.revents |= std::int16_t(e.events & pri);
                    if ((r & POLLOUT) && (s->connected || s->datagram()))
                        e.revents |= std::int16_t(e.events & wrnorm);
                    if (r & POLLHUP) e.revents |= hup;
                    if (r & POLLERR) e.revents |= err;
                    // A readable EOF on a stream reports HUP as well.
                    if ((r & POLLIN) && s->connected && !s->datagram() && (e.events & rdnorm)) {
                        int available = 0;
                        ::ioctl(s->fd,FIONREAD,&available);
                        char probe;
                        if (!available && ::recv(s->fd,&probe,1,MSG_PEEK) == 0) e.revents |= hup;
                    }
                }
                if (e.revents) ++ready_count;
            }
            if (ready_count || (deadline && Clock::now() >= *deadline)) {
                memory.write(array,entries.data(),count * sizeof(Entry));
                return ready_count;
            }
            for (auto& fd : fds) fd.revents = 0;
            std::erase_if(fds,[](const pollfd& p) { return p.fd < 0; });
            wait(lock,c,fds,deadline);
        }
    }

    // ---- WSAEventSelect ----------------------------------------------------

    Va event_select(Socket& s, Call& c) {
        const auto event = c.arg(1);
        const auto mask = Dword(c.arg(2)) & fd_valid;
        s.recorded = 0;
        s.reported = 0;
        s.codes = {};
        s.stalled = false;
        s.event = mask ? event : 0;
        s.mask = event ? mask : 0;
        s.signal = nullptr;
        s.post = nullptr;
        if (s.mask) {
            if (!hooks.event) throw Failure{wsa_invalid};
            s.signal = hooks.event(event);
            if (!s.signal) throw Failure{wsa_invalid};
            s.nonblocking = true;
            // A connection that failed before registration still reports.
            if ((s.mask & fd_connect) && s.pending_error && !s.connecting && !s.connected)
                record(s,fd_connect,s.pending_error);
        }
        wake_watcher();
        return 0;
    }

    // WSAAsyncSelect(socket, window, message, events): the event-select
    // rules, with each event posted as (socket, WSAMAKESELECTREPLY).
    Va async_select(Va token, Socket& s, Call& c) {
        const auto window = c.arg(1);
        const auto message = Dword(c.arg(2));
        const auto mask = Dword(c.arg(3)) & fd_valid;
        s.recorded = 0;
        s.reported = 0;
        s.codes = {};
        s.stalled = false;
        s.event = 0;
        s.signal = nullptr;
        s.post = nullptr;
        s.mask = 0;
        if (mask) {
            if (!window || !hooks.post) throw Failure{wsa_invalid};
            s.post = [post = hooks.post,window,message,token](Dword bit, unsigned code) {
                post(window,message,token,Va(bit) | Va(code & 0xffff) << 16);
            };
            s.mask = mask;
            s.nonblocking = true;
            if ((s.mask & fd_connect) && s.pending_error && !s.connecting && !s.connected)
                record(s,fd_connect,s.pending_error);
        }
        wake_watcher();
        return 0;
    }

    Va enumerate_events(Socket& s, Call& c) {
        const auto event = c.arg(1), output = c.arg(2);
        if (!output) throw Failure{wsa_fault};
        struct Record { Int events; std::array<Int,10> codes; };
        static_assert(sizeof(Record) == 44);
        Record r{Int(s.recorded),s.codes};
        memory.write(output,r);
        s.recorded = 0;
        s.codes = {};
        if (event && hooks.reset_event) hooks.reset_event(event);
        return 0;
    }

    // ---- options -------------------------------------------------------------

    enum class Kind { Int, Bool, Linger, DontLinger, Byte };
    struct Mapping { int level, name; Kind kind; };

    std::optional<Mapping> mapping(Dword level, Dword name) const {
        switch (level) {
        case 0xffff:
            switch (name) {
            case 0x0001: return Mapping{SOL_SOCKET,SO_DEBUG,Kind::Bool};
            case 0x0008: return Mapping{SOL_SOCKET,SO_KEEPALIVE,Kind::Bool};
            case 0x0010: return Mapping{SOL_SOCKET,SO_DONTROUTE,Kind::Bool};
            case 0x0020: return Mapping{SOL_SOCKET,SO_BROADCAST,Kind::Bool};
            case 0x0080: return Mapping{SOL_SOCKET,SO_LINGER,Kind::Linger};
            case 0xffffff7f: return Mapping{SOL_SOCKET,SO_LINGER,Kind::DontLinger};
            case 0x0100: return Mapping{SOL_SOCKET,SO_OOBINLINE,Kind::Bool};
            case 0x1001: return Mapping{SOL_SOCKET,SO_SNDBUF,Kind::Int};
            case 0x1002: return Mapping{SOL_SOCKET,SO_RCVBUF,Kind::Int};
            }
            return std::nullopt;
        case 6:
            switch (name) {
            case 1: return Mapping{IPPROTO_TCP,TCP_NODELAY,Kind::Bool};
            case 3: return Mapping{IPPROTO_TCP,TCP_KEEPALIVE,Kind::Int};
            case 4: return Mapping{IPPROTO_TCP,TCP_MAXSEG,Kind::Int};
            case 16: return Mapping{IPPROTO_TCP,TCP_KEEPCNT,Kind::Int};
            case 17: return Mapping{IPPROTO_TCP,TCP_KEEPINTVL,Kind::Int};
            }
            return std::nullopt;
        case 0:
            switch (name) {
            case 2: return Mapping{IPPROTO_IP,IP_HDRINCL,Kind::Bool};
            case 3: return Mapping{IPPROTO_IP,IP_TOS,Kind::Int};
            case 4: return Mapping{IPPROTO_IP,IP_TTL,Kind::Int};
            case 10: return Mapping{IPPROTO_IP,IP_MULTICAST_TTL,Kind::Byte};
            case 11: return Mapping{IPPROTO_IP,IP_MULTICAST_LOOP,Kind::Byte};
            case 14: return Mapping{IPPROTO_IP,IP_DONTFRAG,Kind::Bool};
            }
            return std::nullopt;
        case 41:
            switch (name) {
            case 4: return Mapping{IPPROTO_IPV6,IPV6_UNICAST_HOPS,Kind::Int};
            case 9: return Mapping{IPPROTO_IPV6,IPV6_MULTICAST_IF,Kind::Int};
            case 10: return Mapping{IPPROTO_IPV6,IPV6_MULTICAST_HOPS,Kind::Int};
            case 11: return Mapping{IPPROTO_IPV6,IPV6_MULTICAST_LOOP,Kind::Int};
            case 27: return Mapping{IPPROTO_IPV6,IPV6_V6ONLY,Kind::Bool};
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    // Options with only guest-visible state on this runtime.
    static bool advisory(Dword level, Dword name) {
        if (level == 0xffff)
            return name == 0x700b || name == 0x7010 || name == 0x3002 || name == 0x3005 || name == 0x3006 ||
                   name == 0x3007 || name == 0x3008 || name == 0x700c;
        if (level == 6) return name == 2 || name == 10 || name == 12 || name == 15;
        if (level == 0) return name == 19 || name == 31 || name == 71 || name == 24;
        if (level == 41) return name == 19 || name == 31 || name == 71 || name == 14;
        return false;
    }

    Va set_option(Socket& s, Call& c) {
        const auto level = Dword(c.arg(1)), name = Dword(c.arg(2));
        const auto value = c.arg(3);
        const auto length = Int(c.arg(4));
        if (length < 0 || (!value && length)) throw Failure{wsa_fault};
        auto integer = [&](int minimum = 4) -> Int {
            if (length < minimum || !value) throw Failure{wsa_fault};
            Int v = 0;
            memory.read(value,&v,std::min<std::size_t>(std::size_t(length),4));
            if (length < 4) v &= (1 << (8 * length)) - 1;
            return v;
        };
        if (level == 0xffff) {
            switch (name) {
            case 0x0004: // SO_REUSEADDR
                s.reuse = integer(1) != 0;
                {
                    const int on = s.reuse;
                    ::setsockopt(s.fd,SOL_SOCKET,SO_REUSEADDR,&on,sizeof on);
                    if (s.datagram()) ::setsockopt(s.fd,SOL_SOCKET,SO_REUSEPORT,&on,sizeof on);
                }
                return 0;
            case 0xfffffffb: // SO_EXCLUSIVEADDRUSE
                s.exclusive = integer(1) != 0;
                if (s.exclusive) {
                    const int off = 0;
                    ::setsockopt(s.fd,SOL_SOCKET,SO_REUSEADDR,&off,sizeof off);
                }
                return 0;
            case 0x1005: s.send_timeout = Dword(integer()); return 0;    // SO_SNDTIMEO
            case 0x1006: s.receive_timeout = Dword(integer()); return 0; // SO_RCVTIMEO
            case 0x0100: s.oob_inline = integer(1) != 0; break;          // falls to the host
            }
        }
        if (level == 6 && name == 3) { // TCP_KEEPALIVE (seconds) also enables keepalives
            const int seconds = integer();
            ::setsockopt(s.fd,IPPROTO_TCP,TCP_KEEPALIVE,&seconds,sizeof seconds);
            return 0;
        }
        if ((level == 0 && (name == 12 || name == 13)) || (level == 41 && (name == 12 || name == 13))) {
            // Membership records have the same layout on both systems.
            const bool v6 = level == 41;
            const std::size_t size = v6 ? 20 : 8;
            if (std::size_t(length) < size) throw Failure{wsa_fault};
            std::array<std::byte,20> record{};
            memory.read(value,record.data(),size);
            const int host_level = v6 ? IPPROTO_IPV6 : IPPROTO_IP;
            const int host_name = v6 ? (name == 12 ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP)
                                     : (name == 12 ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP);
            if (::setsockopt(s.fd,host_level,host_name,record.data(),socklen_t(size))) throw Failure{wsa_error(errno)};
            return 0;
        }
        if (level == 0 && name == 9) { // IP_MULTICAST_IF takes an in_addr
            std::array<std::byte,4> address{};
            if (length < 4) throw Failure{wsa_fault};
            memory.read(value,address.data(),4);
            if (::setsockopt(s.fd,IPPROTO_IP,IP_MULTICAST_IF,address.data(),4)) throw Failure{wsa_error(errno)};
            return 0;
        }
        const auto map = mapping(level,name);
        if (!map) {
            if (advisory(level,name)) return 0;
            if (level != 0xffff && level != 6 && level != 0 && level != 41 && level != 17) throw Failure{wsa_invalid};
            throw Failure{wsa_no_option};
        }
        int result = 0;
        switch (map->kind) {
        case Kind::Linger: {
            if (length < 4) throw Failure{wsa_fault};
            const auto onoff = memory.read<Word>(value), seconds = memory.read<Word>(value + 2);
            linger l{onoff != 0,seconds};
            result = ::setsockopt(s.fd,map->level,map->name,&l,sizeof l);
            break;
        }
        case Kind::DontLinger: {
            linger l{integer(1) == 0,0};
            result = ::setsockopt(s.fd,map->level,map->name,&l,sizeof l);
            break;
        }
        case Kind::Byte: {
            const unsigned char v = static_cast<unsigned char>(integer(1));
            result = ::setsockopt(s.fd,map->level,map->name,&v,1);
            break;
        }
        case Kind::Bool: {
            const int v = integer(1) != 0;
            result = ::setsockopt(s.fd,map->level,map->name,&v,sizeof v);
            break;
        }
        case Kind::Int: {
            const int v = integer();
            result = ::setsockopt(s.fd,map->level,map->name,&v,sizeof v);
            break;
        }
        }
        if (result) {
            // Datagram-only or stream-only options on the other kind.
            if (errno == ENOPROTOOPT || errno == EOPNOTSUPP) throw Failure{wsa_no_option};
            throw Failure{wsa_error(errno)};
        }
        return 0;
    }

    Va get_option(Socket& s, Call& c) {
        const auto level = Dword(c.arg(1)), name = Dword(c.arg(2));
        const auto value = c.arg(3), length = c.arg(4);
        if (!value || !length) throw Failure{wsa_fault};
        const auto capacity = memory.read<Int>(length);
        auto output = [&](const void* data, std::size_t size, std::size_t minimum) -> Va {
            if (capacity < Int(minimum)) throw Failure{wsa_fault};
            const auto n = std::min<std::size_t>(size,std::size_t(capacity));
            memory.check_write(length,4);
            memory.write(value,data,n);
            memory.write<Int>(length,Int(n));
            return 0;
        };
        auto dword = [&](Dword v, std::size_t minimum = 4) { return output(&v,4,minimum); };
        if (level == 0xffff) {
            switch (name) {
            case 0x0002: return dword(s.listening,1);                       // SO_ACCEPTCONN
            case 0x0004: return dword(s.reuse,1);                           // SO_REUSEADDR
            case 0xfffffffb: return dword(s.exclusive,1);                   // SO_EXCLUSIVEADDRUSE
            case 0x1005: return dword(s.send_timeout);
            case 0x1006: return dword(s.receive_timeout);
            case 0x1007: {                                                  // SO_ERROR
                Dword error = s.pending_error;
                if (!error && !s.connecting) {
                    int host = 0;
                    socklen_t size = sizeof host;
                    ::getsockopt(s.fd,SOL_SOCKET,SO_ERROR,&host,&size);
                    error = wsa_error(host);
                }
                s.pending_error = 0;
                return dword(error);
            }
            case 0x1008: return dword(Dword(s.type));                       // SO_TYPE
            case 0x2003:                                                    // SO_MAX_MSG_SIZE
                if (!s.datagram()) throw Failure{wsa_no_option};
                return dword(65507);
            case 0x2004: case 0x2005: {                                     // SO_PROTOCOL_INFOA/W
                const bool wide = name == 0x2005;
                const auto info = protocol_info(s,wide);
                const std::size_t size = wide ? 628 : 372;
                return output(info.data(),size,size);
            }
            case 0x700c: {                                                  // SO_CONNECT_TIME
                Dword seconds = 0xffffffffu;
                if (s.connected)
                    seconds = Dword(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - s.connected_at).count());
                return dword(seconds);
            }
            case 0x3002: return dword(0);                                   // SO_CONDITIONAL_ACCEPT
            }
        }
        if (level == 6 && name == 3) {
            int seconds = 0;
            socklen_t size = sizeof seconds;
            ::getsockopt(s.fd,IPPROTO_TCP,TCP_KEEPALIVE,&seconds,&size);
            return dword(Dword(seconds));
        }
        const auto map = mapping(level,name);
        if (!map) {
            if (advisory(level,name)) return dword(0);
            if (level != 0xffff && level != 6 && level != 0 && level != 41 && level != 17) throw Failure{wsa_invalid};
            throw Failure{wsa_no_option};
        }
        if (map->kind == Kind::Linger || map->kind == Kind::DontLinger) {
            linger l{};
            socklen_t size = sizeof l;
            if (::getsockopt(s.fd,map->level,map->name,&l,&size)) throw Failure{wsa_error(errno)};
            if (map->kind == Kind::DontLinger) return dword(!l.l_onoff,1);
            const std::array<Word,2> guest{Word(l.l_onoff != 0),Word(l.l_linger)};
            return output(guest.data(),4,4);
        }
        int host = 0;
        socklen_t size = sizeof host;
        if (::getsockopt(s.fd,map->level,map->name,&host,&size)) {
            if (errno == ENOPROTOOPT || errno == EOPNOTSUPP) throw Failure{wsa_no_option};
            throw Failure{wsa_error(errno)};
        }
        if (size == 1) host &= 0xff;
        if (map->kind == Kind::Bool) return dword(host != 0,1);
        return dword(Dword(host));
    }

    // ---- ioctl -----------------------------------------------------------------

    Va set_nonblocking(Socket& s, bool on) {
        if (!on && s.mask) throw Failure{wsa_invalid};
        s.nonblocking = on;
        return 0;
    }

    Va available(Socket& s) {
        int n = 0;
        if (s.listening) return 0;
        if (::ioctl(s.fd,FIONREAD,&n)) throw Failure{wsa_error(errno)};
        return Dword(n);
    }

    Va ioctlsocket(Socket& s, Call& c) {
        const auto argument = c.arg(2);
        if (!argument) throw Failure{wsa_fault};
        switch (Dword(c.arg(1))) {
        case 0x8004667e: return set_nonblocking(s,memory.read<Dword>(argument) != 0);
        case 0x4004667f: memory.write<Dword>(argument,Dword(available(s))); return 0;
        case 0x40047307: { // SIOCATMARK
            int mark = 0;
            ::ioctl(s.fd,SIOCATMARK,&mark);
            memory.write<Dword>(argument,mark || s.oob_inline ? 1 : 0);
            return 0;
        }
        default: throw Failure{wsa_invalid};
        }
    }

    Va service_address(Name name) {
        if (auto it = services.find(name); it != services.end()) return it->second;
        if (!hooks.service) throw Failure{wsa_invalid};
        const auto address = hooks.service(name);
        services.emplace(name,address);
        return address;
    }

    Va wsa_ioctl(Va token, Socket& s, Call& c) {
        const auto code = Dword(c.arg(1));
        const auto input = c.arg(2), output = c.arg(4);
        const auto input_size = Dword(c.arg(3)), output_size = Dword(c.arg(5));
        const auto returned = c.arg(6), overlapped = c.arg(7);
        auto reply = [&](const void* data, Dword size) -> Va {
            if (size && (!output || output_size < size)) throw Failure{wsa_fault};
            if (size) memory.write(output,data,size);
            if (returned) memory.write<Dword>(returned,size);
            if (overlapped) {
                memory.write<Va>(overlapped,0);
                memory.write<Va>(overlapped + 8,size);
                if (const auto event = memory.read<Va>(overlapped + 24); event && hooks.event)
                    if (auto signal = hooks.event(event & ~Va{1})) signal();
            }
            return 0;
        };
        switch (code) {
        case 0x8004667e: // FIONBIO
            if (!input || input_size < 4) throw Failure{wsa_fault};
            set_nonblocking(s,memory.read<Dword>(input) != 0);
            return reply(nullptr,0);
        case 0x4004667f: { // FIONREAD
            const Dword n = Dword(available(s));
            return reply(&n,4);
        }
        case 0xc8000006: { // SIO_GET_EXTENSION_FUNCTION_POINTER
            if (!input || input_size < 16) throw Failure{wsa_fault};
            std::array<std::uint8_t,16> id;
            memory.read(input,id.data(),16);
            const auto service = extension(id.data());
            if (!service) throw Failure{wsa_invalid};
            const Va address = service_address(*service);
            return reply(&address,8);
        }
        case 0x48000022: case 0x48000023: case 0x48000024: case 0x48000025: { // SIO_BASE_HANDLE and BSP variants
            const Va base = token;
            return reply(&base,8);
        }
        case 0x98000004: { // SIO_KEEPALIVE_VALS: on/off, idle ms, interval ms
            if (!input || input_size < 12) throw Failure{wsa_fault};
            const auto on = memory.read<Dword>(input), idle = memory.read<Dword>(input + 4),
                       interval = memory.read<Dword>(input + 8);
            const int enable = on != 0, idle_s = int(std::max<Dword>(1,idle / 1000)),
                      interval_s = int(std::max<Dword>(1,interval / 1000));
            ::setsockopt(s.fd,SOL_SOCKET,SO_KEEPALIVE,&enable,sizeof enable);
            if (enable) {
                ::setsockopt(s.fd,IPPROTO_TCP,TCP_KEEPALIVE,&idle_s,sizeof idle_s);
                ::setsockopt(s.fd,IPPROTO_TCP,TCP_KEEPINTVL,&interval_s,sizeof interval_s);
            }
            return reply(nullptr,0);
        }
        case 0x9800000c: case 0x9800000f: case 0x98000010: // UDP_CONNRESET, UDP_NETRESET, LOOPBACK_FAST_PATH
            return reply(nullptr,0);
        case 0x4004747b: { // SIO_IDEAL_SEND_BACKLOG_QUERY
            if (s.datagram()) throw Failure{wsa_unsupported};
            if (!s.connected) throw Failure{wsa_not_connected};
            int size = 0;
            socklen_t length = sizeof size;
            ::getsockopt(s.fd,SOL_SOCKET,SO_SNDBUF,&size,&length);
            const Dword backlog = Dword(std::max(size,65536));
            return reply(&backlog,4);
        }
        default: throw Failure{wsa_unsupported};
        }
    }

    // ---- mswsock extensions -----------------------------------------------------

    Va accept_ex(Call& c) {
        auto listener = get(c.arg(0));
        auto target = get(c.arg(1));
        const auto buffer = c.arg(2);
        const auto receive = Dword(c.arg(3)), local = Dword(c.arg(4)), remote = Dword(c.arg(5));
        const auto bytes_out = c.arg(6), overlapped = c.arg(7);
        if (!listener->listening) throw Failure{wsa_invalid};
        if (!overlapped || !buffer) throw Failure{wsa_fault};
        const auto minimum = listener->family == af_inet6 ? sockaddr_in6_size + 16 : sockaddr_in_size + 16;
        if (local < minimum || remote < minimum) throw Failure{wsa_fault};
        if (target->connected || target->listening || target == listener) throw Failure{wsa_invalid};
        memory.check_write(buffer,std::size_t(receive) + local + remote);
        auto r = request(c,*listener,Op::Accept,overlapped,0);
        r->owner = listener;
        r->target = target;
        r->accept_buffer = buffer;
        r->receive_bytes = receive;
        r->local_bytes = local;
        r->remote_bytes = remote;
        // Try at once; most servers post AcceptEx before any client exists.
        if (listener->accepts.empty()) {
            if (advance_accept(*listener,*r,false)) {
                if (bytes_out) memory.write<Dword>(bytes_out,0);
                return 1;
            }
            if (r->accepted) target->reads.push_back(r);
            else listener->accepts.push_back(r);
        } else listener->accepts.push_back(r);
        listener->stalled = target->stalled = false;
        wake_watcher();
        throw Failure{wsa_io_pending};
    }

    Va connect_ex(Call& c) {
        auto s = get(c.arg(0));
        const auto data = c.arg(3);
        const auto size = Dword(c.arg(4));
        const auto sent_out = c.arg(5), overlapped = c.arg(6);
        if (s->datagram()) throw Failure{wsa_unsupported};
        if (!overlapped) throw Failure{wsa_fault};
        if (!s->bound) throw Failure{wsa_invalid};
        if (s->connected) throw Failure{wsa_connected};
        if (s->connecting || s->listening) throw Failure{wsa_invalid};
        HostAddress address;
        if (const auto error = read_address(memory,c.arg(1),Int(c.arg(2)),address)) throw Failure{error};
        auto r = request(c,*s,Op::Connect,overlapped,0);
        if (size) r->spans.single(data,size);
        s->pending_error = 0;
        if (::connect(s->fd,address.get(),address.size) == 0) {
            s->connected = true;
            s->connected_at = Clock::now();
            if (!size) {
                if (sent_out) memory.write<Dword>(sent_out,0);
                finish(*s,*r,0,0,false);
                return 1;
            }
            r->op = Op::Send;
            s->writes.push_back(r);
        } else if (errno == EINPROGRESS) {
            s->connecting = true;
            s->connect_request = r;
        } else throw Failure{wsa_error(errno)};
        s->stalled = false;
        wake_watcher();
        throw Failure{wsa_io_pending};
    }

    Va disconnect_ex(Call& c) {
        auto s = get(c.arg(0));
        const auto overlapped = c.arg(1);
        if (!s->connected) throw Failure{wsa_not_connected};
        ::shutdown(s->fd,SHUT_WR);
        s->shut_send = true;
        if (overlapped) {
            auto r = request(c,*s,Op::Disconnect,overlapped,0);
            finish(*s,*r,0,0,false);
        }
        return 1;
    }

    // GetAcceptExSockaddrs(buffer, receive, local, remote, &local_ptr,
    // &local_len, &remote_ptr, &remote_len) for blocks from accept_ex.
    void accept_addresses(Call& c) {
        const auto buffer = c.arg(0);
        const auto receive = Dword(c.arg(1)), local = Dword(c.arg(2));
        const auto base = buffer + receive;
        auto report = [&](Va block, Va pointer, Va length) {
            const auto family = memory.read<Word>(block);
            const Int size = family == af_inet6 ? Int(sockaddr_in6_size) : Int(sockaddr_in_size);
            if (pointer) memory.write<Va>(pointer,block);
            if (length) memory.write<Int>(length,size);
        };
        report(base,c.arg(4),c.arg(5));
        report(base + local,c.arg(6),c.arg(7));
    }

    // ---- handle services ---------------------------------------------------

    Va handle(Name name, Va token, Call& c) {
        auto s = get(token);
        if (name == "CloseHandle") return close_socket(token) == 0;
        if (name == "SetHandleInformation" || name == "GetHandleInformation") {
            if (name == "GetHandleInformation" && c.arg(1)) memory.write<Dword>(c.arg(1),0);
            return 1;
        }
        if (name == "CreateIoCompletionPort") {
            if (!hooks.ports) throw Failure{wsa_invalid};
            try { return hooks.ports->create(c,&s->completion); }
            catch (const FileError& e) { throw Failure{e.code}; }
        }
        if (name == "SetFileCompletionNotificationModes") {
            // Flags is a UCHAR; the rest of the register is not part of it.
            const auto flags = Dword(c.arg(1) & 0xff);
            if (flags & ~3u) throw Failure{87};
            s->completion.modes |= flags;
            return 1;
        }
        if (name == "CancelIo" || name == "CancelIoEx") {
            const auto overlapped = name == "CancelIoEx" ? c.arg(1) : 0;
            if (!cancel(*s,overlapped,wsa_operation_aborted)) throw Failure{1168}; // ERROR_NOT_FOUND
            return 1;
        }
        return 0;
    }

    Va overlapped_result(Lock& lock, Va token, Call& c, bool wsa) {
        auto s = get(token);
        const auto overlapped = c.arg(1), bytes_out = c.arg(2);
        const bool wait = c.arg(3) != 0;
        if (!overlapped || !bytes_out) throw Failure{wsa ? wsa_fault : 87u};
        while (memory.read<Dword>(overlapped) == pending_status) {
            if (!wait) throw Failure{wsa_io_incomplete};
            if (stopping) throw Failure{wsa_interrupted};
            completed.wait(lock);
        }
        const auto status = memory.read<Dword>(overlapped);
        memory.write<Dword>(bytes_out,Dword(memory.read<Va>(overlapped + 8)));
        if (wsa && c.arg(4)) memory.write<Dword>(c.arg(4),0);
        if (status) throw Failure{wsa_from_status(status)};
        return 1;
    }

    Va dispatch(Lock& lock, Name name, Call& c) {
        if (stopping) throw Failure{wsa_interrupted};
        if (name == "socket" || name == "WSASocketA" || name == "WSASocketW") return create(name,c);
        if (name == "select") return select(lock,c);
        if (name == "WSAPoll") return poll_sockets(lock,c);
        if (name == "__WSAFDIsSet") {
            const auto pointer = c.arg(1);
            if (!pointer) return 0;
            const auto count = std::min<Dword>(memory.read<Dword>(pointer),set_limit);
            for (Dword i = 0; i < count; ++i)
                if (memory.read<Va>(pointer + 8 + 8*i) == c.arg(0)) return 1;
            return 0;
        }
        if (name == "GetAcceptExSockaddrs") { accept_addresses(c); return 0; }
        if (name == "AcceptEx") return accept_ex(c);
        if (name == "ConnectEx") return connect_ex(c);
        if (name == "DisconnectEx") return disconnect_ex(c);
        const auto token = c.arg(0);
        if (name == "WSAGetOverlappedResult") return overlapped_result(lock,token,c,true);
        if (name == "GetOverlappedResult") return overlapped_result(lock,token,c,false);
        if (handle_service(name)) return handle(name,token,c);
        if (name == "accept" || name == "WSAAccept") {
            if (name == "WSAAccept" && c.arg(3)) throw Failure{wsa_unsupported}; // condition callbacks
            return accept_socket(lock,token,c);
        }
        if (name == "connect" || name == "WSAConnect") {
            if (name == "WSAConnect" && (c.arg(3) || c.arg(4))) throw Failure{wsa_unsupported}; // caller/callee data
            return connect_socket(lock,token,c);
        }
        if (name == "recv" || name == "recvfrom" || name == "WSARecv" || name == "WSARecvFrom")
            return receive(lock,name,token,c);
        if (name == "send" || name == "sendto" || name == "WSASend" || name == "WSASendTo")
            return send(lock,name,token,c);
        if (name == "closesocket") return close_socket(token);
        auto s = get(token);
        if (s->connecting) settle_connect(*s);
        if (name == "bind") return bind_socket(*s,c);
        if (name == "listen") return listen_socket(*s,c);
        if (name == "shutdown") return shutdown_socket(*s,Dword(c.arg(1)));
        if (name == "ioctlsocket") return ioctlsocket(*s,c);
        if (name == "WSAIoctl") return wsa_ioctl(token,*s,c);
        if (name == "getsockopt") return get_option(*s,c);
        if (name == "setsockopt") return set_option(*s,c);
        if (name == "WSAEventSelect") return event_select(*s,c);
        if (name == "WSAEnumNetworkEvents") return enumerate_events(*s,c);
        if (name == "WSAAsyncSelect") return async_select(token,*s,c);
        if (name == "getsockname" || name == "getpeername") {
            sockaddr_storage address{};
            socklen_t size = sizeof address;
            if (name == "getsockname") {
                if (!s->bound) throw Failure{wsa_invalid};
                if (::getsockname(s->fd,reinterpret_cast<sockaddr*>(&address),&size)) throw Failure{wsa_error(errno)};
            } else {
                if (!s->connected) throw Failure{wsa_not_connected};
                if (::getpeername(s->fd,reinterpret_cast<sockaddr*>(&address),&size)) throw Failure{wsa_error(errno)};
            }
            const auto bytes = guest_address(reinterpret_cast<sockaddr*>(&address));
            if (bytes.empty()) throw Failure{wsa_invalid};
            if (const auto error = write_address(memory,c.arg(1),c.arg(2),bytes)) throw Failure{error};
            return 0;
        }
        if (name == "WSADuplicateSocketW" || name == "WSADuplicateSocketA") throw Failure{wsa_unsupported};
        throw Failure{wsa_unsupported};
    }
};

HostSockets::HostSockets(Memory& memory) : impl_(std::make_unique<Impl>(memory)) {}

std::optional<std::string_view> HostSockets::extension(const void* id) {
    for (const auto& e : extensions)
        if (!std::memcmp(e.guid.data(),id,16)) return e.name;
    return std::nullopt;
}
HostSockets::~HostSockets() = default;

void HostSockets::bind(Hooks hooks) {
    std::lock_guard lock(impl_->mutex);
    impl_->hooks = std::move(hooks);
}

bool HostSockets::supports(Name name) {
    constexpr Name names[]{"socket","WSASocketA","WSASocketW","bind","listen","connect","WSAConnect","accept",
        "WSAAccept","closesocket","send","recv","sendto","recvfrom","WSASend","WSARecv","WSASendTo",
        "WSARecvFrom","shutdown","getsockname","getpeername","ioctlsocket","select","__WSAFDIsSet",
        "getsockopt","setsockopt","WSAPoll","WSAEventSelect","WSAEnumNetworkEvents","WSAIoctl","WSAAsyncSelect",
        "WSAGetOverlappedResult","WSADuplicateSocketW","WSADuplicateSocketA","AcceptEx","ConnectEx",
        "DisconnectEx","GetAcceptExSockaddrs"};
    return std::ranges::find(names,name) != std::end(names);
}

bool HostSockets::handle_service(Name name) {
    return name == "CloseHandle" || name == "SetHandleInformation" || name == "GetHandleInformation" ||
           name == "CreateIoCompletionPort" || name == "SetFileCompletionNotificationModes" ||
           name == "CancelIo" || name == "CancelIoEx" || name == "GetOverlappedResult";
}

bool HostSockets::owns(Va handle) {
    std::lock_guard lock(impl_->mutex);
    return impl_->sockets.contains(handle);
}

std::optional<Va> HostSockets::dispatch(Name name, Call& c) {
    if (!supports(name) && !handle_service(name)) return std::nullopt;
    const bool win32 = handle_service(name);
    const bool boolean = win32 || name == "AcceptEx" || name == "ConnectEx" || name == "DisconnectEx" ||
                         name == "WSAGetOverlappedResult";
    try {
        Lock lock(impl_->mutex);
        return impl_->dispatch(lock,name,c);
    } catch (Failure e) { c.error(e.code); }
      catch (const MemoryFault&) { c.error(win32 ? 998u : wsa_fault); }
      catch (const std::bad_alloc&) { c.error(win32 ? 8u : wsa_no_buffers); }
    if (name == "__WSAFDIsSet" || name == "GetAcceptExSockaddrs") return 0;
    if (name == "CreateIoCompletionPort") return 0;
    return boolean ? 0 : UINT64_MAX;
}

void HostSockets::request_stop() {
    std::lock_guard lock(impl_->mutex);
    impl_->stopping = true;
    impl_->wake_all();
}

void HostSockets::reset() {
    std::lock_guard lock(impl_->mutex);
    auto sockets = std::move(impl_->sockets);
    impl_->sockets.clear();
    impl_->release_transfer();
    for (auto& [_,s] : sockets) {
        s->closed = true;
        impl_->cancel(*s,0,wsa_operation_aborted);
        if (s->fd >= 0) ::shutdown(s->fd,SHUT_RDWR);
    }
    impl_->wake_all();
}

} // namespace transmute::win64
