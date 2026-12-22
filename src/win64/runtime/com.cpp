#include "win64/runtime/com.hpp"
#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/registry.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <random>
#include <string>
#include <vector>

namespace transmute::win64 {
namespace {

using Guid = std::array<std::uint8_t,16>;
constexpr unsigned ok = 0, already = 1, invalid = 0x80070057, bad_pointer = 0x80004003,
    no_memory = 0x8007000e, changed_mode = 0x80010106, not_initialized = 0x800401f0,
    class_not_registered = 0x80040154, class_string = 0x800401f3, iid_string = 0x800401f4;

// The first three fields are little-endian integers. The eight remaining
// bytes appear in memory in the same order as in the canonical string.
constexpr unsigned order[]{3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};

std::array<char16_t,39> format(const Guid& id) {
    constexpr char16_t digits[] = u"0123456789ABCDEF";
    std::array<char16_t,39> out{};
    unsigned at = 0;
    out[at++] = u'{';
    for (unsigned i=0; i<16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[at++] = u'-';
        const auto byte = id[order[i]];
        out[at++] = digits[byte >> 4];
        out[at++] = digits[byte & 15];
    }
    out[at] = u'}';
    return out;
}

bool parse(std::u16string_view text, Guid& result) {
    if (text.size() != 38 || text.front() != u'{' || text.back() != u'}') return false;
    auto digit = [](char16_t ch) -> unsigned {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return 16;
    };
    unsigned at = 1;
    for (unsigned i=0; i<16; ++i) {
        if ((i == 4 || i == 6 || i == 8 || i == 10) && text[at++] != u'-') return false;
        const auto hi = digit(text[at++]);
        const auto lo = digit(text[at++]);
        if (hi > 15 || lo > 15) return false;
        result[order[i]] = static_cast<std::uint8_t>(hi*16+lo);
    }
    return true;
}

Va invoke(Call& c, Va self, unsigned slot) {
    const auto vtable = c.memory.read<Va>(self);
    const auto target = c.memory.read<Va>(vtable + sizeof(Va)*slot);
    return c.callback(target,std::array{self});
}

bool registered_id(const Registry* registry, std::u16string name, Guid& result) {
    if (!registry) return false;
    for (unsigned hop=0;hop<2;++hop) {
        if (name.empty() || name.size()>255 || name.find_first_of(u"\\/:")!=name.npos) return false;
        if (const auto clsid=registry->class_string(name+u"\\CLSID",u"",true))
            return parse(*clsid,result);
        const auto current=registry->class_string(name+u"\\CurVer",u"",true);
        if (!current) break;
        name=*current;
    }
    return false;
}

} // namespace

Guid Com::treated_as(Guid id) const {
    // A chain of replacements is followed, but not around in circles.
    for (unsigned hop=0;registry_ && hop<8;++hop) {
        const auto other=registry_->class_string(class_key(id)+u"\\TreatAs",u"",true);
        if (!other || !parse(*other,id)) break;
    }
    return id;
}

std::u16string Com::class_key(const Guid& id) {
    return std::u16string(u"CLSID\\")+format(id).data();
}

bool Com::supports(std::string_view name) {
    if (shlwapi_supports(name) || storage_supports(name)) return true;
    constexpr std::string_view entries[]{
        "OleInitialize","OleUninitialize","CoInitialize","CoInitializeEx","CoUninitialize",
        "OleSetClipboard","OleGetClipboard","OleIsCurrentClipboard","OleFlushClipboard","OleDuplicateData",
        "CoGetApartmentType","CoIncrementMTAUsage","CoDecrementMTAUsage","CoGetContextToken","CoGetObjectContext","CoCreateInstance","CoCreateInstanceEx","CoGetClassObject","CoCreateGuid",
        "CoFreeUnusedLibraries","CoFreeUnusedLibrariesEx","CLSIDFromString","IIDFromString",
        "CoRegisterClassObject","CoRevokeClassObject","CoSuspendClassObjects","CoResumeClassObjects",
        "CoAddRefServerProcess","CoReleaseServerProcess",
        "CoCreateFreeThreadedMarshaler","CoGetMarshalSizeMax","CoMarshalInterface","CoUnmarshalInterface","CoReleaseMarshalData",
        "CoMarshalInterThreadInterfaceInStream","CoGetInterfaceAndReleaseStream",
        "CLSIDFromProgID","CLSIDFromProgIDEx","ProgIDFromCLSID",
        "StringFromGUID2","StringFromCLSID","StringFromIID","CoGetMalloc","CoTaskMemAlloc",
        "CoTaskMemRealloc","CoTaskMemFree","RegisterDragDrop","RevokeDragDrop","DoDragDrop","ReleaseStgMedium",
        "CreateStreamOnHGlobal","GetHGlobalFromStream",
        "ReadClassStm","WriteClassStm","OleLoadFromStream","OleSaveToStream",
        "CoRegisterMessageFilter","CoInitializeSecurity","CoQueryProxyBlanket","CoSetProxyBlanket",
        "CoRegisterInitializeSpy","CoRevokeInitializeSpy","CreateBindCtx","GetRunningObjectTable"
    };
    return std::find(std::begin(entries),std::end(entries),name) != std::end(entries);
}

void Com::thread_exit(Va thread, Call* cleanup) {
    std::vector<Va> pending;
    std::uint64_t apartment{};
    {
        std::lock_guard lock(mutex_);
        auto it=apartments_.find(thread);
        if (it==apartments_.end()) return;
        const auto type=it->second.type;
        apartment=it->second.identity;
        apartments_.erase(it);
        if (thread==sta_) sta_=0;
        if (type==1 && std::ranges::any_of(apartments_,[](const auto& a) { return a.second.type==1; }))
            return; // the other MTA members still share this apartment
        if (type==1 && !mta_usage_) mta_=0;
        std::erase_if(registrations_,[&](const auto& item) {
            auto& record=*item.second;
            if (!record.same_apartment(thread,type)) return false;
            record.revoked=true;
            if (!record.borrowers) pending.push_back(record.object);
            return true;
        });
    }
    detach_marshal(cleanup,apartment);
    detach_clipboard(cleanup,thread);
    detach_drag(cleanup,thread);
    if (cleanup) for (const auto object : pending) invoke(*cleanup,object,2);
}

Va Com::registration(std::string_view name, Call& c, Va thread) {
    // https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-coregisterclassobject
    // Each cookie owns a distinct reference, even for the same class object.
    constexpr unsigned multiple=1, suspended=4, agile=16;
    constexpr unsigned inproc=1, local=4;
    std::unique_lock lock(mutex_);
    if (name=="CoAddRefServerProcess") return ++server_references_;
    if (name=="CoReleaseServerProcess") {
        if (!server_references_ || --server_references_) return server_references_;
        name="CoSuspendClassObjects";
    } else if (!apartments_.contains(thread)) return not_initialized;
    if (name=="CoSuspendClassObjects" || name=="CoResumeClassObjects") {
        for (auto& [cookie,entry] : registrations_)
            entry->suspended=name=="CoSuspendClassObjects";
        return ok;
    }
    const auto type=apartments_.at(thread).type;
    if (name=="CoRevokeClassObject") {
        const auto it=registrations_.find(unsigned(c.arg(0)));
        if (it==registrations_.end()) return 0x800401fbu; // CO_E_OBJNOTREG
        const auto entry=it->second;
        if (!entry->same_apartment(thread,type)) return 0x8001010eu;
        registrations_.erase(it);
        entry->revoked=true;
        if (!entry->borrowers) {
            lock.unlock();
            invoke(c,entry->object,2);
        }
        return ok;
    }
    const auto object=c.arg(1), out=c.arg(4);
    const auto contexts=unsigned(c.arg(2)), flags=unsigned(c.arg(3));
    if (!object || !out || !c.arg(0) || !(contexts & (inproc|local)) || (flags & 3)==3) return invalid;
    if (flags & ~(3u|suspended|agile)) return 0x80004001u;
    auto entry=std::make_shared<Registration>();
    try {
        entry->clsid=c.memory.read<Guid>(c.arg(0));
        c.memory.write<unsigned>(out,0);
    } catch (const MemoryFault&) { return bad_pointer; }
    entry->object=object;
    entry->owner=thread;
    entry->apartment=type;
    entry->contexts=contexts & (inproc|local);
    if ((flags & 3)==multiple && (contexts & local)) entry->contexts|=inproc;
    entry->flags=flags;
    entry->suspended=flags & suspended;
    lock.unlock();
    invoke(c,object,1);
    // AddRef may reenter COM or revoke the result page. Never expose a
    // cookie until both the output and the registration can be published.
    unsigned status=ok;
    lock.lock();
    if (!apartments_.contains(thread) || apartments_.at(thread).type!=type) status=not_initialized;
    else if (registrations_.size()>=65536) status=no_memory;
    else {
        while (!next_cookie_ || registrations_.contains(next_cookie_)) ++next_cookie_;
        const auto cookie=next_cookie_++;
        try {
            registrations_.emplace(cookie,entry);
            c.memory.write(out,cookie);
            return ok;
        } catch (const MemoryFault&) { status=bad_pointer; }
          catch (const std::bad_alloc&) { status=no_memory; }
        registrations_.erase(cookie);
    }
    lock.unlock();
    invoke(c,object,2);
    return status;
}

std::optional<Va> Com::dispatch(std::string_view name, Call& c, Va thread, const Modules& modules) {
    if (name=="RegisterDragDrop" || name=="RevokeDragDrop" || name=="DoDragDrop")
        return drag_call(name,c,thread);
    if (name.starts_with("COM.Data.") || name=="OleSetClipboard" || name=="OleGetClipboard" ||
        name=="OleIsCurrentClipboard" || name=="OleFlushClipboard" || name=="OleDuplicateData")
        return clipboard_call(name,c,thread);
    if (name.starts_with("COM.Factory.")) return builtin_call(name,c);
    if (name.starts_with("COM.Context.")) {
        // IUnknown of a per-apartment context object. References are not
        // counted because the object is never destroyed.
        if (name.back() != '0') return 1;
        if (!c.arg(2)) return bad_pointer;
        const auto iid = c.memory.read<Guid>(c.arg(1));
        const bool known = iid == Guid{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
        c.memory.write<Va>(c.arg(2),known ? c.arg(0) : 0);
        return known ? ok : 0x80004002u; // E_NOINTERFACE
    }
    if (name.starts_with("COM.GIT.") || name.starts_with("COM.FTM.") || name=="CoCreateFreeThreadedMarshaler" ||
        name=="CoGetMarshalSizeMax" || name=="CoMarshalInterface" ||
        name=="CoUnmarshalInterface" || name=="CoReleaseMarshalData" ||
        name=="CoMarshalInterThreadInterfaceInStream" || name=="CoGetInterfaceAndReleaseStream")
        return marshal_call(name,c,thread);
    if (name.starts_with("COM.Bind.") || name=="CreateBindCtx" || name=="GetRunningObjectTable")
        return binding_call(name,c);
    if (name.starts_with("COM.WIC.")) return wic_call(name,c);
    if (name.starts_with("COM.Shell.")) return shell(name,c);
    if (name.starts_with("COM.Stg.") || storage_supports(name)) return storage_call(name,c);
    if (name.starts_with("COM.Picker.")) return dialog_call(name,c);
    if (name.starts_with("COM.Operation.")) return operation_call(name,c);
    if (name=="ReadClassStm" || name=="WriteClassStm" || name=="OleLoadFromStream" || name=="OleSaveToStream")
        return persist(name,c);
    if (name.starts_with("COM.Stream.") || name=="CreateStreamOnHGlobal" || name=="GetHGlobalFromStream" ||
        shlwapi_supports(name))
        return stream(name,c);
    if (name.starts_with("COM.Malloc.") || name=="CoGetMalloc" || name=="CoTaskMemAlloc" ||
        name=="CoTaskMemRealloc" || name=="CoTaskMemFree") {
        try { return allocator(name,c); }
        catch (const MemoryFault&) { return bad_pointer; }
        catch (const std::bad_alloc&) { return name=="CoGetMalloc" ? no_memory : 0u; }
    }
    if (!supports(name)) return std::nullopt;
    if (name=="CoRegisterClassObject" || name=="CoRevokeClassObject" || name=="CoSuspendClassObjects" ||
        name=="CoResumeClassObjects" || name=="CoAddRefServerProcess" || name=="CoReleaseServerProcess") {
        try { return registration(name,c,thread); }
        catch (const std::bad_alloc&) { return no_memory; }
    }
    auto& m = c.memory;
    if (name == "CoCreateGuid") {
        if (!c.arg(0)) return invalid;
        Guid result{};
        std::random_device random;
        for (auto& byte : result) byte = static_cast<std::uint8_t>(random());
        result[7] = (result[7] & 15) | 0x40;
        result[8] = (result[8] & 63) | 0x80;
        m.write(c.arg(0),result);
        return ok;
    }
    if (name == "CLSIDFromString" || name == "IIDFromString" || name.starts_with("CLSIDFromProgID")) try {
        if (!c.arg(1)) return invalid;
        Guid guid{};
        if (!c.arg(0) && name.starts_with("CLSIDFromProgID")) return invalid;
        if (c.arg(0)) {
            const auto value=c.wide(c.arg(0));
            if (name.starts_with("CLSIDFromProgID") || !parse(value,guid)) {
                if (name=="IIDFromString") return iid_string;
                if (!registered_id(registry_,value,guid)) return class_string;
            }
        }
        m.write(c.arg(1),guid);
        return ok;
    } catch (const MemoryFault&) { return bad_pointer; }
      catch (const FileError&) { return 0x80040150u; } // REGDB_E_READREGDB
    if (name == "ProgIDFromCLSID") try {
        if (!c.arg(0) || !c.arg(1)) return invalid;
        const auto id=m.read<Guid>(c.arg(0));
        m.write<Va>(c.arg(1),0);
        if (!registry_) return class_not_registered;
        const auto text=registry_->class_string(class_key(id)+u"\\ProgID",u"",true);
        if (!text || text->empty()) return class_not_registered;
        return task_string(m,c.arg(1),*text);
    } catch (const MemoryFault&) { return bad_pointer; }
      catch (const FileError&) { return 0x80040150u; }
    if (name.starts_with("StringFrom")) {
        // VLC asks for the name of the primary sound device, which has no GUID.
        if (name == "StringFromGUID2" && !c.arg(0)) return 0;
        const auto text = format(m.read<Guid>(c.arg(0)));
        if (name == "StringFromGUID2") {
            if (static_cast<int>(c.arg(2)) < static_cast<int>(text.size()) || !c.arg(1)) return 0;
            m.write(c.arg(1),text);
            return text.size();
        }
        if (!c.arg(1)) return bad_pointer;
        return task_string(m,c.arg(1),text.data());
    }
    if (name == "ReleaseStgMedium") {
        const auto medium = c.arg(0);
        const auto kind = m.read<unsigned>(medium);
        const auto object = m.read<Va>(medium+8);
        const auto release = m.read<Va>(medium+16);
        if (release) invoke(c,release,2);
        else if (object && kind == 1) {
            const std::array args{object};
            Call free(m,args);
            vm_.dispatch("GlobalFree",free);
        } else if (object && (kind == 4 || kind == 8)) invoke(c,object,2);
        else if (object && kind != 0) throw std::runtime_error("unsupported TYMED in ReleaseStgMedium");
        m.write<unsigned>(medium,0);
        return 0;
    }

    // Initialize spies see each CoInitialize and CoUninitialize on their
    // thread: IInitializeSpy Pre/PostInitialize (slots 3, 4) and
    // Pre/PostUninitialize (slots 5, 6).
    static thread_local bool spying = false;
    const bool initialize = name == "CoInitialize" || name == "CoInitializeEx" || name == "OleInitialize";
    const bool uninitialize = name == "CoUninitialize" || name == "OleUninitialize";
    if ((initialize || uninitialize) && !spying) {
        std::vector<Va> spies;
        unsigned refs = 0;
        {
            std::lock_guard guard(mutex_);
            if (auto s = spies_.find(thread); s != spies_.end())
                for (const auto& entry : s->second) spies.push_back(entry.second);
            if (auto a = apartments_.find(thread); a != apartments_.end()) refs = a->second.depth;
        }
        if (!spies.empty()) {
            const auto flags = name == "CoInitializeEx" ? Va(unsigned(c.arg(1))) : Va{2};
            auto call = [&](Va spy, unsigned slot, std::vector<Va> args) {
                const auto table = m.read<Va>(spy);
                args.insert(args.begin(),spy);
                return unsigned(c.callback(m.read<Va>(table + 8*slot),args));
            };
            for (auto s = spies.rbegin(); s != spies.rend(); ++s)
                initialize ? call(*s,3,{flags,refs}) : call(*s,5,{refs});
            spying = true;
            std::optional<Va> result;
            try { result = dispatch(name,c,thread,modules); } catch (...) { spying = false; throw; }
            spying = false;
            {
                std::lock_guard guard(mutex_);
                auto a = apartments_.find(thread);
                refs = a == apartments_.end() ? 0 : a->second.depth;
            }
            for (const auto spy : spies) {
                if (initialize) result = call(spy,4,{Va(unsigned(result.value_or(0))),flags,refs});
                else call(spy,6,{refs});
            }
            return result;
        }
    }
    if (name == "CoRegisterInitializeSpy" || name == "CoRevokeInitializeSpy") {
        // The cookie is a ULARGE_INTEGER returned through a pointer.
        if (name == "CoRegisterInitializeSpy") {
            if (!c.arg(0) || !c.arg(1)) return invalid;
            // The spy must answer IInitializeSpy {00000034-0000-0000-C000-000000000046}.
            const auto iid = vm_.allocate(24,true);
            if (!iid) return no_memory;
            const Guid wanted{0x34,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
            m.write(iid,wanted);
            const auto table = m.read<Va>(c.arg(0));
            const auto status = unsigned(c.callback(m.read<Va>(table),std::array<Va,3>{c.arg(0),iid,iid+16}));
            const auto spy = m.read<Va>(iid+16);
            vm_.release(iid);
            if (status) return status;
            std::lock_guard guard(mutex_);
            const auto cookie = (std::uint64_t(thread & 0xffffffff) << 32) | next_spy_++;
            spies_[thread].push_back({cookie,spy});
            m.write<std::uint64_t>(c.arg(1),cookie);
            return ok;
        }
        Va spy = 0;
        {
            std::lock_guard guard(mutex_);
            auto s = spies_.find(thread);
            if (s == spies_.end()) return invalid;
            auto found = std::ranges::find_if(s->second,[&](const auto& e) { return e.first == c.arg(0); });
            if (found == s->second.end()) return invalid;
            spy = found->second;
            s->second.erase(found);
        }
        invoke(c,spy,2);
        return ok;
    }
    if (name == "CoInitializeSecurity") {
        // Process-wide security can be set once; later calls are too late.
        std::lock_guard guard(mutex_);
        if (security_initialized_) return 0x80010119u; // RPC_E_TOO_LATE
        security_initialized_ = true;
        return ok;
    }
    if (name == "CoQueryProxyBlanket" || name == "CoSetProxyBlanket") {
        // Only proxies implement IClientSecurity, and every object here is
        // in-process, so no interface pointer is a proxy.
        if (!c.arg(0)) return invalid;
        return 0x80004002u; // E_NOINTERFACE
    }

    std::unique_lock lock(mutex_);
    const auto it = apartments_.find(thread);
    // While the process has a multithreaded apartment, every thread that did
    // not initialize COM belongs to it implicitly.
    const bool implicit = it == apartments_.end() && mta_;
    if (name == "CoIncrementMTAUsage") {
        if (!c.arg(0)) return invalid;
        if (!mta_) mta_ = ++next_apartment_;
        ++mta_usage_;
        m.write<Va>(c.arg(0),mta_);
        return ok;
    }
    if (name == "CoDecrementMTAUsage") {
        if (!mta_usage_ || c.arg(0) != mta_) return invalid;
        if (!--mta_usage_ && std::ranges::none_of(apartments_,[](const auto& a) { return a.second.type == 1; }))
            mta_ = 0;
        return ok;
    }
    if (name == "CoRegisterMessageFilter") {
        // Only a single-threaded apartment has a message filter. The
        // previous filter's reference passes to the caller.
        if (it == apartments_.end()) return not_initialized;
        if (it->second.type == 1) return 0x80004021u; // CO_E_NOT_SUPPORTED
        const auto previous = it->second.message_filter;
        it->second.message_filter = c.arg(0);
        lock.unlock();
        if (c.arg(0)) invoke(c,c.arg(0),1);
        if (c.arg(1)) m.write<Va>(c.arg(1),previous);
        else if (previous) invoke(c,previous,2);
        return ok;
    }
    if (name == "CoInitialize" || name == "CoInitializeEx" || name == "OleInitialize") {
        const auto flags = name == "CoInitializeEx" ? static_cast<unsigned>(c.arg(1)) : 2u;
        if (c.arg(0) || (flags & ~14u)) return invalid;
        const bool sta = flags & 2;
        if (it != apartments_.end() && (it->second.type != 1) != sta) return changed_mode;
        auto& apt = apartments_[thread];
        if (!apt.depth) {
            if (sta && !sta_) sta_ = thread;
            apt.type = sta ? (thread == sta_ ? 3 : 0) : 1;
            // A TEB can leave COM and later enter a fresh STA. MTA
            // members, by contrast, share one lifetime until the last exit.
            if (!sta && !mta_) mta_=++next_apartment_;
            apt.identity=sta ? ++next_apartment_ : mta_;
        }
        if (name == "OleInitialize") ++apt.ole;
        return apt.depth++ ? already : ok;
    }
    if (name == "CoUninitialize" || name == "OleUninitialize") {
        if (it == apartments_.end()) return 0;
        auto& apt = it->second;
        if (name == "OleUninitialize") {
            if (!apt.ole) return 0;
            --apt.ole;
        }
        if (!--apt.depth) {
            lock.unlock();
            thread_exit(thread,&c);
        } else if (name=="OleUninitialize" && !apt.ole) {
            lock.unlock();
            detach_clipboard(&c,thread);
            detach_drag(&c,thread);
        }
        return 0;
    }
    if (name == "CoGetContextToken" || name == "CoGetObjectContext") {
        const bool token = name == "CoGetContextToken";
        const auto out = c.arg(token ? 0 : 1);
        if (!out) return token ? bad_pointer : invalid;
        if (!token) m.write<Va>(out,0);
        if (it == apartments_.end() && !implicit) return not_initialized;
        auto& object = contexts_[implicit ? mta_ : it->second.identity];
        if (!object) {
            object = vm_.allocate(8 + 8*context_slots_.size());
            if (!object) return no_memory;
            m.write<Va>(object,object + 8);
            m.write(object + 8,context_slots_);
        }
        if (token) { m.write<Va>(out,object); return ok; }
        lock.unlock();
        const std::array<Va,3> args{object,c.arg(0),out};
        Call query(m,args);
        return dispatch("COM.Context.0",query,thread).value_or(0x80004002u);
    }
    if (name == "CoGetApartmentType") {
        if (!c.arg(0) || !c.arg(1)) return invalid;
        if (it == apartments_.end() && !implicit) return not_initialized;
        m.write(c.arg(0),implicit ? 1u : it->second.type); // APTTYPE_MTA
        m.write<unsigned>(c.arg(1),implicit); // APTTYPEQUALIFIER_IMPLICIT_MTA
        return ok;
    }
    if (name == "CoGetClassObject" || name == "CoCreateInstance" || name == "CoCreateInstanceEx") {
        const auto apartment=implicit ? std::optional<unsigned>{1u} :
            it==apartments_.end() ? std::optional<unsigned>{} : it->second.type;
        lock.unlock();
        try { return activate(name,c,modules,thread,apartment); }
        catch (const std::bad_alloc&) { return no_memory; }
        catch (const FileError&) { return 0x80040150u; }
    }
    if (name == "CoFreeUnusedLibraries" || name == "CoFreeUnusedLibrariesEx") {
        if (it==apartments_.end()) return 0;
        const auto delay=name=="CoFreeUnusedLibrariesEx" ? unsigned(c.arg(0)) :
                         it->second.type==1 ? UINT32_MAX : 0u;
        lock.unlock();
        collect(c,modules,delay);
        return 0;
    }

    return std::nullopt;
}

} // namespace transmute::win64
