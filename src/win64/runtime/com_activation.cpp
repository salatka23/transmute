#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/registry.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Word = std::uint32_t;
using Guid = std::array<std::uint8_t,16>;
constexpr Word bad_pointer=0x80004003, invalid=0x80070057, no_memory=0x8007000e, unexpected=0x8000ffff;
constexpr Word no_interface=0x80004002, not_implemented=0x80004001, wrong_thread=0x8001010e;
constexpr Word no_class=0x80040154, no_aggregation=0x80040110, not_initialized=0x800401f0;
constexpr Word missing_dll=0x800401f8, dll_error=0x800401f9, some_interfaces=0x00080012;
constexpr Guid iunknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid iclassfactory{1,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr bool failed(Word hr) { return hr & 0x80000000u; }

// https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-cocreateinstanceex
// Native storage never crosses the guest ABI. MULTI_QI is captured in one
// operation and published in one operation after all queries finish.
struct Multi {
    Va iid, object;
    Word hr, padding;
};
static_assert(sizeof(Multi)==24 && offsetof(Multi,hr)==16);

struct Storage {
    VirtualMemory& vm;
    Va address;
    ~Storage() { if (address) vm.release(address); }
};

template<class F> struct OnExit {
    F action;
    ~OnExit() { action(); }
};

Va method(Call& c, Va self, unsigned slot) {
    const auto table=c.memory.read<Va>(self);
    return c.memory.read<Va>(table+sizeof(Va)*slot);
}

void release(Call& c, Va& self) {
    if (const Va object=std::exchange(self,0))
        c.callback(method(c,object,2),std::array{object});
}

bool simple_path(std::u16string_view path) {
    if (path.empty() || path.find_first_of(u"\"\r\n")!=path.npos) return false;
    if (path.starts_with(u"\\\\?\\")) path.remove_prefix(4);
    if (path.size()>=3 && (path[0]==u'C' || path[0]==u'c') && path[1]==u':' &&
        (path[2]==u'\\' || path[2]==u'/')) return true;
    return path.find_first_of(u":\\/")==path.npos;
}
} // namespace

Va Com::activate(std::string_view name, Call& c, const Modules& modules, std::optional<unsigned> apartment) {
    const bool direct=name=="CoGetClassObject";
    const bool multi=name=="CoCreateInstanceEx";
    const auto destination=c.arg(multi ? 5 : 4);
    const auto count=multi ? Word(c.arg(4)) : 1u;
    const auto context=Word(c.arg(direct ? 1 : 2));
    const auto outer=direct ? 0 : c.arg(1);
    auto& memory=c.memory;
    if (!destination) return bad_pointer;
    if (!count || count>65536) return invalid;
    Guid clsid{};
    std::vector<Multi> outputs(count);
    std::vector<Guid> requested(count);
    try {
        if (multi) {
            memory.check_write(destination,sizeof(Multi)*count);
            memory.read(destination,outputs.data(),sizeof(Multi)*count);
            for (const auto& query : outputs) if (query.object || query.hr) return invalid;
        } else {
            memory.write<Va>(destination,0);
            outputs[0].iid=c.arg(3);
        }
        if (!c.arg(0)) return invalid;
        clsid=memory.read<Guid>(c.arg(0));
        for (unsigned i=0;i<count;++i) {
            if (!outputs[i].iid) return invalid;
            requested[i]=memory.read<Guid>(outputs[i].iid);
        }
    } catch (const MemoryFault&) { return bad_pointer; }
    const auto fail=[&](Word hr)->Word {
        if (multi) {
            for (auto& query : outputs) { query.object=0; query.hr=hr; }
            try { memory.write(destination,outputs.data(),sizeof(Multi)*count); }
            catch (const MemoryFault&) { return bad_pointer; }
        }
        return hr;
    };
    if (!apartment) return fail(not_initialized);
    if (!(context & 1) || !modules || !registry_) return fail(no_class);
    if ((direct && c.arg(2)) || (multi && c.arg(3))) return fail(not_implemented);
    if (outer && (count!=1 || requested[0]!=iunknown)) return fail(no_aggregation);

    const auto subkey=class_key(clsid)+u"\\InprocServer32";
    auto path=registry_->class_string(subkey,u"",true);
    if (!path || path->empty()) return fail(no_class);
    if (path->size()>1 && path->front()==u'"' && path->back()==u'"') *path=path->substr(1,path->size()-2);
    if (!simple_path(*path)) return fail(missing_dll);
    // https://learn.microsoft.com/windows/win32/com/inprocserver32
    const auto model=fold_case(registry_->class_string(subkey,u"ThreadingModel",true).value_or(u""));
    // Do not hand a raw apartment-affine interface to the wrong thread.
    // Proxy/stub marshaling and host apartments are separate COM facilities.
    if (model!=u"both" && !(model==u"free" && *apartment==1) &&
        !(model==u"apartment" && *apartment!=1) && !(model.empty() && *apartment==3))
        return fail(wrong_thread);

    constexpr char get_class[]="DllGetClassObject", can_unload[]="DllCanUnloadNow";
    Storage scratch{vm_,vm_.allocate(128+(path->size()+1)*2,true)};
    const auto base=scratch.address;
    if (!base) return fail(no_memory);
    const Va iid=base+16, cell=base+32;
    memory.write(base,clsid);
    memory.write(base+48,get_class,sizeof(get_class));
    memory.write(base+80,can_unload,sizeof(can_unload));
    memory.write(base+128,path->c_str(),(path->size()+1)*2);
    const Va module=modules("LoadLibraryW",std::array{base+128});
    if (!module) return fail(missing_dll);
    bool keep=false;
    auto drop_reference=[&] {
        if (!std::exchange(keep,true)) modules("FreeLibrary",std::array{module});
    };
    OnExit reference{[&] {
        try { drop_reference(); }
        catch (...) { /* Preserve an in-flight guest unwind. */ }
    }};
    const Va entry=modules("GetProcAddress",std::array{module,base+48});
    if (!entry) {
        drop_reference();
        return fail(dll_error);
    }
    const Va probe=modules("GetProcAddress",std::array{module,base+80});
    {
        std::lock_guard lock(mutex_);
        const auto [it,inserted]=servers_.try_emplace(module);
        keep=inserted;
        auto& server=it->second;
        server.can_unload=probe;
        ++server.calls;
        ++server.generation;
        server.idle.reset();
    }
    OnExit active{[&] {
        std::lock_guard lock(mutex_);
        --servers_.at(module).calls;
    }};
    drop_reference(); // a cache hit acquired a redundant loader reference

    // No registry, loader or apartment mutex spans a guest call. The module
    // remains pinned through nested calls, QueryInterface, and final Release.
    Va factory{}, instance{};
    bool published=false;
    OnExit cleanup{[&] {
        auto drop=[&](Va& object) {
            try { release(c,object); }
            catch (...) { /* Best effort only while unwinding another failure. */ }
        };
        drop(factory);
        drop(instance);
        if (!published) for (auto& query : outputs) drop(query.object);
    }};
    auto receive=[&](Va& object, Va target, auto args) -> Word {
        memory.write<Va>(cell,0);
        const auto hr=Word(c.callback(target,args));
        if (failed(hr)) return hr;
        object=memory.read<Va>(cell);
        return object ? hr : unexpected;
    };
    memory.write(iid,direct ? requested[0] : iclassfactory);
    Word hr=receive(factory,entry,std::array{base,iid,cell});
    if (failed(hr)) return fail(hr);
    if (direct) {
        outputs[0].object=std::exchange(factory,0);
    } else {
        memory.write(iid,multi ? iunknown : requested[0]);
        hr=receive(instance,method(c,factory,3),std::array{factory,outer,iid,cell});
        release(c,factory);
        if (failed(hr)) return fail(hr);
        if (!multi) {
            outputs[0].object=std::exchange(instance,0);
        } else {
            unsigned matches=0;
            for (unsigned i=0;i<count;++i) {
                memory.write(iid,requested[i]);
                auto& query=outputs[i];
                query.hr=receive(query.object,method(c,instance,0),std::array{instance,iid,cell});
                if (!failed(query.hr)) ++matches;
            }
            release(c,instance);
            hr=matches==count ? 0 : matches ? some_interfaces : no_interface;
        }
    }
    try {
        if (multi) memory.write(destination,outputs.data(),sizeof(Multi)*count);
        else memory.write(destination,outputs[0].object);
    } catch (const MemoryFault&) {
        for (auto& query : outputs) release(c,query.object);
        return bad_pointer;
    }
    published=true;
    return hr;
}

void Com::collect(Call& c, const Modules& modules, unsigned delay_ms) {
    // https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-cofreeunusedlibrariesex
    if (!modules) return;
    using Clock=std::chrono::steady_clock;
    const auto delay=std::chrono::milliseconds(delay_ms==UINT32_MAX ? 600000u : delay_ms);
    std::vector<Va> candidates;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [module,server] : servers_)
            if (server.can_unload && !server.calls && !server.probing) candidates.push_back(module);
    }
    for (const auto module : candidates) {
        Va probe;
        std::uint64_t generation;
        {
            std::lock_guard lock(mutex_);
            const auto it=servers_.find(module);
            if (it==servers_.end() || it->second.calls || it->second.probing || !it->second.can_unload) continue;
            auto& server=it->second;
            server.probing=true;
            probe=server.can_unload;
            generation=server.generation;
        }
        Word status;
        try { status=Word(c.callback(probe,{})); }
        catch (...) {
            std::lock_guard lock(mutex_);
            servers_.at(module).probing=false;
            throw;
        }
        {
            std::lock_guard lock(mutex_);
            auto& server=servers_.at(module);
            server.probing=false;
            // A reentrant activation invalidates even a successful verdict.
            if (status || server.calls || server.generation!=generation) {
                server.idle.reset();
                continue;
            }
            const auto now=Clock::now();
            if (!server.idle) server.idle=now;
            if (now-*server.idle<delay) continue;
            servers_.erase(module);
        }
        modules("FreeLibrary",std::array{module});
    }
}
} // namespace transmute::win64
