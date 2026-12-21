#include "win64/runtime/resolver.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <ifaddrs.h>
#include <map>
#include <mutex>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace transmute::win64 {
namespace net {

std::vector<Resolved> local_addresses(Network network, Word family) {
    std::vector<Resolved> result;
    if (network == Network::Host) {
        ifaddrs* list = nullptr;
        if (::getifaddrs(&list) == 0) {
            for (auto* a = list; a; a = a->ifa_next) {
                if (!a->ifa_addr || !(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
                Resolved r;
                if (a->ifa_addr->sa_family == AF_INET && family != af_inet6) {
                    r.family = af_inet;
                    std::memcpy(r.address.data(),&reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr,4);
                } else if (a->ifa_addr->sa_family == AF_INET6 && family != af_inet) {
                    const auto* in = reinterpret_cast<sockaddr_in6*>(a->ifa_addr);
                    if (IN6_IS_ADDR_LINKLOCAL(&in->sin6_addr)) continue;
                    r.family = af_inet6;
                    std::memcpy(r.address.data(),&in->sin6_addr,16);
                } else continue;
                result.push_back(r);
            }
            ::freeifaddrs(list);
        }
        // IPv4 first, matching the usual Windows preference for a host name.
        std::stable_sort(result.begin(),result.end(),[](const Resolved& a, const Resolved& b) {
            return a.family == af_inet && b.family != af_inet;
        });
    }
    if (result.empty()) {
        if (family != af_inet6) {
            Resolved r;
            r.family = af_inet;
            r.address = {127,0,0,1};
            result.push_back(r);
        }
        if (family == af_inet6 || (family == af_unspec && network == Network::Host)) {
            Resolved r;
            r.family = af_inet6;
            r.address[15] = 1;
            result.push_back(r);
        }
    }
    return result;
}

} // namespace net

namespace {

using namespace net;
using Name = std::string_view;
using Int = std::int32_t;
struct Failure { unsigned code; };

struct Service { Name name; Word port; Name protocol; Name alias; };
// Well-known assignments from the IANA service registry.
constexpr Service services[]{
    {"echo",7,"tcp",""},{"echo",7,"udp",""},{"discard",9,"tcp","sink"},{"discard",9,"udp","sink"},
    {"daytime",13,"tcp",""},{"daytime",13,"udp",""},{"qotd",17,"tcp","quote"},{"chargen",19,"tcp","ttytst"},
    {"ftp-data",20,"tcp",""},{"ftp",21,"tcp",""},{"ssh",22,"tcp",""},{"telnet",23,"tcp",""},
    {"smtp",25,"tcp","mail"},{"time",37,"tcp","timserver"},{"time",37,"udp","timserver"},
    {"nicname",43,"tcp","whois"},{"domain",53,"tcp",""},{"domain",53,"udp",""},
    {"bootps",67,"udp","dhcps"},{"bootpc",68,"udp","dhcpc"},{"tftp",69,"udp",""},{"gopher",70,"tcp",""},
    {"finger",79,"tcp",""},{"http",80,"tcp","www"},{"kerberos",88,"tcp","krb5"},{"kerberos",88,"udp","krb5"},
    {"pop3",110,"tcp",""},{"sunrpc",111,"tcp","rpcbind"},{"sunrpc",111,"udp","rpcbind"},
    {"nntp",119,"tcp","usenet"},{"ntp",123,"udp",""},{"epmap",135,"tcp","loc-srv"},
    {"netbios-ns",137,"udp","nbname"},{"netbios-dgm",138,"udp","nbdatagram"},
    {"netbios-ssn",139,"tcp","nbsession"},{"imap",143,"tcp","imap4"},{"snmp",161,"udp",""},
    {"snmptrap",162,"udp","snmp-trap"},{"ldap",389,"tcp",""},{"https",443,"tcp","MCom"},
    {"https",443,"udp","MCom"},{"microsoft-ds",445,"tcp",""},{"kpasswd",464,"tcp",""},
    {"isakmp",500,"udp","ike"},{"syslog",514,"udp",""},{"printer",515,"tcp","spooler"},
    {"submission",587,"tcp",""},{"ldaps",636,"tcp","sldap"},{"imaps",993,"tcp",""},{"pop3s",995,"tcp","spop3"},
    {"socks",1080,"tcp",""},{"ms-sql-s",1433,"tcp",""},{"ms-wbt-server",3389,"tcp",""},
    {"http-alt",8080,"tcp",""},
};

struct Protocol { Name name; Word number; Name alias; };
constexpr Protocol protocols[]{
    {"ip",0,"IP"},{"icmp",1,"ICMP"},{"ggp",3,"GGP"},{"tcp",6,"TCP"},{"egp",8,"EGP"},{"pup",12,"PUP"},
    {"udp",17,"UDP"},{"hmp",20,"HMP"},{"xns-idp",22,"XNS-IDP"},{"rdp",27,"RDP"},{"ipv6",41,"IPv6"},
    {"ipv6-route",43,"IPv6-Route"},{"ipv6-frag",44,"IPv6-Frag"},{"esp",50,"ESP"},{"ah",51,"AH"},
    {"ipv6-icmp",58,"IPv6-ICMP"},{"ipv6-nonxt",59,"IPv6-NoNxt"},{"ipv6-opts",60,"IPv6-Opts"},{"rvd",66,"RVD"},
};

bool same(Name a, Name b) {
    return a.size() == b.size() && std::equal(a.begin(),a.end(),b.begin(),[](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}

const Service* find_service(Name name, Name protocol) {
    for (const auto& s : services)
        if ((same(s.name,name) || (!s.alias.empty() && same(s.alias,name))) &&
            (protocol.empty() || same(s.protocol,protocol))) return &s;
    return nullptr;
}

const Service* find_port(Word port, Name protocol) {
    for (const auto& s : services)
        if (s.port == port && (protocol.empty() || same(s.protocol,protocol))) return &s;
    return nullptr;
}

std::optional<Word> numeric_port(Name text) {
    if (text.empty() || text.size() > 5) return std::nullopt;
    unsigned value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return std::nullopt;
        value = value * 10 + unsigned(ch - '0');
    }
    if (value > 65535) return std::nullopt;
    return Word(value);
}

bool is_local_name(Name name) {
    return same(name,"localhost") || same(name,"localhost.") || same(name,guest_host_name) ||
           same(name,"localhost.localdomain");
}

// An "address-only" numeric parse used by getaddrinfo (inet_pton forms,
// plus a %scope suffix for IPv6).
std::optional<Resolved> numeric_host(Name text) {
    // getaddrinfo also takes an IPv6 literal in URL brackets, optionally
    // followed by ":port" (the port does not change the address).
    if (text.size() > 2 && text.front() == '[') {
        const auto close = text.find(']');
        if (close == text.npos) return std::nullopt;
        const auto rest = text.substr(close + 1);
        if (!rest.empty() && (rest.front() != ':' || !numeric_port(rest.substr(1)))) return std::nullopt;
        text = text.substr(1,close - 1);
        if (text.find(':') == text.npos) return std::nullopt;
    }
    Resolved r;
    std::array<std::uint8_t,4> v4;
    if (parse_ipv4(text,v4)) {
        r.family = af_inet;
        std::copy(v4.begin(),v4.end(),r.address.begin());
        return r;
    }
    auto body = text;
    std::uint32_t scope = 0;
    if (const auto percent = text.find('%'); percent != text.npos) {
        body = text.substr(0,percent);
        const auto digits = text.substr(percent + 1);
        if (digits.empty()) return std::nullopt;
        for (char ch : digits) {
            if (ch < '0' || ch > '9') {
                scope = ::if_nametoindex(std::string(digits).c_str());
                if (!scope) return std::nullopt;
                break;
            }
            scope = scope * 10 + unsigned(ch - '0');
        }
    }
    std::array<std::uint8_t,16> v6;
    if (parse_ipv6(body,v6)) {
        r.family = af_inet6;
        r.address = v6;
        r.scope = scope;
        return r;
    }
    return std::nullopt;
}

std::string sockaddr_bytes(const Resolved& r, Word port) {
    std::string bytes(r.family == af_inet6 ? sockaddr_in6_size : sockaddr_in_size,'\0');
    bytes[0] = char(r.family);
    bytes[2] = char(port >> 8);
    bytes[3] = char(port);
    if (r.family == af_inet) std::memcpy(bytes.data() + 4,r.address.data(),4);
    else {
        std::memcpy(bytes.data() + 8,r.address.data(),16);
        std::memcpy(bytes.data() + 24,&r.scope,4);
    }
    return bytes;
}

int eai_to_wsa(int error) {
    switch (error) {
    case 0: return 0;
    case EAI_AGAIN: return int(wsa_try_again);
    case EAI_BADFLAGS: return int(wsa_invalid);
    case EAI_FAIL: return int(wsa_no_recovery);
    case EAI_FAMILY: return int(wsa_no_family);
    case EAI_MEMORY: return int(wsa_not_enough_memory);
    case EAI_NONAME: return int(wsa_host_not_found);
#ifdef EAI_NODATA
#if EAI_NODATA != EAI_NONAME
    case EAI_NODATA: return int(wsa_host_not_found);
#endif
#endif
    case EAI_SERVICE: return int(wsa_type_not_found);
    case EAI_SOCKTYPE: return int(wsa_no_type);
    default: return int(wsa_no_recovery);
    }
}

} // namespace

struct Resolver::Impl {
    VirtualMemory& vm;
    Network network;
    std::mutex mutex;
    // Per-thread result areas for the Winsock 1.1 functions.
    std::map<std::pair<unsigned,int>,Va> areas;

    Impl(VirtualMemory& v, Network n) : vm(v), network(n) {}

    Va area(Call& c, int kind, std::size_t size) {
        std::lock_guard lock(mutex);
        auto& slot = areas[{c.thread_id(),kind}];
        if (!slot) slot = vm.allocate(size,true);
        if (!slot) throw Failure{wsa_no_buffers};
        return slot;
    }

    std::string text(Call& c, Va address, bool wide) {
        if (!wide) return c.narrow(address,4096);
        return utf8(c.wide(address,4096));
    }

    // ---- name resolution ---------------------------------------------------

    struct Query {
        Word family{};
        Int socktype{}, protocol{}, flags{};
    };

    // Resolve `node` (may be null) to addresses. Throws a WSA error.
    std::vector<Resolved> lookup(const std::optional<std::string>& node, const Query& q, std::string& canonical) {
        std::vector<Resolved> result;
        if (!node) {
            const bool passive = q.flags & 1;
            for (const Word family : {af_inet6,af_inet}) {
                if (q.family != af_unspec && q.family != family) continue;
                if (family == af_inet6 && q.family == af_unspec && network == Network::Private) continue;
                Resolved r;
                r.family = family;
                if (!passive) {
                    if (family == af_inet) r.address = {127,0,0,1};
                    else r.address[15] = 1;
                }
                result.push_back(r);
            }
            return result;
        }
        const auto& name = *node;
        if (auto numeric = numeric_host(name)) {
            if (q.family != af_unspec && numeric->family != q.family) {
                // AI_V4MAPPED maps an IPv4 literal for an AF_INET6 query.
                if (q.family == af_inet6 && numeric->family == af_inet && (q.flags & 0x800)) {
                    Resolved mapped;
                    mapped.family = af_inet6;
                    mapped.address[10] = mapped.address[11] = 0xff;
                    std::copy_n(numeric->address.begin(),4,mapped.address.begin() + 12);
                    return {mapped};
                }
                throw Failure{wsa_host_not_found};
            }
            canonical = name;
            return {*numeric};
        }
        if (q.flags & 4) throw Failure{wsa_host_not_found}; // AI_NUMERICHOST
        if (name.empty() || name.size() > 255) throw Failure{wsa_host_not_found};
        if (same(name,guest_host_name)) {
            canonical = std::string(guest_host_name);
            auto local = local_addresses(network,q.family);
            if (local.empty()) throw Failure{wsa_host_not_found};
            return local;
        }
        if (network == Network::Private) {
            if (!is_local_name(name)) throw Failure{wsa_host_not_found};
            canonical = name;
            // The private namespace carries IPv4 only; ::1 is reported
            // only to an explicit AF_INET6 query.
            Resolved r;
            if (q.family == af_inet6) {
                r.family = af_inet6;
                r.address[15] = 1;
            } else {
                r.family = af_inet;
                r.address = {127,0,0,1};
            }
            return {r};
        }
        addrinfo hints{};
        hints.ai_family = q.family == af_inet ? AF_INET : q.family == af_inet6 ? AF_INET6 : AF_UNSPEC;
        hints.ai_socktype = q.socktype == 1 ? SOCK_STREAM : q.socktype == 2 ? SOCK_DGRAM : 0;
        if (q.flags & 2) hints.ai_flags |= AI_CANONNAME;
        if (q.flags & 0x400) hints.ai_flags |= AI_ADDRCONFIG;
        if (q.flags & 0x800) hints.ai_flags |= AI_V4MAPPED;
        if (q.flags & 0x100) hints.ai_flags |= AI_ALL;
        addrinfo* list = nullptr;
        const int error = ::getaddrinfo(name.c_str(),nullptr,&hints,&list);
        if (error) throw Failure{unsigned(eai_to_wsa(error))};
        for (auto* a = list; a; a = a->ai_next) {
            if (a->ai_canonname && canonical.empty()) canonical = a->ai_canonname;
            Resolved r;
            if (a->ai_family == AF_INET) {
                r.family = af_inet;
                std::memcpy(r.address.data(),&reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr,4);
            } else if (a->ai_family == AF_INET6) {
                const auto* in = reinterpret_cast<sockaddr_in6*>(a->ai_addr);
                r.family = af_inet6;
                std::memcpy(r.address.data(),&in->sin6_addr,16);
                r.scope = in->sin6_scope_id;
            } else continue;
            const bool duplicate = std::any_of(result.begin(),result.end(),[&](const Resolved& x) {
                return x.family == r.family && x.address == r.address && x.scope == r.scope;
            });
            if (!duplicate) result.push_back(r);
        }
        ::freeaddrinfo(list);
        if (result.empty()) throw Failure{wsa_host_not_found};
        if (canonical.empty()) canonical = name;
        return result;
    }

    Word service_port(const std::optional<std::string>& service, const Query& q) {
        if (!service || service->empty()) return 0;
        if (auto port = numeric_port(*service)) return *port;
        if (q.flags & 8) throw Failure{wsa_type_not_found}; // AI_NUMERICSERV
        const Name protocol = q.socktype == 2 || q.protocol == 17 ? "udp" : q.socktype == 1 || q.protocol == 6 ? "tcp" : "";
        const auto* s = find_service(*service,protocol);
        if (!s && protocol.empty()) s = find_service(*service,"");
        if (!s) throw Failure{wsa_type_not_found};
        return s->port;
    }

    Va getaddrinfo(Call& c, bool wide) {
        const auto node_ptr = c.arg(0), service_ptr = c.arg(1), hints_ptr = c.arg(2), result_ptr = c.arg(3);
        if (!result_ptr) throw Failure{wsa_invalid};
        c.memory.write<Va>(result_ptr,0);
        std::optional<std::string> node, service;
        if (node_ptr) node = text(c,node_ptr,wide);
        if (service_ptr) service = text(c,service_ptr,wide);
        if (!node && !service) throw Failure{wsa_host_not_found};
        Query q;
        if (hints_ptr) {
            q.flags = c.memory.read<Int>(hints_ptr);
            q.family = Word(c.memory.read<Int>(hints_ptr + 4));
            q.socktype = c.memory.read<Int>(hints_ptr + 8);
            q.protocol = c.memory.read<Int>(hints_ptr + 12);
            // Hints must have zero length, canonical name, address and next.
            if (c.memory.read<Va>(hints_ptr + 16) || c.memory.read<Va>(hints_ptr + 24) ||
                c.memory.read<Va>(hints_ptr + 32) || c.memory.read<Va>(hints_ptr + 40)) throw Failure{wsa_invalid};
        }
        if (q.family != af_unspec && q.family != af_inet && q.family != af_inet6) throw Failure{wsa_no_family};
        if (q.socktype < 0 || q.socktype > 5) throw Failure{wsa_no_type};
        if ((q.flags & 2) && !node) throw Failure{wsa_invalid}; // AI_CANONNAME needs a name
        if (node && node->empty() && !service) throw Failure{wsa_host_not_found};
        if (node && node->empty()) node.reset(); // "" behaves like the local host
        const auto port = service_port(service,q);
        std::string canonical;
        const auto addresses = lookup(node,q,canonical);
        return build(c,addresses,q,port,(q.flags & 2) ? canonical : std::string(),wide,result_ptr);
    }

    // One guest block: the nodes, then their addresses, then the canonical
    // name. freeaddrinfo releases the block through its first node.
    Va build(Call& c, const std::vector<Resolved>& addresses, const Query& q, Word port,
             const std::string& canonical, bool wide, Va result_ptr) {
        constexpr std::size_t node_size = 48;
        std::size_t size = addresses.size() * node_size;
        std::vector<std::size_t> offsets;
        for (const auto& a : addresses) {
            offsets.push_back(size);
            size += 32; // room for either address, 8-byte aligned
            (void)a;
        }
        const auto name_offset = size;
        std::u16string wide_name;
        if (!canonical.empty()) {
            if (wide) {
                wide_name = utf16(canonical);
                size += 2 * (wide_name.size() + 1);
            } else size += canonical.size() + 1;
        }
        const auto block = vm.allocate(size,true);
        if (!block) throw Failure{wsa_not_enough_memory};
        std::vector<std::byte> bytes(size);
        for (std::size_t i = 0; i < addresses.size(); ++i) {
            const auto address = sockaddr_bytes(addresses[i],port);
            auto* node = bytes.data() + i * node_size;
            const Int fields[]{0,Int(addresses[i].family),q.socktype,q.protocol};
            std::memcpy(node,fields,sizeof fields);
            const Va length = address.size();
            std::memcpy(node + 16,&length,8);
            const Va name = (i == 0 && !canonical.empty()) ? block + name_offset : 0;
            std::memcpy(node + 24,&name,8);
            const Va where = block + offsets[i];
            std::memcpy(node + 32,&where,8);
            const Va next = i + 1 < addresses.size() ? block + (i + 1) * node_size : 0;
            std::memcpy(node + 40,&next,8);
            std::memcpy(bytes.data() + offsets[i],address.data(),address.size());
        }
        if (!canonical.empty()) {
            if (wide) std::memcpy(bytes.data() + name_offset,wide_name.data(),2 * wide_name.size());
            else std::memcpy(bytes.data() + name_offset,canonical.data(),canonical.size());
        }
        c.memory.write(block,bytes.data(),bytes.size());
        c.memory.write<Va>(result_ptr,block);
        return 0;
    }

    Va getnameinfo(Call& c, bool wide) {
        const auto address = c.arg(0);
        const auto length = Int(c.arg(1));
        const auto host = c.arg(2), service = c.arg(4);
        const auto host_size = Dword(c.arg(3)), service_size = Dword(c.arg(5));
        const auto flags = Int(c.arg(6));
        if (!address) throw Failure{wsa_fault};
        if (!host && !service) throw Failure{wsa_host_not_found};
        HostAddress parsed;
        if (const auto error = read_address(c.memory,address,length,parsed)) {
            throw Failure{error == wsa_fault ? wsa_fault : wsa_no_family};
        }
        const auto* sa = parsed.get();
        const auto port = ntohs(sa->sa_family == AF_INET ? reinterpret_cast<const sockaddr_in*>(sa)->sin_port
                                                         : reinterpret_cast<const sockaddr_in6*>(sa)->sin6_port);
        std::string host_text, service_text;
        if (host) {
            std::string numeric;
            bool loopback = false;
            if (sa->sa_family == AF_INET) {
                const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
                numeric = format_ipv4(reinterpret_cast<const std::uint8_t*>(&in->sin_addr));
                loopback = (ntohl(in->sin_addr.s_addr) >> 24) == 127;
            } else {
                const auto* in = reinterpret_cast<const sockaddr_in6*>(sa);
                numeric = format_ipv6(reinterpret_cast<const std::uint8_t*>(&in->sin6_addr));
                if (in->sin6_scope_id) numeric += "%" + std::to_string(in->sin6_scope_id);
                loopback = IN6_IS_ADDR_LOOPBACK(&in->sin6_addr);
            }
            if (flags & 2) host_text = numeric;                       // NI_NUMERICHOST
            else if (network == Network::Host && !loopback) {
                char name[NI_MAXHOST];
                const int error = ::getnameinfo(sa,parsed.size,name,sizeof name,nullptr,0,
                                                (flags & 4) ? NI_NAMEREQD : 0);
                if (error) throw Failure{unsigned(eai_to_wsa(error))};
                host_text = name;
                if (flags & 1) host_text = host_text.substr(0,host_text.find('.')); // NI_NOFQDN
            } else if (loopback) host_text = std::string(guest_host_name);
            else if (flags & 4) throw Failure{wsa_host_not_found};     // NI_NAMEREQD
            else host_text = numeric;
        }
        if (service) {
            const auto* s = (flags & 8) ? nullptr : find_port(port,(flags & 0x10) ? "udp" : "tcp");
            service_text = s ? std::string(s->name) : std::to_string(port);
        }
        auto put = [&](Va to, Dword capacity, const std::string& value) {
            if (!to) return;
            if (wide) {
                const auto w = utf16(value);
                if (capacity < w.size() + 1) throw Failure{wsa_fault};
                c.memory.write(to,w.c_str(),2 * (w.size() + 1));
            } else {
                if (capacity < value.size() + 1) throw Failure{wsa_fault};
                c.memory.write(to,value.c_str(),value.size() + 1);
            }
        };
        put(host,host_size,host_text);
        put(service,service_size,service_text);
        return 0;
    }

    // ---- Winsock 1.1 database functions -----------------------------------

    // HOSTENT: h_name, h_aliases, h_addrtype, h_length, h_addr_list.
    Va hostent(Call& c, const std::string& name, const std::vector<Resolved>& addresses) {
        constexpr std::size_t size = 2048;
        const auto base = area(c,0,size);
        std::vector<std::byte> bytes(size);
        const auto count = std::min<std::size_t>(addresses.size(),35);
        // Layout: header (32), aliases (8), list (8*(count+1)), addresses, name.
        std::size_t offset = 32;
        const Va aliases = base + offset;
        offset += 8;
        const Va list = base + offset;
        offset += 8 * (count + 1);
        std::vector<Va> pointers;
        for (std::size_t i = 0; i < count; ++i) {
            std::memcpy(bytes.data() + offset,addresses[i].address.data(),4);
            pointers.push_back(base + offset);
            offset += 4;
        }
        pointers.push_back(0);
        std::memcpy(bytes.data() + (list - base),pointers.data(),8 * pointers.size());
        const auto stored = name.substr(0,std::min<std::size_t>(name.size(),size - offset - 1));
        const Va name_at = base + offset;
        std::memcpy(bytes.data() + offset,stored.data(),stored.size());
        std::memcpy(bytes.data(),&name_at,8);
        std::memcpy(bytes.data() + 8,&aliases,8);
        const std::int16_t type = 2, length = 4;
        std::memcpy(bytes.data() + 16,&type,2);
        std::memcpy(bytes.data() + 18,&length,2);
        std::memcpy(bytes.data() + 24,&list,8);
        c.memory.write(base,bytes.data(),bytes.size());
        return base;
    }

    Va gethostbyname(Call& c) {
        std::string name = c.arg(0) ? c.narrow(c.arg(0),1024) : std::string();
        if (name.empty()) name = std::string(guest_host_name);
        Query q;
        q.family = af_inet;
        std::string canonical;
        // Winsock 1.1 also accepts a dotted address and returns it.
        std::array<std::uint8_t,4> v4;
        if (parse_ipv4_classic(name,v4)) {
            Resolved r;
            r.family = af_inet;
            std::copy(v4.begin(),v4.end(),r.address.begin());
            return hostent(c,name,{r});
        }
        q.flags = 2;
        const auto addresses = lookup(name,q,canonical);
        return hostent(c,canonical.empty() ? name : canonical,addresses);
    }

    Va gethostbyaddr(Call& c) {
        const auto address = c.arg(0);
        const auto length = Int(c.arg(1)), type = Int(c.arg(2));
        if (!address) throw Failure{wsa_fault};
        if (type != 2) throw Failure{wsa_no_family};
        if (length < 4) throw Failure{wsa_fault};
        Resolved r;
        r.family = af_inet;
        c.memory.read(address,r.address.data(),4);
        std::string name;
        if (r.address[0] == 127) name = std::string(guest_host_name);
        else if (network == Network::Host) {
            sockaddr_in in{};
            in.sin_len = sizeof in;
            in.sin_family = AF_INET;
            std::memcpy(&in.sin_addr,r.address.data(),4);
            char host[NI_MAXHOST];
            const int error = ::getnameinfo(reinterpret_cast<sockaddr*>(&in),sizeof in,host,sizeof host,
                                            nullptr,0,NI_NAMEREQD);
            if (error) throw Failure{unsigned(eai_to_wsa(error))};
            name = host;
        } else throw Failure{wsa_host_not_found};
        return hostent(c,name,{r});
    }

    // SERVENT (Win64): s_name, s_aliases, s_proto, s_port.
    Va servent(Call& c, const Service& s) {
        constexpr std::size_t size = 128;
        const auto base = area(c,1,size);
        std::vector<std::byte> bytes(size);
        std::size_t offset = 32;
        auto put_text = [&](Name text) {
            const Va at = base + offset;
            std::memcpy(bytes.data() + offset,text.data(),text.size());
            offset += text.size() + 1;
            return at;
        };
        const Va name = put_text(s.name);
        const Va protocol = put_text(s.protocol);
        offset = (offset + 7) & ~std::size_t{7};
        const Va aliases = base + offset;
        Va alias = 0;
        offset += 16;
        if (!s.alias.empty()) {
            alias = put_text(s.alias);
            std::memcpy(bytes.data() + (aliases - base),&alias,8);
        }
        std::memcpy(bytes.data(),&name,8);
        std::memcpy(bytes.data() + 8,&aliases,8);
        std::memcpy(bytes.data() + 16,&protocol,8);
        const Word port = htons(s.port);
        std::memcpy(bytes.data() + 24,&port,2);
        c.memory.write(base,bytes.data(),bytes.size());
        return base;
    }

    // PROTOENT: p_name, p_aliases, p_proto.
    Va protoent(Call& c, const Protocol& p) {
        constexpr std::size_t size = 96;
        const auto base = area(c,2,size);
        std::vector<std::byte> bytes(size);
        const Va name = base + 24, alias = base + 48, aliases = base + 72;
        std::memcpy(bytes.data() + 24,p.name.data(),p.name.size());
        std::memcpy(bytes.data() + 48,p.alias.data(),p.alias.size());
        std::memcpy(bytes.data() + 72,&alias,8);
        std::memcpy(bytes.data(),&name,8);
        std::memcpy(bytes.data() + 8,&aliases,8);
        const std::int16_t number = std::int16_t(p.number);
        std::memcpy(bytes.data() + 16,&number,2);
        c.memory.write(base,bytes.data(),bytes.size());
        return base;
    }

    // ---- address strings ---------------------------------------------------

    std::string address_text(const HostAddress& a, bool with_port) {
        const auto* sa = a.get();
        if (sa->sa_family == AF_INET) {
            const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
            auto text = format_ipv4(reinterpret_cast<const std::uint8_t*>(&in->sin_addr));
            if (with_port && in->sin_port) text += ":" + std::to_string(ntohs(in->sin_port));
            return text;
        }
        const auto* in = reinterpret_cast<const sockaddr_in6*>(sa);
        auto text = format_ipv6(reinterpret_cast<const std::uint8_t*>(&in->sin6_addr));
        if (in->sin6_scope_id) text += "%" + std::to_string(in->sin6_scope_id);
        if (with_port && in->sin6_port) text = "[" + text + "]:" + std::to_string(ntohs(in->sin6_port));
        return text;
    }

    Va address_to_string(Call& c, bool wide) {
        const auto address = c.arg(0);
        const auto length = Int(c.arg(1));
        const auto output = c.arg(3), size_ptr = c.arg(4);
        if (!size_ptr) throw Failure{wsa_fault};
        HostAddress parsed;
        if (const auto error = read_address(c.memory,address,length,parsed))
            throw Failure{error == wsa_no_family ? wsa_invalid : error};
        const auto value = address_text(parsed,true);
        const auto units = wide ? utf16(value).size() + 1 : value.size() + 1;
        const auto capacity = c.memory.read<Dword>(size_ptr);
        c.memory.write<Dword>(size_ptr,Dword(units));
        if (!output || capacity < units) throw Failure{wsa_fault};
        if (wide) {
            const auto w = utf16(value);
            c.memory.write(output,w.c_str(),2 * units);
        } else c.memory.write(output,value.c_str(),units);
        return 0;
    }

    Va string_to_address(Call& c, bool wide) {
        const auto family = Word(c.arg(1));
        const auto output = c.arg(3), size_ptr = c.arg(4);
        if (!c.arg(0) || !size_ptr) throw Failure{wsa_fault};
        const auto value = text(c,c.arg(0),wide);
        std::string host = value;
        std::optional<Word> port = 0;
        Resolved r;
        bool ok = false;
        if (family == af_inet) {
            const auto colon = value.find(':');
            if (colon != value.npos) {
                host = value.substr(0,colon);
                port = numeric_port(Name(value).substr(colon + 1));
            }
            std::array<std::uint8_t,4> v4;
            if (port && parse_ipv4_classic(host,v4)) {
                r.family = af_inet;
                std::copy(v4.begin(),v4.end(),r.address.begin());
                ok = true;
            }
        } else if (family == af_inet6) {
            if (!value.empty() && value.front() == '[') {
                const auto close = value.find(']');
                if (close != value.npos) {
                    host = value.substr(1,close - 1);
                    const auto rest = Name(value).substr(close + 1);
                    if (!rest.empty()) port = rest.front() == ':' ? numeric_port(rest.substr(1)) : std::nullopt;
                } else port.reset();
            }
            if (port) {
                if (auto numeric = numeric_host(host); numeric && numeric->family == af_inet6) {
                    r = *numeric;
                    ok = true;
                }
            }
        } else throw Failure{wsa_no_family};
        if (!ok) throw Failure{wsa_invalid};
        const auto bytes = sockaddr_bytes(r,*port);
        const auto capacity = c.memory.read<Int>(size_ptr);
        c.memory.write<Int>(size_ptr,Int(bytes.size()));
        if (!output || capacity < Int(bytes.size())) throw Failure{wsa_fault};
        c.memory.write(output,bytes.data(),bytes.size());
        return 0;
    }

    Va inet_pton(Call& c, bool wide) {
        const auto family = Int(c.arg(0));
        if (!c.arg(1) || !c.arg(2)) throw Failure{wsa_fault};
        const auto value = text(c,c.arg(1),wide);
        if (family == af_inet) {
            std::array<std::uint8_t,4> v4;
            if (!parse_ipv4(value,v4)) return 0;
            c.memory.write(c.arg(2),v4.data(),4);
            return 1;
        }
        if (family == af_inet6) {
            std::array<std::uint8_t,16> v6;
            if (!parse_ipv6(value,v6)) return 0;
            c.memory.write(c.arg(2),v6.data(),16);
            return 1;
        }
        throw Failure{wsa_no_family};
    }

    Va inet_ntop(Call& c, bool wide) {
        const auto family = Int(c.arg(0));
        const auto source = c.arg(1), output = c.arg(2);
        const auto capacity = c.arg(3);
        if (!source) throw Failure{wsa_fault};
        std::string value;
        if (family == af_inet) {
            std::array<std::uint8_t,4> v4;
            c.memory.read(source,v4.data(),4);
            value = format_ipv4(v4.data());
        } else if (family == af_inet6) {
            std::array<std::uint8_t,16> v6;
            c.memory.read(source,v6.data(),16);
            value = format_ipv6(v6.data());
        } else throw Failure{wsa_no_family};
        if (!output || capacity < value.size() + 1) throw Failure{wsa_invalid_parameter};
        if (wide) {
            const auto w = utf16(value);
            c.memory.write(output,w.c_str(),2 * (w.size() + 1));
        } else c.memory.write(output,value.c_str(),value.size() + 1);
        return output;
    }

    Va dispatch(Name name, Call& c) {
        if (name == "getaddrinfo" || name == "GetAddrInfoW" || name == "GetAddrInfoA")
            return getaddrinfo(c,name == "GetAddrInfoW");
        if (name == "freeaddrinfo" || name == "FreeAddrInfoW" || name == "FreeAddrInfoA") {
            if (c.arg(0)) vm.release(c.arg(0));
            return 0;
        }
        if (name == "getnameinfo" || name == "GetNameInfoW" || name == "GetNameInfoA")
            return getnameinfo(c,name == "GetNameInfoW");
        if (name == "gethostbyname") return gethostbyname(c);
        if (name == "gethostbyaddr") return gethostbyaddr(c);
        if (name == "getservbyname") {
            if (!c.arg(0)) throw Failure{wsa_fault};
            const auto service = c.narrow(c.arg(0),256);
            const auto protocol = c.arg(1) ? c.narrow(c.arg(1),64) : std::string();
            const auto* s = find_service(service,protocol);
            if (!s) throw Failure{wsa_no_data};
            return servent(c,*s);
        }
        if (name == "getservbyport") {
            const auto port = ntohs(Word(c.arg(0)));
            const auto protocol = c.arg(1) ? c.narrow(c.arg(1),64) : std::string();
            const auto* s = find_port(port,protocol);
            if (!s) throw Failure{wsa_no_data};
            return servent(c,*s);
        }
        if (name == "getprotobyname") {
            if (!c.arg(0)) throw Failure{wsa_fault};
            const auto value = c.narrow(c.arg(0),256);
            for (const auto& p : protocols)
                if (same(p.name,value) || same(p.alias,value)) return protoent(c,p);
            throw Failure{wsa_no_data};
        }
        if (name == "getprotobynumber") {
            const auto number = Int(c.arg(0));
            for (const auto& p : protocols)
                if (p.number == number) return protoent(c,p);
            throw Failure{wsa_no_data};
        }
        if (name == "inet_pton" || name == "InetPtonA" || name == "InetPtonW") return inet_pton(c,name == "InetPtonW");
        if (name == "inet_ntop" || name == "InetNtopA" || name == "InetNtopW") return inet_ntop(c,name == "InetNtopW");
        if (name == "inet_addr") {
            if (!c.arg(0)) return 0xffffffffu;
            std::array<std::uint8_t,4> v4;
            const auto value = c.narrow(c.arg(0),256);
            if (!parse_ipv4_classic(value,v4)) return 0xffffffffu; // INADDR_NONE
            Dword result;
            std::memcpy(&result,v4.data(),4);
            return result;
        }
        if (name == "inet_ntoa") {
            const auto value = Dword(c.arg(0));
            std::array<std::uint8_t,4> v4;
            std::memcpy(v4.data(),&value,4);
            const auto text = format_ipv4(v4.data());
            const auto base = area(c,3,32);
            c.memory.write(base,text.c_str(),text.size() + 1);
            return base;
        }
        if (name == "WSAAddressToStringA" || name == "WSAAddressToStringW")
            return address_to_string(c,name.back() == 'W');
        if (name == "WSAStringToAddressA" || name == "WSAStringToAddressW")
            return string_to_address(c,name.back() == 'W');
        if (name == "WSAHtonl" || name == "WSANtohl" || name == "WSAHtons" || name == "WSANtohs") {
            if (!c.arg(2)) throw Failure{wsa_fault};
            if (name.ends_with('l')) c.memory.write<Dword>(c.arg(2),__builtin_bswap32(Dword(c.arg(1))));
            else c.memory.write<Word>(c.arg(2),__builtin_bswap16(Word(c.arg(1))));
            return 0;
        }
        throw Failure{wsa_unsupported};
    }
};

Resolver::Resolver(VirtualMemory& vm, Network network) : impl_(std::make_unique<Impl>(vm,network)) {}
Resolver::~Resolver() = default;

bool Resolver::supports(Name name) {
    constexpr Name names[]{"getaddrinfo","GetAddrInfoW","GetAddrInfoA","freeaddrinfo","FreeAddrInfoW",
        "FreeAddrInfoA","getnameinfo","GetNameInfoW","GetNameInfoA","gethostbyname","gethostbyaddr",
        "getservbyname","getservbyport","getprotobyname","getprotobynumber","inet_pton","inet_ntop",
        "InetPtonW","InetNtopW","InetPtonA","InetNtopA","inet_addr","inet_ntoa","WSAAddressToStringA",
        "WSAAddressToStringW","WSAStringToAddressA","WSAStringToAddressW","WSAHtonl","WSAHtons",
        "WSANtohl","WSANtohs"};
    return std::ranges::find(names,name) != std::end(names);
}

bool Resolver::needs_startup(Name name) {
    return name.starts_with("get") || name.starts_with("Get") || name.starts_with("WSA");
}

bool Resolver::slow(Name name) {
    return name == "getaddrinfo" || name == "GetAddrInfoW" || name == "GetAddrInfoA" || name == "getnameinfo" ||
           name == "GetNameInfoW" || name == "GetNameInfoA" || name == "gethostbyname" || name == "gethostbyaddr";
}

std::optional<Va> Resolver::dispatch(Name name, Call& c) {
    if (!supports(name)) return std::nullopt;
    try {
        return impl_->dispatch(name,c);
    } catch (Failure f) {
        c.error(f.code);
        // The getaddrinfo family returns the error; others use their own
        // failure values and WSAGetLastError.
        if (name.find("addrinfo") != name.npos || name.find("AddrInfo") != name.npos ||
            name.find("nameinfo") != name.npos || name.find("NameInfo") != name.npos) return f.code;
        if (name == "inet_pton" || name.starts_with("InetPton")) return 0xffffffffu; // -1
        if (name.starts_with("WSAAddressTo") || name.starts_with("WSAStringTo") || name.starts_with("WSAH") ||
            name.starts_with("WSAN")) return 0xffffffffu;
        return 0;
    } catch (const MemoryFault&) {
        c.error(wsa_fault);
        if (name.find("addrinfo") != name.npos || name.find("AddrInfo") != name.npos ||
            name.find("nameinfo") != name.npos || name.find("NameInfo") != name.npos) return wsa_fault;
        if (name.starts_with("WSA") || name == "inet_pton" || name.starts_with("InetPton")) return 0xffffffffu;
        return 0;
    } catch (const FileError&) {
        c.error(wsa_invalid);
        return name.find("ddrInfo") != name.npos || name.find("ddrinfo") != name.npos ? wsa_invalid : 0;
    } catch (const std::runtime_error&) {
        c.error(wsa_fault);
        return name.find("ddrInfo") != name.npos || name.find("ddrinfo") != name.npos ? wsa_fault : 0;
    }
}

} // namespace transmute::win64
