// The native registry services, over the same keys and handles as advapi32
// (registry.cpp). Information classes and structures are those of the WDK:
// KEY_*_INFORMATION, KEY_VALUE_*_INFORMATION and RTL_QUERY_REGISTRY_TABLE.
//
// \REGISTRY\Machine is HKEY_LOCAL_MACHINE and \REGISTRY\User\<SID> of the
// guest's account is HKEY_CURRENT_USER.
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/sids.hpp"

#include <optional>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using service::Bytes;
constexpr std::string_view A = "advapi32.dll";
constexpr Va machine = 0xffffffff80000002, current_user = 0xffffffff80000001, users = 0xffffffff80000003;
constexpr Dword key_deleted = 0xc000017c, cannot_delete = 0xc0000121, none_offset = 0xffffffff,
    longest_value = 32766; // bytes

Dword key_status(unsigned error) {
    switch (error) {
    case 0: return 0;
    case 234: return buffer_overflow;
    case 259: return no_more_entries;
    case 1018: return key_deleted;
    case 1021: return 0xc0000181; // STATUS_CHILD_MUST_BE_VOLATILE
    case 1009: case 1015: return 0xc000014c; // STATUS_REGISTRY_CORRUPT
    default: return status_of(error);
    }
}
Dword call(Context& x, std::string_view name, std::initializer_list<Va> args) {
    return Dword(CoreOps::invoke(x,A,name,args));
}
void check(Context& x, std::string_view name, std::initializer_list<Va> args) {
    if (const auto error = call(x,name,args)) throw Status{key_status(error)};
}
void valid(Context& x, Va handle) {
    if (Registry::owns_handle(handle)) return;
    const auto flags = CoreOps::scratch(x,4);
    throw Status{Dword(CoreOps::invoke(x,K,"GetHandleInformation",{handle,flags.address})) ? nt::type_mismatch : nt::invalid_handle};
}

// Where an absolute path starts: a predefined key and the rest of the path.
struct Place { Va root; std::u16string path; };
Place place(std::u16string path) {
    const auto take = [&](std::u16string_view part) {
        if (path.size() < part.size() || !service::same(std::u16string_view(path).substr(0,part.size()),part)) return false;
        if (path.size() > part.size() && path[part.size()] != u'\\') return false;
        path.erase(0,part.size());
        return true;
    };
    if (path.empty() || path[0] != u'\\') throw Status{nt::path_syntax};
    if (path == u"\\") throw Status{nt::type_mismatch}; // the root directory
    if (path[1] == u'\\') throw Status{0xc0000033}; // STATUS_OBJECT_NAME_INVALID
    if (!take(u"\\REGISTRY")) {
        if (take(u"\\Device")) throw Status{nt::type_mismatch};
        throw Status{path.find(u'\\',1) == path.npos ? nt::name_missing : 0xc000003a}; // STATUS_OBJECT_PATH_NOT_FOUND
    }
    Va root{};
    static const std::u16string user_prefix = u"\\USER\\" + sids::user_text();
    static const std::u16string user_classes_prefix = user_prefix + u"_Classes";
    if (take(u"\\MACHINE")) root = machine;
    else if (take(user_classes_prefix)) return {current_user, u"Software\\Classes" + path};
    else if (take(user_prefix)) root = current_user;
    else if (take(u"\\USER")) root = users;
    else throw Status{path.find_first_not_of(u'\\') == path.npos ? nt::denied : nt::name_missing};
    path.erase(0,std::min(path.find_first_not_of(u'\\'),path.size()));
    return {root,path};
}
Place place(Context& x, const Attributes& a) {
    if (!a.present) throw Status{nt::access_violation};
    if (!a.root) return place(a.name);
    valid(x,a.root);
    if (a.name.starts_with(u'\\')) throw Status{nt::path_syntax};
    return {a.root,a.name};
}

struct KeyData {
    std::u16string name, text; // text: the class
    std::uint64_t written{};
    Dword keys{}, longest_key{}, longest_class{}, values{}, longest_name{}, largest{};
};

// Copy as much of a result as fits: the fixed part must.
Va give(Context& x, std::span<const std::uint8_t> data, std::size_t fixed, Va buffer, Dword size, Va returned) {
    put(x, returned, Dword(data.size()));
    if (size < fixed) return too_small;
    x.m.write(buffer, data.data(), std::min<std::size_t>(size, data.size()));
    return size < data.size() ? buffer_overflow : 0;
}

class Record {
public:
    template <class T> requires std::is_arithmetic_v<T> Record& add(T value) {
        append(&value, sizeof value);
        return *this;
    }
    Record& add(std::u16string_view text) {
        if (!text.empty()) append(text.data(), text.size() * 2);
        return *this;
    }
    Record& add(const Bytes& data) {
        if (!data.empty()) append(data.data(), data.size());
        return *this;
    }
    void align(std::size_t to) {
        const auto next = (size_ + to - 1) / to * to;
        if (next == size_) return;
        const auto pad = next - size_;
        if (!spilled_ && next <= stack_.size()) {
            std::memset(stack_.data() + size_, 0, pad);
            size_ = next;
            return;
        }
        spill(next);
        heap_.resize(next, 0);
        size_ = next;
    }
    std::span<const std::uint8_t> view() const noexcept {
        return spilled_ ? std::span<const std::uint8_t>(heap_) : std::span<const std::uint8_t>(stack_.data(), size_);
    }

private:
    void spill(std::size_t needed) {
        if (spilled_) return;
        heap_.reserve(std::max<std::size_t>(stack_.size() * 2, needed));
        heap_.assign(stack_.data(), stack_.data() + size_);
        spilled_ = true;
    }
    void append(const void* src, std::size_t n) {
        if (!spilled_ && size_ + n <= stack_.size()) {
            std::memcpy(stack_.data() + size_, src, n);
            size_ += n;
            return;
        }
        spill(size_ + n);
        const auto at = heap_.size();
        heap_.resize(at + n);
        std::memcpy(heap_.data() + at, src, n);
        size_ = heap_.size();
    }
    std::array<std::uint8_t, 512> stack_{};
    Bytes heap_;
    std::size_t size_{};
    bool spilled_{};
};

} // namespace

std::span<const CoreOps::Entry> CoreOps::nt_registry() {
    static constexpr auto wide = [](Context& x, std::u16string_view text) {
        auto space = scratch(x,text.size()*2+2);
        x.m.write(space.address,text.data(),text.size()*2);
        return space;
    };
    static constexpr auto open_key = [](Context& x, const Place& at, Dword access, Dword options) -> Va {
        const auto text_bytes = at.path.size() * 2 + 2;
        const auto space = scratch(x, 8 + text_bytes);
        const Va out_addr = space.address;
        const Va name_addr = space.address + 8;
        if (!at.path.empty()) x.m.write(name_addr, at.path.data(), at.path.size() * 2);
        check(x, "RegOpenKeyExW", {at.root, name_addr, options, access, out_addr});
        return x.m.read<Va>(out_addr);
    };
    struct KeyHandle {
        Context& x;
        Va value;
        KeyHandle(Context& context, Va handle) : x(context), value(handle) {}
        KeyHandle(const KeyHandle&) = delete;
        ~KeyHandle() { if (value) call(x,"RegCloseKey",{value}); }
    };

    // (handle*, access, attributes, title, class, options, disposition*)
    static constexpr Handler create = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            const auto a = attributes(x,x.arg(2));
            const auto at = place(x,a);
            if (at.path.size() > 0 && at.path.size()-std::min(at.path.size(),at.path.rfind(u'\\')+1) > 255) throw Status{nt::invalid_parameter};
            auto parent = at.path;
            while (!parent.empty() && parent.back() == u'\\') parent.pop_back();
            if (const auto slash = parent.rfind(u'\\'); slash != parent.npos) {
                parent.erase(slash);
                const KeyHandle exists(x,open_key(x,{at.root,parent},0x20019,0));
            }
            if (!x.arg32(1)) { x.m.write<Va>(x.arg(0),0); return nt::denied; }
            const auto name = wide(x,at.path);
            const auto text = x.arg(4) ? wide(x,unicode(x,x.arg(4))) : wide(x,u"");
            const auto out = scratch(x,16);
            check(x,"RegCreateKeyExW",{at.root,name.address,0,x.arg(4) ? text.address : 0,x.arg32(5),
                x.arg32(1),0,out.address,out.address+8});
            x.m.write(x.arg(0),x.m.read<Va>(out.address));
            put(x,x.arg(6),x.m.read<Dword>(out.address+8));
            return 0;
        });
    };
    static constexpr Handler open = [](Context& x) -> Va { // (handle*, access, attributes[, options])
        return native(x,[&]() -> Va {
            const auto a = attributes(x,x.arg(2));
            x.m.write<Va>(x.arg(0),0);
            const auto at = place(x,a);
            if (!x.arg32(1)) return nt::denied;
            x.m.write(x.arg(0),open_key(x,at,x.arg32(1),x.name.ends_with("Ex") ? x.arg32(3) : 0));
            return 0;
        });
    };

    static constexpr auto key_data = [](Context& x, Va handle) {
        KeyData out;
        const auto space = scratch(x,2048);
        x.m.write<Dword>(space.address,512);
        check(x,"RegQueryInfoKeyW",{handle,space.address+64,space.address,0,space.address+4,space.address+8,
            space.address+12,space.address+16,space.address+20,space.address+24,0,space.address+32});
        out.text = x.c.wide(space.address+64,512);
        out.keys = x.m.read<Dword>(space.address+4);
        out.longest_key = x.m.read<Dword>(space.address+8);
        out.longest_class = x.m.read<Dword>(space.address+12);
        out.values = x.m.read<Dword>(space.address+16);
        out.longest_name = x.m.read<Dword>(space.address+20);
        out.largest = x.m.read<Dword>(space.address+24);
        out.written = x.m.read<Va>(space.address+32);
        try {
            const auto path = x.r.registry_.key_path(handle);
            out.name = path;
        } catch (const FileError& e) { throw Status{key_status(e.code)}; }
        return out;
    };
    static constexpr auto describe_key = [](Context& x, Va handle, Dword kind, Va buffer, Dword size, Va returned) -> Va {
        const auto key = key_data(x,handle);
        const auto name = key.name.substr(key.name.rfind(u'\\')+1);
        const auto name_bytes = Dword(name.size()*2), class_bytes = Dword(key.text.size()*2);
        Record r;
        switch (kind) {
        case 0: // KeyBasicInformation
            r.add(key.written).add(Dword{0}).add(name_bytes).add(name);
            return give(x,r.view(),16,buffer,size,returned);
        case 1: { // KeyNodeInformation
            const Dword offset = class_bytes ? (24+name_bytes+3) & ~3u : none_offset;
            r.add(key.written).add(Dword{0}).add(offset).add(class_bytes).add(name_bytes).add(name);
            if (class_bytes) { r.align(4); r.add(key.text); }
            return give(x,r.view(),24,buffer,size,returned);
        }
        case 2: // KeyFullInformation
            r.add(key.written).add(Dword{0}).add(class_bytes ? Dword{44} : none_offset).add(class_bytes).add(key.keys)
             .add(key.longest_key*2).add(key.longest_class*2).add(key.values).add(key.longest_name*2).add(key.largest).add(key.text);
            return give(x,r.view(),44,buffer,size,returned);
        case 3: // KeyNameInformation
            r.add(Dword(key.name.size()*2)).add(key.name);
            return give(x,r.view(),4,buffer,size,returned);
        case 4: // KeyCachedInformation
            r.add(key.written).add(Dword{0}).add(key.keys).add(key.longest_key*2).add(key.values).add(key.longest_name*2)
             .add(key.largest).add(name_bytes).add(Dword{0});
            return give(x,r.view(),40,buffer,size,returned);
        case 5: // KeyFlagsInformation
            r.add(Dword{0}).add(Dword{0}).add(Dword{0});
            return give(x,r.view(),12,buffer,size,returned);
        default: return nt::invalid_parameter;
        }
    };
    static constexpr Handler query = [](Context& x) -> Va { // (key, class, buffer, size, returned*)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            return describe_key(x,x.arg(0),x.arg32(1),x.arg(2),x.arg32(3),x.arg(4));
        });
    };
    static constexpr Handler enumerate = [](Context& x) -> Va { // (key, index, class, buffer, size, returned*)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            const auto space = scratch(x,1024);
            x.m.write<Dword>(space.address,256);
            check(x,"RegEnumKeyExW",{x.arg(0),x.arg32(1),space.address+8,space.address,0,0,0,0});
            const KeyHandle key(x,open_key(x,{x.arg(0),x.c.wide(space.address+8,256)},0x20019,0));
            return describe_key(x,key.value,x.arg32(2),x.arg(3),x.arg32(4),x.arg(5));
        });
    };

    struct Value { std::u16string name; Dword type{}; Bytes data; };
    static constexpr auto read_value = [](Context& x, Va key, const std::u16string& name) {
        // Combine name, type/size header, and an inline 256-byte buffer in one
        // scratch allocation so typical values succeed in 1 VM alloc + 1 query.
        constexpr Dword inline_cap = 256;
        const auto name_bytes = name.size() * 2 + 2;
        const auto name_aligned = (name_bytes + 7) & ~std::size_t{7};
        const auto buf = scratch(x, 16 + inline_cap + name_aligned);
        const Va head_addr = buf.address;
        const Va inline_addr = buf.address + 16;
        const Va name_addr = buf.address + 16 + inline_cap;
        if (!name.empty()) x.m.write(name_addr, name.data(), name.size() * 2);
        x.m.write<Dword>(head_addr + 4, inline_cap);
        Value out{name, 0, {}};
        auto error = call(x, "RegQueryValueExW", {key, name_addr, 0, head_addr, inline_addr, head_addr + 4});
        if (!error) {
            out.type = x.m.read<Dword>(head_addr);
            out.data.resize(x.m.read<Dword>(head_addr + 4));
            if (!out.data.empty()) x.m.read(inline_addr, out.data.data(), out.data.size());
            return out;
        }
        if (error != 234) throw Status{key_status(error)};
        for (;;) {
            const auto size = x.m.read<Dword>(head_addr + 4);
            const auto data = scratch(x, size + 8);
            error = call(x, "RegQueryValueExW", {key, name_addr, 0, head_addr, data.address, head_addr + 4});
            if (error == 234) continue; // it grew meanwhile
            if (error) throw Status{key_status(error)};
            out.type = x.m.read<Dword>(head_addr);
            out.data.resize(x.m.read<Dword>(head_addr + 4));
            if (!out.data.empty()) x.m.read(data.address, out.data.data(), out.data.size());
            return out;
        }
    };
    static constexpr auto describe_value = [](Context& x, const Value& v, Dword kind, Va buffer, Dword size, Va returned) -> Va {
        const auto name = Dword(v.name.size()*2), length = Dword(v.data.size());
        Record r;
        switch (kind) {
        case 0: // KeyValueBasicInformation
            r.add(Dword{0}).add(v.type).add(name).add(v.name);
            return give(x,r.view(),12,buffer,size,returned);
        case 1: case 3: { // KeyValueFullInformation(Align64)
            const Dword align = kind == 3 ? 8 : 4;
            const auto offset = (20+name+align-1) & ~(align-1);
            r.add(Dword{0}).add(v.type).add(length ? offset : none_offset).add(length).add(name).add(v.name);
            if (length) { r.align(align); r.add(v.data); }
            return give(x,r.view(),20,buffer,size,returned);
        }
        case 2: // KeyValuePartialInformation
            r.add(Dword{0}).add(v.type).add(length).add(v.data);
            return give(x,r.view(),12,buffer,size,returned);
        case 4: // KeyValuePartialInformationAlign64
            r.add(v.type).add(length).add(v.data);
            return give(x,r.view(),8,buffer,size,returned);
        default: return nt::invalid_parameter;
        }
    };
    static constexpr Handler query_value = [](Context& x) -> Va { // (key, name, class, buffer, size, returned*)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            if (x.m.read<Word>(x.arg(1)) > longest_value) return nt::name_missing;
            return describe_value(x,read_value(x,x.arg(0),unicode(x,x.arg(1))),x.arg32(2),x.arg(3),x.arg32(4),x.arg(5));
        });
    };
    static constexpr Handler enumerate_value = [](Context& x) -> Va { // (key, index, class, buffer, size, returned*)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            const auto space = scratch(x,65536);
            x.m.write<Dword>(space.address,32000);
            check(x,"RegEnumValueW",{x.arg(0),x.arg32(1),space.address+8,space.address,0,0,0,0});
            return describe_value(x,read_value(x,x.arg(0),x.c.wide(space.address+8,32000)),x.arg32(2),x.arg(3),x.arg32(4),x.arg(5));
        });
    };
    static constexpr Handler query_multiple = [](Context& x) -> Va { // (key, entries, count, buffer, length*, needed*)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            Dword used = 0;
            const auto room = x.m.read<Dword>(x.arg(4));
            for (Dword i = 0; i < x.arg32(2); ++i) { // KEY_VALUE_ENTRY {name*, length, offset, type}
                const auto entry = x.arg(1)+24*i;
                const auto v = read_value(x,x.arg(0),unicode(x,x.m.read<Va>(entry)));
                used = (used+3) & ~3u;
                x.m.write<Dword>(entry+8,Dword(v.data.size()));
                x.m.write<Dword>(entry+12,used);
                x.m.write<Dword>(entry+16,v.type);
                if (used+v.data.size() <= room) x.m.write(x.arg(3)+used,v.data.data(),v.data.size());
                used += Dword(v.data.size());
            }
            x.m.write(x.arg(4),std::min(used,room));
            put(x,x.arg(5),used);
            return used > room ? buffer_overflow : 0;
        });
    };
    static constexpr Handler set_value = [](Context& x) -> Va { // (key, name, title, type, data, size)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            const auto name = wide(x,unicode(x,x.arg(1)));
            // RegSetValueEx includes a NUL that follows the data; this service does not.
            const auto size = x.arg32(5);
            Bytes copy(Va(size)+2,0xff);
            if (size) x.m.read(x.arg(4),copy.data(),size);
            const auto data = scratch(x,copy.size());
            x.m.write(data.address,copy.data(),copy.size());
            check(x,"RegSetValueExW",{x.arg(0),name.address,0,x.arg32(3),data.address,size});
            return 0;
        });
    };
    static constexpr Handler delete_value = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            if (x.m.read<Word>(x.arg(1)) > longest_value) return nt::name_missing;
            const auto name = wide(x,unicode(x,x.arg(1)));
            check(x,"RegDeleteValueW",{x.arg(0),name.address});
            return 0;
        });
    };
    static constexpr Handler delete_key = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            const auto key = key_data(x,x.arg(0));
            if (key.keys) return cannot_delete;
            const auto at = place(key.name);
            if (at.path.empty()) return cannot_delete;
            const auto name = wide(x,at.path);
            check(x,"RegDeleteKeyExW",{at.root,name.address,0,0});
            return 0;
        });
    };
    static constexpr Handler rename_key = [](Context& x) -> Va { // (key, name)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            const auto name = wide(x,unicode(x,x.arg(1)));
            check(x,"RegRenameKey",{x.arg(0),0,name.address});
            return 0;
        });
    };
    static constexpr Handler flush_key = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            check(x,"RegFlushKey",{x.arg(0)});
            return 0;
        });
    };
    // (key, event, apc, context, iosb*, filter, subtree, buffer, size, asynchronous)
    static constexpr Handler notify = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            if (x.arg(2)) return 0xc00000bb; // STATUS_NOT_SUPPORTED: completion by APC
            const bool later = x.arg32(9) & 0xff;
            if (x.arg(4)) x.m.write<Va>(x.arg(4),later ? 0x103 : 0);
            check(x,"RegNotifyChangeKeyValue",{x.arg(0),x.arg32(6) & 0xff,x.arg32(5) ? x.arg32(5) : 0x10000000,x.arg(1),Va(later && x.arg(1))});
            return later ? 0x103 : 0; // STATUS_PENDING
        });
    };
    // Loading and saving hives needs backup and restore privileges.
    static constexpr Handler privileged = [](Context&) -> Va { return no_privilege; };

    // ---- Rtl ----
    static constexpr auto relative_key = [](Context& x, Dword relative, Va path, Dword access, bool create_it) -> Va {
        const auto name = path ? x.c.wide(path,32768) : std::u16string();
        const auto absolute = [&](std::u16string_view base) { return place(std::u16string(base)+(name.empty() ? u"" : u"\\")+name); };
        Place at;
        if (relative & 0x40000000) at = {path,{}}; // RTL_REGISTRY_HANDLE
        else switch (relative & 0xffff) {
        case 0: at = place(name); break;
        case 1: at = absolute(u"\\Registry\\Machine\\System\\CurrentControlSet\\Services"); break;
        case 2: at = absolute(u"\\Registry\\Machine\\System\\CurrentControlSet\\Control"); break;
        case 3: at = absolute(u"\\Registry\\Machine\\Software\\Microsoft\\Windows NT\\CurrentVersion"); break;
        case 4: at = absolute(u"\\Registry\\Machine\\Hardware\\DeviceMap"); break;
        case 5: at = {current_user,name}; break;
        default: throw Status{nt::invalid_parameter};
        }
        if (!create_it) return open_key(x,at,access,0);
        const auto text = wide(x,at.path);
        const auto out = scratch(x,8);
        check(x,"RegCreateKeyExW",{at.root,text.address,0,0,0,access,0,out.address,0});
        return x.m.read<Va>(out.address);
    };
    static constexpr Handler check_key = [](Context& x) -> Va { // (relative to, path)
        return native(x,[&]() -> Va {
            const KeyHandle key(x,relative_key(x,x.arg32(0),x.arg(1),0x20019,x.name == "RtlCreateRegistryKey"));
            return 0;
        });
    };
    static constexpr Handler write_value = [](Context& x) -> Va { // (relative to, path, name, type, data, size)
        return native(x,[&]() -> Va {
            const KeyHandle key(x,relative_key(x,x.arg32(0),x.arg(1),0x20006,true));
            check(x,"RegSetValueExW",{key.value,x.arg(2),0,x.arg32(3),x.arg(4),x.arg32(5)});
            return 0;
        });
    };
    static constexpr Handler remove_value = [](Context& x) -> Va { // (relative to, path, name)
        return native(x,[&]() -> Va {
            const KeyHandle key(x,relative_key(x,x.arg32(0),x.arg(1),0x20006,false));
            check(x,"RegDeleteValueW",{key.value,x.arg(2)});
            return 0;
        });
    };
    static constexpr Handler open_user = [](Context& x) -> Va { // (access, key*)
        return native(x,[&]() -> Va {
            x.m.write(x.arg(1),open_key(x,{current_user,{}},x.arg32(0),0));
            return 0;
        });
    };
    static constexpr Handler user_path = [](Context& x) -> Va { // (UNICODE_STRING*)
        return native(x,[&]() -> Va {
            const auto path = u"\\Registry\\User\\"+sids::user_text();
            const auto block = win32(x,"HeapAlloc",{invoke(x,K,"GetProcessHeap",{}),0,path.size()*2+2});
            x.m.write(block,path.c_str(),path.size()*2+2);
            x.m.write(x.arg(0),Word(path.size()*2));
            x.m.write(x.arg(0)+2,Word(path.size()*2+2));
            x.m.write(x.arg(0)+8,block);
            return 0;
        });
    };

    // RTL_QUERY_REGISTRY_TABLE: routine 0, flags 8, name 16, context 24,
    // default type 32, data 40, length 48; 56 bytes. The table ends with an
    // entry that has neither a routine nor a name.
    static constexpr Dword t_subkey = 1, t_topkey = 2, t_required = 4, t_novalue = 8, t_noexpand = 0x10, t_direct = 0x20,
        t_delete = 0x40;
    struct Row { Va routine; Dword flags; Va name, context; Dword type; Va data; Dword length; };
    static constexpr auto deliver = [](Context& x, const Row& row, Value v, Va context) -> Dword {
        const auto expand = [&](std::u16string_view text) -> Bytes {
            const auto source = wide(x,text);
            const auto needed = Dword(invoke(x,K,"ExpandEnvironmentStringsW",{source.address,0,0}));
            const auto target = scratch(x,Va(needed)*2+2);
            invoke(x,K,"ExpandEnvironmentStringsW",{source.address,target.address,needed});
            Bytes out(needed*2);
            x.m.read(target.address,out.data(),out.size());
            return out;
        };
        const auto text_of = [](const Bytes& data) {
            std::u16string text(data.size()/2,u'\0');
            std::memcpy(text.data(),data.data(),text.size()*2);
            return text;
        };
        const auto send = [&](Dword type, const Bytes& data) -> Dword {
            if (row.flags & t_direct) {
                if (type == 1 || type == 2 || type == 7) { // into a UNICODE_STRING
                    const auto size = std::min<std::size_t>(data.size(),65534);
                    auto buffer = x.m.read<Va>(row.context+8);
                    if (!buffer) {
                        buffer = win32(x,"HeapAlloc",{invoke(x,K,"GetProcessHeap",{}),0,size+2});
                        x.m.write(row.context+8,buffer);
                        x.m.write(row.context+2,Word(size));
                    } else if (x.m.read<Word>(row.context+2) < size) return too_small;
                    x.m.write(buffer,data.data(),size);
                    x.m.write(row.context,Word(size >= 2 ? size-2 : 0));
                } else if (data.size() <= 4) x.m.write(row.context,data.data(),data.size());
                else {
                    // The buffer starts with its size, negative for data
                    // without a preceding length and type.
                    const auto room = x.m.read<std::int32_t>(row.context);
                    if (room < 0) {
                        if (std::size_t(-std::int64_t(room)) < data.size()) return too_small;
                        x.m.write(row.context,data.data(),data.size());
                    } else {
                        if (std::size_t(room) < data.size()+8) return too_small;
                        x.m.write(row.context,Dword(data.size()));
                        x.m.write(row.context+4,type);
                        x.m.write(row.context+8,data.data(),data.size());
                    }
                }
                return 0;
            }
            const auto name = wide(x,v.name);
            const auto copy = scratch(x,data.size()+8);
            x.m.write(copy.address,data.data(),data.size());
            const std::array<Va,6> args{name.address,type,copy.address,data.size(),context,row.context};
            return Dword(x.c.callback(row.routine,args));
        };
        if (!(row.flags & t_noexpand)) {
            if (v.type == 7 && !(row.flags & t_direct)) { // each string of REG_MULTI_SZ by itself
                const auto all = text_of(v.data);
                for (std::size_t at = 0; at < all.size() && all[at];) {
                    const auto end = std::min(all.find(u'\0',at),all.size());
                    const auto part = std::u16string_view(all).substr(at,end-at);
                    if (const auto status = send(1,service::encoded(part,true)); status && status != too_small) return status;
                    at = end+1;
                }
                return 0;
            }
            if (v.type == 2) {
                auto text = text_of(v.data);
                if (const auto end = text.find(u'\0'); end != text.npos) text.resize(end);
                v.data = expand(text);
                v.type = 1;
            }
        }
        return send(v.type,v.data);
    };
    static constexpr Handler query_values = [](Context& x) -> Va { // (relative to, path, table, context, environment)
        return native(x,[&]() -> Va {
            const KeyHandle top(x,relative_key(x,x.arg32(0),x.arg(1),0x20019,false));
            std::optional<KeyHandle> sub;
            const auto context = x.arg(3);
            for (auto at = x.arg(2);; at += 56) {
                const Row row{x.m.read<Va>(at),x.m.read<Dword>(at+8),x.m.read<Va>(at+16),x.m.read<Va>(at+24),
                    x.m.read<Dword>(at+32),x.m.read<Va>(at+40),x.m.read<Dword>(at+48)};
                if (!row.routine && !(row.flags & (t_subkey | t_direct))) break;
                if (row.flags & t_direct && (!row.name || row.flags & t_subkey || row.routine)) return nt::invalid_parameter;
                const auto name = row.name ? x.c.wide(row.name,32768) : std::u16string();
                if (row.flags & (t_subkey | t_topkey)) sub.reset();
                if (row.flags & t_subkey) {
                    if (!row.name) return nt::invalid_parameter;
                    try { sub.emplace(x,open_key(x,{top.value,name},0x20019,0)); }
                    catch (const Status& e) {
                        if (row.flags & t_required || e.value != nt::name_missing) throw;
                        continue;
                    }
                    if (!row.routine) continue;
                }
                const auto key = sub ? sub->value : top.value;
                if (row.flags & t_novalue) {
                    const std::array<Va,6> args{0,0,0,0,context,row.context};
                    if (const auto status = Dword(x.c.callback(row.routine,args))) return status;
                    continue;
                }
                if (!row.name || row.flags & t_subkey) { // every value of the key
                    const auto space = scratch(x,65536);
                    for (Dword i = 0;; ++i) {
                        x.m.write<Dword>(space.address,32000);
                        const auto error = call(x,"RegEnumValueW",{key,i,space.address+8,space.address,0,0,0,0});
                        if (error == 259) { if (!i && row.flags & t_required) return nt::name_missing; break; }
                        if (error) return key_status(error);
                        if (const auto status = deliver(x,row,read_value(x,key,x.c.wide(space.address+8,32000)),context)) return status;
                    }
                    continue;
                }
                Value v;
                try { v = read_value(x,key,name); }
                catch (const Status& e) {
                    if (e.value != nt::name_missing) throw;
                    if (row.flags & t_required) throw;
                    if (!row.type) continue;
                    v = {name,row.type,{}};
                    if (row.data) {
                        auto length = row.length;
                        if (!length && (row.type == 1 || row.type == 2)) length = Dword(x.c.wide(row.data,32768).size()*2+2);
                        v.data.resize(length);
                        x.m.read(row.data,v.data.data(),length);
                    }
                }
                if (const auto status = deliver(x,row,v,context)) return status;
                if (row.flags & t_delete) check(x,"RegDeleteValueW",{key,row.name});
            }
            return 0;
        });
    };
    static constexpr Handler rtlp_query_value = [](Context& x) -> Va { // (key, type*, data, size*, name)
        return native(x,[&]() -> Va {
            valid(x,x.arg(0));
            const auto v = read_value(x,x.arg(0),x.arg(4) ? unicode(x,x.arg(4)) : std::u16string());
            put(x,x.arg(1),v.type);
            const auto room = x.arg(3) ? x.m.read<Dword>(x.arg(3)) : 0;
            put(x,x.arg(3),Dword(v.data.size()));
            if (x.arg(2) && room) x.m.write(x.arg(2),v.data.data(),std::min<std::size_t>(room,v.data.size()));
            return x.arg(2) && room < v.data.size() ? buffer_overflow : 0;
        });
    };

    static constexpr Entry entries[]{
        {T,"NtCreateKey",create},{T,"NtOpenKey",open},{T,"NtOpenKeyEx",open},{T,"NtQueryKey",query},
        {T,"NtEnumerateKey",enumerate},{T,"NtQueryValueKey",query_value},{T,"NtEnumerateValueKey",enumerate_value},
        {T,"NtQueryMultipleValueKey",query_multiple},{T,"NtSetValueKey",set_value},{T,"NtDeleteValueKey",delete_value},
        {T,"NtDeleteKey",delete_key},{T,"NtRenameKey",rename_key},{T,"NtFlushKey",flush_key},{T,"NtNotifyChangeKey",notify},
        {T,"NtLoadKey",privileged},{T,"NtLoadKey2",privileged},{T,"NtLoadKeyEx",privileged},{T,"NtUnloadKey",privileged},
        {T,"NtSaveKey",privileged},{T,"NtRestoreKey",privileged},{T,"NtReplaceKey",privileged},
        {T,"RtlCheckRegistryKey",check_key},{T,"RtlCreateRegistryKey",check_key},{T,"RtlWriteRegistryValue",write_value},
        {T,"RtlDeleteRegistryValue",remove_value},{T,"RtlOpenCurrentUser",open_user},
        {T,"RtlFormatCurrentUserKeyPath",user_path},{T,"RtlQueryRegistryValues",query_values},
        {T,"RtlQueryRegistryValuesEx",query_values},{T,"RtlpNtQueryValueKey",rtlp_query_value},
    };
    return entries;
}

} // namespace transmute::win64
