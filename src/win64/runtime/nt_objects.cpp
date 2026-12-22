// The NT object manager: OBJECT_ATTRIBUTES, named objects, directories and
// symbolic links, waits, alerts and asynchronous procedure calls, from the
// public WDK and winternl.h reference. Win32 synchronization objects are the
// same objects (threads.cpp), and names of every kind live in one namespace
// (object_names.cpp).
//
// Objects belong to this guest process. NtOpenProcess therefore finds this
// process and its children, and names of another process are not visible.
#include "win64/runtime/completion.hpp"
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/thread_pool.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

namespace transmute::win64 {
namespace {

using namespace nt_service;

constexpr Dword inherit = 2, permanent = 0x10, insensitive = 0x40, open_if = 0x80, open_link = 0x100;

struct TypeInfo {
    std::u16string_view name;
    std::array<Dword,4> generic; // read, write, execute, all
    Dword valid;
};
// Access masks from winnt.h and the WDK headers' reference pages.
constexpr TypeInfo types[]{
    {u"Type",{0x20000,0x20000,0x20000,0xf0001},0x1f0001},
    {u"Directory",{0x20003,0x2000c,0x20003,0xf000f},0xf000f},
    {u"SymbolicLink",{0x20001,0x20000,0x20001,0xfffff},0xfffff},
    {u"Token",{0x2001a,0x201e0,0x20005,0xf01ff},0x1f01ff},
    {u"Job",{0x20004,0x2000b,0x120000,0x1f003f},0x1f003f},
    {u"Process",{0x20410,0x20bea,0x121001,0x1fffff},0x1fffff},
    {u"Thread",{0x20048,0x20437,0x121800,0x1fffff},0x1fffff},
    {u"UserApcReserve",{0x20001,0x20002,0x20000,0xf0003},0xf0003},
    {u"IoCompletionReserve",{0x20001,0x20002,0x20000,0xf0003},0xf0003},
    {u"DebugObject",{0x20001,0x20002,0x120000,0x1f000f},0x1f000f},
    {u"Event",{0x20001,0x20002,0x120000,0x1f0003},0x1f0003},
    {u"Mutant",{0x20001,0x20000,0x120000,0x1f0001},0x1f0001},
    {u"Semaphore",{0x20001,0x20002,0x120000,0x1f0003},0x1f0003},
    {u"Timer",{0x20001,0x20002,0x120000,0x1f0003},0x1f0003},
    {u"KeyedEvent",{0x20001,0x20002,0x20000,0xf0003},0x1f0003},
    {u"WindowStation",{0x20303,0x2001c,0x20060,0xf037f},0xf037f},
    {u"Desktop",{0x20041,0x200be,0x20100,0xf01ff},0xf01ff},
    {u"Section",{0x20005,0x20002,0x20008,0xf001f},0x1f001f},
    {u"Key",{0x20019,0x20006,0x20039,0xf003f},0x1f003f},
    {u"Device",{0x120089,0x120116,0x1200a0,0x1f01ff},0x1f01ff},
    {u"IoCompletion",{0x20001,0x20002,0x120000,0x1f0003},0x1f0003},
    {u"File",{0x120089,0x120116,0x1200a0,0x1f01ff},0x1f01ff},
};
const TypeInfo& type_info(std::u16string_view name) {
    return *std::ranges::find(types,name,&TypeInfo::name);
}
Dword granted(ObjectType type, Dword requested) {
    const auto& info = type_info(object_type_name(type));
    if (requested & 0x01000000) throw Status{no_privilege}; // ACCESS_SYSTEM_SECURITY
    auto access = requested & 0x1fffff;
    if (requested & 0x12000000) access |= info.generic[3]; // GENERIC_ALL, MAXIMUM_ALLOWED
    for (unsigned i = 0; i < 3; ++i) if (requested & (0x80000000u >> i)) access |= info.generic[i];
    return access;
}

// Any kernel object handle of this process.
struct Handle {
    std::u16string_view type;
    std::u16string path;
    std::shared_ptr<void> object; // identity, when its owner shares one
    Dword id{};                   // of a process
    Dword access{}, flags{}, handles{1};
};

} // namespace

std::span<const CoreOps::Entry> CoreOps::nt_objects() {
    static constexpr auto describe = [](Context& x, Va handle) -> std::optional<Handle> {
        const auto last = x.c.error();
        struct Restore { Context& x; unsigned last; ~Restore() { x.c.error(last); } } restore{x,last};
        if (handle == process_self) return Handle{u"Process",{},{},Dword(invoke(x,K,"GetCurrentProcessId",{})),0x1fffff,0,1};
        if (const auto info = x.r.threads_.object_info(handle)) {
            auto type = object_type_name(info->type);
            if (info->type == ObjectType::Reserve) type = info->payload ? u"IoCompletionReserve" : u"UserApcReserve";
            return Handle{type,info->path,info->object,0,info->access & 0x1fffff,info->flags,info->handles};
        }
        auto& names = x.r.threads_.object_names();
        if (const auto info = x.r.file_api_.section_info(handle))
            return Handle{u"Section",names.path_of(info->object),info->object,0,
                0xf0001u | (info->rights & Read ? 4u : 0) | (info->rights & Write ? 2u : 0) | (info->rights & Execute ? 8u : 0)};
        if (auto port = x.r.file_api_.completion_ports().object(handle))
            return Handle{u"IoCompletion",names.path_of(port),port,0,0x1f0003};
        if (auto job = x.r.process_.job_object(handle)) return Handle{u"Job",names.path_of(job),job,0,0x1f003f};
        if (const auto id = Dword(invoke(x,K,"GetProcessId",{handle}))) return Handle{u"Process",{},{},id,0x1fffff};
        if (x.r.platform_.token_handle(handle)) return Handle{u"Token",{},{},0,0xf01ff};
        if (Registry::owns_handle(handle)) {
            try { return Handle{u"Key",x.r.registry_.key_path(handle),{},0,0xf003f}; }
            catch (const FileError&) { return std::nullopt; }
        }
        x.c.error(0);
        if (invoke(x,K,"GetFileType",{handle}) || !x.c.error()) {
            Handle result{u"File",{},x.r.file_api_.file_identity(handle),0,0x12019f};
            if (const auto name = x.r.process_.pipe_name(handle)) {
                result.path = u"\\Device\\NamedPipe\\"+*name;
                return result;
            }
            const auto space = scratch(x,65536);
            const auto length = Dword(invoke(x,K,"GetFinalPathNameByHandleW",{handle,space.address,32767,2|8}));
            if (length && length < 32767) result.path = x.c.wide(space.address,32768);
            return result;
        }
        const auto space = scratch(x,256);
        if (invoke(x,"user32.dll","GetUserObjectInformationW",{handle,3,space.address,256,0})) { // UOI_TYPE
            const auto type = x.c.wide(space.address,64);
            invoke(x,"user32.dll","GetUserObjectInformationW",{handle,2,space.address,256,0});
            const auto name = x.c.wide(space.address,128);
            if (type == u"Desktop") return Handle{u"Desktop",u"\\"+name,{},Dword(handle),0xf01ff};
            return Handle{u"WindowStation",u"\\Sessions\\1\\Windows\\WindowStations\\"+name,{},Dword(handle),0xf037f};
        }
        return std::nullopt;
    };
    static constexpr auto expect = [](Context& x, Va handle, ObjectType type, Dword access) -> ThreadApi::ObjectInfo {
        const auto info = x.r.threads_.object_info(handle);
        if (!info || info->type != type) throw Status{info || describe(x,handle) ? nt::type_mismatch : nt::invalid_handle};
        if ((info->access & access) != access) throw Status{nt::denied};
        return *info;
    };
    // The place an object's name leads to; an empty path for no name.
    static constexpr auto locate = [](Context& x, const Attributes& a, bool link) -> ObjectNames::Found {
        std::u16string root;
        if (a.root) {
            const auto info = x.r.threads_.object_info(a.root);
            if (!info) throw Status{describe(x,a.root) ? nt::type_mismatch : nt::invalid_handle};
            if (info->type != ObjectType::Directory) throw Status{nt::type_mismatch};
            root = info->path;
        }
        auto found = x.r.threads_.object_names().find(root,a.name,a.flags & insensitive,link);
        if (found.status) throw Status{found.status};
        return found;
    };
    static constexpr auto open_handle = [](Context& x, const ObjectNames::Found& found, Dword access, Dword flags) -> Va {
        switch (found.type) {
        case ObjectType::Section: {
            FileApi::SectionRequest request;
            request.native = true;
            request.path = found.path;
            request.access = (access & 4 ? Read : 0) | (access & 2 ? Write : 0) | (access & 8 ? Execute : 0);
            request.flags = flags;
            bool existing{};
            return x.r.file_api_.section_handle(request,existing);
        }
        case ObjectType::IoCompletion: return x.r.file_api_.completion_ports().insert(found.object);
        case ObjectType::Job: return x.r.process_.insert_job(found.object,{},access,flags);
        case ObjectType::Device: case ObjectType::Key: throw Status{nt::type_mismatch};
        default: return x.r.threads_.open_object(found.type,found.object,access,flags);
        }
    };
    // (handle*, access, OBJECT_ATTRIBUTES*, ...): `make(path,access,flags)`
    // returns the handle of a new object.
    static constexpr auto create = [](Context& x, ObjectType type, auto make) -> Va {
        const auto out = x.arg(0);
        x.m.write<Va>(out,0);
        const auto a = attributes(x,x.arg(2));
        const auto access = granted(type,x.arg32(1));
        const Dword flags = a.flags & inherit ? 1 : 0;
        ObjectNames::Found found;
        if (!a.name.empty()) found = locate(x,a,type == ObjectType::SymbolicLink || !(a.flags & open_if));
        if (found.type != ObjectType::None) {
            if (!(a.flags & open_if)) throw Status{nt::collision};
            if (found.type != type) throw Status{nt::type_mismatch};
            x.m.write<Va>(out,open_handle(x,found,access,flags));
            return nt::exists;
        }
        if (a.flags & permanent) throw Status{no_privilege}; // SeCreatePermanentPrivilege
        x.m.write<Va>(out,make(found.path,access,flags));
        return 0;
    };
    static constexpr auto open = [](Context& x, ObjectType type) -> Va {
        const auto out = x.arg(0);
        x.m.write<Va>(out,0);
        const auto a = attributes(x,x.arg(2));
        if (!a.present) throw Status{nt::invalid_parameter};
        const auto access = granted(type,x.arg32(1));
        const Dword flags = a.flags & inherit ? 1 : 0;
        if (a.name.empty() && a.root) {
            // The root itself, when it is a kind that names can go through.
            const auto info = x.r.threads_.object_info(a.root);
            if (!info && !describe(x,a.root)) throw Status{nt::invalid_handle};
            if (!info || info->type != type || (type != ObjectType::Directory && type != ObjectType::SymbolicLink))
                throw Status{nt::type_mismatch};
            x.m.write<Va>(out,x.r.threads_.open_object(type,info->object,access,flags));
            return 0;
        }
        if (type == ObjectType::Section && !a.root) {
            // Pagefile sections of other processes have the same names.
            auto found = locate(x,a,false);
            if (found.type == ObjectType::None) found.type = type;
            if (found.type != type) throw Status{nt::type_mismatch};
            x.m.write<Va>(out,open_handle(x,found,access,flags));
            return 0;
        }
        const auto found = locate(x,a,type == ObjectType::SymbolicLink || a.flags & open_link);
        if (found.type == ObjectType::None) throw Status{nt::name_missing};
        if (found.type != type) throw Status{nt::type_mismatch};
        x.m.write<Va>(out,open_handle(x,found,access,flags));
        return 0;
    };
    static constexpr auto synchronization = [](Context& x, ObjectType type, bool manual, unsigned count, unsigned maximum) {
        return create(x,type,[&](const std::u16string& path, Dword access, Dword flags) {
            return x.r.threads_.create_object({type,path,access,flags,manual,count,maximum,{}});
        });
    };
    static constexpr auto payload = [](Context& x, ObjectType type, std::shared_ptr<void> data, std::u16string target = {}) {
        return create(x,type,[&](std::u16string path, Dword access, Dword flags) {
            // Names below a directory without one need a place of their own.
            static std::atomic<unsigned> anonymous;
            if (path.empty() && type == ObjectType::Directory)
                path = u"\ue000"+service::widen(std::to_string(++anonymous));
            return x.r.threads_.insert_payload({type,path,access,flags,false,0,0,target},data);
        });
    };
    // (handle, class, buffer, length, returned length*)
    static constexpr auto query = [](Context& x, auto value, unsigned kind = 0) -> Va {
        if (x.arg32(1) != kind) throw Status{invalid_class};
        if (x.arg32(3) != sizeof value) throw Status{length_mismatch};
        x.m.write(x.arg(2),value);
        put(x,x.arg(4),Dword(sizeof value));
        return 0;
    };
    // Returned text: a UNICODE_STRING followed by its characters.
    static constexpr auto object_type = [](Context& x, Va at, const TypeInfo& type) -> Va {
        const auto bytes = type.name.size()*2+2;
        std::array<Dword,26> info{};
        const std::array<Word,2> lengths{Word(bytes-2),Word(bytes)};
        const Va text = at+104;
        std::memcpy(&info[0],lengths.data(),4);
        std::memcpy(&info[2],&text,8);
        info[4] = info[5] = info[10] = info[11] = 1; // objects and handles, now and at most
        std::memcpy(&info[17],type.generic.data(),16);
        info[21] = type.valid;
        info[22] = 0x100 | Dword(&type-types+2) << 16;
        x.m.write(at,info);
        std::vector<char16_t> name(type.name.begin(),type.name.end());
        name.push_back(0);
        x.m.write(text,name.data(),bytes);
        return 104+bytes;
    };
    static constexpr auto thread_of = [](Context& x, Va handle) -> Va {
        if (handle == thread_self) return handle;
        const auto info = x.r.threads_.object_info(handle);
        if (!info || info->type != ObjectType::Thread)
            throw Status{info || describe(x,handle) ? nt::type_mismatch : nt::invalid_handle};
        return handle;
    };
    static constexpr auto own_process = [](Context& x, Va handle) {
        if (handle == process_self) return;
        const auto info = describe(x,handle);
        if (!info) throw Status{nt::invalid_handle};
        if (info->type != u"Process") throw Status{nt::type_mismatch};
        if (info->id != Dword(invoke(x,K,"GetCurrentProcessId",{}))) throw Status{nt::denied};
    };
    static constexpr auto protection_access = [](Dword protect) -> Va {
        switch (protect & 0xff) {
        case 0x02: return 4;          // PAGE_READONLY: FILE_MAP_READ
        case 0x04: return 2 | 4;      // PAGE_READWRITE
        case 0x08: return 1;          // PAGE_WRITECOPY: FILE_MAP_COPY
        case 0x10: case 0x20: return 0x24;
        case 0x40: return 0x26;
        case 0x80: return 0x21;
        default: throw Status{bad_protection};
        }
    };
    static constexpr auto map_view = [](Context& x, Va section, Va process, Va base, Va offset, Va size, Dword protect) -> Va {
        const auto wanted = x.m.read<Va>(base), length = x.m.read<Va>(size);
        const auto start = offset ? x.m.read<Va>(offset) : 0;
        const auto access = protection_access(protect);
        const auto info = x.r.file_api_.section_info(section);
        if (!info) throw Status{describe(x,section) ? nt::type_mismatch : nt::invalid_handle};
        own_process(x,process);
        if (start & 0xffff || wanted & 0xffff) throw Status{0xc0000220}; // STATUS_MAPPED_ALIGNMENT
        if (start >= info->size || length > info->size-start) throw Status{invalid_view};
        const auto view = win32(x,"MapViewOfFileEx",{section,access,start >> 32,start & 0xffffffff,length,wanted});
        x.m.write<Va>(base,view);
        x.m.write<Va>(size,((length ? length : info->size-start)+4095) & ~Va{4095});
        return 0;
    };
    static constexpr auto client_id = [](Context& x, Va address) -> std::array<Va,2> {
        return x.m.read<std::array<Va,2>>(address);
    };
    static constexpr auto alerts = [](Context& x, Va result) -> Va {
        if (Dword(result) == 0xffffffff) throw Status{status_of(x.c.error())};
        return result == 0xc0 ? user_apc : Dword(result);
    };
    static constexpr auto user_thread = [](Context& x, Va process, Va start, Va argument, bool suspended, Va reserve,
                                           Va commit, Va handle, Va id, Va teb) -> Va {
        own_process(x,process);
        if (!start) throw Status{nt::invalid_parameter};
        const auto space = scratch(x,16);
        const auto thread = win32(x,"CreateThread",{0,reserve ? reserve : commit,start,argument,
            (suspended ? 4u : 0u) | (reserve ? 0x10000u : 0u),space.address});
        const auto tid = x.m.read<Dword>(space.address);
        if (id) x.m.write(id,std::array<Va,2>{invoke(x,K,"GetCurrentProcessId",{}),tid});
        if (teb) {
            // The new thread sets its block up before it runs guest code.
            Va block = 0;
            for (unsigned i = 0; !(block = x.r.thread_block(tid)) && i < 5000; ++i)
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            x.m.write<Va>(teb,block);
        }
        if (handle) x.m.write<Va>(handle,thread);
        else invoke(x,K,"CloseHandle",{thread});
        return 0;
    };

    static constexpr Entry entries[]{
        // Events
        {T,"NtCreateEvent",[](Context& x) { return native(x,[&]() -> Va {
            const auto type = x.arg32(3); // notification (manual reset) or synchronization
            if (type > 1) { attributes(x,x.arg(2)); throw Status{nt::invalid_parameter}; }
            return synchronization(x,ObjectType::Event,!type,(x.arg(4) & 0xff) != 0,1);
        }); }},
        {T,"NtOpenEvent",[](Context& x) { return native(x,[&] { return open(x,ObjectType::Event); }); }},
        {T,"NtSetEvent",[](Context& x) { return native(x,[&]() -> Va {
            const auto info = expect(x,x.arg(0),ObjectType::Event,2);
            win32(x,"SetEvent",{x.arg(0)});
            put(x,x.arg(1),Dword(info.count));
            return 0;
        }); }},
        {T,"NtSetEventBoostPriority",[](Context& x) { return native(x,[&]() -> Va {
            if (expect(x,x.arg(0),ObjectType::Event,2).manual) throw Status{nt::invalid_parameter};
            win32(x,"SetEvent",{x.arg(0)});
            return 0;
        }); }},
        {T,"NtResetEvent",[](Context& x) { return native(x,[&]() -> Va {
            const auto info = expect(x,x.arg(0),ObjectType::Event,2);
            win32(x,"ResetEvent",{x.arg(0)});
            put(x,x.arg(1),Dword(info.count));
            return 0;
        }); }},
        {T,"NtClearEvent",[](Context& x) { return native(x,[&]() -> Va {
            expect(x,x.arg(0),ObjectType::Event,2);
            win32(x,"ResetEvent",{x.arg(0)});
            return 0;
        }); }},
        {T,"NtPulseEvent",[](Context& x) { return native(x,[&]() -> Va {
            const auto info = expect(x,x.arg(0),ObjectType::Event,2);
            win32(x,"PulseEvent",{x.arg(0)});
            put(x,x.arg(1),Dword(info.count));
            return 0;
        }); }},
        {T,"NtQueryEvent",[](Context& x) { return native(x,[&]() -> Va {
            if (x.arg32(1)) throw Status{invalid_class};
            if (x.arg32(3) != 8) throw Status{length_mismatch};
            const auto info = expect(x,x.arg(0),ObjectType::Event,1);
            return query(x,std::array<Dword,2>{info.manual ? 0u : 1u,Dword(info.count)});
        }); }},
        // Mutants
        {T,"NtCreateMutant",[](Context& x) { return native(x,[&] {
            return synchronization(x,ObjectType::Mutant,false,(x.arg(3) & 0xff) != 0,1);
        }); }},
        {T,"NtOpenMutant",[](Context& x) { return native(x,[&] { return open(x,ObjectType::Mutant); }); }},
        {T,"NtReleaseMutant",[](Context& x) { return native(x,[&]() -> Va {
            const auto info = expect(x,x.arg(0),ObjectType::Mutant,0);
            win32(x,"ReleaseMutex",{x.arg(0)});
            put(x,x.arg(1),Dword(info.count));
            return 0;
        }); }},
        {T,"NtQueryMutant",[](Context& x) { return native(x,[&]() -> Va {
            if (x.arg32(1) > 1) throw Status{invalid_class};
            if (x.arg32(3) != (x.arg32(1) ? 16u : 8u)) throw Status{length_mismatch};
            const auto info = expect(x,x.arg(0),ObjectType::Mutant,1);
            if (x.arg32(1)) { // MutantOwnerInformation
                const auto process = info.thread ? Dword(invoke(x,K,"GetCurrentProcessId",{})) : 0;
                return query(x,std::array<Va,2>{process,info.thread},1);
            }
            return query(x,std::array<Dword,2>{Dword(info.count),(info.owned ? 1u : 0u) | (info.abandoned ? 0x100u : 0u)});
        }); }},
        // Semaphores
        {T,"NtCreateSemaphore",[](Context& x) { return native(x,[&]() -> Va {
            const auto count = std::int32_t(x.arg32(3)), maximum = std::int32_t(x.arg32(4));
            if (maximum <= 0 || count < 0 || count > maximum) {
                attributes(x,x.arg(2));
                throw Status{nt::invalid_parameter};
            }
            return synchronization(x,ObjectType::Semaphore,false,unsigned(count),unsigned(maximum));
        }); }},
        {T,"NtOpenSemaphore",[](Context& x) { return native(x,[&] { return open(x,ObjectType::Semaphore); }); }},
        {T,"NtReleaseSemaphore",[](Context& x) { return native(x,[&]() -> Va {
            expect(x,x.arg(0),ObjectType::Semaphore,2);
            win32(x,"ReleaseSemaphore",{x.arg(0),x.arg32(1),x.arg(2)});
            return 0;
        }); }},
        {T,"NtQuerySemaphore",[](Context& x) { return native(x,[&]() -> Va {
            if (x.arg32(1)) throw Status{invalid_class};
            if (x.arg32(3) != 8) throw Status{length_mismatch};
            const auto info = expect(x,x.arg(0),ObjectType::Semaphore,1);
            return query(x,std::array<Dword,2>{Dword(info.count),info.maximum});
        }); }},
        // Timers
        {T,"NtCreateTimer",[](Context& x) { return native(x,[&]() -> Va {
            const auto type = x.arg32(3);
            if (type > 1) { attributes(x,x.arg(2)); throw Status{nt::invalid_parameter}; }
            return synchronization(x,ObjectType::Timer,!type,0,1);
        }); }},
        {T,"NtOpenTimer",[](Context& x) { return native(x,[&] { return open(x,ObjectType::Timer); }); }},
        {T,"NtSetTimer",[](Context& x) { return native(x,[&]() -> Va {
            // (timer, due, APC routine, APC context, resume, period, previous*)
            const auto info = expect(x,x.arg(0),ObjectType::Timer,2);
            if (std::int32_t(x.arg32(5)) < 0) throw Status{nt::invalid_parameter};
            win32(x,"SetWaitableTimer",{x.arg(0),x.arg(1),x.arg32(5),x.arg(2),x.arg(3),x.arg(4) & 0xff});
            put(x,x.arg(6),std::uint8_t(info.count != 0));
            return 0;
        }); }},
        {T,"NtCancelTimer",[](Context& x) { return native(x,[&]() -> Va {
            const auto info = expect(x,x.arg(0),ObjectType::Timer,2);
            win32(x,"CancelWaitableTimer",{x.arg(0)});
            put(x,x.arg(1),std::uint8_t(info.count != 0));
            return 0;
        }); }},
        {T,"NtQueryTimer",[](Context& x) { return native(x,[&]() -> Va {
            if (x.arg32(1)) throw Status{invalid_class};
            if (x.arg32(3) != 16) throw Status{length_mismatch};
            const auto info = expect(x,x.arg(0),ObjectType::Timer,1);
            return query(x,std::array<std::int64_t,2>{info.remaining,info.count != 0});
        }); }},
        // Keyed events. A null handle names one that every process has.
        {T,"NtCreateKeyedEvent",[](Context& x) { return native(x,[&]() -> Va {
            if (x.arg32(3)) throw Status{nt::invalid_parameter};
            return payload(x,ObjectType::KeyedEvent,std::make_shared<int>(0));
        }); }},
        {T,"NtOpenKeyedEvent",[](Context& x) { return native(x,[&] { return open(x,ObjectType::KeyedEvent); }); }},
        {T,"NtWaitForKeyedEvent",[](Context& x) { return native(x,[&]() -> Va {
            const auto event = x.arg(0) ? expect(x,x.arg(0),ObjectType::KeyedEvent,1).object : nullptr;
            if (x.arg(1) & 1) throw Status{invalid_parameter_1};
            return x.r.threads_.keyed_event(event,x.arg(1),false,milliseconds(timeout_ticks(x,x.arg(3)))) ? 0 : timed_out;
        }); }},
        {T,"NtReleaseKeyedEvent",[](Context& x) { return native(x,[&]() -> Va {
            const auto event = x.arg(0) ? expect(x,x.arg(0),ObjectType::KeyedEvent,2).object : nullptr;
            if (x.arg(1) & 1) throw Status{invalid_parameter_1};
            return x.r.threads_.keyed_event(event,x.arg(1),true,milliseconds(timeout_ticks(x,x.arg(3)))) ? 0 : timed_out;
        }); }},
        // Directories and symbolic links
        {T,"NtCreateDirectoryObject",[](Context& x) { return native(x,[&] {
            return payload(x,ObjectType::Directory,nullptr);
        }); }},
        {T,"NtOpenDirectoryObject",[](Context& x) { return native(x,[&] { return open(x,ObjectType::Directory); }); }},
        {T,"NtQueryDirectoryObject",[](Context& x) { return native(x,[&]() -> Va {
            // (directory, buffer, size, single, restart, context*, returned*)
            const auto buffer = x.arg(1), size = Va(x.arg32(2)), context = x.arg(5);
            const bool single = x.arg(3) & 0xff, restart = x.arg(4) & 0xff;
            const auto info = expect(x,x.arg(0),ObjectType::Directory,1);
            const auto start = x.m.read<Dword>(context);
            if (info.path.empty()) throw Status{no_more_entries};
            const auto children = x.r.threads_.object_names().children(info.path);
            const auto first = restart ? 0 : start;
            constexpr Va entry = 32;
            if (first >= children.size()) {
                if (size >= entry) x.m.write(buffer,std::array<Va,4>{});
                put(x,x.arg(6),Dword(entry));
                throw Status{no_more_entries};
            }
            // Entries, an empty one that ends them, then the strings.
            const auto bytes = [&](const ObjectNames::Child& c) {
                return entry+2*(c.name.size()+1)+2*(object_type_name(c.type).size()+1);
            };
            Va used = entry;
            auto last = std::size_t(first);
            while (last < children.size()) {
                const auto more = used+bytes(children[last]);
                if (more > size) break;
                used = more;
                ++last;
                if (single) break;
            }
            if (single && last == first) {
                put(x,x.arg(6),Dword(used+bytes(children[last])));
                throw Status{too_small};
            }
            if (used <= size) {
                auto at = buffer+entry*(last-first+1);
                x.m.write(buffer+entry*(last-first),std::array<Va,4>{});
                const auto text = [&](Va where, std::u16string_view value) {
                    x.m.write(where,std::array<Word,4>{Word(value.size()*2),Word(value.size()*2+2),0,0});
                    x.m.write<Va>(where+8,at);
                    const auto zero = service::encoded(value,true);
                    x.m.write(at,zero.data(),zero.size());
                    at += zero.size();
                };
                for (auto i = std::size_t(first); i < last; ++i) {
                    text(buffer+entry*(i-first),children[i].name);
                    text(buffer+entry*(i-first)+16,object_type_name(children[i].type));
                }
            }
            x.m.write(context,Dword(last));
            put(x,x.arg(6),Dword(used));
            return single || last == children.size() ? 0 : more_entries;
        }); }},
        {T,"NtCreateSymbolicLinkObject",[](Context& x) { return native(x,[&]() -> Va {
            x.m.write<Va>(x.arg(0),0);
            if (!x.arg(2)) throw Status{nt::access_violation};
            attributes(x,x.arg(2));
            if (!x.m.read<Word>(x.arg(3)+2)) throw Status{nt::invalid_parameter};
            auto target = unicode(x,x.arg(3));
            if (target.empty()) throw Status{nt::invalid_parameter};
            return payload(x,ObjectType::SymbolicLink,std::make_shared<std::u16string>(target),target);
        }); }},
        {T,"NtOpenSymbolicLinkObject",[](Context& x) { return native(x,[&] { return open(x,ObjectType::SymbolicLink); }); }},
        {T,"NtQuerySymbolicLinkObject",[](Context& x) { return native(x,[&]() -> Va {
            // (link, target*, returned length*)
            const auto info = expect(x,x.arg(0),ObjectType::SymbolicLink,1);
            auto target = info.payload ? *std::static_pointer_cast<std::u16string>(info.payload) :
                x.r.threads_.object_names().link_target(info.path);
            const auto capacity = x.m.read<Word>(x.arg(1)+2);
            const auto bytes = target.size()*2+2;
            put(x,x.arg(2),Dword(bytes));
            if (capacity < bytes) throw Status{too_small};
            x.m.write(x.m.read<Va>(x.arg(1)+8),target.c_str(),bytes);
            x.m.write(x.arg(1),Word(bytes-2));
            return 0;
        }); }},
        {T,"NtMakeTemporaryObject",[](Context& x) { return native(x,[&]() -> Va {
            const auto info = describe(x,x.arg(0));
            if (!info) throw Status{nt::invalid_handle};
            if (!(info->access & 0x10000)) throw Status{nt::denied}; // DELETE
            if (!info->path.empty()) x.r.threads_.object_names().permanent(info->path,false);
            return 0;
        }); }},
        {T,"NtMakePermanentObject",[](Context& x) { return native(x,[&]() -> Va {
            if (!describe(x,x.arg(0))) throw Status{nt::invalid_handle};
            throw Status{no_privilege};
        }); }},
        // Sections
        {T,"NtCreateSection",[](Context& x) { return native(x,[&]() -> Va {
            // (handle*, access, attributes, size*, protection, SEC_*, file)
            return create(x,ObjectType::Section,[&](const std::u16string& path, Dword access, Dword flags) {
                FileApi::SectionRequest request;
                request.create = request.native = true;
                request.path = path;
                request.file = x.arg(6) ? x.arg(6) : ~Va{};
                request.size = x.arg(3) ? x.m.read<Va>(x.arg(3)) : 0;
                request.protection = x.arg32(4) | x.arg32(5);
                protection_access(x.arg32(4));
                if (!(x.arg32(5) & 0x0d000000)) throw Status{nt::invalid_parameter};
                if (x.arg32(5) & 0x01000000) throw Status{not_implemented}; // SEC_IMAGE
                request.access = (access & 4 ? Read : 0) | (access & 2 ? Write : 0) | (access & 8 ? Execute : 0);
                request.flags = flags;
                bool existing{};
                return x.r.file_api_.section_handle(request,existing);
            });
        }); }},
        {T,"NtOpenSection",[](Context& x) { return native(x,[&] { return open(x,ObjectType::Section); }); }},
        {T,"NtMapViewOfSection",[](Context& x) { return native(x,[&]() -> Va {
            // (section, process, base*, zero bits, commit, offset*, size*,
            // inheritance, allocation type, protection)
            if (x.arg(3) > 21 && x.arg(3) < 32) throw Status{0xc00000f2}; // STATUS_INVALID_PARAMETER_4
            return map_view(x,x.arg(0),x.arg(1),x.arg(2),x.arg(5),x.arg(6),x.arg32(9));
        }); }},
        {T,"NtMapViewOfSectionEx",[](Context& x) { return native(x,[&]() -> Va {
            // (section, process, base*, offset*, size*, type, protection, parameters, count)
            if (x.arg32(8)) throw Status{nt::invalid_parameter};
            return map_view(x,x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4),x.arg32(6));
        }); }},
        // Completion ports
        {T,"NtCreateIoCompletion",[](Context& x) { return native(x,[&]() -> Va {
            return create(x,ObjectType::IoCompletion,[&](const std::u16string& path, Dword, Dword) {
                auto& ports = x.r.file_api_.completion_ports();
                const auto handle = ports.insert();
                if (!path.empty()) x.r.threads_.object_names().insert(path,ObjectType::IoCompletion,ports.object(handle));
                return handle;
            });
        }); }},
        {T,"NtOpenIoCompletion",[](Context& x) { return native(x,[&] { return open(x,ObjectType::IoCompletion); }); }},
        {T,"NtQueryIoCompletion",[](Context& x) { return native(x,[&]() -> Va {
            if (x.arg32(1)) throw Status{invalid_class};
            if (x.arg32(3) != 4) throw Status{length_mismatch};
            return query(x,Dword(x.r.file_api_.completion_ports().depth(x.arg(0))));
        }); }},
        {T,"NtSetIoCompletionEx",[](Context& x) { return native(x,[&]() -> Va {
            // (port, reserve, key, context, status, information)
            expect(x,x.arg(1),ObjectType::Reserve,0);
            return invoke(x,T,"NtSetIoCompletion",{x.arg(0),x.arg(2),x.arg(3),x.arg(4),x.arg(5)});
        }); }},
        {T,"NtAllocateReserveObject",[](Context& x) { return native(x,[&]() -> Va {
            // (handle*, attributes, type: 0 user APC, 1 I/O completion)
            x.m.write<Va>(x.arg(0),0);
            const auto a = attributes(x,x.arg(1));
            if (!a.name.empty()) throw Status{nt::name_invalid};
            if (x.arg32(2) > 1) throw Status{nt::invalid_parameter};
            x.m.write<Va>(x.arg(0),x.r.threads_.insert_payload({ObjectType::Reserve,{},0xf0003,a.flags & inherit ? 1u : 0u,false,0,0,{}},
                x.arg32(2) ? std::make_shared<int>(1) : nullptr));
            return 0;
        }); }},
        // Jobs
        {T,"NtCreateJobObject",[](Context& x) { return native(x,[&]() -> Va {
            return create(x,ObjectType::Job,[&](const std::u16string& path, Dword access, Dword flags) {
                return x.r.process_.insert_job(nullptr,path,access,flags);
            });
        }); }},
        {T,"NtOpenJobObject",[](Context& x) { return native(x,[&] { return open(x,ObjectType::Job); }); }},
        {T,"NtAssignProcessToJobObject",[](Context& x) { return native(x,[&]() -> Va {
            win32(x,"AssignProcessToJobObject",{x.arg(0),x.arg(1)});
            return 0;
        }); }},
        {T,"NtTerminateJobObject",[](Context& x) { return native(x,[&]() -> Va {
            win32(x,"TerminateJobObject",{x.arg(0),x.arg(1)});
            return 0;
        }); }},
        {T,"NtIsProcessInJob",[](Context& x) { return native(x,[&]() -> Va {
            const auto space = scratch(x,16);
            win32(x,"IsProcessInJob",{x.arg(0),x.arg(1),space.address});
            return x.m.read<Dword>(space.address) ? 0x124 : 0x123; // STATUS_PROCESS_(NOT_)IN_JOB
        }); }},
        // Handles
        {T,"NtDuplicateObject",[](Context& x) { return native(x,[&]() -> Va {
            // (source process, source, target process, target*, access, attributes, options)
            const auto out = x.arg(3);
            const auto options = x.arg32(6);
            if (out) x.m.write<Va>(out,0);
            const auto info = describe(x,x.arg(1));
            if (x.arg(0) == process_self && !info) throw Status{nt::invalid_handle};
            auto access = x.arg32(4);
            if (info && !(options & 2)) {
                const auto& type = type_info(info->type);
                if (access & 0x0de00000) throw Status{nt::denied};
                for (unsigned i = 0; i < 3; ++i) if (access & (0x80000000u >> i)) access |= type.generic[i];
                if (access & 0x12000000) access |= type.generic[3];
                access &= 0x1fffff;
            }
            const auto flags = options & 4 && info ? info->flags & 1 : (x.arg32(5) & inherit ? 1u : 0u);
            const auto space = scratch(x,16);
            win32(x,"DuplicateHandle",{x.arg(0),x.arg(1),x.arg(2),x.arg(2) || out ? space.address : 0,access,flags,options & 3});
            if (out) x.m.write<Va>(out,x.m.read<Va>(space.address));
            return 0;
        }); }},
        {T,"NtCompareObjects",[](Context& x) { return native(x,[&]() -> Va {
            const auto a = describe(x,x.arg(0)), b = describe(x,x.arg(1));
            if (!a || !b) throw Status{nt::invalid_handle};
            const bool same = a->type == b->type && a->object == b->object && a->id == b->id &&
                              (a->object || a->id || x.arg(0) == x.arg(1));
            return same ? 0 : not_same;
        }); }},
        {T,"NtQueryObject",[](Context& x) { return native(x,[&]() -> Va {
            // (handle, class, buffer, length, returned*)
            const auto kind = x.arg32(1);
            const auto buffer = x.arg(2), length = Va(x.arg32(3)), returned = x.arg(4);
            if (kind == 3) { // every type
                Va total = 8;
                for (const auto& type : types) total = ((total+7) & ~Va{7})+104+type.name.size()*2+2;
                total = (total+7) & ~Va{7};
                put(x,returned,Dword(total));
                if (length < total) throw Status{length_mismatch};
                x.m.write(buffer,Dword(std::size(types)));
                auto at = buffer+8;
                for (const auto& type : types) at = (at+object_type(x,at,type)+7) & ~Va{7};
                return 0;
            }
            if (kind > 4) throw Status{invalid_class};
            const auto info = describe(x,x.arg(0));
            if (!info) throw Status{nt::invalid_handle};
            if (kind == 0) {
                put(x,returned,Dword(56));
                if (length != 56) throw Status{length_mismatch};
                std::array<Dword,14> basic{};
                basic[0] = (info->flags & 1 ? 2u : 0u);
                basic[1] = info->access;
                basic[2] = info->handles;
                basic[3] = info->handles+1;
                basic[10] = info->path.empty() ? 0 : Dword(16+info->path.size()*2+2);
                basic[11] = Dword(104+type_info(info->type).name.size()*2+2);
                x.m.write(buffer,basic);
                return 0;
            }
            if (kind == 1) {
                auto name = info->path;
                if (!name.empty() && name.front() == u'\ue000') name.erase(0,std::min(name.find(u'\\'),name.size()));
                const auto needed = name.empty() ? Va{16} : 16+name.size()*2+2;
                if (length < 16) { put(x,returned,Dword(needed)); throw Status{length_mismatch}; }
                put(x,returned,Dword(needed));
                if (length < needed) throw Status{info->type == u"File" ? buffer_overflow : length_mismatch};
                x.m.write(buffer,std::array<Word,4>{Word(name.size()*2),Word(name.empty() ? 0 : name.size()*2+2),0,0});
                x.m.write<Va>(buffer+8,name.empty() ? 0 : buffer+16);
                if (!name.empty()) x.m.write(buffer+16,name.c_str(),name.size()*2+2);
                return 0;
            }
            if (kind == 2) {
                const auto& type = type_info(info->type);
                const auto needed = 104+type.name.size()*2+2;
                put(x,returned,Dword(needed));
                if (length < needed) throw Status{length_mismatch};
                object_type(x,buffer,type);
                return 0;
            }
            put(x,returned,Dword(2)); // ObjectHandleFlagInformation: inherit, protect
            if (length != 2) throw Status{length_mismatch};
            const auto space = scratch(x,16);
            win32(x,"GetHandleInformation",{x.arg(0),space.address});
            const auto flags = x.m.read<Dword>(space.address);
            x.m.write(buffer,std::array<std::uint8_t,2>{std::uint8_t(flags & 1),std::uint8_t(flags >> 1 & 1)});
            return 0;
        }); }},
        {T,"NtSetInformationObject",[](Context& x) { return native(x,[&]() -> Va {
            if (x.arg32(1) != 4) throw Status{invalid_class};
            if (x.arg32(3) != 2) throw Status{length_mismatch};
            const auto flags = x.m.read<std::array<std::uint8_t,2>>(x.arg(2));
            win32(x,"SetHandleInformation",{x.arg(0),3,(flags[0] ? 1u : 0u) | (flags[1] ? 2u : 0u)});
            return 0;
        }); }},
        // Processes and threads
        {T,"NtOpenProcess",[](Context& x) { return native(x,[&]() -> Va {
            x.m.write<Va>(x.arg(0),0);
            const auto a = attributes(x,x.arg(2));
            if (!x.arg(3) || !a.name.empty()) throw Status{0xc0000030}; // STATUS_INVALID_PARAMETER_MIX
            const auto [process,thread] = client_id(x,x.arg(3));
            if (!process && !thread) throw Status{invalid_cid};
            const auto handle = invoke(x,K,"OpenProcess",{x.arg32(1),a.flags & inherit ? 1u : 0u,process & ~Va{3}});
            if (!handle) throw Status{x.c.error() == 87 ? invalid_cid : status_of(x.c.error())};
            x.m.write<Va>(x.arg(0),handle);
            return 0;
        }); }},
        {T,"NtOpenThread",[](Context& x) { return native(x,[&]() -> Va {
            x.m.write<Va>(x.arg(0),0);
            const auto a = attributes(x,x.arg(2));
            if (!x.arg(3) || !a.name.empty()) throw Status{0xc0000030};
            const auto [process,thread] = client_id(x,x.arg(3));
            const auto handle = invoke(x,K,"OpenThread",{x.arg32(1),a.flags & inherit ? 1u : 0u,thread});
            if (!handle) throw Status{x.c.error() == 87 ? invalid_cid : status_of(x.c.error())};
            x.m.write<Va>(x.arg(0),handle);
            return 0;
        }); }},
        {T,"NtGetNextThread",[](Context& x) { return native(x,[&]() -> Va {
            // (process, previous, access, attributes, flags: 1 backwards, handle*)
            x.m.write<Va>(x.arg(5),0);
            if (x.arg32(4) > 1) throw Status{nt::invalid_parameter};
            own_process(x,x.arg(0));
            auto threads = x.r.threads_.live_threads();
            std::ranges::sort(threads,{},&ThreadApi::ThreadInfo::id);
            if (x.arg32(4)) std::ranges::reverse(threads);
            auto next = threads.begin();
            if (x.arg(1)) {
                const auto info = x.r.threads_.object_info(x.arg(1));
                if (!info || info->type != ObjectType::Thread) throw Status{info ? nt::type_mismatch : nt::invalid_handle};
                next = std::ranges::find_if(threads,[&](const auto& t) {
                    return x.arg32(4) ? t.id < info->thread : t.id > info->thread; });
            }
            for (; next != threads.end(); ++next)
                if (const auto handle = invoke(x,K,"OpenThread",{x.arg32(2),x.arg32(3) & inherit ? 1u : 0u,next->id})) {
                    x.m.write<Va>(x.arg(5),handle);
                    return 0;
                }
            throw Status{no_more_entries};
        }); }},
        {T,"NtGetNextProcess",[](Context& x) { return native(x,[&]() -> Va {
            // (previous, access, attributes, flags: 1 backwards, handle*)
            x.m.write<Va>(x.arg(4),0);
            if (x.arg32(3) > 1) throw Status{nt::invalid_parameter};
            std::vector<Dword> ids{ProcessApi::current_id()};
            for (const auto& child : x.r.process_.active_children()) ids.push_back(child.id);
            std::ranges::sort(ids);
            if (x.arg32(3)) std::ranges::reverse(ids);
            auto next = ids.begin();
            if (x.arg(0)) {
                const auto info = describe(x,x.arg(0));
                if (!info) throw Status{nt::invalid_handle};
                if (info->type != u"Process") throw Status{nt::type_mismatch};
                next = std::ranges::find_if(ids,[&](Dword id) { return x.arg32(3) ? id < info->id : id > info->id; });
            }
            for (; next != ids.end(); ++next)
                if (const auto handle = invoke(x,K,"OpenProcess",{x.arg32(1),x.arg32(2) & inherit ? 1u : 0u,*next})) {
                    x.m.write<Va>(x.arg(4),handle);
                    return 0;
                }
            throw Status{no_more_entries};
        }); }},
        {T,"NtCreateThreadEx",[](Context& x) { return native(x,[&]() -> Va {
            // (handle*, access, attributes, process, start, argument, flags,
            // zero bits, commit, reserve, attribute list)
            x.m.write<Va>(x.arg(0),0);
            attributes(x,x.arg(2));
            if (x.arg32(6) & ~0xffu) throw Status{nt::invalid_parameter};
            Va id{}, teb{};
            if (const auto list = x.arg(10)) {
                const auto bytes = x.m.read<Va>(list);
                if (bytes < 8 || (bytes-8) % 32) throw Status{nt::invalid_parameter};
                for (Va at = list+8; at < list+bytes; at += 32) {
                    const auto kind = x.m.read<Va>(at);
                    if (kind == 0x10003) id = x.m.read<Va>(at+16);  // PS_ATTRIBUTE_CLIENT_ID
                    if (kind == 0x10004) teb = x.m.read<Va>(at+16); // PS_ATTRIBUTE_TEB_ADDRESS
                }
            }
            return user_thread(x,x.arg(3),x.arg(4),x.arg(5),x.arg32(6) & 1,x.arg(9),x.arg(8),x.arg(0),id,teb);
        }); }},
        {T,"RtlCreateUserThread",[](Context& x) { return native(x,[&]() -> Va {
            // (process, descriptor, suspended, zero bits, reserve, commit,
            // start, argument, handle*, client ID*)
            return user_thread(x,x.arg(0),x.arg(6),x.arg(7),x.arg(2) & 0xff,x.arg(4),x.arg(5),x.arg(8),x.arg(9),0);
        }); }},
        {T,"NtTerminateThread",[](Context& x) { return native(x,[&]() -> Va {
            const auto handle = x.arg(0) ? thread_of(x,x.arg(0)) : thread_self;
            win32(x,"TerminateThread",{handle,x.arg32(1)});
            return 0;
        }); }},
        {T,"NtSuspendThread",[](Context& x) { return native(x,[&]() -> Va {
            put(x,x.arg(1),Dword(win32(x,"SuspendThread",{thread_of(x,x.arg(0))},0xffffffff)));
            return 0;
        }); }},
        {T,"NtResumeThread",[](Context& x) { return native(x,[&]() -> Va {
            put(x,x.arg(1),Dword(win32(x,"ResumeThread",{thread_of(x,x.arg(0))},0xffffffff)));
            return 0;
        }); }},
        {T,"NtGetContextThread",[](Context& x) { return native(x,[&]() -> Va {
            win32(x,"GetThreadContext",{thread_of(x,x.arg(0)),x.arg(1)});
            return 0;
        }); }},
        {T,"NtSetContextThread",[](Context& x) { return native(x,[&]() -> Va {
            win32(x,"SetThreadContext",{thread_of(x,x.arg(0)),x.arg(1)});
            return 0;
        }); }},
        // Waits
        {T,"NtWaitForMultipleObjects",[](Context& x) { return native(x,[&]() -> Va {
            // (count, handles, type: 0 all, 1 any, alertable, timeout*)
            if (!x.arg32(0) || x.arg32(0) > 64) throw Status{invalid_parameter_1};
            if (x.arg32(2) > 1) throw Status{0xc00000f1}; // STATUS_INVALID_PARAMETER_3
            return alerts(x,invoke(x,K,"WaitForMultipleObjectsEx",{x.arg32(0),x.arg(1),x.arg32(2) ? 0u : 1u,
                milliseconds(timeout_ticks(x,x.arg(4))),x.arg(3) & 0xff}));
        }); }},
        {T,"NtSignalAndWaitForSingleObject",[](Context& x) { return native(x,[&]() -> Va {
            // (signal, wait, alertable, timeout*)
            return alerts(x,invoke(x,K,"SignalObjectAndWait",{x.arg(0),x.arg(1),
                milliseconds(timeout_ticks(x,x.arg(3))),x.arg(2) & 0xff}));
        }); }},
        {T,"NtDelayExecution",[](Context& x) { return native(x,[&]() -> Va {
            const auto ticks = timeout_ticks(x,x.arg(1));
            if (x.arg(0) & 0xff)
                return Dword(invoke(x,K,"SleepEx",{milliseconds(ticks),1})) == 192 ? user_apc : 0;
            if (ticks > 0 && ticks < 10000) std::this_thread::sleep_for(std::chrono::nanoseconds(ticks*100));
            else invoke(x,K,"Sleep",{milliseconds(ticks)});
            return 0;
        }); }},
        {T,"NtYieldExecution",[](Context& x) { return native(x,[&]() -> Va {
            invoke(x,K,"SwitchToThread",{});
            return 0;
        }); }},
        {T,"NtAlertThreadByThreadId",[](Context& x) { return native(x,[&]() -> Va {
            return x.r.threads_.alert(x.arg32(0)) ? 0 : invalid_cid;
        }); }},
        {T,"NtAlertMultipleThreadByThreadId",[](Context& x) { return native(x,[&]() -> Va {
            // (thread IDs, count, reserved, reserved)
            std::vector<Va> threads;
            for (Dword i = 0; i < x.arg32(1); ++i) threads.push_back(x.m.read<Va>(x.arg(0)+8*i));
            for (const auto id : threads) if (!x.r.threads_.known_thread(Dword(id))) return invalid_cid;
            for (const auto id : threads) x.r.threads_.alert(Dword(id));
            return 0;
        }); }},
        {T,"NtWaitForAlertByThreadId",[](Context& x) { return native(x,[&]() -> Va {
            return x.r.threads_.wait_alert(milliseconds(timeout_ticks(x,x.arg(1)))) ? 0x101 : timed_out;
        }); }},
        {T,"NtTestAlert",[](Context& x) { return native(x,[&]() -> Va {
            x.r.threads_.test_alert(x.c);
            return 0;
        }); }},
        {T,"NtQueueApcThread",[](Context& x) { return native(x,[&]() -> Va {
            const std::array<Va,3> args{x.arg(2),x.arg(3),x.arg(4)};
            if (!x.r.threads_.queue_apc(thread_of(x,x.arg(0)),x.arg(1),args)) throw Status{0xc0000001};
            return 0;
        }); }},
        {T,"NtQueueApcThreadEx",[](Context& x) { return native(x,[&]() -> Va {
            // (thread, reserve or 1 for a special APC, routine, three arguments)
            const auto thread = thread_of(x,x.arg(0));
            if (x.arg(1) == 1) throw Status{0xc00000bb}; // STATUS_NOT_SUPPORTED
            if (x.arg(1)) expect(x,x.arg(1),ObjectType::Reserve,0);
            const std::array<Va,3> args{x.arg(3),x.arg(4),x.arg(5)};
            if (!x.r.threads_.queue_apc(thread,x.arg(2),args)) throw Status{0xc0000001};
            return 0;
        }); }},
        {T,"NtQueueApcThreadEx2",[](Context& x) { return native(x,[&]() -> Va {
            // (thread, reserve, flags, routine, three arguments)
            const auto thread = thread_of(x,x.arg(0));
            if (x.arg32(2)) throw Status{0xc00000bb};
            if (x.arg(1)) expect(x,x.arg(1),ObjectType::Reserve,0);
            const std::array<Va,3> args{x.arg(4),x.arg(5),x.arg(6)};
            if (!x.r.threads_.queue_apc(thread,x.arg(3),args)) throw Status{0xc0000001};
            return 0;
        }); }},
        // Memory of this process and its children
        {T,"NtReadVirtualMemory",[](Context& x) { return native(x,[&]() -> Va {
            const auto done = invoke(x,K,"ReadProcessMemory",{x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4)});
            if (!done) throw Status{x.c.error() == 299 ? 0x8000000du : status_of(x.c.error())}; // STATUS_PARTIAL_COPY
            return 0;
        }); }},
        {T,"NtWriteVirtualMemory",[](Context& x) { return native(x,[&]() -> Va {
            const auto done = invoke(x,K,"WriteProcessMemory",{x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4)});
            if (!done) throw Status{x.c.error() == 299 ? 0x8000000du : status_of(x.c.error())};
            return 0;
        }); }},
        {T,"NtFlushInstructionCache",[](Context& x) { return native(x,[&]() -> Va {
            win32(x,"FlushInstructionCache",{x.arg(0),x.arg(1),x.arg(2)});
            return 0;
        }); }},
    };
    return entries;
}

} // namespace transmute::win64
