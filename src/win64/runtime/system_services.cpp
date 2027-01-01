#include "win64/runtime/system_services.hpp"
#include "win64/runtime/cache_topology.hpp"
#include "win64/runtime/loopback.hpp"
#include "win64/runtime/resolver.hpp"
#include "win64/runtime/cert_store.hpp"
#include "win64/runtime/interfaces.hpp"
#include "win64/runtime/http_client.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/desktop_services.hpp"
#include "win64/runtime/sspi.hpp"
#include "win64/host/darwin/metrics.hpp"
#include "win64/runtime/message.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Word = std::uint16_t;
using Dword = std::uint32_t;
constexpr unsigned wsa_fault = 10014, wsa_version = 10092, wsa_uninitialized = 10093;
constexpr Va socket_error = UINT64_MAX;

constexpr Dword bad_class = 0xc0000003u, bad_length = 0xc0000004u, bad_handle = 0xc0000008u;
constexpr Dword access_fault = 0xc0000005u;

Va set_version_mask(Call& c) {
    const auto flag = static_cast<Dword>(c.arg(1));
    if (flag > 128 || !std::has_single_bit(flag)) return c.arg(0);
    return c.arg(0) | ((c.arg(2) & 7) << (3 * std::countr_zero(flag)));
}

Va verify_version(Call& c, bool wide) {
    const auto address = c.arg(0);
    const auto fields = static_cast<Dword>(c.arg(1));
    const auto conditions = c.arg(2);
    const unsigned extension = wide ? 276 : 148;
    auto fail = [&](unsigned reason) -> Va { c.error(reason); return 0; };
    if (!address || !fields || fields > 255 || c.memory.read<Dword>(address) != extension + 8)
        return fail(87);
    const auto extra = address + extension;
    const Dword requested[]{
        c.memory.read<Dword>(address + 8), c.memory.read<Dword>(address + 4),
        c.memory.read<Dword>(address + 12), c.memory.read<Dword>(address + 16),
        c.memory.read<Word>(extra + 2), c.memory.read<Word>(extra),
        c.memory.read<Word>(extra + 4), c.memory.read<std::uint8_t>(extra + 6)
    };
    // Same Windows 10 workstation as GetVersionEx, in VER_* bit order.
    constexpr Dword guest[]{0,10,19045,2,0,0,0,1};
    auto op = [&](int index) { return (conditions >> (3 * index)) & 7; };
    for (int i = 0; i < 8; ++i) {
        if (!(fields & (1u << i))) continue;
        if (i == 6 ? op(i) < 6 : (!op(i) || op(i) > 5)) return fail(87);
    }
    auto matches = [&](int index) {
        const auto a = guest[index], b = requested[index];
        switch (op(index)) {
        case 1: return a == b;
        case 2: return a > b;
        case 3: return a >= b;
        case 4: return a < b;
        case 5: return a <= b;
        case 6: return (a & b) == b;
        default: return (a & b) != 0;
        }
    };
    for (int i : {2,3,6,7})
        if ((fields & (1u << i)) && !matches(i)) return fail(1150);
    // Compare (major, minor, service pack major, service pack minor)
    // lexicographically. A lower-level component cannot undo a higher one.
    bool result = true;
    for (int i : {1,0,5,4}) {
        if (!(fields & (1u << i))) continue;
        result = matches(i);
        if (guest[i] != requested[i]) break;
    }
    return result ? 1 : fail(1150);
}

Va processor_topology(Call& c) {
    // One virtual package and NUMA node, eight independent CPU cores and
    // their virtual caches. There is no SMT relationship.
    struct Relation {
        Va mask;
        Dword kind, reserved;
        std::array<Va,2> detail;
    };
    static_assert(sizeof(Relation) == 32);
    std::array<Relation,35> entries{};
    for (unsigned i = 0; i < 8; ++i) entries[i].mask = Va{1} << i;
    entries[8] = {0xff,1,0,{}};
    entries[9] = {0xff,3,0,{}};
    std::size_t next = 10;
    for (const auto& cache : cache_levels)
        for (unsigned i = 0; i < (cache.shared ? 1 : 8); ++i) // CACHE_DESCRIPTOR
            entries[next++] = {cache.shared ? Va{0xff} : Va{1} << i,2,0,
                {Va{cache.level} | (Va{cache.associativity} << 8) | (Va{cache.line} << 16) | (Va{cache.size} << 32),
                 cache.type}};
    if (!c.arg(1)) { c.error(87); return 0; }
    try {
        const auto capacity = c.memory.read<Dword>(c.arg(1));
        c.memory.write<Dword>(c.arg(1),sizeof(entries));
        if (capacity < sizeof(entries)) { c.error(122); return 0; }
        if (!c.arg(0)) { c.error(87); return 0; }
        c.memory.write(c.arg(0),entries);
        return 1;
    } catch (const MemoryFault&) { c.error(998); return 0; }
}

Va query_information(Call& c, Va teb, bool process) {
    if (process && c.arg(0) != UINT64_MAX) return bad_handle;
    const unsigned start = process ? 1 : 0;
    const auto kind = static_cast<Dword>(c.arg(start));
    const auto output = c.arg(start + 1);
    const auto capacity = static_cast<Dword>(c.arg(start + 2));
    const auto size = c.arg(start + 3);
    auto send = [&](const auto& data) -> Va {
        if (size) c.memory.write<Dword>(size, sizeof(data));
        if (capacity < sizeof(data)) return bad_length;
        c.memory.write(output, data);
        return 0;
    };
    if (process) {
        const auto peb = c.memory.read<Va>(teb + 0x60);
        switch (kind) {
        case 0: // PROCESS_BASIC_INFORMATION
            return send(std::array<Va, 6>{0x103, peb, 0xff, 8, c.memory.read<Va>(teb + 0x40), 0});
        case 7: case 26: return send(Va{0}); // no debugger, no WoW64
        case 18: return send(std::uint16_t{0x0200}); // PROCESS_PRIORITY_CLASS: NORMAL
        case 27: case 43: { // ProcessImageFileName / ProcessImageFileNameWin32
            const auto params = c.memory.read<Va>(peb + 0x20);
            const auto units = c.memory.read<Word>(params + 0x60) / 2;
            std::u16string name(units, 0);
            c.memory.read(c.memory.read<Va>(params + 0x68), name.data(), units * 2);
            if (kind == 27 && name.starts_with(u"C:\\")) name = u"\\Device\\HarddiskVolume1\\" + name.substr(3);
            const auto bytes = static_cast<Dword>(name.size()*2);
            const auto needed = bytes + 18;
            if (size) c.memory.write(size, needed);
            if (capacity < needed) return bad_length;
            if (bytes > 65532) return 0xc0000106u;
            std::vector<std::byte> data(needed);
            const std::array<Va,2> descriptor{bytes | (Va(bytes+2) << 16), output+16};
            std::memcpy(data.data(), descriptor.data(), sizeof(descriptor));
            std::memcpy(data.data()+16, name.c_str(), bytes+2);
            c.memory.write(output, data.data(), data.size());
            return 0;
        }
        default: return bad_class;
        }
    }
    if (kind == 0) { // SYSTEM_BASIC_INFORMATION with the guest's 4 KiB pages.
        const auto pages = std::min<Va>(host::metrics().total / page_size, UINT32_MAX);
        return send(std::array<Va,8>{Va{156250} << 32, page_size | (pages << 32),
            (pages ? pages-1 : 0) << 32, 65536, 65536, 0x7ffffffeffff, 0xff, 8});
    }
    if (kind == 1) { // SYSTEM_PROCESSOR_INFORMATION, virtual AMD64
        // Family/model/stepping match CPUID and GetNativeSystemInfo. The
        // NT kernel's private feature mask is distinct from CPUID bits.
        const std::array<Word,6> cpu{9,6,0,8,0,0};
        return send(cpu);
    }
    if (kind == 5) { // SYSTEM_PROCESS_INFORMATION: this runner is the only process it can see
        const auto peb = c.memory.read<Va>(teb + 0x60);
        const auto params = c.memory.read<Va>(peb + 0x20);
        const auto units = c.memory.read<Word>(params + 0x60) / 2;
        std::u16string name(units, 0);
        c.memory.read(c.memory.read<Va>(params + 0x68), name.data(), units * 2);
        if (const auto slash = name.find_last_of(u"\\/"); slash != name.npos) name.erase(0, slash + 1);
        const auto bytes = Dword(name.size() * 2);
        constexpr Dword entry = 0x100, thread = 0x50;
        const Dword needed = entry + thread + bytes + 2;
        if (size) c.memory.write(size, needed);
        if (capacity < needed) return 0xc0000004u;
        std::vector<std::byte> data(needed);
        auto put = [&](std::size_t offset, auto value) { std::memcpy(data.data() + offset, &value, sizeof(value)); };
        const auto pid = c.memory.read<Va>(teb + 0x40), tid = c.memory.read<Va>(teb + 0x48);
        put(0x04, Dword{1});                              // NumberOfThreads
        put(0x38, Word(bytes)); put(0x3a, Word(bytes + 2)); put(0x40, output + entry + thread);
        put(0x48, Dword{8});                              // BasePriority
        put(0x50, pid);                                   // UniqueProcessId
        put(0x64, Dword{1});                              // SessionId
        put(entry + 0x30, pid); put(entry + 0x38, tid);   // ClientId
        put(entry + 0x40, Dword{8}); put(entry + 0x44, Dword{8});
        put(entry + 0x48, Dword{2});                      // ThreadState: Running
        std::memcpy(data.data() + entry + thread, name.data(), bytes);
        c.memory.write(output, data.data(), data.size());
        return 0;
    }
    return bad_class;
}

// Registrations are process-local. There are no ETW trace sessions, so
// enabled queries are false, enable callbacks never fire, and no event data
// is delivered to a host logger or read from a guest payload pointer.
struct EventProviders {
    using Guid = std::array<std::uint8_t,16>;
    struct Provider {
        Guid guid;
        Va callback, context;
        std::vector<std::uint8_t> traits;
        bool descriptor_type{}, track_binary{};
    };
    std::mutex mutex;
    std::map<Va,Provider> providers;
    Va next{0xb0000};

    static bool supports(Name name) {
        constexpr Name names[]{"EventRegister","EventUnregister","EventSetInformation","EventWrite",
            "EventWriteTransfer","EventProviderEnabled","EventEnabled","EventActivityIdControl"};
        return std::ranges::find(names,name) != std::end(names);
    }

    static bool valid_traits(const std::vector<std::uint8_t>& bytes) {
        auto word = [&](std::size_t n) -> std::size_t { return bytes[n] | (bytes[n+1] << 8); };
        if (bytes.size() < 3 || word(0) != bytes.size()) return false;
        const auto end = std::find(bytes.begin()+2,bytes.end(),0);
        if (end == bytes.end()) return false;
        for (std::size_t pos = end - bytes.begin() + 1; pos < bytes.size();) {
            if (bytes.size() - pos < 3) return false;
            const auto length = word(pos);
            if (length < 3 || length > bytes.size() - pos || (bytes[pos+2] == 1 && length != 19)) return false;
            pos += length;
        }
        return true;
    }

    // EventActivityIdControl(code, ActivityId). The thread's activity ID
    // lives in TEB.ActivityId (x64 offset 0x1710), as on Windows.
    static Va activity(Call& c, Va teb) {
        constexpr Dword get = 1, set = 2, create = 3, get_set = 4, create_set = 5;
        const auto code = Dword(c.arg(0));
        const auto pointer = c.arg(1), current = teb + 0x1710;
        if (code < get || code > create_set || !pointer || !teb) return 87;
        auto fresh = [] {
            Guid id;
            arc4random_buf(id.data(),id.size());
            id[7] = (id[7] & 0x0f) | 0x40; // RFC 4122 version 4, little-endian Data3
            id[8] = (id[8] & 0x3f) | 0x80;
            return id;
        };
        const auto previous = c.memory.read<Guid>(current);
        switch (code) {
        case get: c.memory.write(pointer,previous); break;
        case set: c.memory.write(current,c.memory.read<Guid>(pointer)); break;
        case create: c.memory.write(pointer,fresh()); break;
        case get_set:
            c.memory.write(current,c.memory.read<Guid>(pointer));
            c.memory.write(pointer,previous);
            break;
        case create_set:
            c.memory.write(current,fresh());
            c.memory.write(pointer,previous);
            break;
        }
        return 0;
    }

    Va dispatch(Name name, Call& c, Va teb) try {
        if (name == "EventActivityIdControl") return activity(c,teb);
        if (name == "EventProviderEnabled" || name == "EventEnabled") return 0;
        std::lock_guard lock(mutex);
        if (name == "EventRegister") {
            if (!c.arg(0) || !c.arg(3)) return 87;
            const auto guid = c.memory.read<Guid>(c.arg(0));
            c.memory.write(c.arg(3),Va{0});
            if (providers.size() == 1024) return 8;
            const auto key = next++;
            providers.emplace(key,Provider{guid,c.arg(1),c.arg(2),{}});
            try { c.memory.write(c.arg(3),key); }
            catch (...) { providers.erase(key); throw; }
            return 0;
        }
        auto it = providers.find(c.arg(0));
        if (name == "EventUnregister") return providers.erase(c.arg(0)) ? 0 : 6;
        if (name == "EventSetInformation") {
            if (it == providers.end()) return 87;
            const auto kind = Dword(c.arg(1)), size = Dword(c.arg(3));
            auto& provider = it->second;
            if (kind == 0) { provider.track_binary = true; return 0; }
            if (kind == 3) { provider.descriptor_type = true; return 0; }
            if (kind != 2) return 50;
            if (!c.arg(2) || size < 3 || size > 65535 || !provider.traits.empty()) return 87;
            std::vector<std::uint8_t> traits(size);
            c.memory.read(c.arg(2),traits.data(),traits.size());
            if (!valid_traits(traits)) return 87;
            provider.traits = std::move(traits);
            provider.descriptor_type = true;
            return 0;
        }
        if (it == providers.end()) return 6;
        const auto index = name == "EventWrite" ? 2 : 4;
        const auto count = Dword(c.arg(index));
        if (!c.arg(1) || count > 128 || (count && !c.arg(index+1))) return 87;
        return 0;
    } catch (const MemoryFault&) { return 87; }
      catch (const std::bad_alloc&) { return 8; }
};

struct SocketData {
    Word version, highest, sockets, udp;
    Va vendor;
    char description[257], status[129];
    std::byte padding[6];
};
static_assert(sizeof(SocketData) == 408 && offsetof(SocketData, description) == 16 &&
              offsetof(SocketData, status) == 273);

struct Winsock {
    std::mutex mutex;
    Network network;
    Loopback loopback;
    std::unique_ptr<HostSockets> host;
    std::once_flag resolver_once;
    std::optional<Resolver> names;
    unsigned references{};

    VirtualMemory& vm;
    std::set<Va> lookups; // WSALookupServiceBegin handles; every query is empty
    Va next_lookup{0x1f0001};

    Winsock(Memory& memory, VirtualMemory& vm, Network mode) : network(mode), vm(vm) {
        if (mode == Network::Host) host = std::make_unique<HostSockets>(memory);
    }

    Resolver& resolver() {
        std::call_once(resolver_once,[this] { names.emplace(vm,network); });
        return *names;
    }

    void bind(HostSockets::Hooks hooks) {
        loopback.bind_events(hooks.event,hooks.reset_event,hooks.post,hooks.service,hooks.alerts);
        if (host) host->bind(std::move(hooks));
    }

    void stop() {
        loopback.request_stop();
        if (host) host->request_stop();
    }

    static bool supports(Name name) {
        constexpr Name names[]{"WSAStartup","WSACleanup","WSAGetLastError","WSASetLastError",
            "htons","ntohs","htonl","ntohl","WSARecvMsg","WSASendMsg","WSAConnectByNameA","WSAConnectByNameW",
            "WSALookupServiceBeginA","WSALookupServiceBeginW","WSALookupServiceNextA","WSALookupServiceNextW",
            "WSALookupServiceEnd"};
        return Loopback::supports(name) || HostSockets::supports(name) || Resolver::supports(name) ||
               std::ranges::find(names,name) != std::end(names);
    }

    // Calls that can wait for a peer. They run without the startup lock so
    // another thread can send, close or clean up meanwhile.
    static bool waits(Name name) {
        constexpr Name names[]{"accept","WSAAccept","recv","send","select","recvfrom","sendto","WSARecv",
            "WSASend","WSARecvFrom","WSASendTo","WSAPoll","connect","WSAConnect","WSAGetOverlappedResult"};
        return std::ranges::find(names,name) != std::end(names);
    }

    // WSARecvMsg and WSASendMsg carry a WSAMSG: name@0, namelen@8,
    // buffers@16, count@24, control {len@32, buf@40}, flags@48. They run
    // as WSARecvFrom and WSASendTo; no control data is produced.
    Va message_call(Name name, Call& c) {
        auto& m = c.memory;
        const auto msg = c.arg(1);
        if (!msg) { c.error(wsa_fault); return socket_error; }
        const auto buffers = m.read<Va>(msg + 16), count = Va(m.read<std::uint32_t>(msg + 24));
        const auto address = m.read<Va>(msg);
        Va result;
        unsigned error;
        if (name == "WSARecvMsg") {
            // (socket, msg, bytes*, overlapped, completion)
            const std::array<Va,9> args{c.arg(0),buffers,count,c.arg(2),msg + 48,address,address ? msg + 8 : 0,
                                        c.arg(3),c.arg(4)};
            Call proxy(m,args);
            result = dispatch("WSARecvFrom",proxy);
            error = proxy.error();
            m.write<std::uint32_t>(msg + 32,0); // no control data on any outcome
        } else {
            // (socket, msg, flags, bytes*, overlapped, completion)
            const std::array<Va,9> args{c.arg(0),buffers,count,c.arg(3),c.arg(2),address,
                                        Va(m.read<std::uint32_t>(msg + 8)),c.arg(4),c.arg(5)};
            Call proxy(m,args);
            result = dispatch("WSASendTo",proxy);
            error = proxy.error();
        }
        c.error(error);
        return result;
    }

    // WSAConnectByName(socket, node, service, local length*, local address,
    // remote length*, remote address, timeout, reserved): resolve the name
    // and connect to the first address that accepts. The local address is
    // reported without its port, as Windows does.
    Va connect_by_name(Name name, Call& c) {
        auto& m = c.memory;
        if (!c.arg(1) || !c.arg(2) || c.arg(8)) { c.error(10022); return 0; } // WSAEINVAL
        const bool wide = name.back() == 'W';
        const auto scratch = vm.allocate(4096, true);
        if (!scratch) { c.error(10055); return 0; }
        struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, scratch};
        // ADDRINFO hints: TCP over any family.
        m.write<std::int32_t>(scratch + 8, 1);   // SOCK_STREAM
        m.write<std::int32_t>(scratch + 12, 6);  // IPPROTO_TCP
        const Va result = scratch + 64;
        const std::array<Va,4> query{c.arg(1),c.arg(2),scratch,result};
        Call resolve(m,query);
        if (const auto code = Dword(dispatch(wide ? "GetAddrInfoW" : "getaddrinfo",resolve))) {
            c.error(code);
            return 0;
        }
        Dword error = 10060; // WSAETIMEDOUT when no address connects
        bool connected = false;
        for (Va entry = m.read<Va>(result); entry && !connected; entry = m.read<Va>(entry + 40)) {
            const std::array<Va,3> args{c.arg(0),m.read<Va>(entry + 32),m.read<Va>(entry + 16)};
            Call attempt(m,args);
            connected = dispatch("connect",attempt) == 0;
            if (!connected) error = attempt.error();
            if (error == 10038) break; // WSAENOTSOCK
        }
        const std::array<Va,1> list{m.read<Va>(result)};
        Call release_list(m,list);
        dispatch(wide ? "FreeAddrInfoW" : "freeaddrinfo",release_list);
        if (!connected) { c.error(error); return 0; }
        auto report = [&](Name query, Va length, Va address, bool clear_port) {
            if (!length) return true;
            if (!address) {
                // Only the required length is reported.
                const std::array<Va,3> args{c.arg(0),scratch + 128,scratch + 256};
                m.write<std::int32_t>(scratch + 256,128);
                Call probe(m,args);
                if (dispatch(query,probe)) return false;
                m.write<Dword>(length,m.read<Dword>(scratch + 256));
                return true;
            }
            const std::array<Va,3> args{c.arg(0),address,length};
            Call fill(m,args);
            if (dispatch(query,fill)) { c.error(fill.error()); return false; }
            if (clear_port) m.write<std::uint16_t>(address + 2,0);
            return true;
        };
        if (!report("getsockname",c.arg(3),c.arg(4),true) || !report("getpeername",c.arg(5),c.arg(6),false))
            return 0;
        c.error(0);
        return 1;
    }

    // Name-space lookups: the query set must be present and sized; the
    // service then has nothing to enumerate.
    Va lookup_service(Name name, Call& c) {
        auto& m = c.memory;
        std::lock_guard lock(mutex);
        if (name.starts_with("WSALookupServiceBegin")) {
            // (WSAQUERYSET*, flags, HANDLE*)
            if (!c.arg(0) || !c.arg(2)) { c.error(wsa_fault); return socket_error; }
            if (m.read<Dword>(c.arg(0)) < 120) { c.error(10022); return socket_error; }
            const auto handle = next_lookup++;
            lookups.insert(handle);
            m.write<Va>(c.arg(2),handle);
            return 0;
        }
        if (name == "WSALookupServiceEnd") {
            if (!lookups.erase(c.arg(0))) { c.error(6); return socket_error; }
            return 0;
        }
        // WSALookupServiceNext(handle, flags, length*, results)
        if (!lookups.contains(c.arg(0))) { c.error(6); return socket_error; }
        c.error(10110); // WSA_E_NO_MORE
        return socket_error;
    }

    Va dispatch(Name name, Call& c) {
        if (name == "WSARecvMsg" || name == "WSASendMsg") return message_call(name,c);
        if (name.starts_with("WSAConnectByName")) return connect_by_name(name,c);
        if (name.starts_with("WSALookupService")) return lookup_service(name,c);
        if (name == "WSAGetLastError") return c.error();
        if (name == "WSASetLastError") { c.error(static_cast<unsigned>(c.arg(0))); return 0; }
        if (name == "htons" || name == "ntohs") return __builtin_bswap16(static_cast<Word>(c.arg(0)));
        if (name == "htonl" || name == "ntohl") return __builtin_bswap32(static_cast<Dword>(c.arg(0)));
        if (Resolver::supports(name) && !Resolver::needs_startup(name)) return resolver().dispatch(name,c).value();
        std::unique_lock lock(mutex);
        if (name == "WSAStartup") {
            const unsigned major = c.arg(0) & 255, minor = (c.arg(0) >> 8) & 255;
            if (!major) return wsa_version;
            if (!c.arg(1)) return wsa_fault;
            SocketData data{};
            data.highest = 0x0202;
            if (major == 1) {
                data.version = minor ? 0x0101 : 0x0001;
                data.sockets = 32767;
                data.udp = 65507;
            } else data.version = major > 2 || minor >= 2 ? data.highest : Word(2 | (minor << 8));
            constexpr char description[] = "Transmute Windows Sockets 2.2";
            const char* status = host ? "Host network" : "Private loopback only";
            std::memcpy(data.description, description, sizeof(description));
            std::memcpy(data.status, status, std::strlen(status) + 1);
            try { c.memory.write(c.arg(1), data); }
            catch (const MemoryFault&) { return wsa_fault; }
            ++references;
            return 0;
        }
        if (!references) {
            c.error(wsa_uninitialized);
            if (name == "__WSAFDIsSet" || name == "GetAcceptExSockaddrs") return 0;
            if (name == "AcceptEx" || name == "ConnectEx" || name == "DisconnectEx" ||
                name == "WSAGetOverlappedResult") return 0;
            if (name == "getaddrinfo" || name == "GetAddrInfoW" || name == "getnameinfo" ||
                name == "GetNameInfoW") return wsa_uninitialized;
            if (name.starts_with("get")) return 0; // NULL database entries
            return socket_error;
        }
        if (Resolver::supports(name)) {
            if (Resolver::slow(name)) lock.unlock();
            return resolver().dispatch(name,c).value();
        }
        if (name == "WSACleanup") {
            if (!--references) {
                if (host) host->reset();
                else loopback.reset();
            }
            return 0;
        }
        if (host) {
            if (name != "socket" && name != "WSASocketA" && name != "WSASocketW") lock.unlock();
            return host->dispatch(name,c).value();
        }
        // Keep creation atomic with final cleanup. Release the startup lock
        // before any wait so a peer can send, close, or cancel the operation.
        if (waits(name)) lock.unlock();
        if (auto result = loopback.dispatch(name,c)) return *result;
        // A host-only extension has no private implementation.
        c.error(10045); // WSAEOPNOTSUPP
        if (name == "__WSAFDIsSet" || name == "GetAcceptExSockaddrs") return 0;
        if (name == "AcceptEx" || name == "ConnectEx" || name == "DisconnectEx" ||
            name == "WSAGetOverlappedResult") return 0;
        return socket_error;
    }
};

} // namespace

struct SystemServices::Impl {
    template<class T> struct Lazy {
        std::once_flag once;
        std::optional<T> value;
        template<class... Args> T& get(Args&&... args) {
            std::call_once(once,[&] { value.emplace(std::forward<Args>(args)...); });
            return *value;
        }
    };

    Files& files;
    VirtualMemory& vm;
    Memory& memory;
    const Network network;
    DesktopServices desktop;
    Lazy<EventProviders> events;
    Lazy<CertStores> certificates;
    SecurityPackages security;
    Lazy<Interfaces> interfaces;
    std::mutex init;
    HostSockets::Hooks hooks;
    std::unique_ptr<Winsock> sockets;
    std::atomic<bool> sockets_ready{};
    std::atomic<bool> http_ready{};
    bool stopping{};
    std::optional<HttpSessions> http;

    Impl(Files& files, VirtualMemory& vm, Memory& memory, Network network)
        : files(files), vm(vm), memory(memory), network(network), security(vm) {}

    // Each service lives until process teardown. Only construction is
    // serialized here; dispatch and blocking I/O never hold the init lock.
    Winsock& winsock() {
        if (sockets_ready.load(std::memory_order_acquire)) return *sockets;
        std::lock_guard lock(init);
        if (!sockets) {
            auto next = std::make_unique<Winsock>(memory,vm,network);
            next->bind(hooks);
            if (stopping) next->stop();
            sockets = std::move(next);
            hooks = {};
            sockets_ready.store(true,std::memory_order_release);
        }
        return *sockets;
    }
};

SystemServices::SystemServices(Files& files, VirtualMemory& vm, Memory& memory, Network network)
    : impl_(std::make_unique<Impl>(files, vm, memory, network)) {}
SystemServices::~SystemServices() = default;
void SystemServices::request_stop() {
    std::unique_lock lock(impl_->init);
    impl_->stopping = true;
    auto* sockets = impl_->sockets.get();
    auto* sessions = impl_->http ? &*impl_->http : nullptr;
    lock.unlock();
    if (sockets) sockets->stop();
    if (sessions) sessions->request_stop();
}
HttpSessions& SystemServices::http() {
    if (impl_->http_ready.load(std::memory_order_acquire)) return *impl_->http;
    std::lock_guard lock(impl_->init);
    if (!impl_->http) {
        std::function<HostFd(std::uint16_t)> dial = [state=impl_.get()](std::uint16_t port) {
            return state->winsock().loopback.dial(port);
        };
        impl_->http.emplace(impl_->network).bind_loopback(std::move(dial));
        if (impl_->stopping) impl_->http->request_stop();
        impl_->http_ready.store(true,std::memory_order_release);
    }
    return *impl_->http;
}
void SystemServices::join_network(const std::string& group) {
    if (!group.empty()) impl_->winsock().loopback.join(group);
}
std::string SystemServices::share_network() { return impl_->winsock().loopback.share(); }
Network SystemServices::network() const { return impl_->network; }
void SystemServices::bind_network(HostSockets::Hooks hooks) {
    std::unique_lock lock(impl_->init);
    auto* sockets = impl_->sockets.get();
    if (!sockets) impl_->hooks = std::move(hooks);
    else {
        lock.unlock();
        sockets->bind(std::move(hooks));
    }
}
bool SystemServices::owns_socket(Va handle) {
    // Handle probes also run on ordinary files before any Winsock call.
    if (!impl_->sockets_ready.load(std::memory_order_acquire)) return false;
    auto& sockets = *impl_->sockets;
    return sockets.host ? sockets.host->owns(handle) : sockets.loopback.owns(handle);
}
std::optional<Va> SystemServices::socket_handle(Name name, Call& c) {
    auto& sockets = impl_->winsock();
    if (sockets.host) return sockets.host->dispatch(name,c);
    // A private socket is a kernel handle without overlapped I/O.
    auto& loopback = sockets.loopback;
    if (name == "SetHandleInformation" || name == "GetHandleInformation") {
        if (name == "GetHandleInformation" && c.arg(1)) c.memory.write<Dword>(c.arg(1),0);
        return 1;
    }
    if (name == "CloseHandle") {
        const auto result = loopback.dispatch("closesocket",c);
        return result && *result == 0;
    }
    c.error(87); // ERROR_INVALID_PARAMETER
    return 0;
}

std::string_view SystemServices::ordinal(Name library, unsigned ordinal) {
    if (library == "ws2_32.dll") {
        switch (ordinal) {
        case 1: return "accept";
        case 2: return "bind";
        case 3: return "closesocket";
        case 4: return "connect";
        case 5: return "getpeername";
        case 6: return "getsockname";
        case 7: return "getsockopt";
        case 8: return "htonl";
        case 9: return "htons";
        case 10: return "ioctlsocket";
        case 11: return "inet_addr";
        case 12: return "inet_ntoa";
        case 13: return "listen";
        case 14: return "ntohl";
        case 15: return "ntohs";
        case 16: return "recv";
        case 17: return "recvfrom";
        case 18: return "select";
        case 19: return "send";
        case 20: return "sendto";
        case 21: return "setsockopt";
        case 22: return "shutdown";
        case 23: return "socket";
        case 51: return "gethostbyaddr";
        case 52: return "gethostbyname";
        case 53: return "getprotobyname";
        case 54: return "getprotobynumber";
        case 55: return "getservbyname";
        case 56: return "getservbyport";
        case 57: return "gethostname";
        case 101: return "WSAAsyncSelect";
        case 111: return "WSAGetLastError";
        case 112: return "WSASetLastError";
        case 115: return "WSAStartup";
        case 116: return "WSACleanup";
        case 151: return "__WSAFDIsSet";
        }
    }
    return {};
}

bool SystemServices::supports(Name name) {
    return !DesktopServices::owner(name).empty() || name == "GetLogicalProcessorInformation" ||
           name == "VerSetConditionMask" || name == "VerifyVersionInfoW" || name == "VerifyVersionInfoA" ||
           name == "RtlNtStatusToDosError" ||
           name == "NtQueryInformationProcess" || name == "NtQuerySystemInformation" ||
           EventProviders::supports(name) || Winsock::supports(name) ||
           CertStores::supports(name) || SecurityPackages::supports(name) || Interfaces::supports(name) || HttpSessions::supports(name);
}

std::optional<Va> SystemServices::dispatch(Name library, Name name, Call& c, Va teb) {
    if (auto value=impl_->desktop.dispatch(name,c)) return value;
    if (EventProviders::supports(name)) return impl_->events.get().dispatch(name, c, teb);
    if (name == "GetLogicalProcessorInformation") return processor_topology(c);
    if (name == "VerSetConditionMask") return set_version_mask(c);
    if (name == "VerifyVersionInfoW" || name == "VerifyVersionInfoA") return verify_version(c, name.ends_with('W'));
    if (name == "RtlNtStatusToDosError") return dos_error(static_cast<Dword>(c.arg(0)));
    if (name == "NtQueryInformationProcess" || name == "NtQuerySystemInformation") {
        try { return query_information(c, teb, name == "NtQueryInformationProcess"); }
        catch (const MemoryFault&) { return access_fault; }
    }
    if (library == "crypt32.dll" && CertStores::supports(name))
        return impl_->certificates.get(impl_->vm,impl_->files).dispatch(name, c);
    if ((library == "secur32.dll" || library == "sspicli.dll") && SecurityPackages::supports(name))
        return impl_->security.dispatch(name, c);
    if ((library == "wininet.dll" || library == "winhttp.dll") && HttpSessions::supports(name))
        return http().dispatch(name, c);
    if ((library == "iphlpapi.dll" || library == "sensapi.dll") && Interfaces::supports(name))
        return impl_->interfaces.get(impl_->vm,impl_->network).dispatch(name, c);
    if ((library == "ws2_32.dll" || library == "mswsock.dll") && Winsock::supports(name))
        return impl_->winsock().dispatch(name, c);
    return std::nullopt;
}

} // namespace transmute::win64
