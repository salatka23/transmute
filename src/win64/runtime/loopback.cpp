#include "win64/runtime/loopback.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Lock = std::unique_lock<std::mutex>;
using Word = std::uint16_t;
using Dword = std::uint32_t;
using Int = std::int32_t;
struct Failure { unsigned code; };

constexpr unsigned interrupted = 10004, fault = 10014, invalid = 10022, too_many = 10024,
    would_block = 10035, not_socket = 10038, wrong_type = 10041, no_option = 10042,
    no_protocol = 10043, no_type = 10044, unsupported = 10045, no_family = 10047,
    in_use = 10048, unavailable = 10049, unreachable = 10051, connection_reset = 10054,
    no_buffers = 10055, connected = 10056, not_connected = 10057, shut_down = 10058,
    refused = 10061;
constexpr Dword ipv4 = 2, stream = 1, tcp = 6, loopback = 0x0100007f; // 7f 00 00 01 in guest memory
constexpr Dword peek = 2, dont_route = 4, wait_all = 8;
constexpr std::size_t endpoint_limit = 512, byte_limit = 64 * 1024, set_limit = 64;

// The family is little-endian. Only the port and IPv4 address use network order.
struct Address {
    Word family, port;
    Dword address;
    std::array<std::byte,8> padding;
};
struct Timeout { Int seconds, microseconds; };
static_assert(sizeof(Address) == 16 && offsetof(Address,address) == 4 && sizeof(Timeout) == 8);

Word input_port(Call& c, bool binding) {
    if (!c.arg(1) || Int(c.arg(2)) < Int(sizeof(Address))) throw Failure{fault};
    const auto a = c.memory.read<Address>(c.arg(1));
    if (a.family != ipv4) throw Failure{binding ? fault : no_family};
    if (a.address != loopback) throw Failure{binding || !a.address ? unavailable : unreachable};
    if (!binding && !a.port) throw Failure{unavailable};
    return __builtin_bswap16(a.port);
}

void check_address(Call& c, Va address, Va length) {
    if (!address || !length || c.memory.read<Int>(length) < Int(sizeof(Address))) throw Failure{fault};
    c.memory.check_write(address,sizeof(Address));
    c.memory.check_write(length,sizeof(Int));
}

void output_address(Call& c, Va address, Va length, Word port) {
    check_address(c,address,length);
    c.memory.write(address,Address{ipv4,__builtin_bswap16(port),loopback,{}});
    c.memory.write<Int>(length,sizeof(Address));
}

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

struct Socket {
    Word port{};
    bool nonblocking{}, accepted{};
    unsigned connection_error{};
    std::size_t backlog{};
    std::deque<std::shared_ptr<Connection>> pending;
    std::shared_ptr<Connection> connection;

    Direction& incoming() const { return accepted ? connection->to_server : connection->to_client; }
    Direction& outgoing() const { return accepted ? connection->to_client : connection->to_server; }
};

} // namespace

struct Loopback::Impl {
    std::mutex mutex;
    std::condition_variable changed;
    std::map<Va,Socket> sockets;
    std::unique_ptr<std::byte[]> transfer;
    std::size_t queued{}; // pending server endpoints count against the same budget
    Va next{0xe0000}, generation{};
    Word ephemeral{49152};
    bool stopping{};

    Socket& get(Va token) {
        const auto it = sockets.find(token);
        if (it == sockets.end()) throw Failure{not_socket};
        return it->second;
    }

    Va allocate() {
        // Keep the low 20 bits in a distinct handle range. Do not rewind the
        // token counter at cleanup, even when the new guest uses the same port.
        const auto token = next++;
        if ((next & 0xfffff) == 0xf0000) next += 0xf0000;
        if (!sockets.try_emplace(token).second) throw Failure{too_many};
        return token;
    }

    Va create(Name name, Call& c) {
        if (Dword(c.arg(0)) != ipv4) throw Failure{no_family};
        if (Dword(c.arg(1)) != stream) throw Failure{no_type};
        const auto protocol = Dword(c.arg(2));
        if (protocol && protocol != tcp) throw Failure{protocol == 17 ? wrong_type : no_protocol};
        // No protocol providers, socket groups, multipoint or registered I/O.
        // Overlapped-capable sockets can still use synchronous operations.
        if (name != "socket" && (c.arg(3) || Dword(c.arg(4)) || (Dword(c.arg(5)) & ~0x81u)))
            throw Failure{invalid};
        if (sockets.size() + queued >= endpoint_limit) throw Failure{too_many};
        return allocate();
    }

    Socket* owner(Word port) {
        for (auto& [_,s] : sockets)
            if (!s.accepted && s.port == port) return &s;
        return nullptr;
    }

    Word choose_port() {
        // At most one distinct port per live handle can be occupied.
        for (std::size_t i = 0; i <= sockets.size(); ++i) {
            const auto candidate = ephemeral++;
            if (!ephemeral) ephemeral = 49152;
            if (!owner(candidate)) return candidate;
        }
        throw Failure{no_buffers};
    }

    Va connect(Socket& s, Call& c) {
        if (s.backlog) throw Failure{invalid};
        if (s.connection) throw Failure{connected};
        const auto port = input_port(c,false);
        auto* listener = owner(port);
        if (!listener || !listener->backlog || listener->pending.size() >= listener->backlog) {
            if (!s.nonblocking) throw Failure{refused};
            s.connection_error = refused;
            changed.notify_all();
            throw Failure{would_block};
        }
        if (sockets.size() + queued >= endpoint_limit) throw Failure{no_buffers};
        auto link = std::make_shared<Connection>();
        link->client_port = s.port ? s.port : choose_port();
        link->server_port = port;
        listener->pending.push_back(link);
        ++queued;
        s.port = link->client_port;
        s.connection = link;
        s.connection_error = 0;
        changed.notify_all();
        // Completion (including failure above) is observable immediately
        // via select and SO_ERROR, without scheduling a transport worker.
        if (s.nonblocking) throw Failure{would_block};
        return 0;
    }

    // Only the namespace mutex is held here. No guest memory lock, pointer
    // into the VM or reference to a socket is needed across a wait. A close
    // invalidates the handle and final cleanup cancels the entire generation.
    template<class Predicate>
    Socket& await(Lock& lock, Va token, Predicate ready) {
        const auto start = generation;
        for (;;) {
            auto& s = get(token);
            if (ready(s)) return s;
            if (s.nonblocking) throw Failure{would_block};
            changed.wait(lock);
            if (stopping || start != generation) throw Failure{interrupted};
        }
    }

    Va accept(Lock& lock, Call& c) {
        const auto token = c.arg(0), address = c.arg(1), length = c.arg(2);
        if (!get(token).backlog) throw Failure{invalid};
        if (address) check_address(c,address,length);
        auto& listener = await(lock,token,[](const Socket& s) { return !s.pending.empty(); });
        const auto child = allocate();
        auto& s = get(child);
        s.port = listener.port;
        s.accepted = true;
        s.nonblocking = listener.nonblocking;
        s.connection = listener.pending.front();
        try {
            if (address) output_address(c,address,length,s.connection->client_port);
        } catch (...) {
            sockets.erase(child);
            throw;
        }
        listener.pending.pop_front();
        --queued;
        return child;
    }

    Va close(Va token, Socket& s) {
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

    Va send(Lock& lock, Call& c) {
        const auto token = c.arg(0), buffer = c.arg(1);
        const auto length = Int(c.arg(2));
        const auto flags = Dword(c.arg(3));
        if (!get(token).connection) throw Failure{not_connected};
        if (length < 0 || (flags & ~(dont_route | 1u))) throw Failure{invalid};
        if (flags & 1) throw Failure{unsupported}; // MSG_OOB
        if (length && !buffer) throw Failure{fault};
        const auto writable = [&](const Socket& s) {
            const auto& out = s.outgoing();
            if (out.eof) throw Failure{shut_down};
            if (out.receive_closed || s.connection->aborted) {
                s.connection->aborted = true;
                changed.notify_all();
                throw Failure{connection_reset};
            }
            return !length || out.bytes.size() < byte_limit;
        };
        // One transfer buffer per namespace, even with many blocked senders.
        // Probe before a possible wait, then copy again under the lock when
        // there is room. A fault cannot publish a prefix of a failed send.
        const auto limit = std::min<std::size_t>(length,byte_limit);
        if (limit && !transfer) transfer = std::make_unique<std::byte[]>(byte_limit);
        if (!writable(get(token)) && !get(token).nonblocking)
            c.memory.read(buffer,transfer.get(),limit);
        auto& out = await(lock,token,writable).outgoing().bytes;
        const auto size = std::min(limit,byte_limit - out.size());
        if (size) {
            c.memory.read(buffer,transfer.get(),size);
            out.insert(out.end(),transfer.get(),transfer.get() + size);
            changed.notify_all();
        }
        return size;
    }

    Va receive(Lock& lock, Call& c) {
        const auto token = c.arg(0), buffer = c.arg(1);
        const auto length = Int(c.arg(2));
        const auto flags = Dword(c.arg(3));
        if (!get(token).connection) throw Failure{not_connected};
        if (length <= 0 || (flags & ~(peek | wait_all | 1u))) throw Failure{invalid};
        if ((flags & 1) || ((flags & wait_all) && ((flags & peek) || std::size_t(length) > byte_limit)))
            throw Failure{unsupported};
        if (!buffer) throw Failure{fault};
        const auto size = std::min<std::size_t>(length,byte_limit);
        c.memory.check_write(buffer,size);
        auto& in = await(lock,token,[&](const Socket& s) {
            if (s.incoming().receive_closed) throw Failure{shut_down};
            if (s.connection->aborted) throw Failure{connection_reset};
            if ((flags & wait_all) && s.nonblocking) throw Failure{unsupported};
            return s.incoming().eof || s.incoming().bytes.size() >= ((flags & wait_all) ? size : 1);
        }).incoming().bytes;
        const auto count = std::min(size,in.size());
        if (!count) return 0;
        // A nonempty queue always has the transfer buffer allocated by send.
        std::copy_n(in.begin(),count,transfer.get());
        c.memory.write(buffer,transfer.get(),count);
        if (!(flags & peek)) {
            in.erase(in.begin(),in.begin() + count);
            changed.notify_all();
        }
        return count;
    }

    Va ioctl(Socket& s, Call& c) {
        const auto address = c.arg(2);
        if (!address) throw Failure{fault};
        switch (Dword(c.arg(1))) {
        case 0x8004667e: // FIONBIO
            s.nonblocking = c.memory.read<Dword>(address) != 0;
            changed.notify_all();
            return 0;
        case 0x4004667f: // FIONREAD
            c.memory.write<Dword>(address,s.connection ? Dword(s.incoming().bytes.size()) : 0);
            return 0;
        default: throw Failure{invalid};
        }
    }

    Va option(Socket& s, Call& c) {
        const auto address = c.arg(3), length = c.arg(4);
        const auto option = Dword(c.arg(2));
        if (Dword(c.arg(1)) != 0xffff) throw Failure{no_option}; // SOL_SOCKET
        Dword value;
        switch (option) {
        case 2: value = s.backlog != 0; break; // SO_ACCEPTCONN
        case 0x1001: case 0x1002: value = byte_limit; break; // SO_SNDBUF, SO_RCVBUF
        case 0x1007: value = s.connection_error; break; // SO_ERROR
        case 0x1008: value = stream; break; // SO_TYPE
        default: throw Failure{no_option};
        }
        if (!address || !length || c.memory.read<Int>(length) < 4) throw Failure{fault};
        c.memory.check_write(length,sizeof(Int));
        c.memory.write(address,value);
        c.memory.write<Int>(length,sizeof(Dword));
        if (option == 0x1007) s.connection_error = 0;
        return 0;
    }

    static bool ready(const Socket& s, unsigned index) {
        if (index == 2) return s.connection_error != 0;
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
            if (!duration.count()) poll();
            else changed.wait_for(lock,duration,poll);
        } else changed.wait(lock,poll);
        for (const auto& result : output) result.store(c.memory);
        return count;
    }

    Va dispatch(Name name, Call& c) {
        Lock lock(mutex);
        if (stopping) throw Failure{interrupted};
        if (name == "socket" || name == "WSASocketA" || name == "WSASocketW") return create(name,c);
        if (name == "accept") return accept(lock,c);
        if (name == "send") return send(lock,c);
        if (name == "recv") return receive(lock,c);
        if (name == "select") return select(lock,c);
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
            const auto port = input_port(c,true);
            if (port && owner(port)) throw Failure{in_use};
            s.port = port ? port : choose_port();
            return 0;
        }
        if (name == "listen") {
            if (s.connection) throw Failure{connected};
            if (!s.port) throw Failure{invalid};
            const auto backlog = Int(c.arg(1));
            s.backlog = backlog < 0 ? endpoint_limit : std::clamp<std::size_t>(backlog,1,endpoint_limit);
            s.connection_error = 0;
            changed.notify_all();
            return 0;
        }
        if (name == "connect") return connect(s,c);
        if (name == "shutdown") return shutdown(s,Dword(c.arg(1)));
        if (name == "ioctlsocket") return ioctl(s,c);
        if (name == "getsockopt") return option(s,c);
        if (name == "getsockname" || name == "getpeername") {
            Word port = s.port;
            if (name == "getpeername") {
                if (!s.connection) throw Failure{not_connected};
                port = s.accepted ? s.connection->client_port : s.connection->server_port;
            }
            if (!port) throw Failure{invalid};
            output_address(c,c.arg(1),c.arg(2),port);
            return 0;
        }
        throw Failure{unsupported};
    }
};

Loopback::Loopback() : impl_(std::make_unique<Impl>()) {}
Loopback::~Loopback() = default;

bool Loopback::supports(Name name) {
    constexpr Name names[]{"socket","WSASocketA","WSASocketW","bind","listen","connect","accept",
        "closesocket","send","recv","shutdown","getsockname","getpeername","ioctlsocket","select",
        "__WSAFDIsSet","getsockopt"};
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

void Loopback::request_stop() {
    std::lock_guard lock(impl_->mutex);
    impl_->stopping = true;
    impl_->changed.notify_all();
}

void Loopback::reset() {
    std::lock_guard lock(impl_->mutex);
    ++impl_->generation;
    impl_->sockets.clear();
    impl_->transfer.reset();
    impl_->queued = 0;
    impl_->ephemeral = 49152;
    impl_->changed.notify_all();
}

} // namespace transmute::win64
