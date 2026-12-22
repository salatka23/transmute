#include "win64/runtime/loopback.hpp"
#include "win64/runtime/loopback_group.hpp"
#include "win64/runtime/host_sockets.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Lock = std::unique_lock<std::mutex>;
using Clock = std::chrono::steady_clock;
using Word = std::uint16_t;
using Dword = std::uint32_t;
using Int = std::int32_t;
struct Failure { unsigned code; };

constexpr unsigned interrupted = 10004, fault = 10014, invalid = 10022, too_many = 10024,
    would_block = 10035, not_socket = 10038, destination_required = 10039, message_size = 10040,
    wrong_type = 10041, no_option = 10042,
    no_protocol = 10043, no_type = 10044, unsupported = 10045, no_family = 10047,
    in_use = 10048, unavailable = 10049, unreachable = 10051, connection_reset = 10054,
    no_buffers = 10055, connected = 10056, not_connected = 10057, shut_down = 10058,
    refused = 10061;
constexpr Dword ipv4 = 2, stream = 1, datagram = 2, tcp = 6, udp = 17;
constexpr Dword loopback = 0x0100007f; // 7f 00 00 01 in guest memory
constexpr Dword oob = 1, peek = 2, dont_route = 4, wait_all = 8, partial = 0x8000;
constexpr std::size_t endpoint_limit = 512, byte_limit = 64 * 1024, set_limit = 64;
constexpr std::size_t packet_limit = 256, buffer_limit = 64;
constexpr std::size_t max_payload = 65535 - 20 - 8; // IPv4 and UDP headers

// The family is little-endian. Only the port and IPv4 address use network order.
struct Address {
    Word family, port;
    Dword address;
    std::array<std::byte,8> padding;
};
struct Timeout { Int seconds, microseconds; };
static_assert(sizeof(Address) == 16 && offsetof(Address,address) == 4 && sizeof(Timeout) == 8);

enum class AddressUse { Bind, Destination, DatagramPeer };

Word input_port(Call& c, unsigned index, AddressUse use) {
    if (!c.arg(index) || Int(c.arg(index+1)) < Int(sizeof(Address))) throw Failure{fault};
    const auto a = c.memory.read<Address>(c.arg(index));
    const bool binding = use == AddressUse::Bind;
    // A zero address can clear a UDP default peer. A zero bind address
    // (INADDR_ANY) is the wildcard: the namespace has a single interface,
    // 127.0.0.1, so the endpoint takes the same port space and receives only
    // traffic sent inside this runtime. No packet is routed outside it.
    if (use == AddressUse::DatagramPeer && !a.address && (a.family == ipv4 || !a.family)) return 0;
    if (a.family != ipv4) throw Failure{binding ? fault : no_family};
    if (binding && !a.address) return __builtin_bswap16(a.port);
    if (a.address != loopback) throw Failure{binding || !a.address ? unavailable : unreachable};
    if (!binding && !a.port) throw Failure{unavailable};
    return __builtin_bswap16(a.port);
}

void check_address(Call& c, Va address, Va length) {
    if (!address || !length || c.memory.read<Int>(length) < Int(sizeof(Address))) throw Failure{fault};
    c.memory.check_write(address,sizeof(Address));
    c.memory.check_write(length,sizeof(Int));
}

void output_address(Call& c, Va address, Va length, Word port, Dword ip = loopback) {
    check_address(c,address,length);
    c.memory.write(address,Address{ipv4,__builtin_bswap16(port),ip,{}});
    c.memory.write<Int>(length,sizeof(Address));
}

// Capture the Win64 WSABUF records before waiting. A scalar operation uses
// the same copy path with one span and returns its count directly. No guest
// pointer is converted into a host pointer, including zero-length entries.
struct Buffers {
    struct Span { Dword length, padding; Va data; };
    static_assert(sizeof(Span) == 16 && offsetof(Span,data) == 8);
    std::array<Span,buffer_limit> spans;
    Dword count{1}, flags{};
    std::size_t length{};
    Va transferred{}, flags_out{};
    unsigned address_index{};

    Buffers(Call& c, Name name, bool receiving) {
        if (name.starts_with("WSA")) {
            if (name == "WSASendTo" || name == "WSARecvFrom") address_index = 5;
            const unsigned async = address_index ? 7 : 5;
            if (c.arg(async) || c.arg(async+1)) throw Failure{unsupported};
            count = Dword(c.arg(2));
            if (!count || count > spans.size()) throw Failure{invalid};
            transferred = c.arg(3);
            if (!transferred || !c.arg(1)) throw Failure{fault};
            if (receiving) {
                flags_out = c.arg(4);
                if (!flags_out) throw Failure{fault};
                flags = c.memory.read<Dword>(flags_out);
            } else flags = Dword(c.arg(4));
            check_result(c.memory);
            c.memory.read(c.arg(1),spans.data(),count * sizeof(Span));
        } else {
            if (name == "sendto" || name == "recvfrom") address_index = 4;
            if (Int(c.arg(2)) < 0) throw Failure{invalid};
            spans[0] = {Dword(c.arg(2)),0,c.arg(1)};
            flags = Dword(c.arg(3));
        }
        for (Dword i = 0; i < count; ++i) {
            if (spans[i].length && !spans[i].data) throw Failure{fault};
            length += spans[i].length;
        }
        if (length > UINT32_MAX) throw Failure{message_size};
    }

    void check_result(Memory& memory) const {
        if (transferred) memory.check_write(transferred,sizeof(Dword));
        if (flags_out) memory.check_write(flags_out,sizeof(Dword));
    }

    template<class Copy>
    void visit(std::size_t size, Copy copy) const {
        std::size_t offset{};
        for (Dword i = 0; i < count && offset < size; ++i) {
            const auto n = std::min<std::size_t>(spans[i].length,size - offset);
            if (n) copy(spans[i].data,offset,n);
            offset += n;
        }
    }

    void gather(Memory& memory, std::byte* dst, std::size_t size) const {
        visit(size,[&](Va address, std::size_t offset, std::size_t n) {
            memory.read(address,dst + offset,n);
        });
    }

    void check_output(Memory& memory, std::size_t size) const {
        check_result(memory);
        visit(size,[&](Va address, std::size_t, std::size_t n) { memory.check_write(address,n); });
    }

    void scatter(Memory& memory, const std::byte* src, std::size_t size) const {
        visit(size,[&](Va address, std::size_t offset, std::size_t n) {
            memory.write(address,src + offset,n);
        });
    }

    Va complete(Memory& memory, std::size_t size) const {
        if (!transferred) return size;
        memory.write<Dword>(transferred,Dword(size));
        if (flags_out) memory.write<Dword>(flags_out,0);
        return 0;
    }
};

// Win64 fd_set has a 32-bit count, four bytes of padding and SOCKET-sized
// entries. Only touch the populated prefix, including on a timeout.
struct DescriptorSet {
    Va address{};
    Dword count{};
    std::array<Va,set_limit> handles{};

    void load(Memory& memory, Va pointer, bool output) {
        address = pointer;
        if (!pointer) return;
        count = memory.read<Dword>(address);
        if (count > set_limit) throw Failure{invalid};
        if (output) memory.check_write(address,sizeof(Dword));
        if (!count) return;
        if (address > UINT64_MAX - 8) throw Failure{fault};
        const auto bytes = count * sizeof(Va);
        memory.read(address + 8,handles.data(),bytes);
        if (output) memory.check_write(address + 8,bytes);
    }

    void store(Memory& memory) const {
        if (!address) return;
        if (count) memory.write(address + 8,handles.data(),count * sizeof(Va));
        memory.write(address,count);
    }
};

// A connection has two independent byte streams. A pending connection can
// receive bytes or a FIN before the server thread calls accept.
struct Direction {
    std::deque<std::byte> bytes;
    bool eof{}, receive_closed{};
};

struct Connection {
    Word client_port{}, server_port{};
    Direction to_client, to_server;
    bool aborted{};
};

struct Packet {
    Word source;
    std::vector<std::byte> bytes;
};

struct Datagrams {
    Word peer{};
    bool implicit{}, disconnected{}, send_closed{}, receive_closed{};
    std::size_t bytes{};
    std::deque<Packet> inbox;

    // A separate packet budget also bounds a sequence of empty datagrams.
    bool room(std::size_t size) const {
        return inbox.size() < packet_limit && size <= byte_limit - bytes;
    }
};

// WSAEventSelect state: recorded events wait for WSAEnumNetworkEvents;
// reported events stay quiet until the matching call re-enables them.
struct Selection {
    Va event{};
    std::function<void()> signal;
    std::function<void(Dword,unsigned)> post; // WSAAsyncSelect: one window message per event
    Dword mask{}, recorded{}, reported{};
    std::array<Int,10> codes{};
};
constexpr Dword fd_read = 1, fd_write = 2, fd_accept = 8, fd_connect = 16, fd_close = 32;

struct Socket {
    explicit Socket(bool message) { if (message) datagrams.emplace(); }

    Word port{};
    bool wildcard{}; // bound to INADDR_ANY; getsockname reports 0.0.0.0 until connected
    bool nonblocking{}, accepted{}, reuse{}, keepalive{}, nodelay{}, broadcast{}, connect_pending{};
    Dword receive_timeout{}, send_timeout{}, linger{};
    Selection selection;
    unsigned connection_error{};
    std::size_t backlog{};
    std::deque<std::shared_ptr<Connection>> pending;
    std::shared_ptr<Connection> connection;
    std::optional<Datagrams> datagrams;

    Direction& incoming() const { return accepted ? connection->to_server : connection->to_client; }
    Direction& outgoing() const { return accepted ? connection->to_client : connection->to_server; }
};

// One end of a connection to another process. The other end of `connection`
// is moved through a nonblocking Unix-domain socket.
struct Link {
    HostFd fd;
    std::shared_ptr<Connection> connection;
    bool server{}; // this process accepted the connection
    bool sent_eof{}, stopped_reading{};

    Direction& in() const { return server ? connection->to_server : connection->to_client; }
    Direction& out() const { return server ? connection->to_client : connection->to_server; }
    bool wants_input() const {
        return !in().eof && !in().receive_closed && in().bytes.size() < byte_limit;
    }
    bool wants_output() const { return !out().bytes.empty(); }

    // Move what can move now. Returns true if a guest call may proceed.
    bool pump(std::byte* buffer) {
        bool moved = false;
        while (wants_input()) {
            const auto room = byte_limit - in().bytes.size();
            const auto n = ::recv(fd.get(),buffer,room,0);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) break;
            if (n > 0) in().bytes.insert(in().bytes.end(),buffer,buffer + n);
            else if (!n) in().eof = true;
            else connection->aborted = true;
            moved = true;
            if (n < 0) return true;
        }
        while (wants_output()) {
            const auto size = std::min(out().bytes.size(),byte_limit);
            std::copy_n(out().bytes.begin(),size,buffer);
            const auto n = ::send(fd.get(),buffer,size,0);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == ENOBUFS)) break;
            if (n < 0) { // the peer has closed; the next send reports a reset
                out().bytes.clear();
                out().receive_closed = true;
            } else out().bytes.erase(out().bytes.begin(),out().bytes.begin() + n);
            moved = true;
        }
        if (out().eof && !wants_output() && !sent_eof) {
            ::shutdown(fd.get(),SHUT_WR);
            sent_eof = true;
        }
        if (in().receive_closed && !stopped_reading) {
            ::shutdown(fd.get(),SHUT_RD);
            stopped_reading = true;
        }
        return moved;
    }
    bool finished() const {
        return connection->aborted || (sent_eof && (in().eof || in().receive_closed));
    }
};

} // namespace

// The state-change signal. Its own lock is a leaf, so the thread monitor can
// raise it for an APC. A waiter takes a ticket before it looks at the state;
// a change after that ends the wait at once.
class Changes {
public:
    std::uint64_t ticket() {
        std::lock_guard lock(mutex_);
        return count_;
    }
    void notify_all() {
        { std::lock_guard lock(mutex_); ++count_; }
        signal_.notify_all();
    }
    void wait(Lock& outer, std::uint64_t ticket, const std::optional<Clock::time_point>& deadline) {
        outer.unlock();
        {
            std::unique_lock lock(mutex_);
            const auto moved = [&] { return count_ != ticket; };
            if (deadline) signal_.wait_until(lock,*deadline,moved);
            else signal_.wait(lock,moved);
        }
        outer.lock();
    }
private:
    std::mutex mutex_;
    std::condition_variable signal_;
    std::uint64_t count_{};
};

struct Loopback::Impl {
    std::mutex mutex;
    Changes changed;
    AlertableWait alerts;
    std::map<Va,Socket> sockets;
    std::unique_ptr<std::byte[]> transfer;
    std::size_t queued{}; // pending server endpoints count against the same budget
    Va next{0xe0000}, generation{};
    Word ephemeral{49152};
    bool stopping{};
    std::function<std::function<void()>(Va)> signal_event;
    std::function<void(Va)> reset_event;
    std::function<void(Va,Dword,Va,Va)> post_message;
    std::function<Va(std::string_view)> service;

    // Connections with other processes of the guest's process tree. `carrier`
    // waits on the host descriptors; guest calls move data too. Only the
    // carrier closes a descriptor, because it may be polling it.
    std::optional<LoopbackGroup> group;
    bool shared{}; // a child exists or this process is one: publish listeners
    struct Published { Va token; Word port; HostFd fd; };
    std::vector<Published> published;
    std::vector<Link> links;
    std::vector<HostFd> arrivals, retired;
    std::vector<pollfd> watched;
    std::unique_ptr<std::byte[]> carriage;
    HostFd wake_read, wake_write;
    std::thread carrier;

    ~Impl() {
        stop();
        if (carrier.joinable()) carrier.join();
    }

    void wake() {
        const char byte = 0;
        (void)::write(wake_write.get(),&byte,1);
    }

    void start_carrier() {
        if (carrier.joinable()) return;
        int ends[2];
        if (::pipe(ends)) throw Failure{no_buffers};
        wake_read = HostFd(ends[0]);
        wake_write = HostFd(ends[1]);
        for (const int fd : ends) {
            fcntl(fd,F_SETFD,FD_CLOEXEC);
            fcntl(fd,F_SETFL,O_NONBLOCK);
        }
        carriage = std::make_unique<std::byte[]>(byte_limit);
        carrier = std::thread([this] { carry(); });
    }

    void publish(Va token, Word port) {
        auto fd = group->publish(port);
        if (!fd) throw Failure{in_use};
        published.push_back({token,port,std::move(fd)});
        start_carrier();
    }

    void withdraw(Va token) {
        const auto it = std::ranges::find(published,token,&Published::token);
        if (it == published.end()) return;
        group->withdraw(it->port);
        retired.push_back(std::move(it->fd));
        published.erase(it);
    }

    std::vector<pollfd> interests() const {
        std::vector<pollfd> list{{wake_read.get(),POLLIN,0}};
        if (!stopping) {
            for (const auto& p : published) list.push_back({p.fd.get(),POLLIN,0});
            for (const auto& fd : arrivals) list.push_back({fd.get(),POLLIN,0});
        }
        for (const auto& l : links) {
            const short events = short((l.wants_input() && !stopping ? POLLIN : 0) | (l.wants_output() ? POLLOUT : 0));
            if (events) list.push_back({l.fd.get(),events,0});
        }
        return list;
    }

    bool pump_links() {
        bool moved = false;
        for (auto& l : links) {
            if (l.pump(carriage.get())) moved = true;
            if (l.finished()) retired.push_back(std::move(l.fd));
        }
        std::erase_if(links,[](const Link& l) { return !l.fd; });
        // receive() copies through the namespace's transfer buffer.
        if (moved && !transfer) transfer = std::make_unique<std::byte[]>(byte_limit);
        return moved;
    }

    // After a guest call: move its data and tell the carrier what changed.
    void exchange() {
        if (!carrier.joinable()) return;
        if (pump_links()) changed.notify_all();
        const auto now = interests();
        const auto same = [](const pollfd& a, const pollfd& b) { return a.fd == b.fd && a.events == b.events; };
        if (!retired.empty() || !std::ranges::equal(now,watched,same)) wake();
    }

    // A caller sends its port first. Connect it to the listener, or close.
    void admit(const Published& listener, HostFd& fd, Word source) {
        const auto it = sockets.find(listener.token);
        if (it == sockets.end()) return;
        auto& s = it->second;
        if (s.pending.size() >= s.backlog || sockets.size() + queued >= endpoint_limit) return;
        auto connection = std::make_shared<Connection>();
        connection->client_port = source;
        connection->server_port = listener.port;
        if (::send(fd.get(),&LoopbackGroup::accepted,1,0) != 1) return;
        s.pending.push_back(connection);
        ++queued;
        links.push_back({std::move(fd),std::move(connection),true});
        changed.notify_all();
    }

    static void prepare(int fd) {
        const int on = 1, room = int(byte_limit);
        fcntl(fd,F_SETFD,FD_CLOEXEC);
        fcntl(fd,F_SETFL,O_NONBLOCK);
        setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&on,sizeof on);
        setsockopt(fd,SOL_SOCKET,SO_SNDBUF,&room,sizeof room);
        setsockopt(fd,SOL_SOCKET,SO_RCVBUF,&room,sizeof room);
    }

    void carry() {
        Lock lock(mutex);
        std::vector<Va> waiting; // the listener of each arrival
        for (;;) {
            if (pump_links()) changed.notify_all();
            if (!stopping) update_events();
            retired.clear();
            if (stopping && std::ranges::none_of(links,&Link::wants_output)) break;
            auto list = watched = interests();
            lock.unlock();
            const int n = ::poll(list.data(),nfds_t(list.size()),-1);
            lock.lock();
            if (n <= 0) continue;
            if (list[0].revents) for (char bytes[64]; ::read(wake_read.get(),bytes,sizeof bytes) > 0;) {}
            if (stopping) continue;
            for (std::size_t i = arrivals.size(); i-- > 0;) {
                Word source{};
                const auto got = ::recv(arrivals[i].get(),&source,sizeof source,0);
                if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
                const auto from = std::ranges::find(published,waiting[i],&Published::token);
                if (got == sizeof source && from != published.end()) admit(*from,arrivals[i],source);
                arrivals.erase(arrivals.begin() + std::ptrdiff_t(i));
                waiting.erase(waiting.begin() + std::ptrdiff_t(i));
            }
            for (const auto& p : published) {
                HostFd fd(::accept(p.fd.get(),nullptr,nullptr));
                if (!fd) continue;
                prepare(fd.get());
                arrivals.push_back(std::move(fd));
                waiting.push_back(p.token);
            }
        }
        flushed = true;
        changed.notify_all();
    }

    // Data accepted by send() still reaches other processes when this one
    // ends, as with a Windows TCP stack, unless the reader has stalled.
    bool flushed{};
    void stop() {
        Lock lock(mutex);
        if (!stopping) {
            stopping = true;
            for (const auto& p : published) group->withdraw(p.port);
            for (auto& l : links) {
                l.out().eof = true;
                l.in().receive_closed = true;
            }
            changed.notify_all();
        }
        if (!carrier.joinable()) return;
        wake();
        const std::optional deadline = Clock::now() + std::chrono::seconds(2);
        while (!flushed && Clock::now() < *deadline) changed.wait(lock,changed.ticket(),deadline);
        if (!flushed) {
            for (auto& l : links) l.out().bytes.clear();
            wake();
        }
    }

    void record(Socket& s, Dword bit, unsigned code = 0) {
        auto& e = s.selection;
        if (!(e.mask & bit) || (e.reported & bit)) return;
        e.reported |= bit;
        if (e.post) { e.post(bit,code); return; } // a message, not a recorded event
        e.recorded |= bit;
        e.codes[std::countr_zero(bit)] = Int(code);
        if (e.signal) e.signal();
    }

    // Post every network event whose condition now holds.
    void update_events() {
        for (auto& [_,s] : sockets) {
            if (!s.selection.mask) continue;
            if (s.connect_pending) {
                s.connect_pending = false;
                record(s,fd_connect,s.connection_error);
            }
            if (s.backlog) {
                if (!s.pending.empty()) record(s,fd_accept);
                continue;
            }
            if (s.datagrams) {
                if (!s.datagrams->inbox.empty()) record(s,fd_read);
                if (s.port && ready(s,1)) record(s,fd_write);
                continue;
            }
            if (!s.connection) continue;
            const auto& in = s.incoming();
            if (!in.bytes.empty()) record(s,fd_read);
            else if (s.connection->aborted) record(s,fd_close,connection_reset);
            else if (in.eof) record(s,fd_close);
            if (ready(s,1)) record(s,fd_write);
        }
    }

    void reenable(Socket& s, Dword bits) { s.selection.reported &= ~bits; }

    Socket& get(Va token) {
        const auto it = sockets.find(token);
        if (it == sockets.end()) throw Failure{not_socket};
        return it->second;
    }

    Va allocate(bool message = false) {
        // Keep the low 20 bits in a distinct handle range. Do not rewind the
        // token counter at cleanup, even when the new guest uses the same port.
        const auto token = next++;
        if ((next & 0xfffff) == 0xf0000) next += 0xf0000;
        if (!sockets.try_emplace(token,message).second) throw Failure{too_many};
        return token;
    }

    Va create(Name name, Call& c) {
        if (Dword(c.arg(0)) != ipv4) throw Failure{no_family};
        const auto type = Dword(c.arg(1)), protocol = Dword(c.arg(2));
        if (type != stream && type != datagram) throw Failure{no_type};
        if (protocol && protocol != (type == datagram ? udp : tcp))
            throw Failure{protocol == udp || protocol == tcp ? wrong_type : no_protocol};
        // No protocol providers, socket groups, multipoint or registered I/O.
        // Overlapped-capable sockets can still use synchronous operations.
        if (name != "socket" && (c.arg(3) || Dword(c.arg(4)) || (Dword(c.arg(5)) & ~0x81u)))
            throw Failure{invalid};
        if (sockets.size() + queued >= endpoint_limit) throw Failure{too_many};
        return allocate(type == datagram);
    }

    Socket* owner(Word port, bool message) {
        for (auto& [_,s] : sockets)
            if (!s.accepted && s.port == port && s.datagrams.has_value() == message) return &s;
        return nullptr;
    }

    Word choose_port(bool message) {
        for (unsigned i = 0; i < 65536 - 49152; ++i) {
            const auto candidate = ephemeral++;
            if (!ephemeral) ephemeral = 49152;
            if (!owner(candidate,message) && (message || !group || !group->taken(candidate))) return candidate;
        }
        throw Failure{no_buffers};
    }

    // A connection attempt that nothing answers.
    Va refuse(Socket& s) {
        if (!s.nonblocking) throw Failure{refused};
        // The attempt binds the socket implicitly, as on Windows, so
        // getsockname succeeds while the failure is reported.
        if (!s.port) s.port = choose_port(false);
        s.connection_error = refused;
        s.connect_pending = true;
        changed.notify_all();
        throw Failure{would_block};
    }

    Va establish(Socket& s, std::shared_ptr<Connection> link) {
        s.port = link->client_port;
        s.connection = std::move(link);
        s.connection_error = 0;
        s.connect_pending = true;
        changed.notify_all();
        // Completion (including failure above) is observable immediately
        // via select and SO_ERROR, without scheduling a transport worker.
        if (s.nonblocking) throw Failure{would_block};
        return 0;
    }

    // The listener is in another process. That process answers without help
    // from its guest code, so even a nonblocking caller waits for the answer.
    Va connect_out(Lock& lock, Va token, Word port) {
        start_carrier();
        const auto bound = get(token).port;
        auto link = std::make_shared<Connection>();
        link->client_port = bound ? bound : choose_port(false);
        link->server_port = port;
        const auto start = generation;
        const auto shared_group = *group;
        lock.unlock();
        auto fd = shared_group.dial(port,link->client_port);
        lock.lock();
        if (stopping || start != generation) throw Failure{interrupted};
        auto& s = get(token);
        if (s.connection) throw Failure{connected};
        if (!fd) return refuse(s);
        links.push_back({std::move(fd),link});
        return establish(s,std::move(link));
    }

    // A connection the runtime makes itself: one end of a socket pair, whose
    // other end the carrier moves as it does one to another process.
    HostFd dial(Lock& lock, Word port) {
        if (stopping) return {};
        auto* listener = owner(port,false);
        if (!listener) {
            if (!group || !group->taken(port)) return {};
            const auto shared_group = *group;
            const auto source = choose_port(false);
            lock.unlock();
            return shared_group.dial(port,source);
        }
        if (!listener->backlog || listener->pending.size() >= listener->backlog || sockets.size() + queued >= endpoint_limit)
            return {};
        start_carrier();
        int ends[2];
        if (::socketpair(AF_UNIX,SOCK_STREAM,0,ends)) return {};
        HostFd near(ends[0]), far(ends[1]);
        for (const int fd : ends) prepare(fd);
        auto connection = std::make_shared<Connection>();
        connection->client_port = choose_port(false);
        connection->server_port = port;
        listener->pending.push_back(connection);
        ++queued;
        links.push_back({std::move(far),std::move(connection),true});
        changed.notify_all();
        wake();
        return near;
    }

    Va connect(Lock& lock, Va token, Call& c) {
        auto& s = get(token);
        if (s.datagrams) {
            const auto port = input_port(c,1,AddressUse::DatagramPeer);
            auto& d = *s.datagrams;
            if (port && !s.port) {
                s.port = choose_port(true);
                d.implicit = true;
            }
            if (d.peer != port) {
                d.inbox.clear();
                d.bytes = 0;
                d.peer = port;
            }
            d.disconnected = !port;
            changed.notify_all();
            return 0;
        }
        if (s.backlog) throw Failure{invalid};
        if (s.connection) throw Failure{connected};
        const auto port = input_port(c,1,AddressUse::Destination);
        auto* listener = owner(port,false);
        if (!listener && group && group->taken(port)) return connect_out(lock,token,port);
        if (!listener || !listener->backlog || listener->pending.size() >= listener->backlog) return refuse(s);
        if (sockets.size() + queued >= endpoint_limit) throw Failure{no_buffers};
        auto link = std::make_shared<Connection>();
        link->client_port = s.port ? s.port : choose_port(false);
        link->server_port = port;
        listener->pending.push_back(link);
        ++queued;
        return establish(s,std::move(link));
    }

    // Only the namespace mutex is held here. No guest memory lock, pointer
    // into the VM or reference to a socket is needed across a wait. A close
    // invalidates the handle and final cleanup cancels the entire generation.
    // A nonzero `timeout` (SO_RCVTIMEO/SO_SNDTIMEO, ms) fails with WSAETIMEDOUT.
    template<class Predicate>
    Socket& await(Lock& lock, Call& c, Va token, Predicate ready, Dword timeout = 0) {
        const auto start = generation;
        std::optional<Clock::time_point> deadline;
        if (timeout) deadline = Clock::now() + std::chrono::milliseconds(timeout);
        for (;;) {
            const auto ticket = changed.ticket();
            auto& s = get(token);
            if (ready(s)) return s;
            if (s.nonblocking) throw Failure{would_block};
            if (deadline && Clock::now() >= *deadline) throw Failure{10060}; // WSAETIMEDOUT
            pause(lock,c,ticket,deadline);
            if (stopping || start != generation) throw Failure{interrupted};
        }
    }

    // Wait for a change after `ticket`, or run APCs queued to this thread.
    // Either way the caller looks at the state again.
    void pause(Lock& lock, Call& c, std::uint64_t ticket, const std::optional<Clock::time_point>& deadline) {
        const bool alertable = alerts.pending && alerts.run && alerts.wake;
        if (alertable) {
            alerts.wake([this] { changed.notify_all(); });
            if (alerts.pending()) {
                alerts.wake({});
                lock.unlock();
                struct Relock { Lock& lock; ~Relock() { lock.lock(); } } relock{lock};
                alerts.run(c);
                return;
            }
        }
        changed.wait(lock,ticket,deadline);
        if (alertable) alerts.wake({});
    }

    // Wait until `check` holds or the time limit passes.
    template<class Check>
    void wait_until(Lock& lock, Call& c, std::optional<Clock::time_point> deadline, Check check) {
        for (;;) {
            const auto ticket = changed.ticket();
            if (check() || (deadline && Clock::now() >= *deadline)) return;
            pause(lock,c,ticket,deadline);
        }
    }

    Va accept(Lock& lock, Call& c) {
        const auto token = c.arg(0), address = c.arg(1), length = c.arg(2);
        if (get(token).datagrams) throw Failure{unsupported};
        if (!get(token).backlog) throw Failure{invalid};
        if (address) check_address(c,address,length);
        reenable(get(token),fd_accept);
        auto& listener = await(lock,c,token,[](const Socket& s) { return !s.pending.empty(); });
        const auto child = allocate();
        auto& s = get(child);
        auto& owner = get(token);
        s.port = owner.port;
        s.accepted = true;
        s.nonblocking = owner.nonblocking;
        s.receive_timeout = owner.receive_timeout;
        s.send_timeout = owner.send_timeout;
        // An accepted socket inherits the listener's WSAEventSelect registration.
        if (owner.selection.mask && signal_event) {
            s.selection.event = owner.selection.event;
            s.selection.mask = owner.selection.mask;
            s.selection.signal = signal_event(owner.selection.event);
        }
        auto& listener_ref = owner;
        (void)listener;
        s.connection = listener.pending.front();
        try {
            if (address) output_address(c,address,length,s.connection->client_port);
        } catch (...) {
            sockets.erase(child);
            throw;
        }
        listener_ref.pending.pop_front();
        --queued;
        return child;
    }

    Va close(Va token, Socket& s) {
        withdraw(token);
        for (auto& pending : s.pending) pending->aborted = true;
        queued -= s.pending.size();
        if (s.connection) {
            s.outgoing().eof = true;
            s.incoming().receive_closed = true;
            s.incoming().bytes.clear();
        }
        sockets.erase(token);
        changed.notify_all();
        return 0;
    }

    Va shutdown(Socket& s, Dword how) {
        if (how > 2) throw Failure{invalid};
        if (s.datagrams) {
            if (!s.datagrams->peer) throw Failure{not_connected};
            if (how != 0) s.datagrams->send_closed = true;
            // UDP still accepts incoming packets after SD_RECEIVE.
            if (how != 1) s.datagrams->receive_closed = true;
            changed.notify_all();
            return 0;
        }
        if (!s.connection) throw Failure{not_connected};
        if (how != 0) s.outgoing().eof = true;
        if (how != 1) {
            auto& in = s.incoming();
            in.receive_closed = true;
            if (!in.bytes.empty()) {
                in.bytes.clear();
                s.connection->aborted = true;
            }
        }
        changed.notify_all();
        return 0;
    }

    Datagrams* recipient(const Socket& sender, Word port) {
        auto* peer = owner(port,true);
        if (!peer) return nullptr;
        auto& d = *peer->datagrams;
        return d.peer && d.peer != sender.port ? nullptr : &d;
    }

    Va send_packet(Lock& lock, Call& c, const Buffers& buffers) {
        const auto token = c.arg(0);
        const auto index = buffers.address_index;
        const auto port = index && c.arg(index) ? input_port(c,index,AddressUse::Destination)
                                                 : get(token).datagrams->peer;
        if (!port) throw Failure{index ? destination_required : not_connected};
        if (get(token).datagrams->send_closed) throw Failure{shut_down};
        if (buffers.length > max_payload) throw Failure{message_size};
        if (buffers.length && !transfer) transfer = std::make_unique<std::byte[]>(byte_limit);
        // Even a dropped packet must have valid input. A bad span cannot
        // publish a partial packet or implicitly bind the sender.
        buffers.gather(c.memory,transfer.get(),buffers.length);
        if (!get(token).port) {
            get(token).port = choose_port(true);
            get(token).datagrams->implicit = true;
        }
        const auto writable = [&](const Socket& sender) {
            if (sender.datagrams->send_closed) throw Failure{shut_down};
            const auto* target = recipient(sender,port);
            return !target || target->room(buffers.length) || target->receive_closed;
        };
        if (!writable(get(token))) {
            await(lock,c,token,writable);
            buffers.check_result(c.memory);
            buffers.gather(c.memory,transfer.get(),buffers.length);
        }
        // No routing, ICMP or connection setup. Delivery to an unbound
        // port or a socket filtering this source is silently lost.
        const auto& sender = get(token);
        auto* target = recipient(sender,port);
        if (!target || !target->room(buffers.length))
            return buffers.complete(c.memory,buffers.length);
        Packet packet{sender.port,{}};
        if (buffers.length) packet.bytes.assign(transfer.get(),transfer.get() + buffers.length);
        target->inbox.push_back(std::move(packet));
        Va result;
        try { result = buffers.complete(c.memory,buffers.length); }
        catch (...) {
            target->inbox.pop_back();
            throw;
        }
        target->bytes += buffers.length;
        changed.notify_all();
        return result;
    }

    Va send(Lock& lock, Name name, Call& c) {
        const auto token = c.arg(0);
        const bool message = get(token).datagrams.has_value();
        if (!message && !get(token).connection) throw Failure{not_connected};
        const Buffers buffers(c,name,false);
        const auto mask = dont_route | oob | (buffers.transferred ? partial : 0);
        if (buffers.flags & ~mask) throw Failure{invalid};
        if (buffers.flags & (oob | partial)) throw Failure{unsupported};
        if (message) return send_packet(lock,c,buffers);
        const auto writable = [&](const Socket& s) {
            const auto& out = s.outgoing();
            if (out.eof) throw Failure{shut_down};
            if (out.receive_closed || s.connection->aborted) {
                s.connection->aborted = true;
                changed.notify_all();
                throw Failure{connection_reset};
            }
            return !buffers.length || out.bytes.size() < byte_limit;
        };
        // One transfer buffer per namespace, even with many blocked senders.
        // Probe before a possible wait, then copy again under the lock when
        // there is room. A fault cannot publish a prefix of a failed send.
        const auto limit = std::min(buffers.length,byte_limit);
        if (limit && !transfer) transfer = std::make_unique<std::byte[]>(byte_limit);
        if (!writable(get(token)) && !get(token).nonblocking)
            buffers.gather(c.memory,transfer.get(),limit);
        auto& out = await(lock,c,token,writable,get(token).send_timeout).outgoing().bytes;
        const auto size = std::min(limit,byte_limit - out.size());
        if (!size) return buffers.complete(c.memory,0);
        // A short vectored write still validates later spans within the
        // bounded transfer. Only the prefix fitting the stream is committed.
        buffers.gather(c.memory,transfer.get(),buffers.transferred ? limit : size);
        out.insert(out.end(),transfer.get(),transfer.get() + size);
        Va result;
        try { result = buffers.complete(c.memory,size); }
        catch (...) {
            out.resize(out.size() - size);
            throw;
        }
        changed.notify_all();
        return result;
    }

    Va receive_packet(Lock& lock, Call& c, const Buffers& buffers) {
        const auto token = c.arg(0);
        if (!get(token).port) throw Failure{invalid};
        const auto index = buffers.address_index;
        const auto address = index ? c.arg(index) : 0;
        const auto length = address ? c.arg(index+1) : 0;
        if (address) check_address(c,address,length);
        buffers.check_output(c.memory,std::min(buffers.length,max_payload));
        auto& d = *await(lock,c,token,[&](const Socket& s) {
            if (s.datagrams->receive_closed) throw Failure{shut_down};
            if (!index && s.datagrams->disconnected) throw Failure{not_connected};
            return !s.datagrams->inbox.empty();
        },get(token).receive_timeout).datagrams;
        const auto& packet = d.inbox.front();
        const auto size = packet.bytes.size();
        const auto count = std::min(size,buffers.length);
        // Permissions may have changed while sleeping. Validate all outputs
        // again before the first store, and dequeue only after the last.
        buffers.check_output(c.memory,count);
        if (address) output_address(c,address,length,packet.source);
        buffers.scatter(c.memory,packet.bytes.data(),count);
        const auto result = buffers.complete(c.memory,count);
        if (!(buffers.flags & peek)) {
            d.bytes -= size;
            d.inbox.pop_front();
            changed.notify_all();
        }
        if (count < size) throw Failure{message_size};
        return result;
    }

    Va receive(Lock& lock, Name name, Call& c) {
        const auto token = c.arg(0);
        const bool message = get(token).datagrams.has_value();
        if (!message && !get(token).connection) throw Failure{not_connected};
        const Buffers buffers(c,name,true);
        const auto flags = buffers.flags;
        const auto mask = peek | wait_all | oob | (buffers.transferred ? partial : 0);
        if ((!message && !buffers.length) || (flags & ~mask)) throw Failure{invalid};
        if (flags & (oob | partial)) throw Failure{unsupported};
        if ((flags & wait_all) && (message || (flags & peek) || buffers.length > byte_limit))
            throw Failure{unsupported};
        if (message) return receive_packet(lock,c,buffers);
        const auto size = std::min(buffers.length,byte_limit);
        buffers.check_output(c.memory,size);
        auto& in = await(lock,c,token,[&](const Socket& s) {
            if (s.incoming().receive_closed) throw Failure{shut_down};
            if (s.connection->aborted) throw Failure{connection_reset};
            if ((flags & wait_all) && s.nonblocking) throw Failure{unsupported};
            return s.incoming().eof || s.incoming().bytes.size() >= ((flags & wait_all) ? size : 1);
        },get(token).receive_timeout).incoming().bytes;
        const auto count = std::min(size,in.size());
        if (!count) return buffers.complete(c.memory,0);
        // A nonempty queue always has the transfer buffer allocated by send.
        std::copy_n(in.begin(),count,transfer.get());
        buffers.check_output(c.memory,count);
        buffers.scatter(c.memory,transfer.get(),count);
        const auto result = buffers.complete(c.memory,count);
        if (!(flags & peek)) {
            in.erase(in.begin(),in.begin() + count);
            changed.notify_all();
        }
        return result;
    }

    Va ioctl(Socket& s, Call& c) {
        const auto address = c.arg(2);
        if (!address) throw Failure{fault};
        switch (Dword(c.arg(1))) {
        case 0x8004667e: // FIONBIO
            s.nonblocking = c.memory.read<Dword>(address) != 0;
            changed.notify_all();
            return 0;
        case 0x4004667f: { // Winsock FIONREAD sums all queued datagram payloads.
            const auto bytes = s.datagrams ? s.datagrams->bytes : s.connection ? s.incoming().bytes.size() : 0;
            c.memory.write<Dword>(address,Dword(bytes));
            return 0;
        }
        default: throw Failure{invalid};
        }
    }

    // Options with private-namespace meaning. Buffer sizes stay fixed (the
    // namespace has a byte budget), so the values are accepted and ignored.
    Va set_option(Socket& s, Call& c) {
        const auto level = Dword(c.arg(1)), option = Dword(c.arg(2));
        const auto value = c.arg(3);
        const auto length = Int(c.arg(4));
        auto integer = [&](int minimum = 4) -> Dword {
            if (!value || length < minimum) throw Failure{fault};
            Dword v = 0;
            c.memory.read(value,&v,std::min<std::size_t>(std::size_t(length),4));
            if (length < 4) v &= (1u << (8 * length)) - 1;
            return v;
        };
        if (level == 0xffff) {
            switch (option) {
            case 0x0004: s.reuse = integer(1) != 0; return 0;        // SO_REUSEADDR
            case 0xfffffffb: integer(1); return 0;                   // SO_EXCLUSIVEADDRUSE
            case 0x0008: s.keepalive = integer(1) != 0; return 0;    // SO_KEEPALIVE
            case 0x0020:                                             // SO_BROADCAST
                if (!s.datagrams) throw Failure{no_option};
                s.broadcast = integer(1) != 0;
                return 0;
            case 0x0080: {                                           // SO_LINGER
                if (!value || length < 4) throw Failure{fault};
                s.linger = c.memory.read<Dword>(value);
                return 0;
            }
            case 0xffffff7f: integer(1); return 0;                   // SO_DONTLINGER
            case 0x1001: case 0x1002: integer(); return 0;           // SO_SNDBUF, SO_RCVBUF
            case 0x1005: s.send_timeout = integer(); return 0;       // SO_SNDTIMEO
            case 0x1006: s.receive_timeout = integer(); return 0;    // SO_RCVTIMEO
            case 0x700b: case 0x7010: return 0;                      // SO_UPDATE_*_CONTEXT
            }
            throw Failure{no_option};
        }
        if (level == tcp) {
            if (s.datagrams) throw Failure{no_option};
            if (option == 1) { s.nodelay = integer(1) != 0; return 0; } // TCP_NODELAY
            if (option == 3 || option == 16 || option == 17) { integer(); return 0; } // keepalive timing
            throw Failure{no_option};
        }
        if (level == 0) { // IPPROTO_IP
            if (option == 3 || option == 4) { integer(); return 0; } // IP_TOS, IP_TTL
            throw Failure{no_option};
        }
        throw Failure{invalid}; // no IPv6 or other levels in the private namespace
    }

    Va event_select(Socket& s, Call& c) {
        const auto event = c.arg(1);
        const auto mask = Dword(c.arg(2)) & 0x3ff;
        s.selection = {};
        if (event && mask) {
            if (!signal_event) throw Failure{invalid};
            s.selection.signal = signal_event(event);
            if (!s.selection.signal) throw Failure{invalid};
            s.selection.event = event;
            s.selection.mask = mask;
            s.nonblocking = true;
        }
        return 0;
    }

    // WSAAsyncSelect(socket, window, message, events): the event-select
    // rules, with each event posted as (socket, WSAMAKESELECTREPLY).
    Va async_select(Va token, Socket& s, Call& c) {
        const auto window = c.arg(1);
        const auto message = Dword(c.arg(2));
        const auto mask = Dword(c.arg(3)) & 0x3ff;
        s.selection = {};
        if (mask) {
            if (!window || !post_message) throw Failure{invalid};
            s.selection.post = [post = post_message,window,message,token](Dword bit, unsigned code) {
                post(window,message,token,Va(bit) | Va(code & 0xffff) << 16);
            };
            s.selection.mask = mask;
            s.nonblocking = true;
        }
        return 0;
    }

    Va enumerate_events(Socket& s, Call& c) {
        const auto event = c.arg(1), output = c.arg(2);
        if (!output) throw Failure{fault};
        struct Record { Int events; std::array<Int,10> codes; };
        static_assert(sizeof(Record) == 44);
        c.memory.write(output,Record{Int(s.selection.recorded),s.selection.codes});
        s.selection.recorded = 0;
        s.selection.codes = {};
        if (event && reset_event) reset_event(event);
        return 0;
    }

    Va wsa_ioctl(Va token, Socket& s, Call& c) {
        const auto code = Dword(c.arg(1));
        const auto input = c.arg(2), output = c.arg(4), returned = c.arg(6);
        const auto input_size = Dword(c.arg(3)), output_size = Dword(c.arg(5));
        if (c.arg(7) || c.arg(8)) throw Failure{unsupported}; // no overlapped I/O here
        auto reply = [&](const void* data, Dword size) -> Va {
            if (size && (!output || output_size < size)) throw Failure{fault};
            if (size) c.memory.write(output,data,size);
            if (returned) c.memory.write<Dword>(returned,size);
            return 0;
        };
        switch (code) {
        case 0x8004667e: // FIONBIO
            if (!input || input_size < 4) throw Failure{fault};
            if (!c.memory.read<Dword>(input) && s.selection.mask) throw Failure{invalid};
            s.nonblocking = c.memory.read<Dword>(input) != 0;
            changed.notify_all();
            return reply(nullptr,0);
        case 0x4004667f: { // FIONREAD
            const Dword bytes = Dword(s.datagrams ? s.datagrams->bytes : s.connection ? s.incoming().bytes.size() : 0);
            return reply(&bytes,4);
        }
        case 0xc8000006: { // SIO_GET_EXTENSION_FUNCTION_POINTER
            if (!input || input_size < 16) throw Failure{fault};
            std::array<std::byte,16> id;
            c.memory.read(input,id.data(),16);
            const auto name = HostSockets::extension(id.data());
            if (!name || !service) throw Failure{invalid};
            const Va address = service(*name);
            return reply(&address,8);
        }
        case 0x48000022: { // SIO_BASE_HANDLE
            const Va base = token;
            return reply(&base,8);
        }
        case 0x98000004: case 0x9800000c: case 0x9800000f: case 0x98000010: // keepalive, UDP resets, fast path
            return reply(nullptr,0);
        default: throw Failure{unsupported};
        }
    }

    // WSAPOLLFD: SOCKET, events, revents. Readiness comes from select's rules.
    Va poll(Lock& lock, Call& c) {
        const auto array = c.arg(0);
        const auto count = Dword(c.arg(1));
        const auto timeout = Int(c.arg(2));
        struct Entry { Va fd; std::int16_t events, revents; std::uint32_t padding; };
        static_assert(sizeof(Entry) == 16);
        if (!array) throw Failure{fault};
        if (!count || count > endpoint_limit) throw Failure{invalid};
        std::vector<Entry> entries(count);
        c.memory.read(array,entries.data(),count * sizeof(Entry));
        c.memory.check_write(array,count * sizeof(Entry));
        constexpr std::int16_t rdnorm = 0x100, rdband = 0x200, pri = 0x400, wrnorm = 0x10, wrband = 0x20,
            err = 1, hup = 2, nval = 4;
        for (const auto& e : entries)
            if (e.events & ~(rdnorm | rdband | pri | wrnorm | wrband)) throw Failure{invalid};
        const auto start = generation;
        Va total{};
        const auto check = [&] {
            if (stopping || start != generation) throw Failure{interrupted};
            total = 0;
            for (auto& e : entries) {
                e.revents = 0;
                const auto it = sockets.find(e.fd);
                if (it == sockets.end()) e.revents = nval;
                else {
                    auto& s = it->second;
                    if (s.connection_error) e.revents |= err;
                    if (ready(s,0)) e.revents |= std::int16_t(e.events & rdnorm);
                    if (ready(s,1)) e.revents |= std::int16_t(e.events & wrnorm);
                    if (s.connection && !s.backlog) {
                        const auto& in = s.incoming();
                        if (s.connection->aborted) e.revents |= hup;
                        else if (in.eof && in.bytes.empty()) e.revents |= hup;
                    }
                }
                if (e.revents) ++total;
            }
            return total != 0;
        };
        std::optional<Clock::time_point> deadline;
        if (timeout >= 0) deadline = Clock::now() + std::chrono::milliseconds(timeout);
        wait_until(lock,c,deadline,check);
        c.memory.write(array,entries.data(),count * sizeof(Entry));
        return total;
    }

    Va option(Socket& s, Call& c) {
        const auto address = c.arg(3), length = c.arg(4);
        const auto option = Dword(c.arg(2));
        Dword value;
        const auto level = Dword(c.arg(1));
        if (level == tcp && option == 1 && !s.datagrams) { // TCP_NODELAY
            value = s.nodelay;
            if (!address || !length || c.memory.read<Int>(length) < 1) throw Failure{fault};
            c.memory.check_write(length,sizeof(Int));
            c.memory.write(address,value);
            c.memory.write<Int>(length,sizeof(Dword));
            return 0;
        }
        if (level != 0xffff) throw Failure{no_option}; // SOL_SOCKET
        switch (option) {
        case 2: value = s.backlog != 0; break; // SO_ACCEPTCONN
        case 0x1001: case 0x1002: value = byte_limit; break; // SO_SNDBUF, SO_RCVBUF
        case 0x1007: value = s.connection_error; break; // SO_ERROR
        case 0x0004: value = s.reuse; break; // SO_REUSEADDR
        case 0x0008: value = s.keepalive; break; // SO_KEEPALIVE
        case 0x1005: value = s.send_timeout; break; // SO_SNDTIMEO
        case 0x1006: value = s.receive_timeout; break; // SO_RCVTIMEO
        case 0x1008: value = s.datagrams ? datagram : stream; break; // SO_TYPE
        case 0x2003: // SO_MAX_MSG_SIZE
            if (!s.datagrams) throw Failure{no_option};
            value = max_payload;
            break;
        default: throw Failure{no_option};
        }
        if (!address || !length || c.memory.read<Int>(length) < 4) throw Failure{fault};
        c.memory.check_write(length,sizeof(Int));
        c.memory.write(address,value);
        c.memory.write<Int>(length,sizeof(Dword));
        if (option == 0x1007) s.connection_error = 0;
        return 0;
    }

    bool ready(const Socket& s, unsigned index) {
        if (index == 2) return s.connection_error != 0;
        if (s.datagrams) {
            const auto& d = *s.datagrams;
            if (!index) return !d.inbox.empty() || d.receive_closed;
            if (d.send_closed) return false;
            const auto* target = d.peer ? recipient(s,d.peer) : nullptr;
            return !target || target->room(1) || target->receive_closed;
        }
        if (s.backlog) return !index && !s.pending.empty();
        if (!s.connection) return false;
        if (!index) {
            const auto& in = s.incoming();
            return !in.bytes.empty() || in.eof || in.receive_closed || s.connection->aborted;
        }
        const auto& out = s.outgoing();
        return !s.connection->aborted && !out.eof && !out.receive_closed && out.bytes.size() < byte_limit;
    }

    Va select(Lock& lock, Call& c) {
        std::array<DescriptorSet,3> input{}, output{};
        std::size_t requested{};
        for (unsigned i = 0; i < input.size(); ++i) {
            input[i].load(c.memory,c.arg(i + 1),true); // Win64 ignores nfds
            output[i].address = input[i].address;
            requested += input[i].count;
        }
        if (!requested) throw Failure{invalid};
        const auto timeout = c.arg(4), start = generation;
        Va count{};
        const auto poll = [&] {
            if (stopping || start != generation) throw Failure{interrupted};
            count = 0;
            for (unsigned i = 0; i < input.size(); ++i) {
                auto& result = output[i];
                result.count = 0;
                for (unsigned j = 0; j < input[i].count; ++j) {
                    const auto token = input[i].handles[j];
                    if (ready(get(token),i)) result.handles[result.count++] = token;
                }
                count += result.count;
            }
            return count != 0;
        };
        if (timeout) {
            const auto t = c.memory.read<Timeout>(timeout);
            if (t.seconds < 0 || t.microseconds < 0 || t.microseconds >= 1000000) throw Failure{invalid};
            const auto duration = std::chrono::seconds(t.seconds) + std::chrono::microseconds(t.microseconds);
            wait_until(lock,c,Clock::now() + duration,poll);
        } else wait_until(lock,c,std::nullopt,poll);
        for (const auto& result : output) result.store(c.memory);
        return count;
    }

    Va dispatch(Name name, Call& c) {
        Lock lock(mutex);
        if (stopping) throw Failure{interrupted};
        // Every state change happens in a call. Post network events after it.
        struct Events {
            Impl& impl;
            ~Events() {
                impl.exchange();
                impl.update_events();
            }
        } events{*this};
        if (name == "socket" || name == "WSASocketA" || name == "WSASocketW") return create(name,c);
        if (name == "accept" || name == "WSAAccept") {
            if (name == "WSAAccept" && c.arg(3)) throw Failure{unsupported}; // condition callback
            return accept(lock,c);
        }
        if (name == "send" || name == "sendto" || name == "WSASend" || name == "WSASendTo") {
            try { return send(lock,name,c); }
            catch (Failure f) {
                if (f.code == would_block && sockets.contains(c.arg(0))) reenable(get(c.arg(0)),fd_write);
                throw;
            }
        }
        if (name == "recv" || name == "recvfrom" || name == "WSARecv" || name == "WSARecvFrom") {
            if (sockets.contains(c.arg(0))) reenable(get(c.arg(0)),fd_read);
            return receive(lock,name,c);
        }
        if (name == "select") return select(lock,c);
        if (name == "WSAPoll") return poll(lock,c);
        if (name == "__WSAFDIsSet") {
            DescriptorSet set;
            set.load(c.memory,c.arg(1),false);
            const auto end = set.handles.begin() + set.count;
            return std::find(set.handles.begin(),end,c.arg(0)) != end;
        }

        const auto token = c.arg(0);
        auto& s = get(token);
        if (name == "closesocket") return close(token,s);
        if (name == "bind") {
            if (s.port) throw Failure{invalid};
            const auto port = input_port(c,1,AddressUse::Bind);
            const bool message = s.datagrams.has_value();
            if (port && (owner(port,message) || (!message && group && group->live(port)))) throw Failure{in_use};
            s.port = port ? port : choose_port(message);
            s.wildcard = !c.memory.read<Dword>(c.arg(1) + 4);
            return 0;
        }
        if (name == "listen") {
            if (s.datagrams) throw Failure{unsupported};
            if (s.connection) throw Failure{connected};
            if (!s.port) throw Failure{invalid};
            const auto backlog = Int(c.arg(1));
            if (shared && !s.backlog) publish(token,s.port);
            s.backlog = backlog < 0 ? endpoint_limit : std::clamp<std::size_t>(backlog,1,endpoint_limit);
            s.connection_error = 0;
            changed.notify_all();
            return 0;
        }
        if (name == "connect" || name == "WSAConnect") {
            if (name == "WSAConnect" && (c.arg(3) || c.arg(4))) throw Failure{unsupported};
            return connect(lock,token,c);
        }
        if (name == "setsockopt") return set_option(s,c);
        if (name == "WSAEventSelect") return event_select(s,c);
        if (name == "WSAAsyncSelect") return async_select(token,s,c);
        if (name == "WSAEnumNetworkEvents") return enumerate_events(s,c);
        if (name == "WSAIoctl") return wsa_ioctl(token,s,c);
        if (name == "shutdown") return shutdown(s,Dword(c.arg(1)));
        if (name == "ioctlsocket") return ioctl(s,c);
        if (name == "getsockopt") return option(s,c);
        if (name == "getsockname" || name == "getpeername") {
            Word port = s.port;
            Dword ip = loopback;
            if (name == "getpeername") {
                if (s.datagrams) port = s.datagrams->peer;
                else if (s.connection) port = s.accepted ? s.connection->client_port : s.connection->server_port;
                else throw Failure{not_connected};
                if (!port) throw Failure{not_connected};
            } else if (s.datagrams ? !s.datagrams->peer && (s.datagrams->implicit || s.wildcard)
                                   : s.wildcard && !s.connection) ip = 0;
            if (!port) throw Failure{invalid};
            output_address(c,c.arg(1),c.arg(2),port,ip);
            return 0;
        }
        throw Failure{unsupported};
    }
};

Loopback::Loopback() : impl_(std::make_unique<Impl>()) {}
Loopback::~Loopback() = default;

bool Loopback::supports(Name name) {
    constexpr Name names[]{"socket","WSASocketA","WSASocketW","bind","listen","connect","accept",
        "closesocket","send","recv","sendto","recvfrom","WSASend","WSARecv","WSASendTo","WSARecvFrom",
        "shutdown","getsockname","getpeername","ioctlsocket","select","__WSAFDIsSet","getsockopt",
        "setsockopt","WSAPoll","WSAEventSelect","WSAEnumNetworkEvents","WSAIoctl","WSAConnect","WSAAccept",
        "WSAAsyncSelect"};
    return std::ranges::find(names,name) != std::end(names);
}

std::optional<Va> Loopback::dispatch(Name name, Call& c) {
    if (!supports(name)) return std::nullopt;
    try { return impl_->dispatch(name,c); }
    catch (Failure e) { c.error(e.code); }
    catch (const MemoryFault&) { c.error(fault); }
    catch (const std::bad_alloc&) { c.error(no_buffers); }
    return name == "__WSAFDIsSet" ? 0 : UINT64_MAX;
}

bool Loopback::owns(Va handle) {
    std::lock_guard lock(impl_->mutex);
    return impl_->sockets.contains(handle);
}

void Loopback::bind_events(std::function<std::function<void()>(Va)> signal, std::function<void(Va)> reset,
                           std::function<void(Va,std::uint32_t,Va,Va)> post,
                           std::function<Va(std::string_view)> service, AlertableWait alerts) {
    std::lock_guard lock(impl_->mutex);
    impl_->signal_event = std::move(signal);
    impl_->reset_event = std::move(reset);
    impl_->post_message = std::move(post);
    impl_->service = std::move(service);
    impl_->alerts = std::move(alerts);
}

void Loopback::join(const std::string& path) {
    if (path.empty()) return;
    std::lock_guard lock(impl_->mutex);
    impl_->group.emplace(path);
    impl_->shared = true;
    // Clients of one listener are often told apart by their port.
    impl_->ephemeral = Word(49152 + unsigned(::getpid()) * 61u % (65536 - 49152));
}

std::string Loopback::share() {
    std::lock_guard lock(impl_->mutex);
    auto& impl = *impl_;
    if (!impl.group) impl.group.emplace();
    if (!impl.shared) {
        impl.shared = true;
        for (const auto& [token,s] : impl.sockets) {
            if (!s.backlog) continue;
            // A new group has a new directory, so no other process has the port.
            try { impl.publish(token,s.port); } catch (Failure) {}
        }
        if (impl.carrier.joinable()) impl.wake();
    }
    return impl.group->path();
}

HostFd Loopback::dial(std::uint16_t port) {
    Lock lock(impl_->mutex);
    try { return impl_->dial(lock,port); }
    catch (Failure) { return {}; }
}

void Loopback::request_stop() { impl_->stop(); }

void Loopback::reset() {
    std::lock_guard lock(impl_->mutex);
    auto& impl = *impl_;
    ++impl.generation;
    while (!impl.sockets.empty()) impl.close(impl.sockets.begin()->first,impl.sockets.begin()->second);
    impl.exchange();
    impl.transfer.reset();
    impl.queued = 0;
    if (!impl.group) impl.ephemeral = 49152;
    impl.changed.notify_all();
}

} // namespace transmute::win64
