// The parts of advapi32 around the registry, accounts and services: indirect
// registry strings, remote registries, the event log, the local security
// policy, service queries, event tracing control and logons.
//
// The guest runs as one standard user of a stand-alone machine. Questions are
// answered for that user; what an administrator or a privilege would be
// needed for fails with the documented error, and nothing is pretended.
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/thread_pool.hpp"

#include <array>
#include <map>
#include <set>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using service::Block, service::Bytes;
constexpr std::string_view A = "advapi32.dll";
constexpr Va machine_root = 0x80000002, users_root = 0x80000003, performance_root = 0x80000004, user_root = 0x80000001;

struct Error { unsigned code; };

// A BOOL service, and a service that returns the error code itself.
template <class Body> Va boolean(Context& x, Body body) {
    try { body(); return 1; }
    catch (const Error& e) { x.c.error(e.code); }
    catch (const MemoryFault&) { x.c.error(998); }
    return 0;
}
template <class Body> Va code(Body body) {
    try { return unsigned(body()); }
    catch (const Error& e) { return e.code; }
    catch (const MemoryFault&) { return 998; }
}

// Whether a computer name, with or without leading backslashes, is this one.
bool local_machine(Context& x, std::u16string_view name) {
    while (name.starts_with(u'\\')) name.remove_prefix(1);
    if (name.empty() || name == u"." || service::same(name,u"localhost")) return true;
    const auto space = CoreOps::scratch(x,256);
    x.m.write<Dword>(space.address,100);
    return Dword(CoreOps::invoke(x,K,"GetComputerNameW",{space.address+8,space.address})) &&
           service::same(name,x.c.wide(space.address+8,100));
}

// ---- Registry ----

struct RegistryValue { Dword type; Bytes data; };
RegistryValue read_value(Context& x, Va key, std::u16string_view name) {
    const auto text = service::encoded(name,true);
    auto space = CoreOps::scratch(x,16+text.size());
    x.m.write(space.address+16,text.data(),text.size());
    for (Va capacity = 4096;; capacity *= 2) {
        const auto buffer = CoreOps::scratch(x,capacity);
        x.m.write(space.address,Dword(capacity));
        const auto error = Dword(CoreOps::invoke(x,A,"RegQueryValueExW",
            {key,space.address+16,0,space.address+4,buffer.address,space.address}));
        if (error == 234 && capacity < (1u << 24)) continue;
        if (error) throw Error{error};
        RegistryValue out{x.m.read<Dword>(space.address+4),Bytes(x.m.read<Dword>(space.address))};
        x.m.read(buffer.address,out.data.data(),out.data.size());
        return out;
    }
}
std::u16string string_of(const Bytes& data) {
    std::u16string text(data.size()/2,u'\0');
    std::memcpy(text.data(),data.data(),text.size()*2);
    return text.substr(0,text.find(u'\0'));
}
std::u16string expand(Context& x, std::u16string_view text) {
    const auto source = service::encoded(text,true);
    const auto in = CoreOps::scratch(x,source.size());
    const auto out = CoreOps::scratch(x,65536);
    x.m.write(in.address,source.data(),source.size());
    const auto length = Dword(CoreOps::invoke(x,K,"ExpandEnvironmentStringsW",{in.address,out.address,32767}));
    if (!length || length > 32767) throw Error{length ? 234u : x.c.error()};
    return x.c.wide(out.address,32768);
}

struct Module { // a library loaded for its resources only
    Context& x;
    Va handle;
    ~Module() { CoreOps::invoke(x,K,"FreeLibrary",{handle}); }
};
// The text behind "@file,-id": file is relative to `directory` or, without
// one, to the current directory.
std::u16string resource_text(Context& x, std::u16string source, std::u16string directory) {
    const auto comma = source.rfind(u',');
    if (!source.starts_with(u'@') || comma == source.npos || comma < 2 || source.substr(comma+1,1) != u"-") throw Error{13};
    unsigned id = 0;
    for (const auto ch : std::u16string_view(source).substr(comma+2)) {
        if (ch < u'0' || ch > u'9') break;
        id = id*10+(ch-u'0');
    }
    auto file = source.substr(1,comma-1);
    const bool absolute = file.starts_with(u'\\') || (file.size() > 1 && file[1] == u':');
    if (!absolute && !directory.empty()) file = directory+(directory.ends_with(u'\\') ? u"" : u"\\")+file;
    const auto text = service::encoded(file,true);
    const auto in = CoreOps::scratch(x,text.size());
    const auto full = CoreOps::scratch(x,65536);
    x.m.write(in.address,text.data(),text.size());
    if (const auto n = Dword(CoreOps::invoke(x,K,"GetFullPathNameW",{in.address,32767,full.address,0})); !n || n >= 32767)
        throw Error{x.c.error()};
    if (Dword(CoreOps::invoke(x,K,"GetFileAttributesW",{full.address})) == ~Dword{}) throw Error{2};
    // LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE
    const auto library = CoreOps::invoke(x,K,"LoadLibraryExW",{full.address,0,0x22});
    if (!library) throw Error{x.c.error()};
    const Module module{x,library};
    if (!CoreOps::invoke(x,K,"FindResourceW",{library,id/16+1,6})) throw Error{1814};
    const auto buffer = CoreOps::scratch(x,65536);
    if (!Dword(CoreOps::invoke(x,"user32.dll","LoadStringW",{library,id,buffer.address,32767}))) throw Error{1168};
    return x.c.wide(buffer.address,32768);
}
// (key, value, out, size, needed*, flags, directory)
Va load_indirect_string(Context& x) {
    if (!x.wide()) return 120; // the narrow function has never existed
    return code([&]() -> unsigned {
        const auto out = x.arg(2);
        const auto size = x.arg32(3), flags = x.arg32(5);
        if (size & 1 || flags & ~1u || (flags && x.arg(4)) || (!out && size)) return 87;
        const auto value = read_value(x,x.arg(0),service::text(x,x.arg(1),true));
        if (value.type != 1 && value.type != 2) return 13;
        auto text = resource_text(x,expand(x,string_of(value.data)),service::text(x,x.arg(6),true));
        const auto needed = Dword(text.size()*2+2);
        put(x,x.arg(4),needed);
        if (size < needed) {
            if (!flags || size < 2) return 234;
            text.resize(size/2-1);
        }
        x.m.write(out,text.c_str(),text.size()*2+2);
        return 0;
    });
}
Va connect_registry(Context& x) { // (machine, key, out*); RegConnectRegistryEx adds flags before out
    return code([&]() -> unsigned {
        const auto out = x.arg(x.name.find("Ex") != x.name.npos ? 3 : 2);
        const Va key = Dword(x.arg(1));
        if (!out) return 87;
        if (key != machine_root && key != users_root && key != performance_root) return 6;
        if (!local_machine(x,service::text(x,x.arg(0),x.wide()))) return 53; // ERROR_BAD_NETPATH
        return Dword(CoreOps::invoke(x,A,"RegOpenKeyExW",{key,0,0,0x02000000,out}));
    });
}
Va hive_privilege(Context&) { return 1314; } // SeBackupPrivilege or SeRestorePrivilege
Va app_hive(Context& x) { // (file, key*, access, options, reserved): hive files cannot be read here
    if (!x.arg(0) || !x.arg(1) || x.arg32(4)) return 87;
    return code([&] { x.m.write<Va>(x.arg(1),0); return 50; });
}
// (key, VALENT*, count, buffer, size*). VALENT: name, length, data, type.
Va query_multiple(Context& x) {
    return code([&]() -> unsigned {
        const auto count = x.arg32(2);
        if (!x.arg(1) || !x.arg(4)) return 87;
        const auto capacity = x.m.read<Dword>(x.arg(4));
        std::vector<RegistryValue> values;
        Dword total = 0;
        for (Dword i = 0; i < count; ++i) {
            auto value = read_value(x,x.arg(0),service::text(x,x.m.read<Va>(x.arg(1)+32*i),x.wide()));
            if (!x.wide() && (value.type == 1 || value.type == 2 || value.type == 7)) {
                std::u16string text(value.data.size()/2,u'\0');
                std::memcpy(text.data(),value.data.data(),text.size()*2);
                const auto bytes = service::narrow(text);
                value.data.assign(bytes.begin(),bytes.end());
            }
            total += Dword(value.data.size());
            values.push_back(std::move(value));
        }
        x.m.write(x.arg(4),total);
        if (!x.arg(3) || capacity < total) return 234;
        auto at = x.arg(3);
        for (Dword i = 0; i < count; ++i) {
            const auto entry = x.arg(1)+32*i;
            x.m.write(at,values[i].data.data(),values[i].data.size());
            x.m.write(entry+8,Dword(values[i].data.size()));
            x.m.write(entry+16,at);
            x.m.write(entry+24,values[i].type);
            at += values[i].data.size();
        }
        return 0;
    });
}
Va reflection(Context& x) { // no key is reflected between the two views
    return code([&]() -> unsigned {
        if (x.name == "RegQueryReflectionKey") x.m.write<Dword>(x.arg(1),1);
        return 0;
    });
}
Va user_classes(Context& x) { // (token, options, access, out*)
    return code([&]() -> unsigned {
        if (x.arg32(1) || !x.arg(3)) return 87;
        if (!CoreOps::is_token(x,x.arg(0))) return 6;
        const auto path = service::encoded(u"Software\\Classes",true);
        const auto space = CoreOps::scratch(x,path.size());
        x.m.write(space.address,path.data(),path.size());
        return Dword(CoreOps::invoke(x,A,"RegOpenKeyExW",{user_root,space.address,0,x.arg32(2),x.arg(3)}));
    });
}
Va override_key(Context& x) { // (predefined key, replacement or 0)
    if (Dword(x.arg(0)) < 0x80000000 || Dword(x.arg(0)) > 0x80000006) return 6;
    return x.arg(1) ? 50 : 0; // the predefined keys are always the real ones
}
Va no_registry_cache(Context&) { return 0; }

// ---- Time zones, from the machine's time zone keys ----
// DYNAMIC_TIME_ZONE_INFORMATION: bias, standard name[32], date, bias,
// daylight name[32], date, bias, key name[128], daylight time disabled.
// The TZI value is bias, standard bias, daylight bias and the two dates.
constexpr std::u16string_view zones = u"Software\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones";
struct Key { // an open registry key
    Context& x;
    Va handle{};
    Key(Context& context, Va parent, std::u16string_view path) : x(context) {
        const auto text = service::encoded(path,true);
        const auto space = CoreOps::scratch(x,8+text.size());
        x.m.write(space.address+8,text.data(),text.size());
        if (const auto error = Dword(CoreOps::invoke(x,A,"RegOpenKeyExW",{parent,space.address+8,0,0x20019,space.address})))
            throw Error{error};
        handle = x.m.read<Va>(space.address);
    }
    ~Key() { CoreOps::invoke(x,A,"RegCloseKey",{handle}); }
    Key(const Key&) = delete;
};
Va enumerate_zones(Context& x) { // (index, information*)
    return code([&]() -> unsigned {
        if (!x.arg(1)) return 87;
        std::optional<Key> root;
        try { root.emplace(x,machine_root,zones); }
        catch (const Error&) { return 259; }
        const auto space = CoreOps::scratch(x,1024);
        x.m.write<Dword>(space.address,256);
        if (const auto error = Dword(CoreOps::invoke(x,A,"RegEnumKeyExW",
            {root->handle,x.arg32(0),space.address+8,space.address,0,0,0,0}))) return error;
        const auto name = x.c.wide(space.address+8,256);
        const Key zone(x,root->handle,name);
        const auto rule = read_value(x,zone.handle,u"TZI").data;
        if (rule.size() != 44) return 13;
        Block out(432);
        const auto copy = [&](std::size_t to, std::size_t from, std::size_t size) {
            for (std::size_t i = 0; i < size; ++i) out.put(to+i,rule[from+i]);
        };
        copy(0,0,4), copy(68,12,16), copy(84,4,4), copy(152,28,16), copy(168,8,4);
        out.fixed(4,string_of(read_value(x,zone.handle,u"Std").data),32,true);
        out.fixed(88,string_of(read_value(x,zone.handle,u"Dlt").data),32,true);
        out.fixed(172,name,128,true);
        out.write(x.m,x.arg(1));
        return 0;
    });
}
Va zone_years(Context& x) { // (information*, first*, last*): only zones whose rules changed have years
    return code([&]() -> unsigned {
        if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return 87;
        const auto name = x.c.wide(x.arg(0)+172,128);
        try {
            const Key years(x,machine_root,std::u16string(zones)+u"\\"+name+u"\\Dynamic DST");
            const auto number = [&](std::u16string_view value) {
                const auto data = read_value(x,years.handle,value).data;
                Dword out{};
                if (data.size() != 4) throw Error{13};
                std::memcpy(&out,data.data(),4);
                return out;
            };
            const auto first = number(u"FirstEntry"), last = number(u"LastEntry");
            x.m.write(x.arg(1),first);
            x.m.write(x.arg(2),last);
            return 0;
        } catch (const Error&) { return 2; }
    });
}

// ---- Event log ----
// ReportEvent's records are not kept, so every log exists and is empty.
struct EventLogs { std::set<Va> open; Va next = 0x7fd00000; };
template <class Body> auto with_logs(Context& x, Body body) { return CoreOps::with_state<EventLogs>(x,"advapi.eventlog",body); }
void check_log(Context& x) {
    if (!with_logs(x,[&](EventLogs& logs) { return logs.open.contains(x.arg(0)); })) throw Error{6};
}
Va open_log(Context& x) { // (server, log)
    Va result = 0;
    boolean(x,[&] {
        if (!x.arg(1)) throw Error{87};
        if (!local_machine(x,service::text(x,x.arg(0),x.wide()))) throw Error{1722};
        if (service::text(x,x.arg(1),x.wide()).empty()) throw Error{87};
        result = with_logs(x,[](EventLogs& logs) { return *logs.open.insert(logs.next += 16).first; });
    });
    return result;
}
Va open_backup_log(Context& x) { // (server, file)
    boolean(x,[&] {
        if (!x.arg(1)) throw Error{87};
        if (!local_machine(x,service::text(x,x.arg(0),x.wide()))) throw Error{1722};
        const auto attributes = Dword(CoreOps::invoke(x,K,x.wide() ? "GetFileAttributesW" : "GetFileAttributesA",{x.arg(1)}));
        throw Error{attributes == ~Dword{} ? x.c.error() : 1500u}; // ERROR_EVENTLOG_FILE_CORRUPT
    });
    return 0;
}
Va close_log(Context& x) {
    return boolean(x,[&] { if (!with_logs(x,[&](EventLogs& logs) { return logs.open.erase(x.arg(0)); })) throw Error{6}; });
}
Va count_log(Context& x) { // (log, number*): records, or the oldest record's number
    return boolean(x,[&] {
        if (!x.arg(1)) throw Error{87};
        check_log(x);
        x.m.write<Dword>(x.arg(1),0);
    });
}
Va read_log(Context& x) { // (log, flags, record, buffer, size, read*, needed*)
    return boolean(x,[&] {
        const auto flags = x.arg32(1);
        const auto one = [&](Dword a, Dword b) { return bool(flags & a) != bool(flags & b); };
        if (!x.arg(3) || !x.arg(5) || !x.arg(6) || !one(1,2) || !one(4,8)) throw Error{87};
        check_log(x);
        x.m.write<Dword>(x.arg(5),0);
        x.m.write<Dword>(x.arg(6),0);
        throw Error{38}; // ERROR_HANDLE_EOF
    });
}
Va log_information(Context& x) { // (log, level, buffer, size, needed*)
    return boolean(x,[&] {
        if (x.arg32(1)) throw Error{124}; // ERROR_INVALID_LEVEL
        if (!x.arg(2) || !x.arg(4)) throw Error{x.arg(0) ? 1780u : 6u}; // RPC_X_NULL_REF_POINTER
        check_log(x);
        x.m.write<Dword>(x.arg(4),4);
        if (x.arg32(3) < 4) throw Error{122};
        x.m.write<Dword>(x.arg(2),0); // not full
    });
}
Va clear_log(Context& x) { return boolean(x,[&] { check_log(x); throw Error{5}; }); }
Va backup_log(Context& x) {
    return boolean(x,[&] { if (!x.arg(1)) throw Error{87}; check_log(x); throw Error{1314}; });
}
Va notify_log(Context& x) { return boolean(x,[&] { check_log(x); }); } // nothing will be written

// ---- Local security policy ----
struct Policies { std::map<Va,Dword> open; Va next = 0x7fc00000; };
template <class Body> auto with_policies(Context& x, Body body) { return CoreOps::with_state<Policies>(x,"advapi.policies",body); }
constexpr Dword policy_view = 1, policy_lookup = 0x800, invalid_sid = 0xc0000078, none_mapped = 0xc0000073,
    some_not_mapped = 0x107, use_unknown = 8;
void check_policy(Context& x, Dword right) {
    const auto access = with_policies(x,[&](Policies& p) -> std::optional<Dword> {
        const auto found = p.open.find(x.arg(0));
        return found == p.open.end() ? std::nullopt : std::optional(found->second);
    });
    if (!access) throw Status{nt::invalid_handle};
    if ((*access & right) != right) throw Status{nt::denied};
}
Va open_policy(Context& x) { // (system, attributes, access, policy*)
    return native(x,[&]() -> Va {
        if (!x.arg(1) || !x.arg(3)) return nt::invalid_parameter;
        if (x.arg(0) && !local_machine(x,unicode(x,x.arg(0)))) return 0xc0020017; // RPC_NT_SERVER_UNAVAILABLE
        auto access = x.arg32(2);
        // Everyone holds POLICY_EXECUTE: reading the descriptor, viewing
        // local information and looking up names. The rest is privileged.
        constexpr Dword granted = 0x20000 | policy_view | policy_lookup;
        if (access & 0x20000000) access |= granted; // GENERIC_EXECUTE
        if (access & 0x02000000) access |= granted; // MAXIMUM_ALLOWED
        access &= ~0x22000000u;
        if (access & ~granted) return nt::denied;
        const auto handle = with_policies(x,[&](Policies& p) { p.open.emplace(p.next += 16,access); return p.next; });
        x.m.write(x.arg(3),handle);
        return 0;
    });
}
Va close_policy(Context& x) {
    return with_policies(x,[&](Policies& p) { return p.open.erase(x.arg(0)); }) ? 0 : Va(nt::invalid_handle);
}
Va free_policy_memory(Context& x) { service::local_free(x,x.arg(0)); return 0; }

void counted(Block& block, std::size_t field, std::u16string_view text) { // a UNICODE_STRING
    block.put(field,Word(text.size()*2));
    block.put(field+2,Word(text.size()*2+2));
    block.string(field+8,text);
}
Bytes sid_bytes(Context& x, Va address) {
    if (!address || !Dword(CoreOps::invoke(x,A,"IsValidSid",{address}))) throw Status{invalid_sid};
    Bytes out(8+4*x.m.read<std::uint8_t>(address+1));
    x.m.read(address,out.data(),out.size());
    return out;
}
Bytes domain_part(Bytes sid) { // everything but the last sub-authority
    if (sid[1] > 1) { --sid[1]; sid.resize(sid.size()-4); }
    return sid;
}
struct Account { std::u16string name, domain; Bytes sid; Dword use = use_unknown; };
std::optional<Account> account_of(Context& x, const Bytes& sid) {
    const auto space = CoreOps::scratch(x,2048);
    x.m.write(space.address,sid.data(),sid.size());
    x.m.write<Dword>(space.address+80,256);
    x.m.write<Dword>(space.address+84,256);
    if (!Dword(CoreOps::invoke(x,A,"LookupAccountSidW",{0,space.address,space.address+96,space.address+80,
        space.address+608,space.address+84,space.address+88}))) return std::nullopt;
    return Account{x.c.wide(space.address+96,256),x.c.wide(space.address+608,256),sid,x.m.read<Dword>(space.address+88)};
}
std::optional<Account> account_named(Context& x, std::u16string_view name) {
    const auto text = service::encoded(name,true);
    const auto in = CoreOps::scratch(x,text.size());
    const auto space = CoreOps::scratch(x,1024);
    x.m.write(in.address,text.data(),text.size());
    x.m.write<Dword>(space.address,80);
    x.m.write<Dword>(space.address+4,256);
    if (!Dword(CoreOps::invoke(x,A,"LookupAccountNameW",{0,in.address,space.address+16,space.address,
        space.address+96,space.address+4,space.address+8}))) return std::nullopt;
    return account_of(x,sid_bytes(x,space.address+16));
}
std::u16string sid_text(Context& x, const Bytes& sid) {
    const auto space = CoreOps::scratch(x,96);
    x.m.write(space.address+8,sid.data(),sid.size());
    if (!Dword(CoreOps::invoke(x,A,"ConvertSidToStringSidW",{space.address+8,space.address}))) throw Status{invalid_sid};
    const auto local = x.m.read<Va>(space.address);
    auto text = x.c.wide(local,512);
    service::local_free(x,local);
    return text;
}
std::u16string computer(Context& x) {
    const auto space = CoreOps::scratch(x,256);
    x.m.write<Dword>(space.address,100);
    if (!Dword(CoreOps::invoke(x,K,"GetComputerNameW",{space.address+8,space.address}))) throw Status{0xc0000001};
    return x.c.wide(space.address+8,100);
}
std::u16string user(Context& x) {
    const auto space = CoreOps::scratch(x,1024);
    x.m.write<Dword>(space.address,257);
    if (!Dword(CoreOps::invoke(x,A,"GetUserNameW",{space.address+8,space.address}))) throw Status{0xc0000001};
    return x.c.wide(space.address+8,257);
}
Va publish(Context& x, Block& block) {
    const auto address = block.local(x);
    if (!address) throw Status{no_memory};
    return address;
}
// LSA_REFERENCED_DOMAIN_LIST: count, then LSA_TRUST_INFORMATION (name, SID).
struct Domains {
    std::vector<std::pair<std::u16string,Bytes>> list;
    int index(const Account& account) {
        for (std::size_t i = 0; i < list.size(); ++i) if (service::same(list[i].first,account.domain)) return int(i);
        list.emplace_back(account.domain,domain_part(account.sid));
        return int(list.size()-1);
    }
    Va write(Context& x) const {
        Block block(16);
        block.put(0,Dword(list.size()));
        if (!list.empty()) {
            const auto items = block.reserve(24*list.size());
            block.link(8,items);
            for (std::size_t i = 0; i < list.size(); ++i) {
                counted(block,items+24*i,list[i].first);
                block.data(items+24*i+16,list[i].second);
            }
        }
        return publish(x,block);
    }
};
Dword mapping_status(std::size_t mapped, std::size_t count) {
    return mapped == count ? 0 : mapped ? some_not_mapped : none_mapped;
}
Va lookup_names(Context& x) { // (policy[, flags], count, names, domains**, sids**)
    return native(x,[&]() -> Va {
        const bool full = x.name == "LsaLookupNames2"; // whole SIDs rather than relative identifiers
        const unsigned at = full ? 2 : 1;
        check_policy(x,policy_lookup);
        const auto count = x.arg32(at);
        const auto names = x.arg(at+1);
        if (!count || count > 4096) return nt::invalid_parameter;
        Domains domains;
        const std::size_t step = full ? 24 : 12;
        Block out(step*count);
        std::size_t mapped = 0;
        for (Dword i = 0; i < count; ++i) {
            const auto entry = step*i;
            const auto account = account_named(x,unicode(x,names+16*i));
            out.put(entry,account ? account->use : use_unknown);
            const int domain = account ? domains.index(*account) : -1;
            if (full) {
                if (account) out.data(entry+8,account->sid);
                out.put(entry+16,domain);
            } else {
                Dword relative = 0;
                if (account && account->use != 3) std::memcpy(&relative,&account->sid[account->sid.size()-4],4);
                out.put(entry+4,relative);
                out.put(entry+8,domain);
            }
            mapped += bool(account);
        }
        x.m.write(x.arg(at+2),domains.write(x));
        x.m.write(x.arg(at+3),publish(x,out));
        return mapping_status(mapped,count);
    });
}
Va lookup_sids(Context& x) { // (policy, count, sids, domains**, names**)
    return native(x,[&]() -> Va {
        check_policy(x,policy_lookup);
        const auto count = x.arg32(1);
        if (!count || count > 20480) return nt::invalid_parameter;
        Domains domains;
        Block out(32*count); // LSA_TRANSLATED_NAME: use, name, domain index
        std::size_t mapped = 0;
        for (Dword i = 0; i < count; ++i) {
            const auto sid = sid_bytes(x,x.m.read<Va>(x.arg(2)+8*i));
            const auto account = account_of(x,sid);
            out.put(32*i,account ? account->use : use_unknown);
            counted(out,32*i+8,account ? account->name : sid_text(x,sid));
            out.put(32*i+24,account ? domains.index(*account) : -1);
            mapped += bool(account);
        }
        x.m.write(x.arg(3),domains.write(x));
        x.m.write(x.arg(4),publish(x,out));
        return mapping_status(mapped,count);
    });
}
Va query_policy(Context& x) { // (policy, class, buffer**)
    return native(x,[&]() -> Va {
        const auto kind = x.arg32(1);
        if (!x.arg(2)) return nt::invalid_parameter;
        check_policy(x,policy_view);
        const auto machine = [&] {
            const auto account = account_named(x,user(x));
            if (!account) throw Status{none_mapped};
            return domain_part(account->sid);
        };
        switch (kind) {
        case 1: case 2: return nt::denied; // audit settings need POLICY_VIEW_AUDIT_INFORMATION
        case 3: { // primary domain: the workgroup, which has no SID
            Block out(24);
            counted(out,0,u"WORKGROUP");
            return x.m.write(x.arg(2),publish(x,out)), 0;
        }
        case 5: { // account domain: this machine
            Block out(24);
            counted(out,0,computer(x));
            out.data(16,machine());
            return x.m.write(x.arg(2),publish(x,out)), 0;
        }
        case 6: { // PolicyServerRolePrimary
            Block out(4);
            out.put(0,Dword(3));
            return x.m.write(x.arg(2),publish(x,out)), 0;
        }
        case 12: { // DNS domain: name, DNS name, forest, GUID, SID
            Block out(72);
            counted(out,0,u"WORKGROUP");
            return x.m.write(x.arg(2),publish(x,out)), 0;
        }
        default: return nt::invalid_parameter;
        }
    });
}
Va account_rights(Context& x) { // (policy, sid, rights**, count*): none is assigned to a single account
    return native(x,[&]() -> Va {
        x.m.write<Va>(x.arg(2),0);
        x.m.write<Dword>(x.arg(3),0);
        check_policy(x,policy_lookup);
        sid_bytes(x,x.arg(1));
        return nt::name_missing;
    });
}
Va trusted_domains(Context& x) { // (policy, context*, buffer**, size, count*)
    return native(x,[&]() -> Va {
        check_policy(x,policy_view);
        x.m.write<Va>(x.arg(2),0);
        x.m.write<Dword>(x.arg(4),0);
        return no_more_entries;
    });
}
Va change_policy(Context& x) { return native(x,[&]() -> Va { check_policy(x,0); return nt::denied; }); }
Va privilege_name(Context& x) { // (policy, LUID*, name**)
    return native(x,[&]() -> Va {
        if (!x.arg(1) || !x.arg(2)) return nt::invalid_parameter;
        check_policy(x,policy_lookup);
        x.m.write<Va>(x.arg(2),0);
        const auto space = CoreOps::scratch(x,256);
        x.m.write<Dword>(space.address,100);
        if (!Dword(CoreOps::invoke(x,A,"LookupPrivilegeNameW",{0,x.arg(1),space.address+8,space.address})))
            return 0xc0000060; // STATUS_NO_SUCH_PRIVILEGE
        Block out(16);
        counted(out,0,x.c.wide(space.address+8,100));
        x.m.write(x.arg(2),publish(x,out));
        return 0;
    });
}
Va privilege_value(Context& x) { // (policy, name, LUID*)
    return native(x,[&]() -> Va {
        check_policy(x,policy_lookup);
        const auto text = service::encoded(unicode(x,x.arg(1)),true);
        const auto space = CoreOps::scratch(x,text.size());
        x.m.write(space.address,text.data(),text.size());
        return Dword(CoreOps::invoke(x,A,"LookupPrivilegeValueW",{0,space.address,x.arg(2)})) ? 0 : 0xc0000060;
    });
}
Va policy_user(Context& x) { // (user**, domain** or null)
    return native(x,[&]() -> Va {
        const auto string = [&](Va out, std::u16string_view text) {
            Block block(16);
            counted(block,0,text);
            x.m.write(out,publish(x,block));
        };
        string(x.arg(0),user(x));
        if (x.arg(1)) string(x.arg(1),computer(x));
        return 0;
    });
}

// ---- Privileges: the LUIDs are fixed, starting at SE_MIN_WELL_KNOWN_PRIVILEGE ----
struct Privilege { std::u16string_view name, right; }; // "Se" + name + "Privilege", and its user right
constexpr Privilege privileges[]{
    {u"CreateToken",u"Create a token object"}, {u"AssignPrimaryToken",u"Replace a process level token"},
    {u"LockMemory",u"Lock pages in memory"}, {u"IncreaseQuota",u"Adjust memory quotas for a process"},
    {u"MachineAccount",u"Add workstations to domain"}, {u"Tcb",u"Act as part of the operating system"},
    {u"Security",u"Manage auditing and security log"}, {u"TakeOwnership",u"Take ownership of files or other objects"},
    {u"LoadDriver",u"Load and unload device drivers"}, {u"SystemProfile",u"Profile system performance"},
    {u"Systemtime",u"Change the system time"}, {u"ProfileSingleProcess",u"Profile single process"},
    {u"IncreaseBasePriority",u"Increase scheduling priority"}, {u"CreatePagefile",u"Create a pagefile"},
    {u"CreatePermanent",u"Create permanent shared objects"}, {u"Backup",u"Back up files and directories"},
    {u"Restore",u"Restore files and directories"}, {u"Shutdown",u"Shut down the system"},
    {u"Debug",u"Debug programs"}, {u"Audit",u"Generate security audits"},
    {u"SystemEnvironment",u"Modify firmware environment values"}, {u"ChangeNotify",u"Bypass traverse checking"},
    {u"RemoteShutdown",u"Force shutdown from a remote system"}, {u"Undock",u"Remove computer from docking station"},
    {u"SyncAgent",u"Synchronize directory service data"},
    {u"EnableDelegation",u"Enable computer and user accounts to be trusted for delegation"},
    {u"ManageVolume",u"Perform volume maintenance tasks"}, {u"Impersonate",u"Impersonate a client after authentication"},
    {u"CreateGlobal",u"Create global objects"}, {u"TrustedCredManAccess",u"Access Credential Manager as a trusted caller"},
    {u"Relabel",u"Modify an object label"}, {u"IncreaseWorkingSet",u"Increase a process working set"},
    {u"TimeZone",u"Change the time zone"}, {u"CreateSymbolicLink",u"Create symbolic links"},
    {u"DelegateSessionUserImpersonate",u"Obtain an impersonation token for another user in the same session"}};
constexpr Dword first_privilege = 2;
std::u16string constant_name(const Privilege& p) { return u"Se"+std::u16string(p.name)+u"Privilege"; }
void check_system(Context& x) {
    if (!service::text(x,x.arg(0),x.wide()).empty()) throw Error{1722}; // no other system can be reached
}
void put_name(Context& x, std::u16string_view name) { // (.., buffer, size*): characters
    const auto text = service::encoded(name,x.wide());
    const auto length = Dword(text.size()/(x.wide() ? 2 : 1)), room = x.m.read<Dword>(x.arg(3));
    x.m.write(x.arg(3),room < length ? length : length-1);
    if (room < length) throw Error{122};
    x.m.write(x.arg(2),text.data(),text.size());
}
Va find_privilege(Context& x) { // (system, name, LUID*)
    return boolean(x,[&] {
        check_system(x);
        const auto wanted = service::text(x,x.arg(1),x.wide());
        const auto it = std::ranges::find_if(privileges,[&](const Privilege& p) { return service::same(constant_name(p),wanted); });
        if (it == std::end(privileges)) throw Error{1313};
        x.m.write<Va>(x.arg(2),Va(it-std::begin(privileges))+first_privilege);
    });
}
Va name_privilege(Context& x) { // (system, LUID*, buffer, size*)
    return boolean(x,[&] {
        check_system(x);
        const auto id = x.m.read<Va>(x.arg(1));
        if (id < first_privilege || id >= first_privilege+std::size(privileges)) throw Error{1313};
        put_name(x,constant_name(privileges[id-first_privilege]));
    });
}
Va describe_privilege(Context& x) { // (system, name, buffer, size*, language*)
    return boolean(x,[&] {
        check_system(x);
        const auto wanted = service::text(x,x.arg(1),x.wide());
        for (const auto& p : privileges) {
            if (!service::same(constant_name(p),wanted)) continue;
            put<Dword>(x,x.arg(4),0x409);
            return put_name(x,p.right);
        }
        throw Error{1313};
    });
}

// ---- Services ----
// The database is empty (compat.cpp holds its handles), so only calls on the
// manager itself can succeed.
Dword check_manager(Context& x) { // the handle's access
    const auto access = CoreOps::service_access(x,x.arg(0));
    if (!access) throw Error{6};
    return access;
}
Va service_name(Context& x) { // (manager, name, buffer, size*): sizes are in characters
    return boolean(x,[&] {
        check_manager(x);
        const auto size = x.m.read<Dword>(x.arg(3));
        const Dword least = x.wide() ? 2 : 1;
        if (!x.arg(2) || size < least) x.m.write(x.arg(3),least);
        else if (x.wide()) x.m.write<char16_t>(x.arg(2),0);
        else x.m.write<char>(x.arg(2),0);
        throw Error{x.arg(1) ? 1060u : 487u};
    });
}
Va enumerate_services(Context& x) {
    // (manager[, level], type, state, buffer, size, needed*, returned*, resume*[, group])
    return boolean(x,[&] {
        const unsigned at = x.name.find("Ex") != x.name.npos;
        if (at && x.arg32(1)) throw Error{124}; // SC_ENUM_PROCESS_INFO is the only level
        const auto access = check_manager(x);
        if (!x.arg(5+at) || !x.arg(6+at)) throw Error{487};
        x.m.write<Dword>(x.arg(5+at),0);
        x.m.write<Dword>(x.arg(6+at),0);
        const auto type = x.arg32(1+at), state = x.arg32(2+at);
        if (!type || type & ~0x1ffu || !state || state > 3) throw Error{87};
        if (!(access & 4)) throw Error{5}; // SC_MANAGER_ENUMERATE_SERVICE
        put<Dword>(x,x.arg(7+at),0);
    });
}
Va service_handle_only(Context& x) { return x.fail(6); } // no service can be open
Va service_denied(Context& x) { return boolean(x,[&] { check_manager(x); throw Error{5}; }); }
Va notify_service(Context& x) { // (service, mask, SERVICE_NOTIFY*): an error code
    return code([&]() -> unsigned { check_manager(x); return 50; });
}

// ---- Event tracing: no session can run, so providers stay disabled ----
struct Tracing { std::set<Va> providers; Va next = 0x7fb00000; Dword instance{}; };
template <class Body> auto with_tracing(Context& x, Body body) { return CoreOps::with_state<Tracing>(x,"advapi.tracing",body); }
constexpr Dword trace_properties = 120, no_session = 4201; // ERROR_WMI_INSTANCE_NOT_FOUND
Va start_trace(Context& x) { // (session*, name, properties)
    return code([&]() -> unsigned {
        if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return 87;
        const auto size = x.m.read<Dword>(x.arg(2));
        if (size < trace_properties) return 24; // ERROR_BAD_LENGTH
        const auto log_file = x.m.read<Dword>(x.arg(2)+112), session = x.m.read<Dword>(x.arg(2)+116);
        const auto mode = x.m.read<Dword>(x.arg(2)+64);
        if (log_file > size || session > size || session < trace_properties ||
            (log_file && log_file < trace_properties)) return 87;
        if ((mode & 3) == 3) return 87; // a file is sequential or circular
        const auto length = x.wide() ? 2*(x.c.wide(x.arg(1)).size()+1) : x.c.narrow(x.arg(1)).size()+1;
        if (length > (log_file > session ? log_file : size)-session) return 24; // no room for the name
        if (!log_file && !(mode & 0x500)) return 161; // no file, and neither real-time nor buffering mode
        return 5; // sessions are for administrators and performance log users
    });
}
Va control_trace(Context& x) { // (session, name, properties[, code])
    return code([&]() -> unsigned {
        if (!x.arg(2) || (!x.arg(0) && !x.arg(1))) return 87;
        return x.m.read<Dword>(x.arg(2)) < trace_properties ? 24 : no_session;
    });
}
Va all_traces(Context& x) { // (properties**, capacity, count*)
    return code([&]() -> unsigned {
        if (!x.arg(0) || !x.arg(2) || !x.arg32(1) || x.arg32(1) > 64) return 87;
        x.m.write<Dword>(x.arg(2),0);
        return 0;
    });
}
Va enable_trace(Context& x) { // the session is argument 2, or argument 0 of EnableTraceEx2
    const auto session = x.name == "EnableTraceEx" ? x.arg(2) : x.name == "EnableTraceEx2" ? x.arg(0) : x.arg(4);
    return session ? no_session : 87;
}
Va open_trace(Context& x) { // (EVENT_TRACE_LOGFILE*)
    try {
        x.c.error(!x.arg(0) ? 87 : x.m.read<Va>(x.arg(0)+8) ? no_session : 50);
    } catch (const MemoryFault&) { x.c.error(87); }
    return ~Va{};
}
Va process_trace(Context& x) { return x.arg(0) && x.arg32(1) && x.arg32(1) <= 64 ? 6 : 87; }
Va invalid_trace(Context&) { return 6; }
Va register_guids(Context& x) { // (callback, context, control guid, count, guids*, file, resource, registration*)
    return code([&]() -> unsigned {
        if (!x.arg(0) || !x.arg(2) || !x.arg(7) || (x.arg32(3) && !x.arg(4))) return 87;
        const auto handle = with_tracing(x,[](Tracing& t) { return *t.providers.insert(t.next += 16).first; });
        for (Dword i = 0; i < x.arg32(3); ++i) x.m.write(x.arg(4)+16*i+8,handle+1+i);
        x.m.write(x.arg(7),handle);
        return 0;
    });
}
Va unregister_guids(Context& x) {
    return with_tracing(x,[&](Tracing& t) { return t.providers.erase(x.arg(0)); }) ? 0 : 6;
}
Va trace_logger(Context& x) { return x.fail(x.arg(0) ? 6 : 87,~Va{}); }
Va trace_disabled(Context& x) { x.c.error(0); return 0; } // level and flags of a session that is not there
Va trace_instance(Context& x) { // (registration, EVENT_INSTANCE_INFO*)
    return code([&]() -> unsigned {
        if (!x.arg(0) || !x.arg(1)) return 87;
        x.m.write(x.arg(1),x.arg(0));
        x.m.write(x.arg(1)+8,with_tracing(x,[](Tracing& t) { return ++t.instance; }));
        return 0;
    });
}
Va trace_guids(Context& x) { // (guids**, capacity, count*)
    return code([&]() -> unsigned { if (!x.arg(2)) return 87; x.m.write<Dword>(x.arg(2),0); return 0; });
}
Va write_event_string(Context& x) { return !x.arg(0) ? 6 : !x.arg(3) ? 87 : 0; } // (provider, level, keyword, text)
Va write_event_ex(Context& x) { return !x.arg(0) ? 6 : !x.arg(1) ? 87 : 0; }     // (provider, descriptor, ...)

// ---- Logons and other accounts ----
Va logon(Context& x) { // (user, domain, password, type, provider, token*): no password can be verified
    return boolean(x,[&] {
        if (!x.arg(0) || !x.arg(5)) throw Error{87};
        x.m.write<Va>(x.arg(5),0);
        throw Error{1326}; // ERROR_LOGON_FAILURE
    });
}
// Every token in this process belongs to the same account, so taking on
// another one's identity is the same as taking on one's own.
Va impersonate(Context& x) { // (token)
    if (!CoreOps::is_token(x,x.arg(0))) return x.fail(6);
    return CoreOps::invoke(x,A,"ImpersonateSelf",{2});
}
Va impersonate_client(Context& x) { // (pipe): both ends of a pipe run as this account
    const auto flags = CoreOps::scratch(x,4);
    if (!Dword(CoreOps::invoke(x,K,"GetNamedPipeInfo",{x.arg(0),flags.address,0,0,0}))) return 0;
    if (!(x.m.read<Dword>(flags.address) & 1)) return x.fail(1); // the client end
    return CoreOps::invoke(x,A,"ImpersonateSelf",{2});
}
Va set_thread_token(Context& x) { // (thread* or null for the current one, token or 0)
    return boolean(x,[&] {
        if (x.arg(0) && x.m.read<Va>(x.arg(0)) != thread_self) throw Error{50};
        if (x.arg(1) && !CoreOps::is_token(x,x.arg(1))) throw Error{6};
        CoreOps::invoke(x,A,x.arg(1) ? "ImpersonateSelf" : "RevertToSelf",{2});
    });
}
Va restricted_token(Context& x) { // a token's restrictions could not be enforced
    return x.fail(CoreOps::is_token(x,x.arg(0)) ? 50 : 6);
}
Va process_as_user(Context& x) { // (token, CreateProcess arguments...)
    if (!CoreOps::is_token(x,x.arg(0))) return x.fail(6);
    return CoreOps::invoke(x,K,x.wide() ? "CreateProcessW" : "CreateProcessA",{x.arg(1),x.arg(2),x.arg(3),x.arg(4),
        x.arg(5),x.arg(6),x.arg(7),x.arg(8),x.arg(9),x.arg(10)});
}
Va process_with_logon(Context& x) { return x.fail(1326); }
Va needs_privilege(Context& x) { return x.fail(1314); }
Va initiate_shutdown(Context&) { return 5; } // an error code
Va anonymous_token(Context& x) { return x.fail(50); }

// ---- File encryption: the prefix's volume has none ----
Va encrypt_file(Context& x) {
    return boolean(x,[&] {
        if (Dword(CoreOps::invoke(x,K,x.wide() ? "GetFileAttributesW" : "GetFileAttributesA",{x.arg(0)})) == ~Dword{})
            throw Error{x.c.error()};
        if (x.name.starts_with("Encrypt")) throw Error{50};
    });
}
Va encryption_status(Context& x) { // (file, status*)
    return boolean(x,[&] {
        if (!x.arg(1)) throw Error{87};
        if (Dword(CoreOps::invoke(x,K,x.wide() ? "GetFileAttributesW" : "GetFileAttributesA",{x.arg(0)})) == ~Dword{})
            throw Error{x.c.error()};
        x.m.write<Dword>(x.arg(1),6); // FILE_SYSTEM_NOT_SUPPORT
    });
}
Va hardware_profile(Context& x) { // HW_PROFILE_INFO: dock state, GUID[39], name[80]
    return boolean(x,[&] {
        const Key key(x,machine_root,u"SYSTEM\\CurrentControlSet\\Control\\IDConfigDB\\Hardware Profiles\\0001");
        Block out(x.wide() ? 244 : 124);
        out.put(0,Dword(1)); // DOCKINFO_UNDOCKED
        const std::size_t width = x.wide() ? 2 : 1;
        out.fixed(4,string_of(read_value(x,key.handle,u"HwProfileGuid").data),39,x.wide());
        out.fixed(4+39*width,string_of(read_value(x,key.handle,u"FriendlyName").data),80,x.wide());
        out.write(x.m,x.arg(0));
    });
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::logons() {
#define BOTH(name, handler) {A,name "A",handler}, {A,name "W",handler}
    static constexpr Entry entries[]{
        BOTH("LookupPrivilegeValue",find_privilege), BOTH("LookupPrivilegeName",name_privilege),
        BOTH("LookupPrivilegeDisplayName",describe_privilege),
        BOTH("RegLoadMUIString",load_indirect_string), BOTH("RegConnectRegistry",connect_registry),
        BOTH("RegConnectRegistryEx",connect_registry), BOTH("RegSaveKey",hive_privilege),
        BOTH("RegSaveKeyEx",hive_privilege), BOTH("RegRestoreKey",hive_privilege),
        BOTH("RegReplaceKey",hive_privilege), BOTH("RegLoadAppKey",app_hive),
        BOTH("RegQueryMultipleValues",query_multiple), {A,"RegDisableReflectionKey",reflection},
        {A,"RegEnableReflectionKey",reflection}, {A,"RegQueryReflectionKey",reflection},
        {A,"RegOpenUserClassesRoot",user_classes}, {A,"RegOverridePredefKey",override_key},
        {A,"RegDisablePredefinedCache",no_registry_cache}, {A,"RegDisablePredefinedCacheEx",no_registry_cache},
        {A,"EnumDynamicTimeZoneInformation",enumerate_zones},
        {A,"GetDynamicTimeZoneInformationEffectiveYears",zone_years},

        BOTH("OpenEventLog",open_log), BOTH("OpenBackupEventLog",open_backup_log), {A,"CloseEventLog",close_log},
        {A,"GetNumberOfEventLogRecords",count_log}, {A,"GetOldestEventLogRecord",count_log},
        BOTH("ReadEventLog",read_log), {A,"GetEventLogInformation",log_information},
        BOTH("ClearEventLog",clear_log), BOTH("BackupEventLog",backup_log), {A,"NotifyChangeEventLog",notify_log},

        {A,"LsaOpenPolicy",open_policy}, {A,"LsaClose",close_policy}, {A,"LsaFreeMemory",free_policy_memory},
        {A,"LsaLookupNames",lookup_names}, {A,"LsaLookupNames2",lookup_names}, {A,"LsaLookupSids",lookup_sids},
        {A,"LsaQueryInformationPolicy",query_policy}, {A,"LsaEnumerateAccountRights",account_rights},
        {A,"LsaEnumerateTrustedDomains",trusted_domains}, {A,"LsaEnumerateAccountsWithUserRight",change_policy},
        {A,"LsaSetInformationPolicy",change_policy}, {A,"LsaAddAccountRights",change_policy},
        {A,"LsaRemoveAccountRights",change_policy}, {A,"LsaStorePrivateData",change_policy},
        {A,"LsaRetrievePrivateData",change_policy}, {A,"LsaLookupPrivilegeName",privilege_name},
        {A,"LsaLookupPrivilegeValue",privilege_value}, {A,"LsaGetUserName",policy_user},

        BOTH("GetServiceDisplayName",service_name), BOTH("GetServiceKeyName",service_name),
        BOTH("EnumServicesStatus",enumerate_services), BOTH("EnumServicesStatusEx",enumerate_services),
        BOTH("EnumDependentServices",service_handle_only), BOTH("QueryServiceConfig2",service_handle_only),
        {A,"QueryServiceObjectSecurity",service_handle_only}, {A,"SetServiceObjectSecurity",service_handle_only},
        {A,"ChangeServiceConfigA",service_handle_only}, {A,"ChangeServiceConfig2A",service_handle_only},
        BOTH("ControlServiceEx",service_handle_only), {A,"LockServiceDatabase",service_denied},
        {A,"UnlockServiceDatabase",service_handle_only}, BOTH("NotifyServiceStatusChange",notify_service),

        BOTH("StartTrace",start_trace), BOTH("ControlTrace",control_trace), BOTH("QueryTrace",control_trace),
        BOTH("StopTrace",control_trace), BOTH("FlushTrace",control_trace), BOTH("UpdateTrace",control_trace),
        BOTH("QueryAllTraces",all_traces), {A,"EnableTrace",enable_trace}, {A,"EnableTraceEx",enable_trace},
        {A,"EnableTraceEx2",enable_trace}, BOTH("OpenTrace",open_trace), {A,"ProcessTrace",process_trace},
        {A,"CloseTrace",invalid_trace}, BOTH("RegisterTraceGuids",register_guids),
        {A,"UnregisterTraceGuids",unregister_guids}, {A,"TraceEvent",invalid_trace},
        {A,"TraceEventInstance",invalid_trace}, {A,"TraceMessage",invalid_trace}, {A,"TraceMessageVa",invalid_trace},
        {A,"GetTraceLoggerHandle",trace_logger}, {A,"GetTraceEnableLevel",trace_disabled},
        {A,"GetTraceEnableFlags",trace_disabled}, {A,"CreateTraceInstanceId",trace_instance},
        {A,"EnumerateTraceGuids",trace_guids}, {A,"EventWriteString",write_event_string},
        {A,"EventWriteEx",write_event_ex},

        BOTH("LogonUser",logon), BOTH("LogonUserEx",logon), {A,"ImpersonateLoggedOnUser",impersonate},
        {A,"ImpersonateNamedPipeClient",impersonate_client}, {A,"ImpersonateAnonymousToken",anonymous_token},
        {A,"SetThreadToken",set_thread_token}, {A,"CreateRestrictedToken",restricted_token},
        BOTH("CreateProcessAsUser",process_as_user), {A,"CreateProcessWithLogonW",process_with_logon},
        {A,"CreateProcessWithTokenW",needs_privilege}, BOTH("InitiateSystemShutdown",needs_privilege),
        BOTH("InitiateSystemShutdownEx",needs_privilege), BOTH("AbortSystemShutdown",needs_privilege),
        BOTH("InitiateShutdown",initiate_shutdown),

        BOTH("EncryptFile",encrypt_file), BOTH("DecryptFile",encrypt_file),
        BOTH("FileEncryptionStatus",encryption_status), BOTH("GetCurrentHwProfile",hardware_profile),
    };
#undef BOTH
    return entries;
}

} // namespace transmute::win64
