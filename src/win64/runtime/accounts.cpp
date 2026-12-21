// Accounts, credentials, sessions and access checks, from the Microsoft
// Learn reference for advapi32, authz, netapi32 and wtsapi32.
//
//  - Access checks walk the DACL in order, as [MS-DTYP] 2.5.3.2 describes.
//    Conditional (callback) ACEs are not evaluated: an allow ACE grants
//    nothing and a deny ACE still denies.
//  - Credentials with session persistence live in this process. Others are
//    stored in the prefix registry, protected with CryptProtectData.
//  - The guest is one standalone machine with one interactive session and
//    one ordinary account. Changing accounts needs an administrator, and
//    the server service does not run, so there are no network shares.
#include "win64/runtime/service_util.hpp"
#include "win64/runtime/sids.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <map>

namespace transmute::win64 {
namespace {

using namespace service;
using Dword = std::uint32_t;
using Context = CoreOps::Context;
constexpr std::string_view A = "advapi32.dll", Z = "authz.dll", N = "netapi32.dll", W = "wtsapi32.dll", K = "kernel32.dll";
constexpr unsigned access_denied = 5, not_supported = 50, invalid_parameter = 87, insufficient_buffer = 122,
    invalid_level = 124, not_found = 1168, invalid_flags = 1004, bad_username = 2202, bad_net_path = 53,
    invalid_security_descriptor = 1338, generic_not_mapped = 1360;

Bytes read_sid(Memory& m, Va address) {
    const auto count = m.read<std::uint8_t>(address+1);
    if (m.read<std::uint8_t>(address) != 1 || count > 15) throw std::invalid_argument("SID");
    Bytes sid(8+4u*count);
    m.read(address,sid.data(),sid.size());
    return sid;
}

struct Subject { Bytes sid; bool deny_only{}; };
struct Granted { Dword mask; bool allowed; };
constexpr Dword maximum_allowed = 0x02000000, read_control = 0x20000, write_dac = 0x40000;

struct Descriptor {
    Va owner{}, group{}, dacl{};
    bool has_dacl{};
};
std::optional<Descriptor> parse_descriptor(Memory& m, Va address) {
    if (!address || m.read<std::uint8_t>(address) != 1) return std::nullopt;
    const auto control = m.read<std::uint16_t>(address+2);
    Descriptor d;
    auto part = [&](unsigned index) -> Va {
        if (!(control & 0x8000)) return m.read<Va>(address+8+8*index);
        const auto offset = m.read<Dword>(address+4+4*index);
        return offset ? address+offset : 0;
    };
    d.owner = part(0);
    d.group = part(1);
    d.has_dacl = (control & 4) != 0;
    d.dacl = d.has_dacl ? part(3) : 0;
    return d;
}

Granted evaluate(Memory& m, const Descriptor& d, const std::vector<Subject>& subjects, const Bytes& self,
                 Dword desired, Dword everything) {
    const bool maximum = desired & maximum_allowed;
    desired &= ~maximum_allowed;
    if (!d.dacl) return {maximum ? desired | everything : desired,true}; // absent or null DACL: everyone, full access
    static const Bytes principal_self{1,1,0,0,0,0,0,5,10,0,0,0}, owner_rights{1,1,0,0,0,0,0,3,4,0,0,0};
    const auto owner = d.owner ? read_sid(m,d.owner) : Bytes{};
    const bool owned = std::ranges::any_of(subjects,[&](const Subject& s) { return !s.deny_only && s.sid == owner; });
    auto matches = [&](const Bytes& ace, bool deny) {
        if (ace == owner_rights) return owned;
        const auto& sid = ace == principal_self && !self.empty() ? self : ace;
        return std::ranges::any_of(subjects,[&](const Subject& s) { return s.sid == sid && (deny || !s.deny_only); });
    };
    struct Ace { bool deny; Dword mask; Bytes sid; };
    std::vector<Ace> aces;
    const auto count = m.read<std::uint16_t>(d.dacl+4);
    auto at = d.dacl+8;
    for (unsigned i = 0; i < count; ++i) {
        const auto type = m.read<std::uint8_t>(at), flags = m.read<std::uint8_t>(at+1);
        const auto size = m.read<std::uint16_t>(at+2);
        if (size < 8) throw std::invalid_argument("ACE");
        const bool object = type == 5 || type == 6 || type == 11 || type == 12;
        const bool deny = type == 1 || type == 6 || type == 10 || type == 12;
        const bool allow = type == 0 || type == 5;
        if ((allow || deny) && !(flags & 8)) { // INHERIT_ONLY_ACE
            auto sid = at+8;
            bool typed = false;
            if (object) {
                const auto present = m.read<Dword>(at+8);
                typed = present & 1;
                sid += 4 + ((present & 1) ? 16 : 0) + ((present & 2) ? 16 : 0);
            }
            // A property grant says nothing about the whole object.
            if (deny || !typed) aces.push_back({deny,m.read<Dword>(at+4),read_sid(m,sid)});
        }
        at += size;
    }
    Dword granted = 0, denied = 0;
    if (owned && std::ranges::none_of(aces,[&](const Ace& a) { return a.sid == owner_rights; }))
        granted = read_control | write_dac;
    for (const auto& ace : aces) {
        if (!matches(ace.sid,ace.deny)) continue;
        if (ace.deny) denied |= ace.mask & ~granted;
        else granted |= ace.mask & ~denied;
    }
    if (desired & ~granted) return {0,false};
    return {maximum ? granted : desired,maximum ? granted != 0 : true};
}

// The user and enabled groups of a token opened for TOKEN_QUERY.
std::optional<std::vector<Subject>> token_subjects(Context& x, Va token) {
    const auto scratch = CoreOps::scratch(x,8192);
    const auto length = scratch.address, buffer = scratch.address+16;
    constexpr Va capacity = 8192-16;
    std::vector<Subject> subjects;
    if (!CoreOps::invoke(x,A,"GetTokenInformation",{token,1,buffer,capacity,length})) return std::nullopt;
    subjects.push_back({read_sid(x.m,x.m.read<Va>(buffer))});
    if (!CoreOps::invoke(x,A,"GetTokenInformation",{token,2,buffer,capacity,length})) return std::nullopt;
    const auto count = x.m.read<Dword>(buffer);
    for (unsigned i = 0; i < count; ++i) {
        const auto attributes = x.m.read<Dword>(buffer+16+16*i);
        if (attributes & 0x14) // SE_GROUP_ENABLED, SE_GROUP_USE_FOR_DENY_ONLY
            subjects.push_back({read_sid(x.m,x.m.read<Va>(buffer+8+16*i)),(attributes & 0x10) != 0});
    }
    return subjects;
}
// The groups that the guest account has in a new logon session.
std::vector<Subject> account_subjects(Context& x, const Bytes& user, bool with_groups) {
    if (!std::ranges::equal(user,sids::user)) {
        std::vector<Subject> subjects{{user}};
        // Any account is a member of these two, except the well-known
        // principals (authority 5 with one value, or another authority).
        if (with_groups && user.size() > 12 && user[7] == 5) {
            subjects.push_back({{1,1,0,0,0,0,0,1,0,0,0,0}});
            subjects.push_back({{1,1,0,0,0,0,0,5,11,0,0,0}});
        }
        return subjects;
    }
    if (!with_groups) return {{user}};
    const auto scratch = CoreOps::scratch(x,16);
    if (!CoreOps::invoke(x,A,"OpenProcessToken",{~Va{},8,scratch.address})) return {{user}};
    const auto token = x.m.read<Va>(scratch.address);
    auto subjects = token_subjects(x,token);
    CoreOps::invoke(x,K,"CloseHandle",{token});
    return subjects.value_or(std::vector<Subject>{{user}});
}

// CREDENTIALW with its strings held in UTF-16.
struct Attribute { std::u16string keyword; Dword flags; Bytes value; };
struct Credential {
    Dword flags{}, type{}, persist{};
    std::u16string target, comment, alias, user;
    bool has_comment{}, has_alias{}, has_user{};
    Va written{};
    Bytes secret;
    std::vector<Attribute> attributes;
};
constexpr std::u16string_view credential_key = u"Software\\Transmute\\Credentials";

class Writer {
public:
    void number(Va value) { for (unsigned i = 0; i < 8; ++i) bytes.push_back(std::uint8_t(value >> (8*i))); }
    void data(const void* p, std::size_t size) {
        number(size);
        const auto* first = static_cast<const std::uint8_t*>(p);
        bytes.insert(bytes.end(),first,first+size);
    }
    void text(std::u16string_view value) { data(value.data(),value.size()*2); }
    Bytes bytes;
};
class Reader {
public:
    explicit Reader(const Bytes& data) : bytes(data) {}
    Va number() {
        if (bytes.size()-at < 8) throw std::invalid_argument("credential");
        Va value = 0;
        for (unsigned i = 0; i < 8; ++i) value |= Va(bytes[at++]) << (8*i);
        return value;
    }
    Bytes data() {
        const auto size = number();
        if (bytes.size()-at < size) throw std::invalid_argument("credential");
        Bytes out(bytes.begin()+std::ptrdiff_t(at),bytes.begin()+std::ptrdiff_t(at+size));
        at += size;
        return out;
    }
    std::u16string text() {
        const auto raw = data();
        std::u16string out(raw.size()/2,u'\0');
        std::memcpy(out.data(),raw.data(),out.size()*2);
        return out;
    }

private:
    const Bytes& bytes;
    std::size_t at{};
};
Bytes serialize(const Credential& c) {
    Writer w;
    w.number(1); // format version
    for (Va v : {Va(c.flags),Va(c.type),Va(c.persist),c.written,
                 Va(c.has_comment | c.has_alias << 1 | c.has_user << 2)}) w.number(v);
    for (const auto* s : {&c.target,&c.comment,&c.alias,&c.user}) w.text(*s);
    w.data(c.secret.data(),c.secret.size());
    w.number(c.attributes.size());
    for (const auto& a : c.attributes) {
        w.text(a.keyword);
        w.number(a.flags);
        w.data(a.value.data(),a.value.size());
    }
    return std::move(w.bytes);
}
Credential deserialize(const Bytes& bytes) {
    Reader r(bytes);
    if (r.number() != 1) throw std::invalid_argument("credential");
    Credential c;
    c.flags = Dword(r.number()); c.type = Dword(r.number()); c.persist = Dword(r.number());
    c.written = r.number();
    const auto present = r.number();
    c.has_comment = present & 1; c.has_alias = present & 2; c.has_user = present & 4;
    for (auto* s : {&c.target,&c.comment,&c.alias,&c.user}) *s = r.text();
    c.secret = r.data();
    const auto count = r.number();
    for (Va i = 0; i < count; ++i) {
        Attribute a;
        a.keyword = r.text(); a.flags = Dword(r.number()); a.value = r.data();
        c.attributes.push_back(std::move(a));
    }
    return c;
}

struct Accounts {
    std::mutex mutex;
    std::vector<Credential> session; // CRED_PERSIST_SESSION
    Va next_handle = 0x61757a00;
    std::map<Va,bool> managers;
    std::map<Va,std::vector<Subject>> contexts;
};
Accounts& accounts(std::mutex& guard, std::map<std::string,std::shared_ptr<void>,std::less<>>& states) {
    std::lock_guard lock(guard);
    auto& slot = states["accounts"];
    if (!slot) slot = std::make_shared<Accounts>();
    return *std::static_pointer_cast<Accounts>(slot);
}

// CredMarshalCredential text: "@@", the type, then groups of six bits with
// the least significant bits first.
constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789#-";
std::u16string six_bits(const Bytes& data) {
    std::u16string out;
    Dword bits = 0;
    unsigned held = 0;
    for (auto b : data) {
        bits |= Dword(b) << held;
        for (held += 8; held >= 6; held -= 6, bits >>= 6) out.push_back(char16_t(digits[bits & 63]));
    }
    if (held) out.push_back(char16_t(digits[bits & 63]));
    return out;
}
std::optional<Bytes> from_six_bits(std::u16string_view text) {
    Bytes out;
    Dword bits = 0;
    unsigned held = 0;
    for (auto c : text) {
        const auto value = c < 128 ? digits.find(char(c)) : digits.npos;
        if (value == digits.npos) return std::nullopt;
        bits |= Dword(value) << held;
        if ((held += 6) >= 8) { out.push_back(std::uint8_t(bits)); bits >>= 8; held -= 8; }
    }
    return out;
}
struct Marshaled { Dword type{}; Bytes hash; std::u16string user; bool valid{}; };
Marshaled unmarshal(std::u16string_view text) {
    Marshaled out;
    if (text.size() < 3 || text[0] != u'@' || text[1] != u'@') return out;
    const auto type = text[2] < 128 ? digits.find(char(text[2])) : digits.npos;
    if (type == digits.npos) return out;
    out.type = Dword(type);
    text.remove_prefix(3);
    if (type == 1) { // CertCredential: a 20-byte hash
        auto hash = from_six_bits(text);
        if (text.size() != 27 || !hash) return out;
        out.hash = std::move(*hash);
        out.valid = out.hash.size() == 20;
    } else if (type == 2) { // UsernameTargetCredential: byte count, then UTF-16
        if (text.size() < 6) return out;
        const auto head = from_six_bits(text.substr(0,6));
        if (!head || head->size() != 4) return out;
        Dword size;
        std::memcpy(&size,head->data(),4);
        text.remove_prefix(6);
        if (!size || (size & 1) || size > 0xffff || text.size() != (Va(size)*8+5)/6) return out;
        const auto user = from_six_bits(text);
        if (!user || user->size() < size) return out;
        out.user.resize(size/2);
        std::memcpy(out.user.data(),user->data(),size);
        out.valid = true;
    }
    return out;
}

std::u16string lookup_name(Context& x, std::string_view library, std::string_view api) {
    const auto scratch = CoreOps::scratch(x,1024);
    x.m.write<Dword>(scratch.address,256);
    if (!CoreOps::invoke(x,library,api,{scratch.address+16,scratch.address})) return {};
    return x.c.wide(scratch.address+16);
}
std::u16string user_name(Context& x) { return lookup_name(x,A,"GetUserNameW"); }
std::u16string computer_name(Context& x) { return lookup_name(x,K,"GetComputerNameW"); }
Va system_time(Context& x) {
    const auto scratch = CoreOps::scratch(x,16);
    CoreOps::invoke(x,K,"GetSystemTimeAsFileTime",{scratch.address});
    return x.m.read<Va>(scratch.address);
}

// 0 for this machine, or the error that says why the name is not usable.
unsigned server(Context& x, Va address) {
    if (!address) return 0;
    auto name = x.c.wide(address);
    if (name.empty()) return 0;
    if (name.find_first_not_of(u'\\') == name.npos) return 123; // ERROR_INVALID_NAME
    name.erase(0,name.find_first_not_of(u'\\'));
    return same(name,computer_name(x)) || same(name,u"localhost") || name == u"127.0.0.1" || name == u"." ? 0
                                                                                                           : bad_net_path;
}
Va deliver(Context& x, Va output, Block& block) {
    const auto base = block.local(x);
    if (!base) return 8;
    x.m.write<Va>(output,base);
    return 0;
}

struct Process { Dword id; std::u16string name; };
std::vector<Process> processes(Context& x) {
    std::vector<Process> out;
    const auto snapshot = CoreOps::invoke(x,K,"CreateToolhelp32Snapshot",{2,0});
    if (!snapshot || snapshot == ~Va{}) return out;
    const auto scratch = CoreOps::scratch(x,1024);
    x.m.write<Dword>(scratch.address,568); // PROCESSENTRY32W
    for (auto ok = CoreOps::invoke(x,K,"Process32FirstW",{snapshot,scratch.address}); Dword(ok);
         ok = CoreOps::invoke(x,K,"Process32NextW",{snapshot,scratch.address}))
        out.push_back({x.m.read<Dword>(scratch.address+8),x.c.wide(scratch.address+44)});
    CoreOps::invoke(x,K,"CloseHandle",{snapshot});
    return out;
}
constexpr Dword session_id = 1;
bool this_session(Dword id) { return id == session_id || id == ~0u; }

} // namespace

std::span<const CoreOps::Entry> CoreOps::accounts() {
    static constexpr auto state = [](Context& x) -> Accounts& {
        return win64::accounts(x.r.core_mutex_,x.r.core_state_);
    };

    // ---- access checks ----------------------------------------------------
    static constexpr Handler access_check = [](Context& x) -> Va {
        // (descriptor, token, desired, mapping, privileges, length, granted, status)
        const auto d = parse_descriptor(x.m,x.arg(0));
        if (!d || !d->owner || !d->group) return x.fail(invalid_security_descriptor);
        const auto desired = x.arg32(2);
        if (desired & 0xf0000000u) return x.fail(generic_not_mapped);
        if (!x.arg(6) || !x.arg(7) || !x.arg(5)) return x.fail(998);
        const auto length = x.m.read<Dword>(x.arg(5));
        constexpr unsigned privilege_set = 20; // no privilege is ever used
        if (length < privilege_set) {
            x.m.write<Dword>(x.arg(5),privilege_set);
            return x.fail(insufficient_buffer);
        }
        if (!x.arg(4)) return x.fail(998);
        const auto subjects = token_subjects(x,x.arg(1));
        if (!subjects) return 0;
        x.m.write<Va>(x.arg(4),0);
        const auto everything = x.arg(3) ? x.m.read<Dword>(x.arg(3)+12) : 0x1f01ffu;
        Granted result{};
        try { result = evaluate(x.m,*d,*subjects,{},desired,everything); }
        catch (const std::invalid_argument&) { return x.fail(invalid_security_descriptor); }
        x.m.write<Dword>(x.arg(6),result.mask);
        x.m.write<Dword>(x.arg(7),result.allowed);
        if (!result.allowed) x.c.error(access_denied);
        return 1;
    };
    static constexpr auto new_context = [](Context& x, Va output, std::vector<Subject> subjects) -> Va {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        const auto handle = s.next_handle += 16;
        s.contexts.emplace(handle,std::move(subjects));
        x.m.write<Va>(output,handle);
        return 1;
    };
    static constexpr auto manager = [](Context& x, Va handle) {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        return s.managers.contains(handle);
    };

    // ---- credentials ------------------------------------------------------
    static constexpr auto value_name = [](Dword type, std::u16string_view target) {
        auto text = widen(std::to_string(type)+":")+std::u16string(target);
        for (auto& c : text) c = Text::change_case(c,false);
        return text;
    };
    // Run CryptProtectData or CryptUnprotectData over `data`.
    static constexpr auto protect = [](Context& x, std::string_view api, const Bytes& data) -> std::optional<Bytes> {
        const auto scratch = CoreOps::scratch(x,64+data.size());
        const auto in = scratch.address, out = scratch.address+16, bytes = scratch.address+64;
        x.m.write(bytes,data.data(),data.size());
        x.m.write(in,std::array<Va,4>{data.size(),bytes,0,0});
        constexpr Va ui_forbidden = 1;
        if (!Dword(invoke(x,"crypt32.dll",api,{in,0,0,0,0,ui_forbidden,out}))) return std::nullopt;
        Bytes result(x.m.read<Dword>(out));
        const auto block = x.m.read<Va>(out+8);
        x.m.read(block,result.data(),result.size());
        local_free(x,block);
        return result;
    };
    static constexpr auto with_key = [](Context& x, auto&& action) -> unsigned {
        const auto scratch = CoreOps::scratch(x,256);
        const auto name = encoded(credential_key,true);
        x.m.write(scratch.address+16,name.data(),name.size());
        constexpr Va current_user = 0xffffffff80000001;
        const auto status = Dword(invoke(x,A,"RegCreateKeyExW",
            {current_user,scratch.address+16,0,0,0,0xf003f,0,scratch.address,0}));
        if (status) return status;
        const auto key = x.m.read<Va>(scratch.address);
        const unsigned result = action(key);
        invoke(x,A,"RegCloseKey",{key});
        return result;
    };
    static constexpr auto stored = [](Context& x) {
        std::vector<Credential> all;
        with_key(x,[&](Va key) -> unsigned {
            constexpr Va name_capacity = 32768, data_capacity = 65536;
            const auto scratch = CoreOps::scratch(x,64+name_capacity*2+data_capacity);
            const auto name = scratch.address+64, data = name+name_capacity*2;
            for (Va index = 0;; ++index) {
                x.m.write<Dword>(scratch.address,name_capacity);
                x.m.write<Dword>(scratch.address+8,data_capacity);
                const auto status = Dword(invoke(x,A,"RegEnumValueW",
                    {key,index,name,scratch.address,0,0,data,scratch.address+8}));
                if (status) return status;
                Bytes bytes(x.m.read<Dword>(scratch.address+8));
                x.m.read(data,bytes.data(),bytes.size());
                if (const auto plain = protect(x,"CryptUnprotectData",bytes))
                    try { all.push_back(deserialize(*plain)); } catch (const std::invalid_argument&) {}
            }
        });
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        all.insert(all.end(),s.session.begin(),s.session.end());
        return all;
    };
    static constexpr auto erase = [](Context& x, Dword type, std::u16string_view target) -> bool {
        bool found = false;
        {
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            found = std::erase_if(s.session,[&](const Credential& c) {
                return c.type == type && same(c.target,target);
            }) != 0;
        }
        const auto status = with_key(x,[&](Va key) -> unsigned {
            const auto name = encoded(value_name(type,target),true);
            const auto scratch = CoreOps::scratch(x,name.size());
            x.m.write(scratch.address,name.data(),name.size());
            return Dword(invoke(x,A,"RegDeleteValueW",{key,scratch.address}));
        });
        return found || !status;
    };
    static constexpr auto emit = [](Block& block, std::size_t at, const Credential& c, bool wide) {
        block.put(at,c.flags); block.put(at+4,c.type);
        block.string(at+8,c.target,wide);
        if (c.has_comment) block.string(at+16,c.comment,wide);
        block.put(at+24,c.written);
        // A domain password is only for the system's authentication packages.
        if (c.type != 2 && c.type != 3 && !c.secret.empty()) {
            block.put(at+32,Dword(c.secret.size()));
            block.data(at+40,c.secret);
        }
        block.put(at+48,c.persist);
        block.put(at+52,Dword(c.attributes.size()));
        if (!c.attributes.empty()) {
            const auto list = block.reserve(24*c.attributes.size());
            block.link(at+56,list);
            for (std::size_t i = 0; i < c.attributes.size(); ++i) {
                const auto& a = c.attributes[i];
                block.string(list+24*i,a.keyword,wide);
                block.put(list+24*i+8,a.flags);
                block.put(list+24*i+12,Dword(a.value.size()));
                block.data(list+24*i+16,a.value);
            }
        }
        if (c.has_alias) block.string(at+64,c.alias,wide);
        if (c.has_user) block.string(at+72,c.user,wide);
    };
    static constexpr Handler cred_read = [](Context& x) -> Va {
        // (target, type, flags, output)
        const auto type = x.arg32(1);
        if (!x.arg(0) || !x.arg(3) || !type || type > 6) return x.fail(invalid_parameter);
        if (x.arg32(2)) return x.fail(invalid_flags);
        const auto target = text(x,x.arg(0),x.wide());
        for (const auto& c : stored(x)) {
            if (c.type != type || !same(c.target,target)) continue;
            Block block(80);
            emit(block,0,c,x.wide());
            const auto base = block.local(x);
            if (!base) return x.fail(8);
            x.m.write<Va>(x.arg(3),base);
            return 1;
        }
        return x.fail(not_found);
    };
    static constexpr Handler cred_write = [](Context& x) -> Va {
        const auto in = x.arg(0);
        const auto options = x.arg32(1);
        constexpr Dword preserve_blob = 1;
        if (!in) return x.fail(invalid_parameter);
        if (options & ~preserve_blob) return x.fail(invalid_flags);
        const bool wide = x.wide();
        auto pointer = [&](unsigned at) { return x.m.read<Va>(in+at); };
        Credential c;
        c.flags = x.m.read<Dword>(in);
        c.type = x.m.read<Dword>(in+4);
        c.persist = x.m.read<Dword>(in+48);
        const auto size = x.m.read<Dword>(in+32), count = x.m.read<Dword>(in+52);
        if (!pointer(8) || !c.type || c.type > 6 || !c.persist || c.persist > 3 || size > 5*512 || count > 64 ||
            (size && !pointer(40)) || (count && !pointer(56))) return x.fail(invalid_parameter);
        c.target = text(x,pointer(8),wide);
        if (c.target.empty()) return x.fail(invalid_parameter);
        c.has_user = pointer(72);
        c.user = text(x,pointer(72),wide);
        // Domain credentials name their account as DOMAIN\user or user@domain.
        if ((c.type == 2 || c.type == 4) &&
            (c.user.empty() || c.user.find_first_of(u"\\@") == c.user.npos)) return x.fail(bad_username);
        c.has_comment = pointer(16);
        c.comment = text(x,pointer(16),wide);
        c.has_alias = pointer(64);
        c.alias = text(x,pointer(64),wide);
        c.secret.resize(size);
        x.m.read(pointer(40),c.secret.data(),size);
        for (unsigned i = 0; i < count; ++i) {
            const auto at = pointer(56)+24*i;
            Attribute a{text(x,x.m.read<Va>(at),wide),x.m.read<Dword>(at+8),Bytes(x.m.read<Dword>(at+12))};
            if (a.value.size() > 256) return x.fail(invalid_parameter);
            x.m.read(x.m.read<Va>(at+16),a.value.data(),a.value.size());
            c.attributes.push_back(std::move(a));
        }
        if (options & preserve_blob) {
            if (size) return x.fail(invalid_parameter);
            bool found = false;
            for (auto& old : stored(x))
                if (old.type == c.type && same(old.target,c.target)) { c.secret = old.secret; found = true; }
            if (!found) return x.fail(not_found);
        }
        c.written = system_time(x);
        if (c.persist == 1) {
            erase(x,c.type,c.target);
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            s.session.push_back(std::move(c));
            x.c.error(0);
            return 1;
        }
        const auto sealed = protect(x,"CryptProtectData",serialize(c));
        if (!sealed) return x.fail(1312); // ERROR_NO_SUCH_LOGON_SESSION: the credential set cannot be used
        erase(x,c.type,c.target);
        const auto status = with_key(x,[&](Va key) -> unsigned {
            const auto name = encoded(value_name(c.type,c.target),true);
            const auto scratch = CoreOps::scratch(x,name.size()+16+sealed->size());
            const auto data = scratch.address+((name.size()+15) & ~std::size_t{15});
            x.m.write(scratch.address,name.data(),name.size());
            x.m.write(data,sealed->data(),sealed->size());
            return Dword(invoke(x,A,"RegSetValueExW",{key,scratch.address,0,3,data,sealed->size()}));
        });
        x.c.error(status);
        return status == 0;
    };
    static constexpr Handler cred_delete = [](Context& x) -> Va {
        const auto type = x.arg32(1);
        if (!x.arg(0) || !type || type > 6) return x.fail(invalid_parameter);
        if (x.arg32(2)) return x.fail(invalid_flags);
        if (!erase(x,type,text(x,x.arg(0),x.wide()))) return x.fail(not_found);
        return 1;
    };
    static constexpr Handler cred_enumerate = [](Context& x) -> Va {
        // (filter, flags, count, output); a filter is a name or a prefix with '*'
        constexpr Dword all_credentials = 1;
        if (!x.arg(2) || !x.arg(3)) return x.fail(invalid_parameter);
        if (x.arg32(1) & ~all_credentials) return x.fail(invalid_flags);
        if (x.arg32(1) && x.arg(0)) return x.fail(invalid_flags);
        const auto filter = text(x,x.arg(0),x.wide());
        const auto star = filter.find(u'*');
        auto list = stored(x);
        std::erase_if(list,[&](const Credential& c) {
            if (filter.empty()) return false;
            if (star == filter.npos) return !same(c.target,filter);
            return c.target.size() < star || !same(std::u16string_view(c.target).substr(0,star),
                                                   std::u16string_view(filter).substr(0,star));
        });
        if (list.empty()) return x.fail(not_found);
        Block block(8*list.size());
        for (std::size_t i = 0; i < list.size(); ++i) {
            const auto at = block.reserve(80);
            block.link(8*i,at);
            emit(block,at,list[i],x.wide());
        }
        const auto base = block.local(x);
        if (!base) return x.fail(8);
        x.m.write<Dword>(x.arg(2),Dword(list.size()));
        x.m.write<Va>(x.arg(3),base);
        return 1;
    };
    static constexpr Handler cred_domain = [](Context& x) -> Va {
        // (target information, flags, count, output): no network
        // credentials manager selects one of the stored entries.
        if (!x.arg(0) || !x.arg(2) || !x.arg(3)) return x.fail(invalid_parameter);
        x.m.write<Dword>(x.arg(2),0);
        x.m.write<Va>(x.arg(3),0);
        return x.fail(not_found);
    };
    static constexpr Handler cred_marshal = [](Context& x) -> Va {
        const auto type = x.arg32(0);
        if (!x.arg(1) || !x.arg(2) || (type != 1 && type != 2)) return x.fail(invalid_parameter);
        Bytes data;
        if (type == 1) {
            if (x.m.read<Dword>(x.arg(1)) < 24) return x.fail(invalid_parameter);
            data.resize(20);
            x.m.read(x.arg(1)+4,data.data(),20);
        } else {
            const auto user = text(x,x.m.read<Va>(x.arg(1)),true); // the structure is always Unicode
            if (user.empty()) return x.fail(invalid_parameter);
            const auto size = Dword(user.size()*2);
            data.resize(4);
            std::memcpy(data.data(),&size,4);
        }
        auto out = std::u16string(u"@@") + char16_t(digits[type]) + six_bits(data);
        if (type == 2) {
            const auto user = text(x,x.m.read<Va>(x.arg(1)),true);
            Bytes raw(user.size()*2);
            std::memcpy(raw.data(),user.data(),raw.size());
            out += six_bits(raw);
        }
        Block block(0);
        const auto bytes = encoded(out,x.wide());
        block.append(bytes.data(),bytes.size());
        const auto base = block.local(x);
        if (!base) return x.fail(8);
        x.m.write<Va>(x.arg(2),base);
        return 1;
    };
    static constexpr Handler cred_unmarshal = [](Context& x) -> Va {
        if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return x.fail(invalid_parameter);
        const auto result = unmarshal(text(x,x.arg(0),x.wide()));
        x.m.write<Dword>(x.arg(1),result.type);
        if (!result.valid) return x.fail(invalid_parameter);
        Block block(result.type == 1 ? 24 : 8);
        if (result.type == 1) {
            block.put(0,Dword(24));
            for (unsigned i = 0; i < 20; ++i) block.put(4+i,result.hash[i]);
        } else block.string(0,result.user);
        const auto base = block.local(x);
        if (!base) return x.fail(8);
        x.m.write<Va>(x.arg(2),base);
        return 1;
    };
    static constexpr Handler cred_marshaled = [](Context& x) -> Va {
        return unmarshal(text(x,x.arg(0),x.wide())).valid ? 1 : x.fail(invalid_parameter);
    };

    // ---- terminal sessions ------------------------------------------------
    static constexpr Handler wts_processes = [](Context& x) -> Va {
        // (server, reserved, version, output, count)
        if (!x.arg(3) || !x.arg(4) || x.arg32(1) || x.arg32(2) != 1) return x.fail(invalid_parameter);
        const auto list = processes(x);
        Block block(24*list.size());
        const Bytes user(sids::user.begin(),sids::user.end());
        for (std::size_t i = 0; i < list.size(); ++i) {
            block.put(24*i,session_id); block.put(24*i+4,list[i].id);
            block.string(24*i+8,list[i].name,x.wide());
            block.data(24*i+16,user);
        }
        x.m.write<Va>(x.arg(3),block.local(x));
        x.m.write<Dword>(x.arg(4),Dword(list.size()));
        x.c.error(0);
        return 1;
    };
    static constexpr Handler wts_processes_ex = [](Context& x) -> Va {
        // (server, level, session, output, count)
        if (!x.arg(1) || !x.arg(3) || !x.arg(4)) return x.fail(invalid_parameter);
        const auto level = x.m.read<Dword>(x.arg(1)), session = x.arg32(2);
        if (level > 1) return x.fail(invalid_parameter);
        if (level) return x.fail(not_supported);
        constexpr Dword any_session = 0xfffffffe;
        auto list = this_session(session) || session == any_session ? processes(x) : std::vector<Process>{};
        Block block(24*list.size());
        const Bytes user(sids::user.begin(),sids::user.end());
        for (std::size_t i = 0; i < list.size(); ++i) {
            block.put(24*i,session_id); block.put(24*i+4,list[i].id);
            block.string(24*i+8,list[i].name,x.wide());
            block.data(24*i+16,user);
        }
        x.m.write<Va>(x.arg(3),block.local(x));
        x.m.write<Dword>(x.arg(4),Dword(list.size()));
        x.c.error(0);
        return 1;
    };
    static constexpr Handler wts_free = [](Context& x) -> Va { local_free(x,x.arg(0)); return 1; };
    static constexpr Handler wts_free_ex = [](Context& x) -> Va {
        if (x.arg32(0) > 2) return x.fail(invalid_parameter);
        local_free(x,x.arg(1));
        return 1;
    };
    static constexpr Handler wts_sessions = [](Context& x) -> Va {
        // (server, reserved, version, output, count)
        if (!x.arg(3) || !x.arg(4) || x.arg32(1) || x.arg32(2) != 1) return x.fail(invalid_parameter);
        Block block(24);
        block.put(0,session_id);
        block.string(8,u"Console",x.wide());
        block.put(16,Dword(0)); // WTSActive
        x.m.write<Va>(x.arg(3),block.local(x));
        x.m.write<Dword>(x.arg(4),1);
        return 1;
    };
    static constexpr Handler wts_query = [](Context& x) -> Va {
        // (server, session, class, output, bytes)
        if (!x.arg(3) || !x.arg(4)) return x.fail(1784); // ERROR_INVALID_USER_BUFFER
        if (!this_session(x.arg32(1))) return x.fail(2); // ERROR_FILE_NOT_FOUND
        const bool wide = x.wide();
        Block block(0);
        auto string = [&](std::u16string_view value) {
            const auto bytes = encoded(value,wide);
            block.append(bytes.data(),bytes.size(),1);
        };
        switch (x.arg32(2)) {
        case 0: case 1: case 2: case 3: case 10: case 11: string(u""); break; // only remote clients supply these
        case 4: block.put(0,session_id); break;
        case 5: string(user_name(x)); break;
        case 6: string(u"Console"); break;
        case 7: string(computer_name(x)); break;
        case 8: block.put(0,Dword(0)); break;  // WTSActive
        case 9: case 13: block.put(0,Dword(0)); break;
        case 12: case 16: block.put(0,std::uint16_t(0)); break; // console protocol
        case 14: block.reserve(24); break;
        case 15: block.reserve(12); break;
        case 24: { // WTSINFO
            const auto now = system_time(x);
            const std::size_t unit = wide ? 2 : 1, name = 32, domain = name+32*unit, user = domain+17*unit,
                times = (user+21*unit+7) & ~std::size_t{7};
            block.reserve(times+40);
            block.put(4,session_id);
            block.fixed(name,u"Console",32,wide);
            block.fixed(domain,computer_name(x),17,wide);
            block.fixed(user,user_name(x),21,wide);
            block.put(times+32,now);
            break;
        }
        case 25: { // WTSINFOEX, level 1
            const auto now = system_time(x);
            const std::size_t unit = wide ? 2 : 1, name = 20, user = name+33*unit, domain = user+21*unit,
                times = (domain+18*unit+7) & ~std::size_t{7};
            block.reserve(times+64);
            block.put(0,Dword(1));
            block.put(8,session_id);
            block.put(16,Dword(1)); // WTS_SESSIONSTATE_UNLOCK
            block.fixed(name,u"Console",33,wide);
            block.fixed(user,user_name(x),21,wide);
            block.fixed(domain,computer_name(x),18,wide);
            block.put(times+32,now);
            break;
        }
        case 29: block.put(0,std::uint8_t(0)); break; // WTSIsRemoteSession
        default: return x.fail(not_supported);
        }
        const auto size = Dword(block.size());
        x.m.write<Va>(x.arg(3),block.local(x));
        x.m.write<Dword>(x.arg(4),size);
        return 1;
    };

    // ---- LAN Manager ------------------------------------------------------
    static constexpr Handler user_info = [](Context& x) -> Va {
        // (server, user, level, output)
        const auto level = x.arg32(2);
        constexpr std::array<Dword,9> levels{0,1,2,3,4,10,11,20,23};
        if (std::ranges::find(levels,level) == levels.end()) return invalid_level;
        if (const auto error = server(x,x.arg(0))) return error;
        if (!x.arg(1) || !x.arg(3)) return invalid_parameter;
        x.m.write<Va>(x.arg(3),0);
        const auto name = user_name(x);
        if (!same(x.c.wide(x.arg(1)),name)) return 2221; // NERR_UserNotFound
        constexpr Dword normal_account = 0x201; // UF_SCRIPT | UF_NORMAL_ACCOUNT
        Block block(level == 0 ? 8 : level == 1 ? 56 : level == 10 ? 32 : 40);
        block.string(0,name);
        switch (level) {
        case 0: break;
        case 1:
            block.put(20,Dword(1)); // USER_PRIV_USER
            for (unsigned at : {24u,32u,48u}) block.string(at,u"");
            block.put(40,normal_account);
            break;
        case 10:
            for (unsigned at : {8u,16u}) block.string(at,u"");
            block.string(24,name);
            break;
        case 23:
            block.string(8,name);
            block.string(16,u"");
            block.put(24,normal_account);
            block.data(32,Bytes(sids::user.begin(),sids::user.end()));
            break;
        default: return not_supported;
        }
        return deliver(x,x.arg(3),block);
    };
    static constexpr Handler denied = [](Context& x) -> Va {
        const auto error = server(x,x.arg(0));
        return error ? error : access_denied;
    };
    static constexpr Handler no_shares = [](Context& x) -> Va {
        const auto error = server(x,x.arg(0));
        return error ? error : 2114; // NERR_ServerNotStarted
    };
    static constexpr Handler no_domain = [](Context& x) -> Va {
        if (x.arg(2)) x.m.write<Va>(x.arg(2),0);
        return 2453; // NERR_DCNotFound
    };
    static constexpr auto lan_text = [](Context& x, const std::u16string& value, Va output, Va length) -> Va {
        const auto capacity = x.m.read<Dword>(length), needed = Dword(value.size()+1);
        x.m.write<Dword>(length,needed);
        if (!output || capacity < needed) return insufficient_buffer;
        const auto bytes = encoded(value,true);
        x.m.write(output,bytes.data(),bytes.size());
        return 0;
    };
    static constexpr Handler http_from_unc = [](Context& x) -> Va {
        // \\server[@SSL][@port]\path -> http[s]://server[:port]/path
        if (!x.arg(0) || !x.arg(2)) return invalid_parameter;
        auto path = x.c.wide(x.arg(0));
        std::ranges::replace(path,u'/',u'\\');
        constexpr unsigned bad_net_name = 67;
        if (!path.starts_with(u"\\\\") || path.size() < 3 || path[2] == u'\\') return bad_net_name;
        auto end = path.find(u'\\',2);
        auto host = path.substr(2,end == path.npos ? end : end-2);
        auto rest = end == path.npos ? std::u16string{} : path.substr(end+1);
        if (host == u"." || rest.starts_with(u"\\") || rest.ends_with(u"\\\\") || rest.find(u':') != rest.npos)
            return bad_net_name;
        if (rest.ends_with(u"\\")) rest.pop_back();
        bool secure = false;
        std::u16string port;
        if (const auto at = host.find(u'@'); at != host.npos) {
            auto options = host.substr(at+1);
            host.resize(at);
            const auto next = options.find(u'@');
            const auto first = options.substr(0,next);
            if (same(first,u"SSL")) {
                secure = true;
                if (next != options.npos) port = options.substr(next+1);
            } else if (next == options.npos) port = first;
            else return invalid_parameter;
            if (!std::ranges::all_of(port,[](char16_t c) { return c >= u'0' && c <= u'9'; })) return invalid_parameter;
            if (port == (secure ? u"443" : u"80")) port.clear();
        }
        std::ranges::replace(rest,u'\\',u'/');
        auto url = std::u16string(secure ? u"https://" : u"http://")+host;
        if (!port.empty()) url += u":"+port;
        if (!rest.empty()) url += u"/"+rest;
        return lan_text(x,url,x.arg(1),x.arg(2));
    };
    static constexpr Handler unc_from_http = [](Context& x) -> Va {
        if (!x.arg(0) || !x.arg(2)) return invalid_parameter;
        const auto url = x.c.wide(x.arg(0));
        const auto colon = url.find(u':');
        if (colon == url.npos) return invalid_parameter;
        const auto scheme = url.substr(0,colon);
        const bool secure = same(scheme,u"https");
        if (!secure && !same(scheme,u"http")) return invalid_parameter;
        constexpr unsigned bad_net_name = 67;
        auto rest = url.substr(colon+1);
        if (!rest.starts_with(u"//")) return bad_net_name;
        rest.erase(0,2);
        const auto slash = rest.find(u'/');
        auto host = rest.substr(0,slash);
        auto path = slash == rest.npos ? std::u16string{} : rest.substr(slash+1);
        while (path.ends_with(u'/')) path.pop_back();
        std::u16string port;
        if (const auto at = host.find(u':'); at != host.npos) {
            port = host.substr(at+1);
            host.resize(at);
            Dword number = 0;
            for (auto c : port) {
                if (c < u'0' || c > u'9' || (number = number*10+(c-u'0')) > 65535) return bad_net_path;
            }
            if (port.empty()) return bad_net_path;
            if (number == (secure ? 443u : 80u)) port.clear();
        }
        if (host.empty()) return bad_net_path;
        std::ranges::replace(path,u'/',u'\\');
        auto unc = u"\\\\"+host;
        if (secure) unc += u"@SSL";
        if (!port.empty()) unc += u"@"+port;
        unc += u"\\DavWWWRoot";
        if (!path.empty()) unc += u"\\"+path;
        return lan_text(x,unc,x.arg(1),x.arg(2));
    };

    static constexpr Entry entries[]{
        {A,"AccessCheck",access_check},
        {Z,"AuthzInitializeResourceManager",[](Context& x) -> Va {
            // (flags, access callback, compute groups, free groups, name, output)
            if (!x.arg(5)) return x.fail(invalid_parameter);
            if (x.arg32(0) & ~0x1fu) return x.fail(invalid_parameter);
            if (x.arg(1) || x.arg(2) || x.arg(3)) return x.fail(not_supported); // conditional ACEs and dynamic groups
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            const auto handle = s.next_handle += 16;
            s.managers.emplace(handle,true);
            x.m.write<Va>(x.arg(5),handle);
            return 1;
        }},
        {Z,"AuthzFreeResourceManager",[](Context& x) -> Va {
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            return s.managers.erase(x.arg(0)) ? 1 : x.fail(6);
        }},
        {Z,"AuthzInitializeContextFromToken",[](Context& x) -> Va {
            // (flags, token, manager, expiration, identifier, group arguments, output)
            if (!x.arg(6) || x.arg32(0)) return x.fail(invalid_parameter);
            if (!manager(x,x.arg(2))) return x.fail(invalid_parameter);
            auto subjects = token_subjects(x,x.arg(1));
            return subjects ? new_context(x,x.arg(6),std::move(*subjects)) : 0;
        }},
        {Z,"AuthzInitializeContextFromSid",[](Context& x) -> Va {
            constexpr Dword skip_groups = 2;
            if (!x.arg(6) || !x.arg(1) || (x.arg32(0) & ~0xeu)) return x.fail(invalid_parameter);
            if (!manager(x,x.arg(2))) return x.fail(invalid_parameter);
            Bytes sid;
            try { sid = read_sid(x.m,x.arg(1)); }
            catch (const std::invalid_argument&) { return x.fail(1337); } // ERROR_INVALID_SID
            return new_context(x,x.arg(6),account_subjects(x,sid,!(x.arg32(0) & skip_groups)));
        }},
        {Z,"AuthzInitializeContextFromAuthzContext",[](Context& x) -> Va {
            // (flags, context, expiration, identifier, group arguments, output)
            if (!x.arg(5) || x.arg32(0)) return x.fail(invalid_parameter);
            std::vector<Subject> copy;
            {
                auto& s = state(x);
                std::lock_guard lock(s.mutex);
                const auto it = s.contexts.find(x.arg(1));
                if (it == s.contexts.end()) return x.fail(6);
                copy = it->second;
            }
            return new_context(x,x.arg(5),std::move(copy));
        }},
        {Z,"AuthzFreeContext",[](Context& x) -> Va {
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            return s.contexts.erase(x.arg(0)) ? 1 : x.fail(6);
        }},
        {Z,"AuthzAccessCheck",[](Context& x) -> Va {
            // (flags, context, request, audit event, descriptor, more
            //  descriptors, their count, reply, cached results)
            const auto request = x.arg(2), reply = x.arg(7);
            if (!request || !reply) return x.fail(invalid_parameter);
            std::vector<Subject> subjects;
            {
                auto& s = state(x);
                std::lock_guard lock(s.mutex);
                const auto it = s.contexts.find(x.arg(1));
                if (it == s.contexts.end()) return x.fail(6);
                subjects = it->second;
            }
            if (x.m.read<Dword>(request+24) || x.arg32(6) || x.arg(8)) return x.fail(not_supported);
            const auto results = x.m.read<Dword>(reply);
            const auto masks = x.m.read<Va>(reply+8), audits = x.m.read<Va>(reply+16), errors = x.m.read<Va>(reply+24);
            if (results != 1 || !masks || !errors) return x.fail(invalid_parameter);
            const auto d = parse_descriptor(x.m,x.arg(4));
            if (!d || !d->owner) return x.fail(invalid_security_descriptor);
            const auto self = x.m.read<Va>(request+8);
            Granted result{};
            try {
                result = evaluate(x.m,*d,subjects,self ? read_sid(x.m,self) : Bytes{},x.m.read<Dword>(request),0x1fffff);
            } catch (const std::invalid_argument&) { return x.fail(invalid_security_descriptor); }
            x.m.write<Dword>(masks,result.mask);
            if (audits) x.m.write<Dword>(audits,0);
            x.m.write<Dword>(errors,result.allowed ? 0 : access_denied);
            return 1;
        }},

        {A,"CredReadW",cred_read},{A,"CredReadA",cred_read},
        {A,"CredWriteW",cred_write},{A,"CredWriteA",cred_write},
        {A,"CredDeleteW",cred_delete},{A,"CredDeleteA",cred_delete},
        {A,"CredEnumerateW",cred_enumerate},{A,"CredEnumerateA",cred_enumerate},
        {A,"CredReadDomainCredentialsW",cred_domain},{A,"CredReadDomainCredentialsA",cred_domain},
        {A,"CredMarshalCredentialW",cred_marshal},{A,"CredMarshalCredentialA",cred_marshal},
        {A,"CredUnmarshalCredentialW",cred_unmarshal},{A,"CredUnmarshalCredentialA",cred_unmarshal},
        {A,"CredIsMarshaledCredentialW",cred_marshaled},{A,"CredIsMarshaledCredentialA",cred_marshaled},
        {A,"CredFree",[](Context& x) -> Va { local_free(x,x.arg(0)); return 0; }},
        {A,"CredGetSessionTypes",[](Context& x) -> Va {
            if (!x.arg(1)) return x.fail(invalid_parameter);
            for (Dword i = 0; i < x.arg32(0); ++i)
                x.m.write<Dword>(x.arg(1)+4*i,i && i <= 6 ? 3 : 0); // CRED_PERSIST_ENTERPRISE
            return 1;
        }},

        {W,"WTSEnumerateProcessesW",wts_processes},{W,"WTSEnumerateProcessesA",wts_processes},
        {W,"WTSEnumerateProcessesExW",wts_processes_ex},{W,"WTSEnumerateProcessesExA",wts_processes_ex},
        {W,"WTSFreeMemory",wts_free},
        {W,"WTSFreeMemoryExW",wts_free_ex},{W,"WTSFreeMemoryExA",wts_free_ex},
        {W,"WTSEnumerateSessionsW",wts_sessions},{W,"WTSEnumerateSessionsA",wts_sessions},
        {W,"WTSQuerySessionInformationW",wts_query},{W,"WTSQuerySessionInformationA",wts_query},
        // Only a service that runs as LocalSystem may take a user's token.
        {W,"WTSQueryUserToken",[](Context& x) -> Va { return x.fail(x.arg(1) ? 1314 : invalid_parameter); }},
        {W,"WTSOpenServerW",[](Context& x) -> Va { return server(x,x.arg(0)) ? x.fail(1722) : 0; }},
        {W,"WTSCloseServer",[](Context&) -> Va { return 0; }},

        {N,"NetApiBufferSize",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return invalid_parameter;
            x.m.write<Dword>(x.arg(1),Dword(invoke(x,K,"LocalSize",{x.arg(0)})));
            return 0;
        }},
        {N,"NetApiBufferReallocate",[](Context& x) -> Va {
            // (old block, size, output)
            if (!x.arg(2)) return invalid_parameter;
            const auto old = x.arg(0);
            const Va size = x.arg32(1);
            if (!size) {
                local_free(x,old);
                x.m.write<Va>(x.arg(2),0);
                return 0;
            }
            const auto block = invoke(x,K,"LocalAlloc",{0x40,size});
            if (!block) return 8;
            if (old) {
                Bytes copy(std::min<Va>(size,invoke(x,K,"LocalSize",{old})));
                x.m.read(old,copy.data(),copy.size());
                x.m.write(block,copy.data(),copy.size());
                local_free(x,old);
            }
            x.m.write<Va>(x.arg(2),block);
            return 0;
        }},
        {N,"NetpGetComputerName",[](Context& x) -> Va {
            if (!x.arg(0)) return invalid_parameter;
            Block block(0);
            const auto name = encoded(computer_name(x),true);
            block.append(name.data(),name.size());
            return deliver(x,x.arg(0),block);
        }},
        {N,"NetUserGetInfo",user_info},
        {N,"NetUserAdd",denied},{N,"NetUserDel",denied},{N,"NetUserSetInfo",denied},
        {N,"NetLocalGroupAdd",denied},{N,"NetLocalGroupDel",denied},{N,"NetLocalGroupAddMembers",denied},
        {N,"NetLocalGroupDelMembers",denied},{N,"NetUserChangePassword",denied},
        {N,"NetUserEnum",[](Context& x) -> Va {
            // (server, level, filter, output, length, read, total, resume)
            if (!x.arg(3) || !x.arg(5) || !x.arg(6)) return invalid_parameter;
            if (const auto error = server(x,x.arg(0))) return error;
            if (x.arg32(1)) return x.arg32(1) > 23 ? invalid_level : not_supported;
            Block block(8);
            block.string(0,user_name(x));
            x.m.write<Dword>(x.arg(5),1);
            x.m.write<Dword>(x.arg(6),1);
            return deliver(x,x.arg(3),block);
        }},
        {N,"NetUserGetLocalGroups",[](Context& x) -> Va {
            // (server, user, level, flags, output, length, read, total)
            if (!x.arg(1) || !x.arg(4) || !x.arg(6) || !x.arg(7)) return invalid_parameter;
            if (x.arg32(2)) return invalid_level;
            if (const auto error = server(x,x.arg(0))) return error;
            auto user = x.c.wide(x.arg(1));
            if (const auto slash = user.rfind(u'\\'); slash != user.npos) user.erase(0,slash+1);
            if (!same(user,user_name(x))) return 2221;
            Block block(8);
            block.string(0,u"Users");
            x.m.write<Dword>(x.arg(6),1);
            x.m.write<Dword>(x.arg(7),1);
            return deliver(x,x.arg(4),block);
        }},
        {N,"NetQueryDisplayInformation",[](Context& x) -> Va {
            // (server, level, index, count, length, returned, output)
            if (!x.arg(5) || !x.arg(6)) return invalid_parameter;
            if (const auto error = server(x,x.arg(0))) return error;
            if (x.arg32(1) != 1) return x.arg32(1) && x.arg32(1) < 4 ? not_supported : invalid_level;
            Block block(40);
            const auto name = user_name(x);
            block.string(0,name);
            block.string(8,u"");
            block.put(16,Dword(0x201));
            block.string(24,name);
            block.put(32,sids::user_rid);
            block.put(36,Dword(1));
            x.m.write<Dword>(x.arg(5),x.arg32(2) ? 0 : 1);
            return deliver(x,x.arg(6),block);
        }},
        {N,"NetUserModalsGet",[](Context& x) -> Va {
            // (server, level, output)
            if (!x.arg(2)) return invalid_parameter;
            if (const auto error = server(x,x.arg(0))) return error;
            const auto level = x.arg32(1);
            if (level > 3) return invalid_level;
            if (level == 1) return not_supported;
            Block block(level == 0 ? 20 : level == 2 ? 16 : 12);
            if (level == 0) {
                // No minimum length, age or history, and no forced logoff.
                block.put(4,~0u); block.put(12,~0u);
            } else if (level == 2) {
                block.string(0,computer_name(x));
                Bytes domain(sids::user.begin(),sids::user.end()-4);
                domain[1] = 4;
                block.data(8,domain);
            } else { block.put(0,Dword(600)); block.put(4,Dword(600)); } // no lockout threshold
            return deliver(x,x.arg(2),block);
        }},
        {N,"NetLocalGroupGetInfo",[](Context& x) -> Va {
            // (server, group, level, output)
            if (!x.arg(1) || !x.arg(3)) return invalid_parameter;
            if (const auto error = server(x,x.arg(0))) return error;
            if (x.arg32(2) > 1) return invalid_level;
            const auto name = x.c.wide(x.arg(1));
            for (const auto known : {std::u16string_view(u"Administrators"),std::u16string_view(u"Users")}) {
                if (!same(name,known)) continue;
                Block block(x.arg32(2) ? 16 : 8);
                block.string(0,known);
                if (x.arg32(2)) block.string(8,u"");
                return deliver(x,x.arg(3),block);
            }
            return 2220; // NERR_GroupNotFound
        }},
        {N,"NetLocalGroupGetMembers",[](Context& x) -> Va {
            // (server, group, level, output, length, read, total, resume)
            if (!x.arg(1) || !x.arg(3) || !x.arg(5) || !x.arg(6)) return invalid_parameter;
            if (const auto error = server(x,x.arg(0))) return error;
            const auto level = x.arg32(2);
            if (level > 3) return invalid_level;
            const auto name = x.c.wide(x.arg(1));
            // The account can approve elevation, so it administers the machine.
            if (!same(name,u"Administrators") && !same(name,u"Users")) return 2220;
            if (level == 1 || level == 2) return not_supported;
            Block block(8);
            if (level == 0) block.data(0,Bytes(sids::user.begin(),sids::user.end()));
            else block.string(0,computer_name(x)+u"\\"+user_name(x));
            x.m.write<Dword>(x.arg(5),1);
            x.m.write<Dword>(x.arg(6),1);
            return deliver(x,x.arg(3),block);
        }},
        {N,"NetWkstaGetInfo",[](Context& x) -> Va {
            // (server, level, output)
            if (!x.arg(2)) return invalid_parameter;
            if (const auto error = server(x,x.arg(0))) return error;
            const auto level = x.arg32(1);
            if (level < 100 || level > 102) return invalid_level;
            Block block(level == 100 ? 32 : level == 101 ? 40 : 48);
            block.put(0,Dword(500)); // PLATFORM_ID_NT
            block.string(8,computer_name(x));
            block.string(16,u"WORKGROUP");
            block.put(24,Dword(10)); block.put(28,Dword(0)); // Windows 10
            if (level > 100) block.string(32,u"");
            if (level > 101) block.put(40,Dword(1)); // logged-on users
            return deliver(x,x.arg(2),block);
        }},
        {N,"NetWkstaUserGetInfo",[](Context& x) -> Va {
            // (reserved, level, output)
            if (!x.arg(2) || x.arg(0)) return invalid_parameter;
            const auto level = x.arg32(1);
            Block block(level == 1 ? 32 : 8);
            if (level == 0) block.string(0,user_name(x));
            else if (level == 1) {
                block.string(0,user_name(x));
                const auto machine = computer_name(x);
                block.string(8,machine);
                block.string(16,u"");
                block.string(24,machine);
            } else if (level == 1101) block.string(0,u"");
            else return invalid_level;
            return deliver(x,x.arg(2),block);
        }},
        {N,"NetWkstaTransportEnum",[](Context& x) -> Va {
            // (server, level, output, length, read, total, resume)
            if (x.arg32(1)) return invalid_level;
            if (const auto error = server(x,x.arg(0))) return error;
            return 1231; // ERROR_NETWORK_UNREACHABLE: no redirector transports
        }},
        {N,"NetShareEnum",no_shares},{N,"NetShareGetInfo",no_shares},{N,"NetShareAdd",no_shares},
        {N,"NetShareDel",no_shares},{N,"NetServerGetInfo",no_shares},{N,"NetSessionEnum",no_shares},
        {N,"NetServerEnum",[](Context& x) -> Va {
            if (x.arg(2)) x.m.write<Va>(x.arg(2),0);
            return 6118; // ERROR_NO_BROWSER_SERVERS_FOUND
        }},
        {N,"NetGetDCName",no_domain},{N,"NetGetAnyDCName",no_domain},
        {N,"DsGetDcNameW",[](Context& x) -> Va {
            // (computer, domain, GUID, site, flags, output)
            if (!x.arg(5)) return invalid_parameter;
            x.m.write<Va>(x.arg(5),0);
            return 1355; // ERROR_NO_SUCH_DOMAIN
        }},
        {N,"DsRoleGetPrimaryDomainInformation",[](Context& x) -> Va {
            // (server, level, output)
            const auto level = x.arg32(1);
            if (!x.arg(2) || !level || level > 3) return invalid_parameter;
            if (const auto error = server(x,x.arg(0))) return error;
            Block block(level == 1 ? 48 : level == 2 ? 8 : 4);
            // Basic: a standalone workstation in a workgroup. The other
            // levels report no upgrade and an idle machine.
            if (level == 1) block.string(8,u"WORKGROUP");
            return deliver(x,x.arg(2),block);
        }},
        {N,"DsRoleFreeMemory",[](Context& x) -> Va { local_free(x,x.arg(0)); return 0; }},
        {N,"DavGetHTTPFromUNCPath",http_from_unc},
        {N,"DavGetUNCFromHTTPPath",unc_from_http},
    };
    return entries;
}

} // namespace transmute::win64
