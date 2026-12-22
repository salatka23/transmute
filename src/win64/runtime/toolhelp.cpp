#include "win64/runtime/runtime.hpp"

#include <algorithm>
#include <type_traits>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Name = std::string_view;
constexpr Dword heaps=1, processes=2, threads=4, modules=8, wow_modules=16, inherit=0x80000000;
constexpr Va first_handle=0x70000, end_handle=0x80000;
constexpr Dword no_more_files=18, invalid_handle=6, bad_length=24, invalid_parameter=87, bad_address=998;

Va fail(Call& c, Dword error, Va result=0) {
    c.error(error);
    return result;
}

std::u16string_view leaf(std::u16string_view path) {
    return path.substr(path.find_last_of(u"\\/")+1);
}

// Explicit 64-bit guest layouts. Native service code never returns a host
// pointer, PID or thread handle. Only the API-defined bytes are written.
template<class Char>
struct ProcessEntry {
    Dword size, usage, pid, padding;
    Va heap;
    Dword module, count, parent, priority, flags;
    Char name[260];
};
template<class Char>
struct ModuleEntry {
    Dword size, id, owner, global, local, pad;
    Va address;
    Dword bytes, pad2;
    Va image;
    Char name[256], path[260];
};
struct ThreadEntry { Dword size, usage, id, owner; int priority, delta; Dword flags; };
struct HeapEntry { Va size; Dword owner, pad; Va heap; Dword flags, pad2; };
static_assert(sizeof(ProcessEntry<char16_t>)==568 && sizeof(ProcessEntry<char>)==304);
static_assert(offsetof(ProcessEntry<char16_t>,name)==44 && offsetof(ModuleEntry<char16_t>,path)==560);
static_assert(sizeof(ModuleEntry<char16_t>)==1080 && sizeof(ModuleEntry<char>)==568);
static_assert(sizeof(ThreadEntry)==28 && sizeof(HeapEntry)==32);

template<class Char, std::size_t n>
void put(Char (&target)[n], std::u16string_view text) {
    if constexpr (std::is_same_v<Char,char>) {
        const auto bytes=utf8(text);
        auto count=std::min(n-1,bytes.size());
        while (count && count<bytes.size() && (bytes[count]&0xc0)==0x80) --count;
        std::copy_n(bytes.data(),count,target);
    } else {
        auto count=std::min(n-1,text.size());
        if (count && count<text.size() && text[count-1]>=0xd800 && text[count-1]<=0xdbff) --count;
        std::copy_n(text.data(),count,target);
    }
}

template<class Char>
void encode(ProcessEntry<Char>& dest, const Toolhelp::Process& src, unsigned) {
    dest.pid=src.id;
    dest.parent=src.parent;
    dest.count=src.threads;
    dest.priority=8;
    put(dest.name,src.name);
}
template<class Char>
void encode(ModuleEntry<Char>& dest, const GuestModule& src, unsigned pid) {
    dest.id=1;
    dest.owner=pid;
    dest.global=dest.local=0xffff;
    dest.address=dest.image=src.base;
    dest.bytes=src.size;
    put(dest.name,leaf(src.path));
    put(dest.path,src.path);
}
void encode(ThreadEntry& dest, const Toolhelp::Thread& src, unsigned) {
    dest.id=src.id;
    dest.owner=src.owner;
    dest.priority=src.priority;
}
void encode(HeapEntry& dest, Va heap, unsigned pid) {
    dest.owner=pid;
    dest.heap=heap;
    dest.flags=heap==VirtualMemory::process_heap;
}

struct Snapshot {
    Toolhelp::Catalog data;
    std::size_t process{}, thread{}, module{}, heap{};

    template<class Row, class Item>
    Va read(Call& c, const std::vector<Item>& list, std::size_t& cursor, bool first) const {
        const auto output=c.arg(1);
        Row row{};
        if (c.memory.read<decltype(row.size)>(output)<sizeof(row)) return fail(c,bad_length);
        const auto index=first ? 0 : cursor;
        if (index>=list.size()) return fail(c,no_more_files);
        row.size=sizeof(row);
        encode(row,list[index],data.pid);
        c.memory.write(output,row);
        cursor=index+1; // An invalid destination must not consume an entry.
        return 1;
    }

    Va next(Name name,Call& c) {
        const bool first=name.find("First")!=name.npos;
        if (name.starts_with("Thread32")) return read<ThreadEntry>(c,data.threads,thread,first);
        if (name.starts_with("Heap32")) return read<HeapEntry>(c,data.heaps,heap,first);
        if (name.starts_with("Process32")) {
            if (name.ends_with('W')) return read<ProcessEntry<char16_t>>(c,data.processes,process,first);
            return read<ProcessEntry<char>>(c,data.processes,process,first);
        }
        if (name.ends_with('W')) return read<ModuleEntry<char16_t>>(c,data.modules,module,first);
        return read<ModuleEntry<char>>(c,data.modules,module,first);
    }
};
} // namespace

struct Toolhelp::Impl {
    struct Entry { std::shared_ptr<Snapshot> snapshot; Dword flags; };
    std::map<Va,Entry> entries;
    std::mutex mutex;
    Va next=first_handle;

    Va add(Entry entry) {
        for (Va i=first_handle;i<end_handle;i+=4) {
            const auto token=next;
            next+=4;
            if (next>=end_handle) next=first_handle;
            if (!entries.contains(token)) {
                entries.emplace(token,std::move(entry));
                return token;
            }
        }
        return 0;
    }
};

Toolhelp::Toolhelp() : impl_(std::make_unique<Impl>()) {}
Toolhelp::~Toolhelp() = default;

bool Toolhelp::supports(Name name) {
    constexpr Name names[]{"CreateToolhelp32Snapshot",
        "Thread32First","Thread32Next","Heap32ListFirst","Heap32ListNext",
        "Process32First","Process32FirstW","Process32Next","Process32NextW",
        "Module32First","Module32FirstW","Module32Next","Module32NextW"};
    return std::ranges::find(names,name)!=std::end(names);
}

Va Toolhelp::create(Call& c, Catalog catalog) {
    auto snapshot=std::make_shared<Snapshot>();
    snapshot->data=std::move(catalog);
    std::lock_guard lock(impl_->mutex);
    auto token=impl_->add({std::move(snapshot),Dword(bool(c.arg(0)&inherit))});
    return token ? token : fail(c,4,UINT64_MAX);
}

std::optional<Va> Toolhelp::dispatch(Name name,Call& c) try {
    const bool duplicate=name=="DuplicateHandle";
    const auto token=c.arg(duplicate ? 1 : 0);
    if (token<first_handle || token>=end_handle) {
        if (supports(name)) return fail(c,invalid_handle);
        return std::nullopt;
    }
    std::lock_guard lock(impl_->mutex);
    const auto it=impl_->entries.find(token);
    if (it==impl_->entries.end()) return fail(c,invalid_handle);
    auto& entry=it->second;
    if (name=="CloseHandle") {
        if (entry.flags&2) return c.protected_close();
        impl_->entries.erase(it);
        return 1;
    }
    if (name=="GetHandleInformation") {
        c.memory.write(c.arg(1),entry.flags);
        return 1;
    }
    if (name=="SetHandleInformation") {
        const auto mask=Dword(c.arg(1));
        if (mask&~3u) return fail(c,invalid_parameter);
        entry.flags=(entry.flags&~mask)|(Dword(c.arg(2))&mask);
        return 1;
    }
    if (duplicate) {
        if (c.arg(0)!=UINT64_MAX || c.arg(2)!=UINT64_MAX) return fail(c,invalid_handle);
        const auto options=Dword(c.arg(6));
        if (options&~3u) return fail(c,invalid_parameter);
        auto snapshot=entry.snapshot;
        if (options&1) {
            if (entry.flags&2) return c.protected_close();
            impl_->entries.erase(it);
        }
        if (!c.arg(3)) return fail(c,invalid_parameter);
        const auto dest=impl_->add({std::move(snapshot),Dword(c.arg(5)) ? 1u : 0u});
        if (!dest) return fail(c,4);
        try { c.memory.write(c.arg(3),dest); }
        catch (...) { impl_->entries.erase(dest); throw; }
        return 1;
    }
    return entry.snapshot->next(name,c);
} catch (const MemoryFault&) {
    return fail(c,bad_address);
} catch (const std::bad_alloc&) {
    return fail(c,8);
}

std::vector<GuestModule> Runtime::module_list() {
    std::lock_guard lock(modules_mutex_);
    std::vector<GuestModule> result;
    result.reserve(modules_.size());
    auto append=[&](const Module& module) {
        if (module.detaching) return;
        const auto entry=module.image ? module.image->entry_rva() : 0;
        result.push_back({module.base,entry ? module.base+entry : 0,
                          module.image ? module.image->size() : 0x10000u,module.path});
    };
    if (const auto it=modules_.find(image_base_);it!=modules_.end()) append(it->second);
    for (const auto& [base,module] : modules_) if (base!=image_base_) append(module);
    return result;
}

std::optional<Va> Runtime::toolhelp_api(Name name,Call& c) {
    if (name!="CreateToolhelp32Snapshot") return toolhelp_.dispatch(name,c);
    const auto flags=Dword(c.arg(0)),target=Dword(c.arg(1)),self=ProcessApi::current_id();
    constexpr Dword valid=heaps|processes|threads|modules|wow_modules;
    if (!(flags&valid) || (flags&~(valid|inherit))) return fail(c,invalid_parameter,UINT64_MAX);
    // The guest cannot map or inspect another process's address space.
    if (target && target!=self && (flags&(heaps|modules|wow_modules))) return fail(c,5,UINT64_MAX);
    try {
        Toolhelp::Catalog data;
        data.pid=self;
        // Never keep a loader or thread lock across a second subsystem's
        // lock. Snapshot rows own their values after each source is released.
        if (flags&modules) data.modules=module_list();
        if (flags&heaps) data.heaps=vm_.heap_handles();
        if (flags&(processes|threads)) {
            const auto active=threads_.live_threads();
            if (flags&processes)
                data.processes.push_back({self,ProcessApi::parent_id(),Dword(active.size()),
                                          std::u16string(leaf(image_name_))});
            if (flags&threads)
                for (auto item : active)
                    data.threads.push_back({item.id,self,std::clamp(8+item.priority,1,15)});
            for (const auto& child : process_.other_processes()) {
                // Other runners report process and primary-thread state.
                // No Darwin task enumeration or host PIDs are involved.
                if (flags&processes)
                    data.processes.push_back({child.id,child.parent,1,std::u16string(leaf(child.path))});
                if ((flags&threads) && child.primary_active) data.threads.push_back({child.id+1,child.id,8});
            }
        }
        return toolhelp_.create(c,std::move(data));
    } catch (const std::bad_alloc&) {
        return fail(c,8,UINT64_MAX);
    }
}

} // namespace transmute::win64
