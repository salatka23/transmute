#include "win64/runtime/interfaces.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/resolver.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <fstream>
#include <ifaddrs.h>
#include <map>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <net/route.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

namespace transmute::win64 {
namespace {

using namespace net;
using Name = std::string_view;
using Bytes = std::array<std::uint8_t,16>;

constexpr Dword no_error = 0, file_not_found = 2, not_enough_memory = 8, invalid_parameter = 87,
    buffer_overflow = 111, insufficient_buffer = 122, invalid_name = 123, no_data = 232,
    network_unreachable = 1231;

// IANA ifType values, shared by Windows IFTYPE and Darwin IFT_*.
constexpr Dword if_other = 1, if_ethernet = 6, if_ppp = 23, if_loopback = 24, if_wireless = 71,
    if_tunnel = 131;
constexpr Dword infinite = 0xffffffffu;

struct Address {
    Word family{};
    Bytes bytes{};
    unsigned prefix{};
    std::uint32_t scope{};
};

struct Counters {
    std::uint64_t in_octets{}, in_unicast{}, in_multicast{}, in_discards{}, in_errors{}, in_unknown{},
        out_octets{}, out_unicast{}, out_multicast{}, out_errors{}, out_queue{};
};

struct Interface {
    Dword index{};
    Dword type{if_other};
    std::string host;            // Darwin name; also accepted by name lookups
    std::string name;            // NDIS-style name, e.g. ethernet_32772
    std::u16string alias, description;
    std::array<std::uint8_t,16> guid{};
    std::vector<std::uint8_t> mac;
    Dword mtu{};
    bool admin_up{}, running{}, point_to_point{}, multicast{};
    std::uint64_t speed{};
    Counters counters;
    std::vector<Address> addresses;

    Va luid() const {
        const Va luid_index = type == if_loopback ? 0 : 32768u + index;
        return (Va{type & 0xffff} << 48) | ((luid_index & 0xffffff) << 24);
    }
    bool has(Word family) const {
        return std::ranges::any_of(addresses,[&](const Address& a) { return a.family == family; });
    }
    bool up() const { return admin_up && running; }
};

struct Route {
    Word family{};
    Dword index{};
    Bytes gateway{};
    bool scoped{};
};

std::u16string widen(std::string_view text) { return {text.begin(),text.end()}; }

const char* type_name(Dword type) {
    switch (type) {
    case if_loopback: return "loopback";
    case if_ethernet: return "ethernet";
    case if_wireless: return "wireless";
    case if_tunnel: return "tunnel";
    case if_ppp: return "ppp";
    default: return "other";
    }
}

// A stable GUID for an interface name (FNV-1a, RFC 4122 version 8 layout).
std::array<std::uint8_t,16> name_guid(std::string_view name) {
    std::array<std::uint8_t,16> guid{};
    std::uint64_t h1 = 0xcbf29ce484222325ull, h2 = 0x84222325cbf29ce4ull;
    for (const unsigned char ch : std::string("transmute-interface:") + std::string(name)) {
        h1 = (h1 ^ ch) * 0x100000001b3ull;
        h2 = (h2 ^ ch) * 0x100000001b3ull + 0x9e3779b97f4a7c15ull;
    }
    std::memcpy(guid.data(),&h1,8);
    std::memcpy(guid.data() + 8,&h2,8);
    guid[7] = static_cast<std::uint8_t>((guid[7] & 0x0f) | 0x80);
    guid[8] = static_cast<std::uint8_t>((guid[8] & 0x3f) | 0x80);
    return guid;
}

std::string guid_text(const std::array<std::uint8_t,16>& g) {
    // GUID fields are little-endian Data1/Data2/Data3 followed by Data4 bytes.
    char text[40];
    std::snprintf(text,sizeof(text),"{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        g[3],g[2],g[1],g[0],g[5],g[4],g[7],g[6],g[8],g[9],g[10],g[11],g[12],g[13],g[14],g[15]);
    return text;
}

unsigned prefix_length(const sockaddr* mask) {
    if (!mask) return 0;
    const std::uint8_t* bytes{};
    std::size_t size{};
    if (mask->sa_family == AF_INET6) {
        bytes = reinterpret_cast<const sockaddr_in6*>(mask)->sin6_addr.s6_addr;
        size = 16;
    } else {
        // Darwin netmasks may carry a short sa_len and no family.
        bytes = reinterpret_cast<const std::uint8_t*>(&reinterpret_cast<const sockaddr_in*>(mask)->sin_addr);
        size = std::min<std::size_t>(4,mask->sa_len > 4 ? mask->sa_len - 4 : 0);
    }
    unsigned bits = 0;
    for (std::size_t i = 0; i < size; ++i) bits += static_cast<unsigned>(__builtin_popcount(bytes[i]));
    return bits;
}

Interface loopback_interface(bool ipv6) {
    Interface it;
    it.index = 1;
    it.type = if_loopback;
    it.host = "lo0";
    it.name = "loopback_0";
    it.alias = u"Loopback Pseudo-Interface 1";
    it.description = u"Software Loopback Interface 1";
    it.guid = name_guid("loopback_0");
    it.mtu = infinite;
    it.admin_up = it.running = it.multicast = true;
    it.speed = 1073741824ull;
    Address v4;
    v4.family = af_inet;
    v4.bytes = {127,0,0,1};
    v4.prefix = 8;
    it.addresses.push_back(v4);
    if (ipv6) {
        Address v6;
        v6.family = af_inet6;
        v6.bytes[15] = 1;
        v6.prefix = 128;
        it.addresses.push_back(v6);
    }
    return it;
}

std::vector<Interface> host_interfaces() {
    std::map<std::string,Interface> byname;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return {};
    for (auto* a = list; a; a = a->ifa_next) {
        if (!a->ifa_name) continue;
        auto& it = byname[a->ifa_name];
        if (it.host.empty()) {
            it.host = a->ifa_name;
            it.index = ::if_nametoindex(a->ifa_name);
            it.admin_up = a->ifa_flags & IFF_UP;
            it.running = a->ifa_flags & IFF_RUNNING;
            it.point_to_point = a->ifa_flags & IFF_POINTOPOINT;
            it.multicast = a->ifa_flags & IFF_MULTICAST;
            if (a->ifa_flags & IFF_LOOPBACK) it.type = if_loopback;
        }
        if (!a->ifa_addr) continue;
        if (a->ifa_addr->sa_family == AF_LINK) {
            const auto* link = reinterpret_cast<const sockaddr_dl*>(a->ifa_addr);
            if (link->sdl_alen && link->sdl_alen <= 8) {
                const auto* mac = reinterpret_cast<const std::uint8_t*>(LLADDR(link));
                it.mac.assign(mac,mac + link->sdl_alen);
            }
            if (it.type != if_loopback) {
                switch (link->sdl_type) {
                case IFT_ETHER: case IFT_IEEE8023ADLAG: case IFT_BRIDGE: it.type = if_ethernet; break;
                case IFT_PPP: it.type = if_ppp; break;
                case IFT_GIF: case IFT_STF: it.type = if_tunnel; break;
                default: it.type = it.point_to_point ? if_tunnel : if_other; break;
                }
            }
            if (const auto* data = static_cast<const if_data*>(a->ifa_data)) {
                it.mtu = data->ifi_mtu;
                it.speed = data->ifi_baudrate;
                auto& c = it.counters;
                c.in_octets = data->ifi_ibytes;
                c.out_octets = data->ifi_obytes;
                c.in_multicast = data->ifi_imcasts;
                c.out_multicast = data->ifi_omcasts;
                c.in_unicast = data->ifi_ipackets >= data->ifi_imcasts ? data->ifi_ipackets - data->ifi_imcasts : 0;
                c.out_unicast = data->ifi_opackets >= data->ifi_omcasts ? data->ifi_opackets - data->ifi_omcasts : 0;
                c.in_errors = data->ifi_ierrors;
                c.out_errors = data->ifi_oerrors;
                c.in_discards = data->ifi_iqdrops;
                c.in_unknown = data->ifi_noproto;
            }
            continue;
        }
        Address address;
        if (a->ifa_addr->sa_family == AF_INET) {
            address.family = af_inet;
            std::memcpy(address.bytes.data(),&reinterpret_cast<const sockaddr_in*>(a->ifa_addr)->sin_addr,4);
        } else if (a->ifa_addr->sa_family == AF_INET6) {
            const auto* in = reinterpret_cast<const sockaddr_in6*>(a->ifa_addr);
            address.family = af_inet6;
            std::memcpy(address.bytes.data(),&in->sin6_addr,16);
            address.scope = in->sin6_scope_id;
            // KAME stores the link-local scope in the second 16-bit word.
            if (address.bytes[0] == 0xfe && (address.bytes[1] & 0xc0) == 0x80) {
                if (!address.scope) address.scope = (address.bytes[2] << 8) | address.bytes[3];
                address.bytes[2] = address.bytes[3] = 0;
            }
        } else continue;
        address.prefix = prefix_length(a->ifa_netmask);
        it.addresses.push_back(address);
    }
    ::freeifaddrs(list);
    std::vector<Interface> result;
    for (auto& [host,it] : byname) {
        if (!it.index) continue;
        if (it.type == if_loopback) {
            it.name = "loopback_0";
            it.alias = u"Loopback Pseudo-Interface 1";
            it.description = u"Software Loopback Interface 1";
            if (!it.mtu) it.mtu = infinite;
        } else {
            it.name = std::string(type_name(it.type)) + "_" + std::to_string(32768u + it.index);
            it.alias = widen(host);
            it.description = u"Transmute host interface " + widen(host);
        }
        it.guid = name_guid(it.name);
        result.push_back(std::move(it));
    }
    std::ranges::sort(result,{},&Interface::index);
    return result;
}

// Default routes from the Darwin routing table (RTF_GATEWAY entries whose
// destination is the zero network).
std::vector<Route> default_routes() {
    std::vector<Route> routes;
    for (const int family : {AF_INET,AF_INET6}) {
        int mib[] = {CTL_NET,PF_ROUTE,0,family,NET_RT_FLAGS,RTF_GATEWAY};
        std::size_t size = 0;
        if (::sysctl(mib,6,nullptr,&size,nullptr,0) != 0 || !size) continue;
        std::vector<char> buffer(size + size / 4);
        size = buffer.size();
        if (::sysctl(mib,6,buffer.data(),&size,nullptr,0) != 0) continue;
        for (std::size_t at = 0; at + sizeof(rt_msghdr) <= size;) {
            const auto* header = reinterpret_cast<const rt_msghdr*>(buffer.data() + at);
            if (header->rtm_msglen == 0) break;
            const auto end = at + header->rtm_msglen;
            const sockaddr* parts[RTAX_MAX]{};
            auto cursor = at + sizeof(rt_msghdr);
            for (int i = 0; i < RTAX_MAX && cursor < end; ++i) {
                if (!(header->rtm_addrs & (1 << i))) continue;
                const auto* sa = reinterpret_cast<const sockaddr*>(buffer.data() + cursor);
                parts[i] = sa;
                const std::size_t length = sa->sa_len ? sa->sa_len : sizeof(std::uint32_t);
                cursor += (length + sizeof(std::uint32_t) - 1) & ~(sizeof(std::uint32_t) - 1);
            }
            at = end;
            const auto* destination = parts[RTAX_DST];
            const auto* gateway = parts[RTAX_GATEWAY];
            if (!destination || !gateway || gateway->sa_family != family) continue;
            if (parts[RTAX_NETMASK] && prefix_length(parts[RTAX_NETMASK]) != 0) continue;
            Route route;
            route.index = header->rtm_index;
            route.scoped = header->rtm_flags & RTF_IFSCOPE;
            if (family == AF_INET) {
                if (reinterpret_cast<const sockaddr_in*>(destination)->sin_addr.s_addr != 0) continue;
                route.family = af_inet;
                std::memcpy(route.gateway.data(),&reinterpret_cast<const sockaddr_in*>(gateway)->sin_addr,4);
            } else {
                if (!IN6_IS_ADDR_UNSPECIFIED(&reinterpret_cast<const sockaddr_in6*>(destination)->sin6_addr)) continue;
                route.family = af_inet6;
                std::memcpy(route.gateway.data(),&reinterpret_cast<const sockaddr_in6*>(gateway)->sin6_addr,16);
                if (route.gateway[0] == 0xfe && (route.gateway[1] & 0xc0) == 0x80)
                    route.gateway[2] = route.gateway[3] = 0;
            }
            routes.push_back(route);
        }
    }
    // Unscoped defaults are the system's primary choice.
    std::ranges::stable_partition(routes,[](const Route& r) { return !r.scoped; });
    return routes;
}

struct Resolv {
    std::vector<Address> servers;
    std::vector<std::string> search;
};

// The Darwin resolver mirrors its primary configuration to /etc/resolv.conf.
Resolv host_resolv() {
    Resolv result;
    std::ifstream in("/etc/resolv.conf");
    std::string line;
    while (std::getline(in,line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#' || line[first] == ';') continue;
        std::string key, value;
        std::size_t at = line.find_first_of(" \t",first);
        key = line.substr(first,at == std::string::npos ? std::string::npos : at - first);
        auto rest = at == std::string::npos ? std::string() : line.substr(at);
        std::vector<std::string> words;
        for (std::size_t p = 0; p < rest.size();) {
            const auto s = rest.find_first_not_of(" \t",p);
            if (s == std::string::npos) break;
            const auto e = rest.find_first_of(" \t",s);
            words.push_back(rest.substr(s,e == std::string::npos ? std::string::npos : e - s));
            p = e == std::string::npos ? rest.size() : e;
        }
        if (key == "nameserver" && !words.empty()) {
            auto text = words[0];
            Address address;
            if (const auto percent = text.find('%'); percent != std::string::npos) text.resize(percent);
            std::array<std::uint8_t,4> v4;
            std::array<std::uint8_t,16> v6;
            if (parse_ipv4(text,v4)) {
                address.family = af_inet;
                std::copy(v4.begin(),v4.end(),address.bytes.begin());
            } else if (parse_ipv6(text,v6)) {
                address.family = af_inet6;
                address.bytes = v6;
            } else continue;
            result.servers.push_back(address);
        } else if ((key == "search" || key == "domain") && result.search.empty()) {
            result.search = words;
        }
    }
    return result;
}

std::string sockaddr_bytes(const Address& a, Word port = 0) {
    std::string out(a.family == af_inet6 ? sockaddr_in6_size : sockaddr_in_size,'\0');
    std::memcpy(out.data(),&a.family,2);
    const Word network_port = htons(port);
    std::memcpy(out.data() + 2,&network_port,2);
    if (a.family == af_inet) std::memcpy(out.data() + 4,a.bytes.data(),4);
    else {
        std::memcpy(out.data() + 8,a.bytes.data(),16);
        std::memcpy(out.data() + 24,&a.scope,4);
    }
    return out;
}

bool same_prefix(const Bytes& a, const Bytes& b, unsigned bits) {
    for (unsigned i = 0; i < 16 && bits; ++i) {
        const unsigned take = std::min(bits,8u);
        const std::uint8_t mask = static_cast<std::uint8_t>(0xff00u >> take);
        if ((a[i] & mask) != (b[i] & mask)) return false;
        bits -= take;
    }
    return true;
}

Bytes network_of(const Address& a) {
    Bytes out{};
    unsigned bits = a.prefix;
    for (unsigned i = 0; i < 16 && bits; ++i) {
        const unsigned take = std::min(bits,8u);
        out[i] = static_cast<std::uint8_t>(a.bytes[i] & (0xff00u >> take));
        bits -= take;
    }
    return out;
}

bool link_local(const Address& a) {
    return a.family == af_inet6 ? a.bytes[0] == 0xfe && (a.bytes[1] & 0xc0) == 0x80
                                : a.bytes[0] == 169 && a.bytes[1] == 254;
}

bool loopback_address(Word family, const Bytes& bytes) {
    if (family == af_inet) return bytes[0] == 127;
    return std::all_of(bytes.begin(),bytes.begin() + 15,[](auto b) { return b == 0; }) && bytes[15] == 1;
}

// Guest structures are assembled at offsets in one byte block, then pointer
// fields are relocated against the guest base address.
struct Block {
    std::vector<std::uint8_t> bytes;
    std::vector<std::pair<std::size_t,std::size_t>> pointers; // field offset -> target offset

    std::size_t reserve(std::size_t size, std::size_t align = 8) {
        const auto at = (bytes.size() + align - 1) & ~(align - 1);
        bytes.resize(at + size);
        return at;
    }
    template<class T> void put(std::size_t at, T value) { std::memcpy(bytes.data() + at,&value,sizeof(T)); }
    void put(std::size_t at, const void* data, std::size_t size) { std::memcpy(bytes.data() + at,data,size); }
    void link(std::size_t field, std::size_t target) { pointers.emplace_back(field,target); }
    std::size_t text(std::u16string_view s) {
        const auto at = reserve((s.size() + 1) * 2,2);
        put(at,s.data(),s.size() * 2);
        return at;
    }
    std::size_t text(std::string_view s) {
        const auto at = reserve(s.size() + 1,1);
        put(at,s.data(),s.size());
        return at;
    }
    void write(Memory& memory, Va base) {
        for (auto [field,target] : pointers) put<Va>(field,base + target);
        memory.write(base,bytes.data(),bytes.size());
    }
};

// SOCKET_ADDRESS {LPSOCKADDR, INT} at `field`; the sockaddr follows.
void socket_address(Block& b, std::size_t field, const Address& a) {
    const auto bytes = sockaddr_bytes(a);
    const auto at = b.reserve(bytes.size(),4);
    b.put(at,bytes.data(),bytes.size());
    b.link(field,at);
    b.put<std::int32_t>(field + 8,static_cast<std::int32_t>(bytes.size()));
}

void write_wide(Memory& m, Va at, std::u16string_view s, std::size_t capacity) {
    const auto n = std::min(s.size(),capacity - 1);
    m.write(at,s.data(),n * 2);
    m.write<char16_t>(at + n * 2,0);
}

std::u16string read_wide(Memory& m, Va at, std::size_t limit = 512) {
    std::u16string s;
    for (std::size_t i = 0; i < limit; ++i) {
        const auto ch = m.read<char16_t>(at + i * 2);
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}

std::string read_narrow(Memory& m, Va at, std::size_t limit = 512) {
    std::string s;
    for (std::size_t i = 0; i < limit; ++i) {
        const auto ch = m.read<char>(at + i);
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}

bool equal_ascii_nocase(std::u16string_view a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return false;
    }
    return true;
}

} // namespace

struct Interfaces::Impl {
    VirtualMemory& vm;
    Network network;

    std::vector<Interface> snapshot() const {
        if (network == Network::Private) return {loopback_interface(false)};
        auto list = host_interfaces();
        if (list.empty()) list.push_back(loopback_interface(true));
        return list;
    }

    static const Interface* by_luid(const std::vector<Interface>& list, Va luid) {
        for (const auto& it : list) if (it.luid() == luid) return &it;
        return nullptr;
    }
    static const Interface* by_index(const std::vector<Interface>& list, Dword index) {
        for (const auto& it : list) if (it.index == index) return &it;
        return nullptr;
    }
    static const Interface* by_name(const std::vector<Interface>& list, std::u16string_view name) {
        for (const auto& it : list)
            if (equal_ascii_nocase(widen(it.name),name) || equal_ascii_nocase(widen(it.host),name)) return &it;
        return nullptr;
    }

    std::vector<Route> routes() const {
        return network == Network::Host ? default_routes() : std::vector<Route>{};
    }

    // Interfaces that carry the system DNS configuration: those with a
    // default route, or else every running non-loopback interface.
    static bool dns_interface(const Interface& it, const std::vector<Route>& routes) {
        if (it.type == if_loopback || !it.up()) return false;
        if (routes.empty()) return true;
        return std::ranges::any_of(routes,[&](const Route& r) { return r.index == it.index; });
    }

    // ---------------------------------------------------------------- GAA
    Dword adapters_addresses(Call& c) {
        auto& m = c.memory;
        const auto family = static_cast<Word>(c.arg(0));
        const auto flags = static_cast<Dword>(c.arg(1));
        const Va out = c.arg(3), size_ptr = c.arg(4);
        if ((c.arg(0) != af_unspec && c.arg(0) != af_inet && c.arg(0) != af_inet6) || c.arg(2) || !size_ptr)
            return invalid_parameter;
        const auto list = snapshot();
        const auto routes = this->routes();
        const auto resolv = network == Network::Host ? host_resolv() : Resolv{};
        constexpr Dword skip_unicast = 1, skip_dns = 8, include_prefix = 0x10, skip_friendly = 0x20,
            include_gateways = 0x80, include_all = 0x100, skip_dns_info = 0x800;

        Block b;
        std::size_t previous = SIZE_MAX;
        for (const auto& it : list) {
            const bool v4 = it.has(af_inet), v6 = it.has(af_inet6);
            if (family == af_inet && !v4 && !(flags & include_all)) continue;
            if (family == af_inet6 && !v6 && !(flags & include_all)) continue;
            const auto at = b.reserve(448);
            if (previous != SIZE_MAX) b.link(previous + 8,at);
            previous = at;
            b.put<Dword>(at,448);
            b.put<Dword>(at + 4,v4 ? it.index : 0);
            b.link(at + 16,b.text(guid_text(it.guid)));

            if (!(flags & skip_unicast)) {
                std::size_t link = at + 24;
                for (const auto& a : it.addresses) {
                    if (family != af_unspec && a.family != family) continue;
                    const auto u = b.reserve(64);
                    b.link(link,u);
                    link = u + 8;
                    b.put<Dword>(u,64);
                    const bool loop = loopback_address(a.family,a.bytes);
                    b.put<Dword>(u + 4,!loop && !link_local(a) ? 1u : 0u); // IP_ADAPTER_ADDRESS_DNS_ELIGIBLE
                    socket_address(b,u + 16,a);
                    // Origins: well known for loopback and link-local, otherwise unknown.
                    const Dword prefix_origin = loop || link_local(a) ? 2 : 0;
                    const Dword suffix_origin = loop ? 2 : link_local(a) ? 4 : 0;
                    b.put<Dword>(u + 32,prefix_origin);
                    b.put<Dword>(u + 36,suffix_origin);
                    b.put<Dword>(u + 40,4); // IpDadStatePreferred
                    b.put<Dword>(u + 44,infinite);
                    b.put<Dword>(u + 48,infinite);
                    b.put<Dword>(u + 52,infinite);
                    b.put<std::uint8_t>(u + 56,static_cast<std::uint8_t>(a.prefix));
                }
            }
            if (!(flags & skip_dns) && dns_interface(it,routes)) {
                std::size_t link = at + 48;
                for (const auto& server : resolv.servers) {
                    if (family != af_unspec && server.family != family) continue;
                    const auto d = b.reserve(32);
                    b.link(link,d);
                    link = d + 8;
                    b.put<Dword>(d,32);
                    socket_address(b,d + 16,server);
                }
            }
            const std::u16string suffix = !(flags & skip_dns_info) && dns_interface(it,routes) && !resolv.search.empty()
                ? widen(resolv.search.front()) : u"";
            b.link(at + 56,b.text(suffix));
            b.link(at + 64,b.text(it.description));
            b.link(at + 72,b.text(flags & skip_friendly ? std::u16string() : it.alias));
            if (!it.mac.empty()) b.put(at + 80,it.mac.data(),it.mac.size());
            b.put<Dword>(at + 88,static_cast<Dword>(it.mac.size()));
            Dword adapter_flags = 0x1 | 0x2; // DDNS enabled, register adapter suffix
            if (v4) adapter_flags |= 0x80;
            if (v6) adapter_flags |= 0x100;
            if (!it.multicast) adapter_flags |= 0x10;
            if (it.type == if_loopback) adapter_flags &= ~Dword{0x3};
            b.put<Dword>(at + 92,adapter_flags);
            b.put<Dword>(at + 96,it.mtu);
            b.put<Dword>(at + 100,it.type);
            b.put<Dword>(at + 104,it.up() ? 1 : 2); // IfOperStatusUp / Down
            b.put<Dword>(at + 108,v6 ? it.index : 0);
            for (int scope = 1; scope <= 4; ++scope) b.put<Dword>(at + 112 + scope * 4,it.index);
            for (int scope = 5; scope < 16; ++scope) b.put<Dword>(at + 112 + scope * 4,1);
            if (flags & include_prefix) {
                std::size_t link = at + 176;
                for (const auto& a : it.addresses) {
                    if (family != af_unspec && a.family != family) continue;
                    Address network = a;
                    network.bytes = network_of(a);
                    const auto p = b.reserve(40);
                    b.link(link,p);
                    link = p + 8;
                    b.put<Dword>(p,40);
                    socket_address(b,p + 16,network);
                    b.put<Dword>(p + 32,a.prefix);
                }
            }
            b.put<std::uint64_t>(at + 184,it.speed);
            b.put<std::uint64_t>(at + 192,it.speed);
            if (flags & include_gateways) {
                std::size_t link = at + 208;
                for (const auto& r : routes) {
                    if (r.index != it.index || (family != af_unspec && r.family != family)) continue;
                    Address gateway;
                    gateway.family = r.family;
                    gateway.bytes = r.gateway;
                    if (r.family == af_inet6 && link_local(gateway)) gateway.scope = it.index;
                    const auto g = b.reserve(32);
                    b.link(link,g);
                    link = g + 8;
                    b.put<Dword>(g,32);
                    socket_address(b,g + 16,gateway);
                }
            }
            const Dword metric = it.type == if_loopback ? 75 : 25;
            b.put<Dword>(at + 216,v4 ? metric : 0);
            b.put<Dword>(at + 220,v6 ? metric : 0);
            b.put<Va>(at + 224,it.luid());
            b.put<Dword>(at + 248,1);  // NET_IF_COMPARTMENT_ID_PRIMARY
            b.put<Dword>(at + 268,1);  // NET_IF_CONNECTION_DEDICATED
            b.put<Dword>(at + 272,it.type == if_tunnel ? 1 : 0); // TUNNEL_TYPE_OTHER / NONE
        }
        if (previous == SIZE_MAX) {
            m.write<Dword>(size_ptr,0);
            return no_data;
        }
        const auto required = static_cast<Dword>(b.bytes.size());
        const auto capacity = m.read<Dword>(size_ptr);
        if (!out || capacity < required) {
            m.write<Dword>(size_ptr,required);
            return buffer_overflow;
        }
        b.write(m,out);
        return no_error;
    }

    // ------------------------------------------------------ GetAdaptersInfo
    static void addr_string(Block& b, std::size_t at, const std::string& address, const std::string& mask) {
        std::memcpy(b.bytes.data() + at + 8,address.data(),std::min<std::size_t>(address.size(),15));
        std::memcpy(b.bytes.data() + at + 24,mask.data(),std::min<std::size_t>(mask.size(),15));
    }

    static std::string mask_text(unsigned prefix) {
        const std::uint32_t mask = prefix ? 0xffffffffu << (32 - prefix) : 0;
        const std::uint8_t bytes[4]{static_cast<std::uint8_t>(mask >> 24),static_cast<std::uint8_t>(mask >> 16),
            static_cast<std::uint8_t>(mask >> 8),static_cast<std::uint8_t>(mask)};
        return format_ipv4(bytes);
    }

    Dword adapters_info(Call& c) {
        auto& m = c.memory;
        const Va out = c.arg(0), size_ptr = c.arg(1);
        if (!size_ptr) return invalid_parameter;
        const auto list = snapshot();
        const auto routes = this->routes();
        Block b;
        std::size_t previous = SIZE_MAX;
        for (const auto& it : list) {
            // The IPv4-only adapter list leaves out the loopback interface.
            if (it.type == if_loopback) continue;
            std::vector<const Address*> v4;
            for (const auto& a : it.addresses) if (a.family == af_inet) v4.push_back(&a);
            const auto at = b.reserve(704);
            if (previous != SIZE_MAX) b.link(previous,at);
            previous = at;
            b.put<Dword>(at + 8,it.index);
            const auto name = guid_text(it.guid);
            std::memcpy(b.bytes.data() + at + 12,name.data(),name.size());
            const std::string description(it.description.begin(),it.description.end());
            std::memcpy(b.bytes.data() + at + 272,description.data(),std::min<std::size_t>(description.size(),131));
            b.put<Dword>(at + 404,static_cast<Dword>(it.mac.size()));
            if (!it.mac.empty()) b.put(at + 408,it.mac.data(),it.mac.size());
            b.put<Dword>(at + 416,it.index);
            b.put<Dword>(at + 420,it.type == if_wireless ? 71 : it.type == if_ppp ? 23 : it.type == if_ethernet ? 6 : 1);
            b.link(at + 432,at + 440);
            if (v4.empty()) addr_string(b,at + 440,"0.0.0.0","0.0.0.0");
            std::size_t link = SIZE_MAX;
            for (std::size_t i = 0; i < v4.size(); ++i) {
                const auto entry = i == 0 ? at + 440 : b.reserve(48);
                if (link != SIZE_MAX) b.link(link,entry);
                link = entry;
                addr_string(b,entry,format_ipv4(v4[i]->bytes.data()),mask_text(v4[i]->prefix));
            }
            std::string gateway = "0.0.0.0";
            for (const auto& r : routes)
                if (r.index == it.index && r.family == af_inet) { gateway = format_ipv4(r.gateway.data()); break; }
            addr_string(b,at + 488,gateway,gateway == "0.0.0.0" ? "0.0.0.0" : "255.255.255.255");
            addr_string(b,at + 536,"","");
            addr_string(b,at + 592,"","");
            addr_string(b,at + 640,"","");
        }
        if (previous == SIZE_MAX) return no_data;
        const auto required = static_cast<Dword>(b.bytes.size());
        if (!out || m.read<Dword>(size_ptr) < required) {
            m.write<Dword>(size_ptr,required);
            return buffer_overflow;
        }
        b.write(m,out);
        return no_error;
    }

    Dword network_params(Call& c) {
        auto& m = c.memory;
        const Va out = c.arg(0), size_ptr = c.arg(1);
        if (!size_ptr) return invalid_parameter;
        const auto resolv = network == Network::Host ? host_resolv() : Resolv{};
        Block b;
        b.reserve(600);
        b.put(0,guest_host_name.data(),guest_host_name.size());
        if (!resolv.search.empty()) {
            const auto& domain = resolv.search.front();
            b.put(132,domain.data(),std::min<std::size_t>(domain.size(),131));
        }
        std::size_t link = SIZE_MAX;
        bool first = true;
        for (const auto& server : resolv.servers) {
            if (server.family != af_inet) continue;
            const auto entry = first ? 272 : b.reserve(48);
            if (first) b.link(264,272);
            if (link != SIZE_MAX) b.link(link,entry);
            link = entry;
            first = false;
            addr_string(b,entry,format_ipv4(server.bytes.data()),"");
        }
        b.put<Dword>(320,1); // BROADCAST_NODETYPE
        b.put<Dword>(592,1); // EnableDns
        const auto required = static_cast<Dword>(b.bytes.size());
        if (!out || m.read<Dword>(size_ptr) < required) {
            m.write<Dword>(size_ptr,required);
            return buffer_overflow;
        }
        b.write(m,out);
        return no_error;
    }

    Dword ip_addr_table(Call& c) {
        auto& m = c.memory;
        const Va out = c.arg(0), size_ptr = c.arg(1);
        if (!size_ptr) return invalid_parameter;
        struct Row { Dword address, index, mask; };
        std::vector<Row> rows;
        for (const auto& it : snapshot())
            for (const auto& a : it.addresses) {
                if (a.family != af_inet) continue;
                Row r{};
                std::memcpy(&r.address,a.bytes.data(),4);
                r.index = it.index;
                r.mask = a.prefix ? htonl(0xffffffffu << (32 - a.prefix)) : 0;
                rows.push_back(r);
            }
        if (c.arg(2)) std::ranges::sort(rows,{},[](const Row& r) { return ntohl(r.address); });
        const auto required = static_cast<Dword>(4 + rows.size() * 24);
        if (!out || m.read<Dword>(size_ptr) < required) {
            m.write<Dword>(size_ptr,required);
            return insufficient_buffer;
        }
        m.write<Dword>(out,static_cast<Dword>(rows.size()));
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const Va row = out + 4 + i * 24;
            m.write<Dword>(row,rows[i].address);
            m.write<Dword>(row + 4,rows[i].index);
            m.write<Dword>(row + 8,rows[i].mask);
            m.write<Dword>(row + 12,1);
            m.write<Dword>(row + 16,65535);
            m.write<std::uint16_t>(row + 20,0);
            m.write<std::uint16_t>(row + 22,1); // MIB_IPADDR_PRIMARY
        }
        return no_error;
    }

    // ---------------------------------------------------------- MIB_IF_ROW2
    static void if_row(Memory& m, Va row, const Interface& it, bool statistics) {
        std::vector<std::uint8_t> r(1352);
        auto put = [&](std::size_t at, auto value) { std::memcpy(r.data() + at,&value,sizeof(value)); };
        put(0,it.luid());
        put(8,it.index);
        std::memcpy(r.data() + 12,it.guid.data(),16);
        auto wide = [&](std::size_t at, const std::u16string& s) {
            std::memcpy(r.data() + at,s.data(),std::min<std::size_t>(s.size(),256) * 2);
        };
        wide(28,it.alias);
        wide(542,it.description);
        put(1056,static_cast<Dword>(it.mac.size()));
        if (!it.mac.empty()) {
            std::memcpy(r.data() + 1060,it.mac.data(),it.mac.size());
            std::memcpy(r.data() + 1092,it.mac.data(),it.mac.size());
        }
        put(1124,it.mtu);
        put(1128,it.type);
        put(1132,Dword{it.type == if_tunnel ? 1u : 0u});
        put(1136,Dword{it.type == if_loopback ? 17u : it.type == if_tunnel ? 15u : 0u}); // NDIS_MEDIUM
        put(1140,Dword{0});
        put(1144,Dword{it.type == if_loopback ? 1u : it.point_to_point ? 3u : 2u}); // NET_IF_ACCESS_TYPE
        put(1148,Dword{0}); // send and receive
        std::uint8_t flags = 0;
        if (!it.mac.empty()) flags |= 1 | 4;   // HardwareInterface, ConnectorPresent
        if (!it.running) flags |= 16;          // NotMediaConnected
        r[1152] = flags;
        put(1156,Dword{it.up() ? 1u : 2u});
        put(1160,Dword{it.admin_up ? 1u : 2u});
        put(1164,Dword{it.running ? 1u : 2u});
        put(1184,Dword{1});
        put(1192,it.speed);
        put(1200,it.speed);
        if (statistics) {
            const auto& c = it.counters;
            put(1208,c.in_octets);
            put(1216,c.in_unicast);
            put(1224,c.in_multicast);
            put(1232,c.in_discards);
            put(1240,c.in_errors);
            put(1248,c.in_unknown);
            put(1256,c.in_octets);
            put(1264,std::uint64_t{0});
            put(1280,c.out_octets);
            put(1288,c.out_unicast);
            put(1296,c.out_multicast);
            put(1312,c.out_errors);
            put(1320,c.out_octets);
            put(1344,c.out_queue);
        }
        m.write(row,r.data(),r.size());
    }

    Dword if_table(Call& c, bool extended) {
        const Va out = extended ? c.arg(1) : c.arg(0);
        if (!out) return invalid_parameter;
        const auto level = extended ? static_cast<Dword>(c.arg(0)) : 0;
        if (level > 1) return invalid_parameter;
        const auto list = snapshot();
        const auto table = vm.allocate(8 + list.size() * 1352,true);
        if (!table) return not_enough_memory;
        c.memory.write<Dword>(table,static_cast<Dword>(list.size()));
        for (std::size_t i = 0; i < list.size(); ++i) if_row(c.memory,table + 8 + i * 1352,list[i],level == 0);
        c.memory.write<Va>(out,table);
        return no_error;
    }

    Dword if_entry(Call& c, bool extended) {
        const Va row = extended ? c.arg(1) : c.arg(0);
        if (!row) return invalid_parameter;
        const auto level = extended ? static_cast<Dword>(c.arg(0)) : 0;
        if (level > 1) return invalid_parameter;
        const auto list = snapshot();
        const auto luid = c.memory.read<Va>(row);
        const auto* it = luid ? by_luid(list,luid) : by_index(list,c.memory.read<Dword>(row + 8));
        if (!it) return file_not_found;
        if_row(c.memory,row,*it,level == 0);
        return no_error;
    }

    // ------------------------------------------------------------ routes
    struct Best {
        const Interface* interface{};
        Address source;
        Address next_hop;
        Address prefix;
    };

    // Ask the Darwin stack which source address (and so which interface) a
    // datagram to `destination` would use; connect() on UDP sends nothing.
    std::optional<Address> host_source(const Address& destination, Dword index, const Address* source) {
        const int domain = destination.family == af_inet6 ? AF_INET6 : AF_INET;
        const int fd = ::socket(domain,SOCK_DGRAM,0);
        if (fd < 0) return std::nullopt;
        struct Close { int fd; ~Close() { ::close(fd); } } guard{fd};
        if (index) {
            const int level = domain == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
            const int option = domain == AF_INET6 ? IPV6_BOUND_IF : IP_BOUND_IF;
            if (::setsockopt(fd,level,option,&index,sizeof(index)) != 0) return std::nullopt;
        }
        sockaddr_storage storage{};
        auto fill = [&](const Address& a) {
            storage = {};
            if (domain == AF_INET) {
                auto* in = reinterpret_cast<sockaddr_in*>(&storage);
                in->sin_len = sizeof(*in);
                in->sin_family = AF_INET;
                std::memcpy(&in->sin_addr,a.bytes.data(),4);
                return static_cast<socklen_t>(sizeof(*in));
            }
            auto* in = reinterpret_cast<sockaddr_in6*>(&storage);
            in->sin6_len = sizeof(*in);
            in->sin6_family = AF_INET6;
            std::memcpy(&in->sin6_addr,a.bytes.data(),16);
            in->sin6_scope_id = a.scope;
            return static_cast<socklen_t>(sizeof(*in));
        };
        if (source) {
            const auto length = fill(*source);
            if (::bind(fd,reinterpret_cast<sockaddr*>(&storage),length) != 0) return std::nullopt;
        }
        auto length = fill(destination);
        reinterpret_cast<sockaddr_in*>(&storage)->sin_port = htons(9);
        if (::connect(fd,reinterpret_cast<sockaddr*>(&storage),length) != 0) return std::nullopt;
        storage = {};
        length = sizeof(storage);
        if (::getsockname(fd,reinterpret_cast<sockaddr*>(&storage),&length) != 0) return std::nullopt;
        Address result;
        result.family = destination.family;
        if (domain == AF_INET) std::memcpy(result.bytes.data(),&reinterpret_cast<sockaddr_in*>(&storage)->sin_addr,4);
        else {
            const auto* in = reinterpret_cast<sockaddr_in6*>(&storage);
            std::memcpy(result.bytes.data(),&in->sin6_addr,16);
            result.scope = in->sin6_scope_id;
        }
        return result;
    }

    std::optional<Best> best_route(const std::vector<Interface>& list, const Address& destination,
                                   Dword index, const Address* source, Dword& error) {
        error = network_unreachable;
        Best best;
        best.next_hop.family = best.prefix.family = destination.family;
        const bool loop = loopback_address(destination.family,destination.bytes);
        if (network == Network::Private || loop) {
            const Interface* it = nullptr;
            for (const auto& i : list) if (i.type == if_loopback) it = &i;
            if (!loop || !it || !it->has(destination.family) || (index && index != it->index)) return std::nullopt;
            best.interface = it;
            for (const auto& a : it->addresses) if (a.family == destination.family) best.source = a;
            best.source.bytes = destination.bytes;
            best.prefix.bytes = network_of(best.source);
            best.prefix.prefix = best.source.prefix;
            best.source.prefix = 0;
            return best;
        }
        const auto chosen = host_source(destination,index,source);
        if (!chosen) return std::nullopt;
        // Find the interface that owns the chosen source address.
        for (const auto& it : list)
            for (const auto& a : it.addresses)
                if (a.family == chosen->family && a.bytes == chosen->bytes && (!index || it.index == index)) {
                    best.interface = &it;
                    best.source = a;
                }
        if (!best.interface) return std::nullopt;
        if (same_prefix(destination.bytes,best.source.bytes,best.source.prefix) ||
            (destination.family == af_inet6 && link_local(destination))) {
            best.prefix.bytes = network_of(best.source);
            best.prefix.prefix = best.source.prefix;
        } else {
            const auto routes = default_routes();
            const Route* route = nullptr;
            for (const auto& r : routes)
                if (r.family == destination.family && r.index == best.interface->index) { route = &r; break; }
            if (!route) return std::nullopt;
            best.next_hop.bytes = route->gateway;
            if (destination.family == af_inet6 && link_local(best.next_hop)) best.next_hop.scope = best.interface->index;
        }
        best.source.prefix = 0;
        error = no_error;
        return best;
    }

    // A SOCKADDR_INET (28 bytes) from guest memory.
    static std::optional<Address> read_inet(Memory& m, Va at) {
        Address a;
        a.family = m.read<Word>(at);
        if (a.family == af_inet) {
            const auto v = m.read<Dword>(at + 4);
            std::memcpy(a.bytes.data(),&v,4);
        } else if (a.family == af_inet6) {
            for (int i = 0; i < 16; ++i) a.bytes[i] = m.read<std::uint8_t>(at + 8 + i);
            a.scope = m.read<Dword>(at + 24);
        } else return std::nullopt;
        return a;
    }

    static void write_inet(Memory& m, Va at, const Address& a) {
        std::array<std::uint8_t,28> bytes{};
        const auto s = sockaddr_bytes(a);
        std::memcpy(bytes.data(),s.data(),s.size());
        m.write(at,bytes.data(),bytes.size());
    }

    // A MIB_IPFORWARD_ROW2.
    static constexpr std::size_t route_row_size = 104;
    static void route_row(Memory& m, Va at, const Best& route) {
        std::array<std::uint8_t,route_row_size> r{};
        auto put = [&](std::size_t offset, auto value) { std::memcpy(r.data() + offset,&value,sizeof(value)); };
        put(0,route.interface->luid());
        put(8,route.interface->index);
        const auto prefix = sockaddr_bytes(route.prefix);
        std::memcpy(r.data() + 12,prefix.data(),prefix.size());
        r[40] = static_cast<std::uint8_t>(route.prefix.prefix);
        const auto hop = sockaddr_bytes(route.next_hop);
        std::memcpy(r.data() + 44,hop.data(),hop.size());
        put(76,infinite);
        put(80,infinite);
        put(84,Dword{route.interface->type == if_loopback ? 256u : 0u});
        put(88,Dword{route.prefix.prefix == 0 ? 3u : 2u}); // MIB_IPPROTO_NETMGMT / LOCAL
        r[92] = route.interface->type == if_loopback;
        r[93] = 1;
        r[94] = 0;
        r[95] = 1;
        m.write(at,r.data(),r.size());
    }

    // GetIpForwardTable2(family, table**): the default routes, the networks
    // of the interfaces and their own addresses.
    Dword forward_table(Call& c) {
        const auto family = static_cast<Word>(c.arg(0));
        if ((c.arg(0) != af_unspec && c.arg(0) != af_inet && c.arg(0) != af_inet6) || !c.arg(1)) return invalid_parameter;
        const auto list = snapshot();
        std::vector<Best> rows;
        for (const auto& route : routes()) {
            const auto* it = by_index(list,route.index);
            if (!it || (family && route.family != family)) continue;
            Best row;
            row.interface = it;
            row.prefix.family = row.next_hop.family = route.family;
            row.next_hop.bytes = route.gateway;
            if (route.family == af_inet6 && link_local(row.next_hop)) row.next_hop.scope = it->index;
            rows.push_back(row);
        }
        for (const auto& it : list) {
            if (!it.up()) continue;
            for (const auto& address : it.addresses) {
                if (family && address.family != family) continue;
                Best row;
                row.interface = &it;
                row.prefix.family = row.next_hop.family = address.family;
                row.prefix.bytes = network_of(address);
                row.prefix.prefix = address.prefix;
                rows.push_back(row);
                const auto whole = address.family == af_inet6 ? 128u : 32u;
                if (address.prefix == whole) continue;
                row.prefix.bytes = address.bytes;
                row.prefix.prefix = static_cast<decltype(row.prefix.prefix)>(whole);
                rows.push_back(row);
            }
        }
        if (rows.empty()) return 1168; // ERROR_NOT_FOUND
        const auto table = vm.allocate(8 + rows.size() * route_row_size,true);
        if (!table) return not_enough_memory;
        c.memory.write<Dword>(table,static_cast<Dword>(rows.size()));
        for (std::size_t i = 0; i < rows.size(); ++i) route_row(c.memory,table + 8 + i * route_row_size,rows[i]);
        c.memory.write<Va>(c.arg(1),table);
        return no_error;
    }

    Dword best_route2(Call& c) {
        auto& m = c.memory;
        const Va luid_ptr = c.arg(0), source_ptr = c.arg(2), destination_ptr = c.arg(3);
        const Va row = c.arg(5), best_source = c.arg(6);
        auto index = static_cast<Dword>(c.arg(1));
        if (!destination_ptr || !row || !best_source) return invalid_parameter;
        const auto destination = read_inet(m,destination_ptr);
        if (!destination) return invalid_parameter;
        const auto list = snapshot();
        if (luid_ptr) {
            const auto* it = by_luid(list,m.read<Va>(luid_ptr));
            if (!it) return file_not_found;
            index = it->index;
        } else if (index && !by_index(list,index)) return file_not_found;
        std::optional<Address> source;
        if (source_ptr) {
            const auto family = m.read<Word>(source_ptr);
            if (family == af_inet || family == af_inet6) {
                source = read_inet(m,source_ptr);
                const bool unspecified = std::all_of(source->bytes.begin(),source->bytes.end(),[](auto b) { return !b; });
                if (source->family != destination->family) return invalid_parameter;
                if (unspecified) source.reset();
            }
        }
        Dword error{};
        const auto best = best_route(list,*destination,index,source ? &*source : nullptr,error);
        if (!best) return error;
        route_row(m,row,*best);
        write_inet(m,best_source,best->source);
        return no_error;
    }

    Dword best_interface(Call& c, bool extended) {
        auto& m = c.memory;
        const Va out = c.arg(1);
        if (!out) return invalid_parameter;
        Address destination;
        if (extended) {
            if (!c.arg(0)) return invalid_parameter;
            const auto a = read_inet(m,c.arg(0));
            if (!a) return invalid_parameter;
            destination = *a;
        } else {
            destination.family = af_inet;
            const auto v = static_cast<Dword>(c.arg(0));
            std::memcpy(destination.bytes.data(),&v,4);
        }
        const auto list = snapshot();
        Dword error{};
        const auto best = best_route(list,destination,0,nullptr,error);
        if (!best) return error;
        m.write<Dword>(out,best->interface->index);
        return no_error;
    }

    // ------------------------------------------------------- conversions
    Va convert(Name name, Call& c) {
        auto& m = c.memory;
        const auto list = snapshot();
        auto luid_at = [&](Va at) -> const Interface* { return at ? by_luid(list,m.read<Va>(at)) : nullptr; };
        if (name == "ConvertInterfaceIndexToLuid") {
            if (!c.arg(1)) return invalid_parameter;
            const auto* it = by_index(list,static_cast<Dword>(c.arg(0)));
            m.write<Va>(c.arg(1),it ? it->luid() : 0);
            return it ? no_error : file_not_found;
        }
        if (name == "ConvertInterfaceLuidToIndex") {
            if (!c.arg(0) || !c.arg(1)) return invalid_parameter;
            const auto* it = luid_at(c.arg(0));
            m.write<Dword>(c.arg(1),it ? it->index : 0);
            return it ? no_error : file_not_found;
        }
        if (name == "ConvertInterfaceLuidToNameW" || name == "ConvertInterfaceLuidToNameA" ||
            name == "ConvertInterfaceLuidToAlias") {
            if (!c.arg(0) || !c.arg(1)) return invalid_parameter;
            const auto* it = luid_at(c.arg(0));
            if (!it) return invalid_parameter;
            const auto length = c.arg(2);
            if (name == "ConvertInterfaceLuidToNameA") {
                if (length <= it->name.size()) return not_enough_memory;
                m.write(c.arg(1),it->name.c_str(),it->name.size() + 1);
                return no_error;
            }
            const auto text = name == "ConvertInterfaceLuidToAlias" ? it->alias : widen(it->name);
            if (length <= text.size()) return not_enough_memory;
            write_wide(m,c.arg(1),text,text.size() + 1);
            return no_error;
        }
        if (name == "ConvertInterfaceNameToLuidW" || name == "ConvertInterfaceNameToLuidA" ||
            name == "ConvertInterfaceAliasToLuid") {
            if (!c.arg(0) || !c.arg(1)) return invalid_parameter;
            const auto text = name.ends_with('A') ? widen(read_narrow(m,c.arg(0))) : read_wide(m,c.arg(0));
            const Interface* it = nullptr;
            if (name == "ConvertInterfaceAliasToLuid") {
                for (const auto& i : list) if (equal_ascii_nocase(i.alias,text)) it = &i;
            } else it = by_name(list,text);
            m.write<Va>(c.arg(1),it ? it->luid() : 0);
            return it ? no_error : name == "ConvertInterfaceAliasToLuid" ? invalid_parameter : invalid_name;
        }
        if (name == "ConvertInterfaceLuidToGuid") {
            if (!c.arg(0) || !c.arg(1)) return invalid_parameter;
            const auto* it = luid_at(c.arg(0));
            if (!it) return invalid_parameter;
            m.write(c.arg(1),it->guid.data(),16);
            return no_error;
        }
        if (name == "ConvertInterfaceGuidToLuid") {
            if (!c.arg(0) || !c.arg(1)) return invalid_parameter;
            std::array<std::uint8_t,16> guid;
            m.read(c.arg(0),guid.data(),16);
            for (const auto& it : list)
                if (it.guid == guid) { m.write<Va>(c.arg(1),it.luid()); return no_error; }
            return invalid_parameter;
        }
        if (name == "if_nametoindex") {
            if (!c.arg(0)) return 0;
            const auto* it = by_name(list,widen(read_narrow(m,c.arg(0))));
            return it ? it->index : 0;
        }
        if (name == "if_indextoname") {
            const auto* it = by_index(list,static_cast<Dword>(c.arg(0)));
            if (!it || !c.arg(1)) return 0;
            m.write(c.arg(1),it->name.c_str(),it->name.size() + 1);
            return c.arg(1);
        }
        return invalid_parameter;
    }
};

Interfaces::Interfaces(VirtualMemory& vm, Network network) : impl_(std::make_unique<Impl>(Impl{vm,network})) {}
Interfaces::~Interfaces() = default;

bool Interfaces::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "GetAdaptersAddresses","GetAdaptersInfo","GetNetworkParams","GetIpAddrTable",
        "GetNumberOfInterfaces","GetIfTable2","GetIfTable2Ex","GetIfEntry2","GetIfEntry2Ex","FreeMibTable",
        "ConvertInterfaceIndexToLuid","ConvertInterfaceLuidToIndex","ConvertInterfaceLuidToNameW",
        "ConvertInterfaceLuidToNameA","ConvertInterfaceNameToLuidW","ConvertInterfaceNameToLuidA",
        "ConvertInterfaceLuidToAlias","ConvertInterfaceAliasToLuid","ConvertInterfaceLuidToGuid",
        "ConvertInterfaceGuidToLuid","if_nametoindex","if_indextoname","GetBestRoute2","GetIpForwardTable2",
        "GetBestInterface","GetBestInterfaceEx","GetCurrentThreadCompartmentId",
        "SetCurrentThreadCompartmentId","IsNetworkAlive"
    };
    return std::ranges::find(api,name) != std::end(api);
}

std::optional<Va> Interfaces::dispatch(std::string_view name, Call& c) {
    auto& impl = *impl_;
    if (name == "GetAdaptersAddresses") return impl.adapters_addresses(c);
    if (name == "GetAdaptersInfo") return impl.adapters_info(c);
    if (name == "GetNetworkParams") return impl.network_params(c);
    if (name == "GetIpAddrTable") return impl.ip_addr_table(c);
    if (name == "GetNumberOfInterfaces") {
        if (!c.arg(0)) return invalid_parameter;
        c.memory.write<Dword>(c.arg(0),static_cast<Dword>(impl.snapshot().size()));
        return no_error;
    }
    if (name == "GetIfTable2" || name == "GetIfTable2Ex") return impl.if_table(c,name == "GetIfTable2Ex");
    if (name == "GetIfEntry2" || name == "GetIfEntry2Ex") return impl.if_entry(c,name == "GetIfEntry2Ex");
    if (name == "FreeMibTable") {
        if (c.arg(0)) impl.vm.release(c.arg(0));
        return 0;
    }
    if (name == "GetBestRoute2") return impl.best_route2(c);
    if (name == "GetIpForwardTable2") return impl.forward_table(c);
    if (name == "GetBestInterface" || name == "GetBestInterfaceEx") return impl.best_interface(c,name.ends_with("Ex"));
    if (name == "GetCurrentThreadCompartmentId") return 1; // NET_IF_COMPARTMENT_ID_PRIMARY
    if (name == "SetCurrentThreadCompartmentId") return c.arg(0) == 1 ? no_error : invalid_parameter;
    if (name == "IsNetworkAlive") {
        // NETWORK_ALIVE_LAN when a non-loopback interface is running.
        const auto list = impl.snapshot();
        const bool alive = std::ranges::any_of(list,[](const Interface& it) {
            return it.type != if_loopback && it.up() && !it.addresses.empty();
        });
        if (c.arg(0)) c.memory.write<Dword>(c.arg(0),alive ? 1 : 0);
        c.error(0);
        return alive ? 1 : 0;
    }
    if (supports(name)) return impl.convert(name,c);
    return std::nullopt;
}

} // namespace transmute::win64
