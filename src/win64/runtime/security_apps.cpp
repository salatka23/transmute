// Security descriptors, access control lists and token services that
// complete security.cpp and platform.cpp, with their native forms. Formats
// from [MS-DTYP] 2.4 and the advapi32 pages on Microsoft Learn.
//
// ACL: revision u8, 0, size u16, ACE count u16, 0; then ACEs of type u8,
// flags u8, size u16 and a body. An absolute descriptor is revision u8, 0,
// control u16 and pointers to owner, group, SACL and DACL at 8, 16, 24, 32.
#include "win64/runtime/nt_util.hpp"

#include <array>
#include <map>
#include <optional>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using service::Bytes;
constexpr std::string_view A = "advapi32.dll";
constexpr Word dacl_present = 4, sacl_present = 0x10, self_relative = 0x8000;
constexpr Dword owner_info = 1, group_info = 2, dacl_info = 4, sacl_info = 8;

struct Error { unsigned code; };

template <class Body> Va win32_service(Context& x, Body body) {
    try { body(); return 1; }
    catch (const Error& e) { x.c.error(e.code); }
    catch (const Status& e) { x.c.error(unsigned(CoreOps::invoke(x,T,"RtlNtStatusToDosError",{e.value}))); }
    catch (const MemoryFault&) { x.c.error(998); }
    return 0;
}
Va advapi(Context& x, std::string_view name, std::initializer_list<Va> args) {
    const auto result = CoreOps::invoke(x,A,name,args);
    if (!Dword(result)) throw Error{x.c.error()};
    return result;
}

struct Parts { Word control{}; std::array<Va,4> part{}; }; // owner, group, SACL, DACL
Parts parts(Context& x, Va descriptor) {
    if (!descriptor || x.m.read<std::uint8_t>(descriptor) != 1) throw Error{1338};
    Parts out;
    out.control = x.m.read<Word>(descriptor+2);
    for (unsigned i = 0; i < 4; ++i) {
        if (i == 2 && !(out.control & sacl_present)) continue;
        if (i == 3 && !(out.control & dacl_present)) continue;
        if (out.control & self_relative) {
            if (const auto offset = x.m.read<Dword>(descriptor+4+4*i)) out.part[i] = descriptor+offset;
        } else out.part[i] = x.m.read<Va>(descriptor+8+8*i);
    }
    return out;
}
Bytes part_bytes(Context& x, Va address, bool sid) {
    if (!address) return {};
    if (!Dword(CoreOps::invoke(x,A,sid ? "IsValidSid" : "IsValidAcl",{address}))) throw Error{sid ? 1337u : 1336u};
    Bytes out(sid ? 8+4*x.m.read<std::uint8_t>(address+1) : x.m.read<Word>(address+2));
    x.m.read(address,out.data(),out.size());
    return out;
}

struct Descriptor { Word control{}; std::array<Bytes,4> part; };
Descriptor read_descriptor(Context& x, Va address) {
    const auto p = parts(x,address);
    Descriptor out{Word(p.control & ~self_relative),{}};
    for (unsigned i = 0; i < 4; ++i) out.part[i] = part_bytes(x,p.part[i],i < 2);
    return out;
}
Bytes relative(const Descriptor& d, Dword info) {
    Bytes out(20);
    out[0] = 1;
    Word control = self_relative;
    for (unsigned i = 0; i < 4; ++i) {
        constexpr Dword wanted[]{owner_info,group_info,sacl_info,dacl_info};
        if (!(info & wanted[i])) continue;
        if (i >= 2) control |= d.control & (i == 2 ? 0x2a30 : 0x150c);
        if (d.part[i].empty()) continue;
        const auto offset = Dword(out.size());
        std::memcpy(out.data()+4+4*i,&offset,4);
        out.insert(out.end(),d.part[i].begin(),d.part[i].end());
        out.resize((out.size()+3) & ~std::size_t{3});
    }
    std::memcpy(out.data()+2,&control,2);
    return out;
}

// Descriptors set on kernel objects other than files, by object identity,
// and on registry keys, by path.
struct ObjectSecurity {
    struct Item { std::weak_ptr<void> object; Bytes descriptor; };
    std::map<void*,Item> items;
    std::map<std::u16string,Bytes> keys;
};

} // namespace

std::span<const CoreOps::Entry> CoreOps::security() {
    // ---- Access control lists ----
    static constexpr auto append_ace = [](Context& x, Va acl, Va revision, std::uint8_t type, Dword flags, Dword mask, Va sid) {
        const auto body = part_bytes(x,sid,true);
        const auto space = scratch(x,8+body.size());
        x.m.write<std::uint8_t>(space.address,type);
        x.m.write<std::uint8_t>(space.address+1,std::uint8_t(flags));
        x.m.write(space.address+2,Word(8+body.size()));
        x.m.write(space.address+4,mask);
        x.m.write(space.address+8,body.data(),body.size());
        advapi(x,"AddAce",{acl,revision,0xffffffff,space.address,8+body.size()});
    };
    static constexpr Handler add_audit = [](Context& x) -> Va { // (acl, revision[, flags], mask, sid, success, failure)
        return win32_service(x,[&] {
            const unsigned next = x.name.ends_with("Ex") ? 3 : 2;
            const auto flags = (next == 3 ? x.arg32(2) : 0) | (x.arg32(next+2) ? 0x40u : 0) | (x.arg32(next+3) ? 0x80u : 0);
            append_ace(x,x.arg(0),x.arg(1),2,flags,x.arg32(next),x.arg(next+1));
        });
    };
    static constexpr Handler add_mandatory = [](Context& x) -> Va { // (acl, revision, flags, policy, sid)
        return win32_service(x,[&] {
            if (x.arg32(3) & ~7u) throw Error{87};
            append_ace(x,x.arg(0),x.arg(1),0x11,x.arg32(2),x.arg32(3),x.arg(4));
        });
    };
    // The end of the last ACE; no place at all when the ACEs fill the list.
    static constexpr Handler first_free = [](Context& x) -> Va {
        const auto acl = x.arg(0);
        x.m.write<Va>(x.arg(1),0);
        const auto revision = x.m.read<std::uint8_t>(acl);
        if (revision < 2 || revision > 4) return x.fail(1336);
        const auto end = acl+x.m.read<Word>(acl+2);
        auto at = acl+8;
        for (unsigned n = x.m.read<Word>(acl+4); n; --n) {
            if (at >= end) return x.fail(1336);
            at += x.m.read<Word>(at+2);
        }
        if (at <= end) x.m.write(x.arg(1),at);
        return 1;
    };
    static constexpr Handler set_acl_information = [](Context& x) -> Va { // (acl, data, length, class)
        return win32_service(x,[&] {
            if (x.arg32(3) != 1) throw Error{87}; // AclRevisionInformation
            if (x.arg32(2) < 4) throw Error{122};
            const auto revision = x.m.read<Dword>(x.arg(1));
            if (revision < x.m.read<std::uint8_t>(x.arg(0)) || revision > 4) throw Error{1306};
            x.m.write(x.arg(0),std::uint8_t(revision));
        });
    };

    // ---- Descriptors ----
    static constexpr Handler set_control = [](Context& x) -> Va { // (descriptor, mask, bits)
        return win32_service(x,[&] {
            constexpr Dword changeable = 0x3f00; // auto-inherit and protection bits
            if (x.arg32(1) & ~changeable || x.arg32(2) & ~x.arg32(1)) throw Error{87};
            const auto control = x.m.read<Word>(x.arg(0)+2);
            x.m.write(x.arg(0)+2,Word((control & ~x.arg32(1)) | x.arg32(2)));
        });
    };
    static constexpr Handler set_sacl = [](Context& x) -> Va { // (descriptor, present, acl, defaulted)
        return win32_service(x,[&] {
            const auto at = x.arg(0);
            if (x.m.read<std::uint8_t>(at) != 1) throw Error{1305};
            auto control = x.m.read<Word>(at+2);
            if (control & self_relative) throw Error{1338};
            control &= ~(sacl_present | 0x20);
            if (x.arg32(1)) control |= sacl_present | (x.arg32(3) ? 0x20 : 0);
            x.m.write(at+2,control);
            x.m.write<Va>(at+24,x.arg32(1) ? x.arg(2) : 0);
        });
    };
    // (relative, absolute, size*, dacl, size*, sacl, size*, owner, size*, group, size*)
    static constexpr Handler make_absolute = [](Context& x) -> Va {
        return win32_service(x,[&] {
            const auto d = parts(x,x.arg(0));
            if (!(d.control & self_relative)) throw Error{1361}; // ERROR_BAD_DESCRIPTOR_FORMAT
            constexpr unsigned argument[]{7,9,5,3};
            std::array<Bytes,4> data;
            for (unsigned i = 0; i < 4; ++i) data[i] = part_bytes(x,d.part[i],i < 2);
            bool fits = x.m.read<Dword>(x.arg(2)) >= 40;
            x.m.write<Dword>(x.arg(2),40);
            for (unsigned i = 0; i < 4; ++i) {
                const auto size = x.arg(argument[i]+1);
                fits &= x.m.read<Dword>(size) >= data[i].size();
                x.m.write(size,Dword(data[i].size()));
            }
            if (!fits) throw Error{122};
            x.m.write(x.arg(1),std::array<std::uint8_t,40>{1});
            x.m.write(x.arg(1)+2,Word(d.control & ~self_relative));
            for (unsigned i = 0; i < 4; ++i) {
                if (data[i].empty()) continue;
                x.m.write(x.arg(argument[i]),data[i].data(),data[i].size());
                x.m.write(x.arg(1)+8+8*i,x.arg(argument[i]));
            }
        });
    };

    // ---- Securable objects ----
    static constexpr auto key_path = [](Context& x, Va handle) -> std::optional<std::u16string> {
        const auto root = Dword(handle);
        if (!Registry::owns_handle(handle) && (root < 0x80000000 || root > 0x80000006)) return std::nullopt;
        try {
            auto path = x.r.registry_.key_path(handle);
            for (auto& ch : path) ch = Text::change_case(ch,true);
            return path;
        } catch (const FileError& e) { throw Error{e.code}; }
    };
    static constexpr auto object_descriptor = [](Context& x, Va handle, Dword info) -> Bytes {
        const auto key = key_path(x,handle);
        if (key) {
            const auto kept = with_state<ObjectSecurity>(x,"security.objects",[&](ObjectSecurity& all) {
                const auto found = all.keys.find(*key);
                return found == all.keys.end() ? Bytes{} : found->second;
            });
            if (!kept.empty()) return kept;
        }
        const auto space = scratch(x,65536);
        x.c.error(0);
        const auto length = key ? 0 : Dword(invoke(x,K,"GetFinalPathNameByHandleW",{handle,space.address,32767,0}));
        if (length && length < 32767) { // a file: its descriptor belongs to the path
            const auto needed = scratch(x,4);
            const auto buffer = scratch(x,65536);
            advapi(x,"GetFileSecurityW",{space.address,info,buffer.address,65536,needed.address});
            Bytes out(x.m.read<Dword>(needed.address));
            x.m.read(buffer.address,out.data(),out.size());
            return out;
        }
        if (const auto object = key ? std::nullopt : x.r.threads_.object_info(handle)) {
            const auto kept = with_state<ObjectSecurity>(x,"security.objects",[&](ObjectSecurity& all) {
                const auto found = all.items.find(object->object.get());
                return found == all.items.end() || found->second.object.expired() ? Bytes{} : found->second.descriptor;
            });
            if (!kept.empty()) return kept;
        }
        x.c.error(0);
        const auto result = scratch(x,8);
        if (const auto error = Dword(invoke(x,A,"GetSecurityInfo",{handle,6,Va(info & 7 ? info & 7 : 7),0,0,0,0,result.address})))
            throw Error{error};
        const auto block = x.m.read<Va>(result.address);
        const auto d = read_descriptor(x,block);
        service::local_free(x,block);
        return relative(d,info);
    };
    static constexpr auto valid_handle = [](Context& x, Va handle) {
        if (key_path(x,handle)) return;
        const auto flags = scratch(x,4);
        if (handle != process_self && handle != thread_self &&
            !Dword(invoke(x,K,"GetHandleInformation",{handle,flags.address}))) throw Error{6};
    };
    // The bytes of an object's descriptor that `info` asks for.
    static constexpr auto described = [](Context& x) {
        valid_handle(x,x.arg(0));
        const auto info = x.arg32(1);
        if (info & sacl_info) throw Error{1314};
        const auto stored = object_descriptor(x,x.arg(0),info);
        const auto space = scratch(x,stored.size());
        x.m.write(space.address,stored.data(),stored.size());
        return relative(read_descriptor(x,space.address),info);
    };
    // (handle, information, descriptor, length, needed*)
    static constexpr auto query_security = [](Context& x) {
        const auto bytes = described(x);
        x.m.write(x.arg(4),Dword(bytes.size()));
        if (x.arg32(3) < bytes.size()) throw Error{122};
        x.m.write(x.arg(2),bytes.data(),bytes.size());
    };
    static constexpr auto change_security = [](Context& x) { // (handle, information, descriptor)
        const auto info = x.arg32(1);
        if (!x.arg(2)) throw Error{998};
        const auto change = read_descriptor(x,x.arg(2));
        valid_handle(x,x.arg(0));
        if (info & sacl_info) throw Error{1314};
        if ((info & owner_info && change.part[0].empty()) || (info & group_info && change.part[1].empty())) throw Error{1338};
        const auto key = key_path(x,x.arg(0));
        const auto space = scratch(x,65536);
        const auto length = key ? 0 : Dword(invoke(x,K,"GetFinalPathNameByHandleW",{x.arg(0),space.address,32767,0}));
        if (length && length < 32767) {
            advapi(x,"SetFileSecurityW",{space.address,info,x.arg(2)});
            return;
        }
        const auto object = key ? std::nullopt : x.r.threads_.object_info(x.arg(0));
        if (!key && !object) throw Error{50}; // no place to keep it: say so
        const auto old = object_descriptor(x,x.arg(0),7);
        const auto copy = scratch(x,old.size());
        x.m.write(copy.address,old.data(),old.size());
        auto merged = read_descriptor(x,copy.address);
        if (info & owner_info) merged.part[0] = change.part[0];
        if (info & group_info) merged.part[1] = change.part[1];
        if (info & dacl_info) {
            merged.part[3] = change.part[3];
            merged.control = Word((merged.control & ~0x150c) | (change.control & 0x150c));
        }
        with_state<ObjectSecurity>(x,"security.objects",[&](ObjectSecurity& all) {
            std::erase_if(all.items,[](const auto& item) { return item.second.object.expired(); });
            if (key) all.keys[*key] = relative(merged,7);
            else all.items[object->object.get()] = {object->object,relative(merged,7)};
        });
    };
    // Registry forms return the error; (key, information, descriptor, length*)
    static constexpr auto registry_service = [](Context& x, auto body) -> Va {
        if (!key_path(x,x.arg(0))) return 6;
        const auto last = x.c.error();
        const auto done = win32_service(x,[&] { body(x); });
        const auto error = x.c.error();
        x.c.error(last);
        return done ? 0 : error;
    };
    static constexpr Handler get_key_security = [](Context& x) -> Va {
        return registry_service(x,[](Context& y) {
            const auto bytes = described(y);
            const auto capacity = y.m.read<Dword>(y.arg(3));
            y.m.write(y.arg(3),Dword(bytes.size()));
            if (capacity < bytes.size()) throw Error{122};
            y.m.write(y.arg(2),bytes.data(),bytes.size());
        });
    };
    static constexpr Handler set_key_security = [](Context& x) -> Va { return registry_service(x,change_security); };
    static constexpr Handler get_object_security = [](Context& x) -> Va { return win32_service(x,[&] { query_security(x); }); };
    static constexpr Handler set_object_security = [](Context& x) -> Va { return win32_service(x,[&] { change_security(x); }); };
    static constexpr auto native_security = [](Context& x, auto body) {
        return native(x,[&]() -> Va {
            try { body(x); return 0; }
            catch (const Error& e) { return e.code == 122 ? Dword(too_small) : e.code == 1314 ? Dword(no_privilege) : status_of(e.code); }
        });
    };
    static constexpr Handler nt_query_security = [](Context& x) -> Va { return native_security(x,query_security); };
    static constexpr Handler nt_set_security = [](Context& x) -> Va { return native_security(x,change_security); };

    // Rights an ACL gives a trustee, counting the groups every account of
    // this machine belongs to.
    static constexpr Handler effective_rights = [](Context& x) -> Va { // (acl, TRUSTEE*, mask*): an error code
        try {
            const auto trustee = x.arg(1);
            const auto form = x.m.read<Dword>(trustee+12);
            const auto name = x.m.read<Va>(trustee+24);
            Bytes sid;
            if (form == 0) sid = part_bytes(x,name,true);
            else if (form == 1) {
                const auto space = scratch(x,2048);
                x.m.write<Dword>(space.address,512);
                x.m.write<Dword>(space.address+4,256);
                if (!Dword(invoke(x,A,x.wide() ? "LookupAccountNameW" : "LookupAccountNameA",
                    {0,name,space.address+1024,space.address,space.address+16,space.address+4,space.address+8}))) return x.c.error();
                sid = part_bytes(x,space.address+1024,true);
            } else return 87;
            const auto acl = part_bytes(x,x.arg(0),false);
            const std::vector<Bytes> groups{{1,1,0,0,0,0,0,1,0,0,0,0},{1,1,0,0,0,0,0,5,11,0,0,0},
                {1,2,0,0,0,0,0,5,32,0,0,0,0x21,2,0,0}};
            Dword allowed = 0, denied = 0;
            Word count;
            std::memcpy(&count,acl.data()+4,2);
            for (std::size_t at = 8; count && at+16 <= acl.size(); --count) {
                Word size;
                Dword mask;
                std::memcpy(&size,acl.data()+at+2,2);
                std::memcpy(&mask,acl.data()+at+4,4);
                if (acl[at] <= 1 && !(acl[at+1] & 8)) { // not inherit-only
                    const Bytes ace(acl.begin()+std::ptrdiff_t(at+8),acl.begin()+std::ptrdiff_t(std::min<std::size_t>(acl.size(),at+16+4u*acl[at+9])));
                    if (ace == sid || std::ranges::find(groups,ace) != groups.end())
                        (acl[at] ? denied : allowed) |= mask & ~(acl[at] ? allowed : denied);
                }
                at += size;
            }
            x.m.write(x.arg(2),allowed);
            return 0;
        } catch (const Error& e) { return e.code; }
        catch (const MemoryFault&) { return 87; }
    };

    // ---- Tokens ----
    static constexpr auto token_information = [](Context& x, Va token, Dword kind) -> Bytes {
        const auto space = scratch(x,4096);
        advapi(x,"GetTokenInformation",{token,kind,space.address,4080,space.address+4088});
        Bytes out(x.m.read<Dword>(space.address+4088));
        x.m.read(space.address,out.data(),out.size());
        return out;
    };
    // (token, PRIVILEGE_SET*, BOOL*): all of them, or any one
    static constexpr auto check_privileges = [](Context& x) {
        const auto held = token_information(x,x.arg(0),3);
        const auto set = x.arg(1);
        const auto count = x.m.read<Dword>(set);
        const bool all = x.m.read<Dword>(set+4) & 1;
        if (count > 1024) throw Error{87};
        Dword found = 0, total = 0;
        std::memcpy(&total,held.data(),4);
        for (Dword i = 0; i < count; ++i) {
            const auto at = set+8+12*i;
            const auto luid = x.m.read<Va>(at);
            for (Dword k = 0; k < total; ++k) {
                Va id;
                Dword attributes;
                std::memcpy(&id,held.data()+4+12*k,8);
                std::memcpy(&attributes,held.data()+12+12*k,4);
                if (id != luid || !(attributes & 2)) continue;
                ++found;
                x.m.write<Dword>(at+8,x.m.read<Dword>(at+8) | 0x80000000);
            }
        }
        return all ? found == count : found != 0;
    };
    static constexpr Handler privilege_check = [](Context& x) -> Va {
        return win32_service(x,[&] { x.m.write<Dword>(x.arg(2),check_privileges(x)); });
    };
    static constexpr Handler nt_privilege_check = [](Context& x) -> Va {
        return native_security(x,[](Context& y) { y.m.write<std::uint8_t>(y.arg(2),check_privileges(y)); });
    };
    // (token, class, data, length). The one account of the guest cannot
    // become someone else: owner and group only accept what they may be.
    static constexpr auto change_token = [](Context& x) {
        const auto kind = x.arg32(1);
        if (!x.r.platform_.token_handle(x.arg(0))) throw Error{6};
        if (kind == 6) { // TokenDefaultDacl
            if (x.arg32(3) < 8) throw Error{24};
            x.r.platform_.token_dacl(x.arg(0),part_bytes(x,x.m.read<Va>(x.arg(2)),false));
            return;
        }
        if (kind != 4 && kind != 5) throw Error{kind == 12 || kind == 25 ? 1314u : 87u};
        if (x.arg32(3) < 8) throw Error{24};
        const auto wanted = part_bytes(x,x.m.read<Va>(x.arg(2)),true);
        const auto space = scratch(x,4096);
        advapi(x,"GetTokenInformation",{x.arg(0),kind,space.address,4080,space.address+4088});
        if (part_bytes(x,x.m.read<Va>(space.address),true) != wanted) throw Error{kind == 4 ? 1307u : 1308u};
    };
    static constexpr Handler set_token = [](Context& x) -> Va { return win32_service(x,[&] { change_token(x); }); };
    static constexpr Handler nt_set_token = [](Context& x) -> Va { return native_security(x,change_token); };
    static constexpr Handler nt_open_thread_token = [](Context& x) -> Va { // (thread, access, as self[, attributes], token*)
        return native(x,[&]() -> Va {
            const auto out = x.arg(x.name.ends_with("Ex") ? 4 : 3);
            x.m.write<Va>(out,0);
            if (Dword(invoke(x,A,"OpenThreadToken",{x.arg(0),x.arg32(1),x.arg32(2) & 0xff,out}))) return 0;
            const auto error = x.c.error();
            return error == 1008 ? 0xc000007cu : status_of(error); // STATUS_NO_TOKEN
        });
    };
    static constexpr Handler nt_duplicate_token = [](Context& x) -> Va { // (token, access, attributes, effective, type, token*)
        return native(x,[&]() -> Va {
            const auto a = attributes(x,x.arg(2));
            Dword level = 2;
            if (a.present) // SECURITY_QUALITY_OF_SERVICE.ImpersonationLevel
                if (const auto quality = x.m.read<Va>(x.arg(2)+40)) level = x.m.read<Dword>(quality+4);
            if (Dword(invoke(x,A,"DuplicateTokenEx",{x.arg(0),x.arg32(1),0,level,x.arg32(4),x.arg(5)}))) return 0;
            return status_of(x.c.error());
        });
    };
    // (descriptor, token, access, mapping, privileges, length*, granted*, status*)
    static constexpr Handler nt_access_check = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            const auto allowed = scratch(x,4);
            if (!Dword(invoke(x,A,"AccessCheck",{x.arg(0),x.arg(1),x.arg32(2),x.arg(3),x.arg(4),x.arg(5),x.arg(6),allowed.address}))) {
                const auto error = x.c.error();
                return error == 122 ? Dword(too_small) : status_of(error);
            }
            x.m.write<Dword>(x.arg(7),x.m.read<Dword>(allowed.address) ? 0 : nt::denied);
            return 0;
        });
    };
    static constexpr Handler nt_luid = [](Context& x) -> Va {
        return native(x,[&]() -> Va { return Dword(invoke(x,A,"AllocateLocallyUniqueId",{x.arg(0)})) ? 0 : status_of(x.c.error()); });
    };
    static constexpr Handler adjust_privilege = [](Context& x) -> Va { // (privilege, enable, thread, old*)
        return native(x,[&]() -> Va {
            const auto space = scratch(x,64);
            const auto token = space.address, wanted = space.address+16, old = space.address+32;
            const bool thread = x.arg32(2) & 0xff;
            if (!Dword(thread ? invoke(x,A,"OpenThreadToken",{thread_self,0x28,0,token})
                              : invoke(x,A,"OpenProcessToken",{process_self,0x28,token})))
                return x.c.error() == 1008 ? 0xc000007cu : status_of(x.c.error());
            x.m.write<Dword>(wanted,1);
            x.m.write<Va>(wanted+4,x.arg32(0));
            x.m.write<Dword>(wanted+12,x.arg32(1) & 0xff ? 2 : 0);
            x.m.write<Dword>(space.address+56,16);
            x.c.error(0);
            const auto done = Dword(invoke(x,A,"AdjustTokenPrivileges",{x.m.read<Va>(token),0,wanted,16,old,space.address+56}));
            const auto error = x.c.error();
            invoke(x,K,"CloseHandle",{x.m.read<Va>(token)});
            if (!done) return status_of(error);
            if (error == 1300) return no_privilege; // ERROR_NOT_ALL_ASSIGNED
            const bool changed = x.m.read<Dword>(old);
            x.m.write<std::uint8_t>(x.arg(3),changed ? (x.m.read<Dword>(old+12) & 2) != 0 : (x.arg32(1) & 0xff) != 0);
            return 0;
        });
    };
    static constexpr Handler sid_string = [](Context& x) -> Va { // (UNICODE_STRING*, sid, allocate)
        return native(x,[&]() -> Va {
            const auto space = scratch(x,8);
            if (!Dword(invoke(x,A,"ConvertSidToStringSidW",{x.arg(1),space.address}))) return 0xc0000078; // STATUS_INVALID_SID
            const auto local = x.m.read<Va>(space.address);
            const auto text = x.c.wide(local,512);
            service::local_free(x,local);
            const auto bytes = text.size()*2;
            if (x.arg32(2) & 0xff) {
                x.m.write(x.arg(0)+8,win32(x,"HeapAlloc",{invoke(x,K,"GetProcessHeap",{}),0,bytes+2}));
                x.m.write(x.arg(0)+2,Word(bytes+2));
            } else if (x.m.read<Word>(x.arg(0)+2) < bytes) return buffer_overflow;
            const auto buffer = x.m.read<Va>(x.arg(0)+8);
            x.m.write(x.arg(0),Word(bytes));
            x.m.write(buffer,text.data(),bytes);
            if (x.m.read<Word>(x.arg(0)+2) > bytes) x.m.write<Word>(buffer+bytes,0);
            return 0;
        });
    };
    // ---- Trustees and explicit entries ----
    // TRUSTEE: pMultipleTrustee, operation (8), form (12), type (16), name (24).
    // EXPLICIT_ACCESS: permissions, mode (4), inheritance (8), a TRUSTEE (16).
    enum Form : Dword { is_sid, is_name, objects_and_sid = 3, objects_and_name = 4 };
    static constexpr auto write_trustee = [](Context& x, Va trustee, Dword form, Va name) {
        x.m.write(trustee,std::array<Va,4>{0,Va(form) << 32,0,name}); // NO_MULTIPLE_TRUSTEE, TRUSTEE_IS_UNKNOWN
    };
    static constexpr Handler explicit_access = [](Context& x) -> Va { // (entry, name, permissions, mode, inheritance)
        x.m.write(x.arg(0),std::array<Dword,4>{x.arg32(2),x.arg32(3),x.arg32(4),0});
        write_trustee(x,x.arg(0)+16,is_name,x.arg(1));
        return 0;
    };
    static constexpr Handler trustee_objects = [](Context& x) -> Va { // (trustee, objects, object guid, inherited guid, sid)
        const auto objects = x.arg(1);
        const Dword present = (x.arg(2) ? 1 : 0) | (x.arg(3) ? 2 : 0);
        x.m.write(objects,present);
        for (unsigned i = 0; i < 2; ++i)
            x.m.write(objects+4+16*i,x.arg(2+i) ? x.m.read<std::array<Dword,4>>(x.arg(2+i)) : std::array<Dword,4>{});
        x.m.write(objects+40,x.arg(4));
        write_trustee(x,x.arg(0),objects_and_sid,objects);
        return 0;
    };
    static constexpr Handler trustee_object_names = [](Context& x) -> Va { // (trustee, objects, type, object, inherited, name)
        const auto objects = x.arg(1);
        const Dword present = (x.arg(3) ? 1 : 0) | (x.arg(4) ? 2 : 0);
        x.m.write(objects,std::array<Dword,2>{present,x.arg32(2)});
        x.m.write(objects+8,std::array<Va,3>{x.arg(3),x.arg(4),x.arg(5)});
        write_trustee(x,x.arg(0),objects_and_name,objects);
        return 0;
    };
    static constexpr Handler multiple_trustee = [](Context& x) -> Va {
        if (!x.arg(0)) return 0;
        return x.name.starts_with("GetMultipleTrusteeOperation") ? x.m.read<Dword>(x.arg(0)+8) : x.m.read<Va>(x.arg(0));
    };
    // The inverse of SetEntriesInAcl: one entry for each ACE that allows, denies or audits.
    static constexpr Handler explicit_entries = [](Context& x) -> Va { // (acl, count*, entries**)
        if (!x.arg(1) || !x.arg(2)) return 87;
        x.m.write<Dword>(x.arg(1),0);
        x.m.write<Va>(x.arg(2),0);
        if (!x.arg(0)) return 0;
        const auto acl = part_bytes(x,x.arg(0),false);
        struct Found { Dword mask, mode, flags; Bytes sid; };
        std::vector<Found> found;
        std::size_t sids = 0;
        Word count;
        std::memcpy(&count,acl.data()+4,2);
        for (std::size_t at = 8; count; --count) {
            Word size;
            std::memcpy(&size,acl.data()+at+2,2);
            if (const auto type = acl[at]; type <= 2) {
                Found f{0,type == 0 ? 1u : type == 1 ? 3u : acl[at+1] & 0x40 ? 5u : 6u,acl[at+1] & 0x1fu,
                        Bytes(acl.begin()+std::ptrdiff_t(at)+8,acl.begin()+std::ptrdiff_t(at)+size)};
                std::memcpy(&f.mask,acl.data()+at+4,4);
                sids += f.sid.size();
                found.push_back(std::move(f));
            }
            at += size;
        }
        if (found.empty()) return 0;
        const auto block = invoke(x,K,"LocalAlloc",{0,found.size()*48+sids});
        if (!block) return 8;
        Va entry = block, sid = block+found.size()*48;
        for (const auto& f : found) {
            x.m.write(entry,std::array<Dword,4>{f.mask,f.mode,f.flags,0});
            write_trustee(x,entry+16,is_sid,sid);
            x.m.write(sid,f.sid.data(),f.sid.size());
            sid += f.sid.size();
            entry += 48;
        }
        x.m.write(x.arg(1),Dword(found.size()));
        x.m.write(x.arg(2),block);
        return 0;
    };
    static constexpr Handler build_descriptor = [](Context& x) -> Va {
        // (owner, group, access count, access, audit count, audit, old, size*, new**)
        try {
            const bool wide = x.wide();
            const auto old = x.arg(6);
            if (old && !(x.m.read<Word>(old+2) & self_relative)) return 1338;
            auto d = old ? read_descriptor(x,old) : Descriptor{};
            for (unsigned i = 0; i < 2; ++i) {
                const auto trustee = x.arg(i);
                if (!trustee) continue;
                const auto form = x.m.read<Dword>(trustee+12);
                const auto name = x.m.read<Va>(trustee+24);
                if (form == is_sid) { d.part[i] = part_bytes(x,name,true); continue; }
                if (form != is_name) return 87;
                const auto space = scratch(x,68+16+1024);
                x.m.write(space.address+68,std::array<Dword,3>{68,512,0});
                advapi(x,wide ? "LookupAccountNameW" : "LookupAccountNameA",
                       {0,name,space.address,space.address+68,space.address+84,space.address+72,space.address+76});
                d.part[i] = part_bytes(x,space.address,true);
            }
            for (unsigned i = 0; i < 2; ++i) {
                const auto count = x.arg32(i ? 4 : 2);
                if (!count) continue;
                auto& list = d.part[i ? 2 : 3];
                const auto space = scratch(x,8+list.size());
                if (!list.empty()) x.m.write(space.address+8,list.data(),list.size());
                const auto error = Dword(invoke(x,A,wide ? "SetEntriesInAclW" : "SetEntriesInAclA",
                    {count,x.arg(i ? 5 : 3),list.empty() ? 0 : space.address+8,space.address}));
                if (error) return error;
                const auto made = x.m.read<Va>(space.address);
                list = part_bytes(x,made,false);
                service::local_free(x,made);
                d.control |= i ? sacl_present : dacl_present;
            }
            const auto bytes = relative(d,owner_info|group_info|dacl_info|sacl_info);
            const auto block = invoke(x,K,"LocalAlloc",{0,bytes.size()});
            if (!block) return 8;
            x.m.write(block,bytes.data(),bytes.size());
            if (x.arg(7)) x.m.write(x.arg(7),Dword(bytes.size()));
            x.m.write(x.arg(8),block);
            return 0;
        } catch (const Error& e) { return e.code; }
    };

    // ---- Domains of security identifiers ----
    // S-1-5-21-a-b-c is the domain of S-1-5-21-a-b-c-r, S-1-5-32 that of S-1-5-32-r.
    static constexpr auto domain_of = [](Context& x, Va sid) -> Bytes {
        auto bytes = part_bytes(x,sid,true);
        if (bytes.empty()) throw Error{1337};
        Dword first = 0;
        if (bytes[1]) std::memcpy(&first,bytes.data()+8,4);
        const unsigned parts = first == 21 && bytes[1] >= 4 ? 4 : first == 32 ? 1 : 0;
        constexpr std::array<std::uint8_t,6> nt{0,0,0,0,0,5};
        if (!parts || !std::equal(nt.begin(),nt.end(),bytes.begin()+2)) return {};
        bytes[1] = std::uint8_t(parts);
        bytes.resize(8+4*parts);
        return bytes;
    };
    static constexpr Handler equal_domain = [](Context& x) -> Va { // (sid, sid, equal*)
        return win32_service(x,[&] {
            const auto a = domain_of(x,x.arg(0)), b = domain_of(x,x.arg(1));
            if (!x.arg(2)) throw Error{87};
            if (a.empty() || b.empty()) throw Error{1258}; // ERROR_NON_DOMAIN_SID
            x.m.write<Dword>(x.arg(2),a == b);
            x.c.error(0);
        });
    };
    static constexpr Handler account_domain = [](Context& x) -> Va { // (sid, domain, size*)
        return win32_service(x,[&] {
            const auto domain = domain_of(x,x.arg(0));
            if (!x.arg(2)) throw Error{87};
            if (domain.size() != 24) throw Error{1257}; // ERROR_NON_ACCOUNT_SID
            const auto room = x.m.read<Dword>(x.arg(2));
            x.m.write<Dword>(x.arg(2),24);
            if (!x.arg(1)) throw Error{87};
            if (room < 24) throw Error{122};
            x.m.write(x.arg(1),domain.data(),domain.size());
        });
    };

    static constexpr Handler status_error = [](Context& x) -> Va { return invoke(x,T,"RtlNtStatusToDosError",{x.arg32(0)}); };

    static constexpr Entry entries[]{
        {A,"AddAuditAccessAce",add_audit},{A,"AddAuditAccessAceEx",add_audit},{A,"AddMandatoryAce",add_mandatory},
        {A,"FindFirstFreeAce",first_free},{A,"SetAclInformation",set_acl_information},
        {A,"SetSecurityDescriptorControl",set_control},{A,"SetSecurityDescriptorSacl",set_sacl},
        {A,"MakeAbsoluteSD",make_absolute},{A,"GetKernelObjectSecurity",get_object_security},
        {A,"SetKernelObjectSecurity",set_object_security},{A,"RegGetKeySecurity",get_key_security},
        {A,"RegSetKeySecurity",set_key_security},{T,"NtQuerySecurityObject",nt_query_security},
        {T,"NtSetSecurityObject",nt_set_security},{A,"GetEffectiveRightsFromAclW",effective_rights},
        {A,"GetEffectiveRightsFromAclA",effective_rights},
        {A,"PrivilegeCheck",privilege_check},{T,"NtPrivilegeCheck",nt_privilege_check},
        {A,"SetTokenInformation",set_token},{T,"NtSetInformationToken",nt_set_token},
        {T,"NtOpenThreadToken",nt_open_thread_token},{T,"NtOpenThreadTokenEx",nt_open_thread_token},
        {T,"NtDuplicateToken",nt_duplicate_token},{T,"NtAccessCheck",nt_access_check},
        {T,"NtAllocateLocallyUniqueId",nt_luid},{T,"RtlAdjustPrivilege",adjust_privilege},
        {T,"RtlConvertSidToUnicodeString",sid_string},{A,"LsaNtStatusToWinError",status_error},
        {A,"BuildExplicitAccessWithNameA",explicit_access},{A,"BuildExplicitAccessWithNameW",explicit_access},
        {A,"BuildTrusteeWithObjectsAndSidA",trustee_objects},{A,"BuildTrusteeWithObjectsAndSidW",trustee_objects},
        {A,"BuildTrusteeWithObjectsAndNameA",trustee_object_names},{A,"BuildTrusteeWithObjectsAndNameW",trustee_object_names},
        {A,"GetMultipleTrusteeA",multiple_trustee},{A,"GetMultipleTrusteeW",multiple_trustee},
        {A,"GetMultipleTrusteeOperationA",multiple_trustee},{A,"GetMultipleTrusteeOperationW",multiple_trustee},
        {A,"GetExplicitEntriesFromAclA",explicit_entries},{A,"GetExplicitEntriesFromAclW",explicit_entries},
        {A,"BuildSecurityDescriptorA",build_descriptor},{A,"BuildSecurityDescriptorW",build_descriptor},
        {A,"EqualDomainSid",equal_domain},{A,"GetWindowsAccountDomainSid",account_domain},
    };
    return entries;
}

} // namespace transmute::win64
