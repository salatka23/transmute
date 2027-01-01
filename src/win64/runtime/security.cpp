// Security identifiers, ACLs, security descriptors and account lookup
// (advapi32), following the Microsoft Learn reference and [MS-DTYP].
// The guest has one interactive account, TRANSMUTE\Transmute. Descriptors
// are kept per guest file path for this process so a later query sees
// what an earlier one stored. They never change host permissions: the
// prefix belongs to the macOS user, who is also the guest's only account.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/sids.hpp"
#include "win64/gui/message_acp.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Text = std::u16string;
using Bytes = std::vector<std::uint8_t>;

struct Fail { unsigned code; };

constexpr Name security_names[]{
    "CopySid","IsWellKnownSid","CreateWellKnownSid","GetSidIdentifierAuthority","GetSidLengthRequired",
    "InitializeSid","EqualPrefixSid","ConvertSidToStringSidW","ConvertSidToStringSidA",
    "ConvertStringSidToSidW","ConvertStringSidToSidA",
    "LookupAccountSidW","LookupAccountSidA","LookupAccountNameW","LookupAccountNameA",
    "InitializeAcl","IsValidAcl","GetAclInformation","GetAce","AddAce","DeleteAce",
    "AddAccessAllowedAce","AddAccessAllowedAceEx","AddAccessDeniedAce","AddAccessDeniedAceEx",
    "SetEntriesInAclW","SetEntriesInAclA",
    "GetSecurityDescriptorOwner","SetSecurityDescriptorOwner","GetSecurityDescriptorGroup",
    "SetSecurityDescriptorGroup","GetSecurityDescriptorSacl","GetSecurityDescriptorLength",
    "IsValidSecurityDescriptor","MakeSelfRelativeSD",
    "GetNamedSecurityInfoW","GetNamedSecurityInfoA","SetNamedSecurityInfoW","SetNamedSecurityInfoA",
    "GetSecurityInfo","SetSecurityInfo","GetFileSecurityW","GetFileSecurityA",
    "SetFileSecurityW","SetFileSecurityA",
    "ConvertStringSecurityDescriptorToSecurityDescriptorW",
    "ConvertStringSecurityDescriptorToSecurityDescriptorA",
    "ConvertSecurityDescriptorToStringSecurityDescriptorW",
    "ConvertSecurityDescriptorToStringSecurityDescriptorA","OpenProcessToken",
    "BuildTrusteeWithSidW","BuildTrusteeWithSidA","BuildTrusteeWithNameW","BuildTrusteeWithNameA",
    "GetTrusteeFormW","GetTrusteeFormA","GetTrusteeTypeW","GetTrusteeTypeA",
    "GetTrusteeNameW","GetTrusteeNameA",
};

// Functions that return a Win32 error code instead of BOOL + last error.
bool returns_status(Name name) {
    return name.starts_with("SetEntriesInAcl") || name.find("SecurityInfo") != Name::npos;
}

struct Known {
    int type; // WELL_KNOWN_SID_TYPE, or -1 when CreateWellKnownSid cannot build it
    std::uint8_t authority;
    std::array<std::uint32_t,2> sub;
    std::uint8_t count;
    const char16_t* name;
    const char16_t* domain;
    unsigned use; // SID_NAME_USE
    const char16_t* alias; // SDDL abbreviation
};

constexpr Known known[]{
    {0,0,{0},1,u"NULL SID",u"",5,nullptr},
    {1,1,{0},1,u"Everyone",u"",5,u"WD"},
    {2,2,{0},1,u"LOCAL",u"",5,nullptr},
    {3,3,{0},1,u"CREATOR OWNER",u"",5,u"CO"},
    {4,3,{1},1,u"CREATOR GROUP",u"",5,u"CG"},
    {-1,3,{4},1,u"OWNER RIGHTS",u"",5,u"OW"},
    {9,5,{2},1,u"NETWORK",u"NT AUTHORITY",5,u"NU"},
    {10,5,{3},1,u"BATCH",u"NT AUTHORITY",5,nullptr},
    {11,5,{4},1,u"INTERACTIVE",u"NT AUTHORITY",5,u"IU"},
    {12,5,{6},1,u"SERVICE",u"NT AUTHORITY",5,u"SU"},
    {13,5,{7},1,u"ANONYMOUS LOGON",u"NT AUTHORITY",5,u"AN"},
    {16,5,{10},1,u"SELF",u"NT AUTHORITY",5,u"PS"},
    {17,5,{11},1,u"Authenticated Users",u"NT AUTHORITY",5,u"AU"},
    {18,5,{12},1,u"RESTRICTED",u"NT AUTHORITY",5,u"RC"},
    {22,5,{18},1,u"SYSTEM",u"NT AUTHORITY",5,u"SY"},
    {23,5,{19},1,u"LOCAL SERVICE",u"NT AUTHORITY",5,u"LS"},
    {24,5,{20},1,u"NETWORK SERVICE",u"NT AUTHORITY",5,u"NS"},
    {25,5,{32},1,u"BUILTIN",u"BUILTIN",3,nullptr},
    {26,5,{32,544},2,u"Administrators",u"BUILTIN",4,u"BA"},
    {27,5,{32,545},2,u"Users",u"BUILTIN",4,u"BU"},
    {28,5,{32,546},2,u"Guests",u"BUILTIN",4,u"BG"},
    {29,5,{32,547},2,u"Power Users",u"BUILTIN",4,u"PU"},
    {66,16,{4096},1,u"Low Mandatory Level",u"Mandatory Label",10,u"LW"},
    {67,16,{8192},1,u"Medium Mandatory Level",u"Mandatory Label",10,u"ME"},
    {68,16,{12288},1,u"High Mandatory Level",u"Mandatory Label",10,u"HI"},
    {69,16,{16384},1,u"System Mandatory Level",u"Mandatory Label",10,u"SI"},
};

Bytes make_sid(std::uint8_t authority, std::span<const std::uint32_t> sub) {
    Bytes sid{1,static_cast<std::uint8_t>(sub.size()),0,0,0,0,0,authority};
    for (auto value : sub)
        for (unsigned b = 0; b < 4; ++b) sid.push_back(static_cast<std::uint8_t>(value >> (8*b)));
    return sid;
}
Bytes make_sid(const Known& k) { return make_sid(k.authority,std::span(k.sub.data(),k.count)); }
Bytes known_sid(int type) {
    return make_sid(*std::ranges::find_if(known,[&](const Known& k) { return k.type == type; }));
}
const Bytes& user_sid() { static const Bytes sid(sids::user.begin(),sids::user.end()); return sid; }
const Bytes& none_sid() { static const Bytes sid(sids::none.begin(),sids::none.end()); return sid; }
Bytes machine_sid() {
    const std::array<std::uint32_t,4> sub{21,sids::machine[0],sids::machine[1],sids::machine[2]};
    return make_sid(5,sub);
}

Bytes read_sid(Memory& m, Va address) {
    if (!address || m.read<std::uint8_t>(address) != 1) throw Fail{1337};
    const auto count = m.read<std::uint8_t>(address+1);
    if (count > 15) throw Fail{1337};
    Bytes sid(8+4*count);
    m.read(address,sid.data(),sid.size());
    return sid;
}

std::uint32_t sub_authority(const Bytes& sid, unsigned i) {
    std::uint32_t v;
    std::memcpy(&v,sid.data()+8+4*i,4);
    return v;
}

Text lower(Text text) {
    for (auto& c : text) if (c >= u'A' && c <= u'Z') c += 32;
    return text;
}

Text decimal(std::uint64_t value) {
    std::string s = std::to_string(value);
    return Text(s.begin(),s.end());
}

Text sid_string(const Bytes& sid) {
    std::uint64_t authority = 0;
    for (unsigned i = 2; i < 8; ++i) authority = authority*256+sid[i];
    Text text = u"S-1-";
    if (authority >> 32) {
        static constexpr char hex[] = "0123456789ABCDEF";
        text += u"0x";
        for (unsigned i = 2; i < 8; ++i) { text += char16_t(hex[sid[i]>>4]); text += char16_t(hex[sid[i]&15]); }
    } else text += decimal(authority);
    for (unsigned i = 0; i < sid[1]; ++i) text += u"-" + decimal(sub_authority(sid,i));
    return text;
}

std::optional<std::uint64_t> number(std::u16string_view text) {
    if (text.empty() || text.size() > 20) return std::nullopt;
    std::uint64_t value = 0;
    for (auto c : text) {
        if (c < u'0' || c > u'9') return std::nullopt;
        value = value*10+(c-u'0');
    }
    return value;
}

std::optional<Bytes> parse_sid(std::u16string_view text) {
    if (text.size() == 2) {
        Text upper(text);
        for (auto& c : upper) if (c >= u'a' && c <= u'z') c -= 32;
        for (const auto& k : known) if (k.alias && upper == k.alias) return make_sid(k);
        return std::nullopt;
    }
    if (text.size() < 5 || (text[0] != u'S' && text[0] != u's') || text.substr(1,3) != u"-1-") return std::nullopt;
    std::vector<std::u16string_view> parts;
    for (std::size_t start = 4;;) {
        const auto dash = text.find(u'-',start);
        parts.push_back(text.substr(start,dash == Text::npos ? Text::npos : dash-start));
        if (dash == Text::npos) break;
        start = dash+1;
    }
    const auto authority = number(parts[0]);
    if (!authority || *authority >= (1ull<<48) || parts.size() > 16) return std::nullopt;
    std::vector<std::uint32_t> sub;
    for (std::size_t i = 1; i < parts.size(); ++i) {
        const auto v = number(parts[i]);
        if (!v || *v > 0xffffffffu) return std::nullopt;
        sub.push_back(static_cast<std::uint32_t>(*v));
    }
    auto sid = make_sid(0,sub);
    for (unsigned i = 0; i < 6; ++i) sid[2+i] = static_cast<std::uint8_t>(*authority >> (8*(5-i)));
    return sid;
}

struct Account { Text name, domain; unsigned use; };

std::optional<Account> account_of(const Bytes& sid) {
    if (sid == user_sid()) return Account{u"Transmute",u"TRANSMUTE",1};
    if (sid == none_sid()) return Account{u"None",u"TRANSMUTE",2};
    if (sid == machine_sid()) return Account{u"TRANSMUTE",u"TRANSMUTE",3};
    for (const auto& k : known) if (make_sid(k) == sid) return Account{k.name,k.domain,k.use};
    return std::nullopt;
}

std::optional<std::pair<Bytes,Account>> account_named(Text name) {
    Text domain;
    if (const auto slash = name.find(u'\\'); slash != Text::npos) {
        domain = lower(name.substr(0,slash));
        name = name.substr(slash+1);
    }
    const auto wanted = lower(name);
    auto matches = [&](const Account& a) {
        if (!domain.empty() && lower(a.domain) != domain) return false;
        auto known_as = lower(a.name);
        if (known_as == wanted) return true;
        // Service accounts are also written without the space, as in
        // "NT AUTHORITY\\LocalService".
        if (!known_as.ends_with(u" service")) return false;
        std::erase(known_as,u' ');
        return known_as == wanted;
    };
    std::vector<Bytes> candidates{user_sid(),none_sid(),machine_sid()};
    for (const auto& k : known) candidates.push_back(make_sid(k));
    for (const auto& sid : candidates)
        if (auto a = account_of(sid); a && matches(*a)) return std::pair{sid,*a};
    return std::nullopt;
}

// ACL: {revision u8, sbz u8, size u16, count u16, sbz u16}, then ACEs of
// {type u8, flags u8, size u16, body}. Allowed/denied bodies are mask + SID.
struct Ace { std::uint8_t type, flags; std::uint32_t mask; Bytes sid; Bytes raw; };

std::vector<Ace> parse_acl(const Bytes& acl) {
    if (acl.size() < 8) throw Fail{1336};
    std::uint16_t count;
    std::memcpy(&count,acl.data()+4,2);
    std::vector<Ace> aces;
    std::size_t at = 8;
    for (unsigned i = 0; i < count; ++i) {
        if (at+4 > acl.size()) throw Fail{1336};
        std::uint16_t size;
        std::memcpy(&size,acl.data()+at+2,2);
        if (size < 4 || at+size > acl.size()) throw Fail{1336};
        Ace ace{acl[at],acl[at+1],0,{},Bytes(acl.begin()+at,acl.begin()+at+size)};
        if (ace.type <= 1 && size >= 16) {
            std::memcpy(&ace.mask,acl.data()+at+4,4);
            const auto subs = acl[at+9];
            if (8u+8u+4u*subs <= size) ace.sid.assign(acl.begin()+at+8,acl.begin()+at+16+4*subs);
        }
        aces.push_back(std::move(ace));
        at += size;
    }
    return aces;
}

Bytes read_acl(Memory& m, Va address) {
    if (!address) throw Fail{87};
    const auto revision = m.read<std::uint8_t>(address);
    const auto size = m.read<std::uint16_t>(address+2);
    if (revision < 2 || revision > 4 || size < 8) throw Fail{1336};
    Bytes acl(size);
    m.read(address,acl.data(),size);
    parse_acl(acl);
    return acl;
}

Bytes ace_bytes(std::uint8_t type, std::uint8_t flags, std::uint32_t mask, const Bytes& sid) {
    const auto size = static_cast<std::uint16_t>(8+sid.size());
    Bytes ace{type,flags,static_cast<std::uint8_t>(size),static_cast<std::uint8_t>(size>>8)};
    for (unsigned b = 0; b < 4; ++b) ace.push_back(static_cast<std::uint8_t>(mask >> (8*b)));
    ace.insert(ace.end(),sid.begin(),sid.end());
    return ace;
}

Bytes build_acl(const std::vector<Ace>& aces, std::uint8_t revision = 2) {
    Bytes acl(8);
    for (const auto& ace : aces) acl.insert(acl.end(),ace.raw.begin(),ace.raw.end());
    acl[0] = revision;
    acl[2] = static_cast<std::uint8_t>(acl.size()); acl[3] = static_cast<std::uint8_t>(acl.size()>>8);
    acl[4] = static_cast<std::uint8_t>(aces.size()); acl[5] = static_cast<std::uint8_t>(aces.size()>>8);
    return acl;
}

Ace make_ace(std::uint8_t type, std::uint8_t flags, std::uint32_t mask, const Bytes& sid) {
    return Ace{type,flags,mask,sid,ace_bytes(type,flags,mask,sid)};
}

constexpr std::uint16_t owner_defaulted = 1, group_defaulted = 2, dacl_present = 4, dacl_defaulted = 8,
                        sacl_present = 0x10, dacl_protected = 0x1000, self_relative = 0x8000;

struct Descriptor {
    std::uint16_t control = 0;
    std::optional<Bytes> owner, group, dacl, sacl;
};

Descriptor read_descriptor(Memory& m, Va address) {
    if (!address || m.read<std::uint8_t>(address) != 1) throw Fail{1338};
    Descriptor d;
    d.control = m.read<std::uint16_t>(address+2);
    const bool relative = d.control & self_relative;
    auto component = [&](unsigned index) -> Va {
        if (relative) {
            const auto offset = m.read<std::uint32_t>(address+4+4*index);
            return offset ? address+offset : 0;
        }
        return m.read<Va>(address+8+8*index);
    };
    if (auto p = component(0)) d.owner = read_sid(m,p);
    if (auto p = component(1)) d.group = read_sid(m,p);
    if (d.control & sacl_present) if (auto p = component(2)) d.sacl = read_acl(m,p);
    if (d.control & dacl_present) if (auto p = component(3)) d.dacl = read_acl(m,p);
    d.control &= ~self_relative;
    return d;
}

// Self-relative layout: header, owner, group, SACL, DACL.
Bytes relative_bytes(const Descriptor& d) {
    Bytes out(20);
    out[0] = 1;
    auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(out.data()+at,&v,4); };
    auto append = [&](const std::optional<Bytes>& part, std::size_t slot) {
        if (!part) return;
        put32(slot,static_cast<std::uint32_t>(out.size()));
        out.insert(out.end(),part->begin(),part->end());
    };
    append(d.owner,4);
    append(d.group,8);
    append(d.sacl,12);
    append(d.dacl,16);
    const std::uint16_t control = d.control | self_relative;
    std::memcpy(out.data()+2,&control,2);
    return out;
}

Descriptor default_descriptor() {
    constexpr std::uint32_t all = 0x1f01ff; // FILE_ALL_ACCESS
    Descriptor d;
    d.control = dacl_present;
    d.owner = user_sid();
    d.group = none_sid();
    d.dacl = build_acl({make_ace(0,0,all,user_sid()),make_ace(0,0,all,known_sid(22)),
                        make_ace(0,0,all,known_sid(26))});
    return d;
}

Descriptor filtered(const Descriptor& d, std::uint32_t info) {
    Descriptor out;
    if (info & 1) out.owner = d.owner;
    if (info & 2) out.group = d.group;
    if (info & 4) {
        out.dacl = d.dacl;
        out.control |= d.control & (dacl_present|dacl_defaulted|dacl_protected);
    }
    return out;
}

struct Mask { const char16_t* code; std::uint32_t mask; };
constexpr Mask masks[]{
    {u"GA",0x10000000},{u"GR",0x80000000},{u"GW",0x40000000},{u"GX",0x20000000},
    {u"RC",0x20000},{u"SD",0x10000},{u"WD",0x40000},{u"WO",0x80000},
    {u"FA",0x1f01ff},{u"FR",0x120089},{u"FW",0x120116},{u"FX",0x1200a0},
    {u"KA",0xf003f},{u"KR",0x20019},{u"KW",0x20006},{u"KX",0x20019},
    {u"CC",1},{u"DC",2},{u"LC",4},{u"SW",8},{u"RP",0x10},{u"WP",0x20},{u"DT",0x40},{u"LO",0x80},{u"CR",0x100},
};
struct Flag { const char16_t* code; std::uint8_t flag; };
constexpr Flag ace_flags[]{{u"OI",1},{u"CI",2},{u"NP",4},{u"IO",8},{u"ID",0x10},{u"SA",0x40},{u"FA",0x80}};

// SDDL per [MS-DTYP] 2.5.1, for owner, group, DACL and SACL with
// allow, deny, audit and mandatory-label ACEs.
Descriptor parse_sddl(std::u16string_view text) {
    Descriptor d;
    auto trim = [](std::u16string_view s) {
        while (!s.empty() && s.front() == u' ') s.remove_prefix(1);
        while (!s.empty() && s.back() == u' ') s.remove_suffix(1);
        return s;
    };
    auto sid_of = [&](std::u16string_view s) {
        auto sid = parse_sid(trim(s));
        if (!sid) throw Fail{1337};
        return *sid;
    };
    auto acl_of = [&](std::u16string_view body, bool dacl) {
        std::size_t i = 0;
        while (i < body.size() && body[i] != u'(') {
            if (body[i] == u'P') { if (dacl) d.control |= dacl_protected; ++i; }
            else if (body.substr(i,2) == u"AI" || body.substr(i,2) == u"AR") i += 2;
            else throw Fail{1336};
        }
        std::vector<Ace> aces;
        while (i < body.size()) {
            if (body[i] != u'(') throw Fail{1336};
            const auto close = body.find(u')',i);
            if (close == Text::npos) throw Fail{1336};
            std::vector<std::u16string_view> f;
            auto inner = body.substr(i+1,close-i-1);
            for (std::size_t s = 0;;) {
                const auto semi = inner.find(u';',s);
                f.push_back(inner.substr(s,semi == Text::npos ? Text::npos : semi-s));
                if (semi == Text::npos) break;
                s = semi+1;
            }
            if (f.size() != 6) throw Fail{1336};
            std::uint8_t type;
            if (f[0] == u"A") type = 0;
            else if (f[0] == u"D") type = 1;
            else if (f[0] == u"AU") type = 2;
            else if (f[0] == u"ML") type = 0x11;
            else throw Fail{1336};
            std::uint8_t flags = 0;
            for (std::size_t k = 0; k < f[1].size(); k += 2) {
                const auto code = f[1].substr(k,2);
                const auto it = std::ranges::find_if(ace_flags,[&](const Flag& x) { return code == x.code; });
                if (it == std::end(ace_flags)) throw Fail{1336};
                flags |= it->flag;
            }
            std::uint32_t mask = 0;
            const auto rights = trim(f[2]);
            if (rights.starts_with(u"0x") || rights.starts_with(u"0X")) {
                for (auto c : rights.substr(2)) {
                    const int v = c >= u'0' && c <= u'9' ? c-u'0' : c >= u'a' && c <= u'f' ? c-u'a'+10 :
                                  c >= u'A' && c <= u'F' ? c-u'A'+10 : -1;
                    if (v < 0) throw Fail{1336};
                    mask = mask*16+v;
                }
            } else if (auto n = number(rights)) mask = static_cast<std::uint32_t>(*n);
            else for (std::size_t k = 0; k < rights.size(); k += 2) {
                const auto code = rights.substr(k,2);
                const auto it = std::ranges::find_if(masks,[&](const Mask& x) { return code == x.code; });
                if (it == std::end(masks)) throw Fail{1336};
                mask |= it->mask;
            }
            if (!f[3].empty() || !f[4].empty()) throw Fail{1336}; // object ACEs
            aces.push_back(make_ace(type,flags,mask,sid_of(f[5])));
            i = close+1;
        }
        return build_acl(aces);
    };
    // Split on the component tags O:, G:, D:, S: at top level.
    std::size_t i = 0;
    text = trim(text);
    while (i < text.size()) {
        if (i+1 >= text.size() || text[i+1] != u':') throw Fail{1336};
        const auto tag = text[i];
        std::size_t end = i+2, depth = 0;
        while (end < text.size()) {
            if (text[end] == u'(') ++depth;
            else if (text[end] == u')') --depth;
            else if (!depth && end+1 < text.size() && text[end+1] == u':' &&
                     (text[end] == u'O' || text[end] == u'G' || text[end] == u'D' || text[end] == u'S'))
                break;
            ++end;
        }
        const auto body = text.substr(i+2,end-i-2);
        if (tag == u'O') d.owner = sid_of(body);
        else if (tag == u'G') d.group = sid_of(body);
        else if (tag == u'D') {
            d.control |= dacl_present;
            if (body != u"NO_ACCESS_CONTROL") d.dacl = acl_of(body,true);
        }
        else if (tag == u'S') { d.sacl = acl_of(body,false); d.control |= sacl_present; }
        else throw Fail{1336};
        i = end;
    }
    return d;
}

Text sddl_sid(const Bytes& sid) {
    for (const auto& k : known) if (k.alias && make_sid(k) == sid) return k.alias;
    return sid_string(sid);
}

Text format_sddl(const Descriptor& d, std::uint32_t info) {
    Text out;
    auto hex = [](std::uint32_t v) {
        static constexpr char digits[] = "0123456789ABCDEF";
        Text s = u"0x";
        bool started = false;
        for (int shift = 28; shift >= 0; shift -= 4) {
            const auto n = (v >> shift) & 15;
            if (n || started || !shift) { s += char16_t(digits[n]); started = true; }
        }
        return s;
    };
    auto acl = [&](const Bytes& bytes) {
        Text s;
        for (const auto& ace : parse_acl(bytes)) {
            if (ace.sid.empty()) continue;
            s += ace.type == 0 ? u"(A;" : ace.type == 1 ? u"(D;" : ace.type == 2 ? u"(AU;" : u"(ML;";
            for (const auto& f : ace_flags) if (ace.flags & f.flag) s += f.code;
            s += u";";
            const auto exact = std::ranges::find_if(masks,[&](const Mask& m) { return m.mask == ace.mask; });
            s += exact != std::end(masks) ? Text(exact->code) : hex(ace.mask);
            s += u";;;" + sddl_sid(ace.sid) + u")";
        }
        return s;
    };
    if ((info & 1) && d.owner) out += u"O:" + sddl_sid(*d.owner);
    if ((info & 2) && d.group) out += u"G:" + sddl_sid(*d.group);
    if ((info & 4) && (d.control & dacl_present)) {
        out += u"D:";
        if (d.control & dacl_protected) out += u"P";
        out += d.dacl ? acl(*d.dacl) : Text(u"NO_ACCESS_CONTROL");
    }
    if ((info & 8) && d.sacl) out += u"S:" + acl(*d.sacl);
    return out;
}

} // namespace

bool Runtime::security_export(std::string_view library, std::string_view name) {
    return (library == "advapi32.dll" || library == "kernelbase.dll" || library == "sechost.dll") &&
           std::ranges::find(security_names,name) != std::end(security_names);
}

std::optional<Va> Runtime::security_api(std::string_view name, Call& c) {
    if (std::ranges::find(security_names,name) == std::end(security_names)) return std::nullopt;
    auto& m = c.memory;
    const bool wide = !name.ends_with('A');
    auto text = [&](Va address) -> Text {
        if (!address) return {};
        return wide ? c.wide(address) : acp::decode(c.narrow(address));
    };
    auto local = [&](const void* data, std::size_t size) -> Va {
        const std::array<Va,2> args{0x40,std::max<Va>(size,1)}; // LMEM_ZEROINIT
        Call proxy(memory_,args);
        const auto block = vm_.dispatch("LocalAlloc",proxy).value_or(0);
        if (!block) throw Fail{8};
        if (size) memory_.write(block,data,size);
        return block;
    };
    auto local_text = [&](const Text& value) -> Va {
        if (wide) return local(value.c_str(),2*(value.size()+1));
        const auto bytes = acp::encode(value);
        return local(bytes.c_str(),bytes.size()+1);
    };
    // Writes a string to a caller buffer with a character count in/out.
    // Returns false (and the needed count) when the buffer is too small.
    auto put_text = [&](Va buffer, Va count, const Text& value) {
        const auto capacity = m.read<std::uint32_t>(count);
        const std::size_t needed = wide ? value.size() : acp::encode(value).size();
        if (!buffer || capacity <= needed) {
            m.write<std::uint32_t>(count,static_cast<std::uint32_t>(needed+1));
            return false;
        }
        if (wide) m.write(buffer,value.c_str(),2*(value.size()+1));
        else { const auto b = acp::encode(value); m.write(buffer,b.c_str(),b.size()+1); }
        m.write<std::uint32_t>(count,static_cast<std::uint32_t>(needed));
        return true;
    };
    auto remote = [&](Va system) {
        if (!system) return false;
        auto host = lower(text(system));
        while (host.starts_with(u"\\")) host.erase(0,1);
        return !host.empty() && host != u"transmute" && host != u"localhost" && host != u".";
    };
    auto file_key = [&](const Text& path) {
        try { files_.info(path); }
        catch (const FileError& e) { throw Fail{e.code}; }
        return fold_case(files_.full_path(path));
    };
    static std::mutex store_mutex;
    static std::map<Text,Descriptor> store;
    auto stored = [&](const Text& key) {
        std::lock_guard lock(store_mutex);
        const auto it = store.find(key);
        return it == store.end() ? default_descriptor() : it->second;
    };
    auto update = [&](const Text& key, std::uint32_t info, const Descriptor& change) {
        if (info & 8) throw Fail{1314}; // SACL needs SeSecurityPrivilege
        if ((info & 1) && change.owner && *change.owner != user_sid() &&
            *change.owner != known_sid(26)) throw Fail{1307}; // ERROR_INVALID_OWNER
        std::lock_guard lock(store_mutex);
        auto [it, added] = store.try_emplace(key,default_descriptor());
        auto& d = it->second;
        if ((info & 1) && change.owner) d.owner = change.owner;
        if ((info & 2) && change.group) d.group = change.group;
        if (info & 4) {
            d.dacl = change.dacl;
            d.control = (d.control & ~(dacl_present|dacl_defaulted|dacl_protected)) |
                        (change.control & (dacl_present|dacl_defaulted|dacl_protected));
            if (info & 0x80000000u) d.control |= dacl_protected;   // PROTECTED_DACL
            if (info & 0x20000000u) d.control &= ~dacl_protected;  // UNPROTECTED_DACL
        }
    };
    // Writes the requested component pointers of a fresh self-relative
    // descriptor that the caller releases with LocalFree.
    auto give = [&](const Descriptor& full, std::uint32_t info, Va owner, Va group, Va dacl, Va sacl, Va out) -> Va {
        if (info & 8) return 1314;
        if (!out && !owner && !group && !dacl) return 87;
        const auto d = filtered(full,info);
        const auto bytes = relative_bytes(d);
        const auto block = local(bytes.data(),bytes.size());
        auto at = [&](std::size_t slot) -> Va {
            std::uint32_t offset;
            std::memcpy(&offset,bytes.data()+slot,4);
            return offset ? block+offset : 0;
        };
        if (owner) m.write<Va>(owner,at(4));
        if (group) m.write<Va>(group,at(8));
        if (dacl) m.write<Va>(dacl,at(16));
        if (sacl) m.write<Va>(sacl,0);
        if (out) m.write<Va>(out,block);
        return 0;
    };

    // TRUSTEE: {pMultipleTrustee, MultipleTrusteeOperation, TrusteeForm,
    // TrusteeType, ptstrName}; the SID or name is referenced, not copied.
    if (name.starts_with("BuildTrusteeWith")) {
        if (!c.arg(0)) return 0;
        m.write<Va>(c.arg(0),0);
        m.write<std::uint32_t>(c.arg(0)+8,0);  // NO_MULTIPLE_TRUSTEE
        m.write<std::uint32_t>(c.arg(0)+12,name.starts_with("BuildTrusteeWithSid") ? 0 : 1); // TRUSTEE_IS_SID/NAME
        m.write<std::uint32_t>(c.arg(0)+16,0); // TRUSTEE_IS_UNKNOWN
        m.write<Va>(c.arg(0)+24,c.arg(1));
        return 0;
    }
    if (name.starts_with("GetTrustee")) {
        if (!c.arg(0)) return 0;
        if (name.starts_with("GetTrusteeForm")) return m.read<std::uint32_t>(c.arg(0)+12);
        if (name.starts_with("GetTrusteeType")) return m.read<std::uint32_t>(c.arg(0)+16);
        return m.read<Va>(c.arg(0)+24);
    }
    try {
        if (name == "OpenProcessToken") {
            // Every guest process runs as the same account, so a token for
            // any open process handle describes that account.
            if (c.arg(0) == ~Va{}) return std::nullopt;
            const std::array<Va,1> query{c.arg(0)};
            Call id(memory_,query);
            if (!process_.dispatch("GetProcessId",id).value_or(0)) throw Fail{6};
            const std::array<Va,3> args{~Va{},c.arg(1),c.arg(2)};
            Call proxy(memory_,args);
            const auto result = platform_.dispatch("OpenProcessToken",proxy,0).value_or(0);
            if (!result) c.error(proxy.error());
            return result;
        }
        if (name == "CopySid") {
            const auto sid = read_sid(m,c.arg(2));
            if (static_cast<std::uint32_t>(c.arg(0)) < sid.size()) throw Fail{122};
            m.write(c.arg(1),sid.data(),sid.size());
            return 1;
        }
        if (name == "IsWellKnownSid" || name == "CreateWellKnownSid") {
            const bool create = name.starts_with("Create");
            const int type = static_cast<int>(c.arg(create ? 0 : 1));
            const auto it = std::ranges::find_if(known,[&](const Known& k) { return k.type == type; });
            if (!create) return it != std::end(known) && read_sid(m,c.arg(0)) == make_sid(*it);
            if (it == std::end(known)) throw Fail{87};
            const auto sid = make_sid(*it);
            if (!c.arg(3)) throw Fail{87};
            const auto capacity = m.read<std::uint32_t>(c.arg(3));
            m.write<std::uint32_t>(c.arg(3),static_cast<std::uint32_t>(sid.size()));
            if (capacity < sid.size() || !c.arg(2)) throw Fail{122};
            m.write(c.arg(2),sid.data(),sid.size());
            return 1;
        }
        if (name == "GetSidIdentifierAuthority") return c.arg(0)+2;
        if (name == "GetSidLengthRequired") return 8+4*static_cast<std::uint8_t>(c.arg(0));
        if (name == "InitializeSid") {
            const auto count = static_cast<std::uint8_t>(c.arg(2));
            if (count > 15) throw Fail{87};
            std::array<std::uint8_t,6> authority;
            m.read(c.arg(1),authority.data(),6);
            m.write<std::uint8_t>(c.arg(0),1);
            m.write<std::uint8_t>(c.arg(0)+1,count);
            m.write(c.arg(0)+2,authority.data(),6);
            for (unsigned i = 0; i < count; ++i) m.write<std::uint32_t>(c.arg(0)+8+4*i,0);
            return 1;
        }
        if (name == "EqualPrefixSid") {
            auto a = read_sid(m,c.arg(0)), b = read_sid(m,c.arg(1));
            if (a[1] != b[1] || !a[1]) return 0;
            c.error(0);
            return std::equal(a.begin()+2,a.end()-4,b.begin()+2);
        }
        if (name.starts_with("ConvertSidToStringSid")) {
            if (!c.arg(1)) throw Fail{87};
            m.write<Va>(c.arg(1),local_text(sid_string(read_sid(m,c.arg(0)))));
            return 1;
        }
        if (name.starts_with("ConvertStringSidToSid")) {
            if (!c.arg(0) || !c.arg(1)) throw Fail{87};
            const auto sid = parse_sid(text(c.arg(0)));
            if (!sid) throw Fail{1337};
            m.write<Va>(c.arg(1),local(sid->data(),sid->size()));
            return 1;
        }
        if (name.starts_with("LookupAccountSid")) {
            if (remote(c.arg(0))) throw Fail{1722};
            const auto account = account_of(read_sid(m,c.arg(1)));
            if (!account) throw Fail{1332}; // ERROR_NONE_MAPPED
            if (!c.arg(3) || !c.arg(5)) throw Fail{87};
            const bool a = put_text(c.arg(2),c.arg(3),account->name);
            const bool b = put_text(c.arg(4),c.arg(5),account->domain);
            if (!a || !b) throw Fail{122};
            if (c.arg(6)) m.write<std::uint32_t>(c.arg(6),account->use);
            return 1;
        }
        if (name.starts_with("LookupAccountName")) {
            if (remote(c.arg(0))) throw Fail{1722};
            if (!c.arg(1) || !c.arg(3) || !c.arg(5)) throw Fail{87};
            const auto found = account_named(text(c.arg(1)));
            if (!found) throw Fail{1332};
            const auto& [sid, account] = *found;
            const auto capacity = m.read<std::uint32_t>(c.arg(3));
            m.write<std::uint32_t>(c.arg(3),static_cast<std::uint32_t>(sid.size()));
            const bool domain = put_text(c.arg(4),c.arg(5),account.domain);
            if (capacity < sid.size() || !c.arg(2) || !domain) throw Fail{122};
            m.write(c.arg(2),sid.data(),sid.size());
            if (c.arg(6)) m.write<std::uint32_t>(c.arg(6),account.use);
            return 1;
        }
        if (name == "InitializeAcl") {
            const auto size = static_cast<std::uint32_t>(c.arg(1));
            const auto revision = static_cast<std::uint32_t>(c.arg(2));
            if (revision < 2 || revision > 4) throw Fail{1336};
            if (size < 8 || size > 0xffff) throw Fail{size < 8 ? 122u : 87u};
            m.write(c.arg(0),std::array<std::uint8_t,8>{static_cast<std::uint8_t>(revision),0,
                    static_cast<std::uint8_t>(size&~3u),static_cast<std::uint8_t>(size>>8),0,0,0,0});
            return 1;
        }
        if (name == "IsValidAcl") {
            try { read_acl(m,c.arg(0)); return 1; } catch (Fail) { return 0; }
        }
        // ACL mutation works on the guest buffer in place, bounded by AclSize.
        auto used = [&](Va acl) {
            const auto bytes = read_acl(m,acl);
            std::size_t at = 8;
            for (const auto& ace : parse_acl(bytes)) at += ace.raw.size();
            return std::pair{bytes,at};
        };
        if (name == "GetAclInformation") {
            const auto [bytes, at] = used(c.arg(0));
            const auto cls = static_cast<std::uint32_t>(c.arg(3));
            const auto length = static_cast<std::uint32_t>(c.arg(2));
            if (cls == 1) { // AclRevisionInformation
                if (length < 4) throw Fail{122};
                m.write<std::uint32_t>(c.arg(1),bytes[0]);
                return 1;
            }
            if (cls != 2 || length < 12) throw Fail{cls == 2 ? 122u : 87u};
            m.write(c.arg(1),std::array<std::uint32_t,3>{static_cast<std::uint32_t>(parse_acl(bytes).size()),
                    static_cast<std::uint32_t>(at),static_cast<std::uint32_t>(bytes.size()-at)});
            return 1;
        }
        if (name == "GetAce") {
            const auto bytes = read_acl(m,c.arg(0));
            const auto index = static_cast<std::uint32_t>(c.arg(1));
            const auto aces = parse_acl(bytes);
            if (index >= aces.size()) throw Fail{87};
            Va at = c.arg(0)+8;
            for (std::uint32_t i = 0; i < index; ++i) at += aces[i].raw.size();
            m.write<Va>(c.arg(2),at);
            return 1;
        }
        auto insert = [&](Va acl, std::uint32_t index, const Bytes& raw) {
            const auto [bytes, at] = used(acl);
            const auto aces = parse_acl(bytes);
            if (at+raw.size() > bytes.size()) throw Fail{1344}; // ERROR_ALLOTTED_SPACE_EXCEEDED
            std::size_t offset = 8;
            const auto position = std::min<std::size_t>(index,aces.size());
            for (std::size_t i = 0; i < position; ++i) offset += aces[i].raw.size();
            Bytes updated(bytes.begin(),bytes.begin()+at);
            updated.insert(updated.begin()+offset,raw.begin(),raw.end());
            std::size_t added = 0;
            for (std::size_t p = 0; p < raw.size();) {
                std::uint16_t size;
                std::memcpy(&size,raw.data()+p+2,2);
                if (size < 4) throw Fail{87};
                p += size;
                ++added;
            }
            const auto count = static_cast<std::uint16_t>(aces.size()+added);
            std::memcpy(updated.data()+4,&count,2);
            m.write(acl,updated.data(),updated.size());
        };
        if (name.starts_with("AddAccess")) {
            const bool ex = name.ends_with("Ex");
            const auto revision = static_cast<std::uint32_t>(c.arg(1));
            if (revision < 2 || revision > 4) throw Fail{1336};
            const auto flags = ex ? static_cast<std::uint8_t>(c.arg(2)) : 0;
            const auto mask = static_cast<std::uint32_t>(c.arg(ex ? 3 : 2));
            const auto sid = read_sid(m,c.arg(ex ? 4 : 3));
            insert(c.arg(0),0xffffffffu,ace_bytes(name.find("Denied") != Name::npos,flags,mask,sid));
            return 1;
        }
        if (name == "AddAce") {
            const auto length = static_cast<std::uint32_t>(c.arg(4));
            Bytes raw(length);
            if (length) m.read(c.arg(3),raw.data(),length);
            insert(c.arg(0),static_cast<std::uint32_t>(c.arg(2)),raw);
            return 1;
        }
        if (name == "DeleteAce") {
            const auto [bytes, at] = used(c.arg(0));
            auto aces = parse_acl(bytes);
            const auto index = static_cast<std::uint32_t>(c.arg(1));
            if (index >= aces.size()) throw Fail{87};
            aces.erase(aces.begin()+index);
            auto rebuilt = build_acl(aces,bytes[0]);
            std::memcpy(rebuilt.data()+2,bytes.data()+2,2); // keep the allocated size
            m.write(c.arg(0),rebuilt.data(),rebuilt.size());
            return 1;
        }
        if (name.starts_with("SetEntriesInAcl")) {
            const auto count = static_cast<std::uint32_t>(c.arg(0));
            if (!c.arg(3) || (count && !c.arg(1))) return 87;
            std::vector<Ace> aces;
            if (c.arg(2)) aces = parse_acl(read_acl(m,c.arg(2)));
            std::vector<Ace> denies, grants;
            for (std::uint32_t i = 0; i < count; ++i) {
                const Va e = c.arg(1)+48*i;
                const auto access = m.read<std::uint32_t>(e);
                const auto mode = m.read<std::uint32_t>(e+4);
                const auto flags = static_cast<std::uint8_t>(m.read<std::uint32_t>(e+8) & 0x1f);
                const auto form = m.read<std::uint32_t>(e+28);
                const auto pointer = m.read<Va>(e+40);
                Bytes sid;
                if (form == 0) sid = read_sid(m,pointer);
                else if (form == 1) {
                    auto who = text(pointer);
                    if (lower(who) == u"current_user") sid = user_sid();
                    else if (auto found = account_named(who)) sid = found->first;
                    else return 1332;
                } else return 87;
                if (mode == 4 || mode == 2) // REVOKE_ACCESS leaves what is denied, SET_ACCESS nothing
                    std::erase_if(aces,[&](const Ace& a) { return a.type <= (mode == 2 ? 1 : 0) && a.sid == sid; });
                if (mode == 1 || mode == 2) { // GRANT_ACCESS, SET_ACCESS
                    auto same = std::ranges::find_if(aces,[&](const Ace& a) {
                        return a.type == 0 && a.flags == flags && a.sid == sid; });
                    if (mode == 1 && same != aces.end()) *same = make_ace(0,flags,same->mask | access,sid);
                    else grants.push_back(make_ace(0,flags,access,sid));
                } else if (mode == 3) denies.push_back(make_ace(1,flags,access,sid)); // DENY_ACCESS
                else if (mode != 4 && mode != 0) return 87;
            }
            // What the list denied at its start stays before the new grants.
            const auto rest = std::ranges::find_if(aces,[](const Ace& a) { return a.type != 1; });
            std::vector<Ace> result = denies;
            result.insert(result.end(),aces.begin(),rest);
            result.insert(result.end(),grants.begin(),grants.end());
            result.insert(result.end(),rest,aces.end());
            const auto acl = build_acl(result);
            m.write<Va>(c.arg(3),local(acl.data(),acl.size()));
            return 0;
        }
        if (name == "GetSecurityDescriptorOwner" || name == "GetSecurityDescriptorGroup") {
            const auto address = c.arg(0);
            if (!address || !c.arg(1) || !c.arg(2)) throw Fail{87};
            if (m.read<std::uint8_t>(address) != 1) throw Fail{1338};
            const auto control = m.read<std::uint16_t>(address+2);
            const unsigned index = name.ends_with("Group");
            Va pointer;
            if (control & self_relative) {
                const auto offset = m.read<std::uint32_t>(address+4+4*index);
                pointer = offset ? address+offset : 0;
            } else pointer = m.read<Va>(address+8+8*index);
            m.write<Va>(c.arg(1),pointer);
            m.write<std::uint32_t>(c.arg(2),bool(control & (index ? group_defaulted : owner_defaulted)));
            return 1;
        }
        if (name == "SetSecurityDescriptorOwner" || name == "SetSecurityDescriptorGroup") {
            const auto address = c.arg(0);
            if (!address || m.read<std::uint8_t>(address) != 1) throw Fail{1338};
            auto control = m.read<std::uint16_t>(address+2);
            if (control & self_relative) throw Fail{1338};
            const unsigned index = name.ends_with("Group");
            const auto bit = index ? group_defaulted : owner_defaulted;
            control = static_cast<std::uint16_t>((control & ~bit) | (static_cast<std::uint32_t>(c.arg(2)) ? bit : 0));
            m.write<Va>(address+8+8*index,c.arg(1));
            m.write<std::uint16_t>(address+2,control);
            return 1;
        }
        if (name == "GetSecurityDescriptorSacl") {
            const auto d = read_descriptor(m,c.arg(0));
            if (!c.arg(1) || !c.arg(2) || !c.arg(3)) throw Fail{87};
            const auto control = m.read<std::uint16_t>(c.arg(0)+2);
            const bool present = control & sacl_present;
            m.write<std::uint32_t>(c.arg(1),present);
            if (present) {
                Va pointer;
                if (control & self_relative) {
                    const auto offset = m.read<std::uint32_t>(c.arg(0)+12);
                    pointer = offset ? c.arg(0)+offset : 0;
                } else pointer = m.read<Va>(c.arg(0)+24);
                m.write<Va>(c.arg(2),pointer);
                m.write<std::uint32_t>(c.arg(3),bool(control & 0x20));
            }
            (void)d;
            return 1;
        }
        if (name == "GetSecurityDescriptorLength") {
            try { return relative_bytes(read_descriptor(m,c.arg(0))).size(); } catch (Fail) { return 0; }
        }
        if (name == "IsValidSecurityDescriptor") {
            try { read_descriptor(m,c.arg(0)); return 1; } catch (Fail f) { c.error(f.code); return 0; }
        }
        if (name == "MakeSelfRelativeSD") {
            if (!c.arg(2)) throw Fail{87};
            const auto source = c.arg(0);
            if (source && (m.read<std::uint16_t>(source+2) & self_relative)) throw Fail{1338};
            const auto bytes = relative_bytes(read_descriptor(m,source));
            const auto capacity = m.read<std::uint32_t>(c.arg(2));
            if (capacity < bytes.size() || !c.arg(1)) {
                m.write<std::uint32_t>(c.arg(2),static_cast<std::uint32_t>(bytes.size()));
                throw Fail{122};
            }
            m.write(c.arg(1),bytes.data(),bytes.size());
            return 1;
        }
        if (name.starts_with("GetNamedSecurityInfo")) {
            if (!c.arg(0)) return 87;
            const auto type = static_cast<std::uint32_t>(c.arg(1));
            const auto info = static_cast<std::uint32_t>(c.arg(2));
            Descriptor d = default_descriptor();
            if (type == 1) d = stored(file_key(text(c.arg(0))));
            else if (type != 4 && type != 2 && type != 6) return 87;
            return give(d,info,c.arg(3),c.arg(4),c.arg(5),c.arg(6),c.arg(7));
        }
        if (name == "GetSecurityInfo") {
            if (!c.arg(0) || c.arg(0) == ~Va{}) return 6;
            return give(default_descriptor(),static_cast<std::uint32_t>(c.arg(2)),
                        c.arg(3),c.arg(4),c.arg(5),c.arg(6),c.arg(7));
        }
        auto change = [&](std::uint32_t info, Va owner, Va group, Va dacl) {
            Descriptor d;
            if ((info & 1) && owner) d.owner = read_sid(m,owner);
            if ((info & 2) && group) d.group = read_sid(m,group);
            if (info & 4) {
                d.control |= dacl_present;
                if (dacl) d.dacl = read_acl(m,dacl);
            }
            return d;
        };
        if (name.starts_with("SetNamedSecurityInfo")) {
            if (!c.arg(0)) return 87;
            const auto type = static_cast<std::uint32_t>(c.arg(1));
            const auto info = static_cast<std::uint32_t>(c.arg(2));
            const auto d = change(info,c.arg(3),c.arg(4),c.arg(5));
            if (type == 1) update(file_key(text(c.arg(0))),info,d);
            else if (type != 4) return 87;
            else if (info & 8) return 1314;
            return 0;
        }
        if (name == "SetSecurityInfo") {
            if (!c.arg(0) || c.arg(0) == ~Va{}) return 6;
            const auto info = static_cast<std::uint32_t>(c.arg(2));
            if (info & 8) return 1314;
            change(info,c.arg(3),c.arg(4),c.arg(5));
            return 0;
        }
        if (name.starts_with("GetFileSecurity")) {
            const auto info = static_cast<std::uint32_t>(c.arg(1));
            if (info & 8) throw Fail{1314};
            const auto bytes = relative_bytes(filtered(stored(file_key(text(c.arg(0)))),info));
            if (!c.arg(4)) throw Fail{87};
            m.write<std::uint32_t>(c.arg(4),static_cast<std::uint32_t>(bytes.size()));
            if (static_cast<std::uint32_t>(c.arg(3)) < bytes.size() || !c.arg(2)) throw Fail{122};
            m.write(c.arg(2),bytes.data(),bytes.size());
            return 1;
        }
        if (name.starts_with("SetFileSecurity")) {
            const auto info = static_cast<std::uint32_t>(c.arg(1));
            update(file_key(text(c.arg(0))),info,read_descriptor(m,c.arg(2)));
            return 1;
        }
        if (name.starts_with("ConvertStringSecurityDescriptorToSecurityDescriptor")) {
            if (!c.arg(0) || !c.arg(2)) throw Fail{87};
            if (static_cast<std::uint32_t>(c.arg(1)) != 1) throw Fail{1305}; // SDDL_REVISION_1
            const auto bytes = relative_bytes(parse_sddl(text(c.arg(0))));
            m.write<Va>(c.arg(2),local(bytes.data(),bytes.size()));
            if (c.arg(3)) m.write<std::uint32_t>(c.arg(3),static_cast<std::uint32_t>(bytes.size()));
            return 1;
        }
        if (name.starts_with("ConvertSecurityDescriptorToStringSecurityDescriptor")) {
            if (!c.arg(3)) throw Fail{87};
            if (static_cast<std::uint32_t>(c.arg(1)) != 1) throw Fail{1305};
            const auto value = format_sddl(read_descriptor(m,c.arg(0)),static_cast<std::uint32_t>(c.arg(2)));
            m.write<Va>(c.arg(3),local_text(value));
            if (c.arg(4)) m.write<std::uint32_t>(c.arg(4),static_cast<std::uint32_t>(value.size()+1));
            return 1;
        }
    } catch (Fail f) {
        if (returns_status(name)) return f.code;
        c.error(f.code);
        return 0;
    } catch (const MemoryFault&) {
        if (returns_status(name)) return 998;
        c.error(998); // ERROR_NOACCESS
        return 0;
    }
    return std::nullopt;
}

} // namespace transmute::win64
