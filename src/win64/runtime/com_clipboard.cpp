#include "win64/runtime/com.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/clipboard.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <set>
#include <vector>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Guid=std::array<std::uint8_t,16>;
using Bytes=Clipboard::Bytes;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid iid_data{14,1,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid iid_enum{3,1,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Word bad_pointer=0x80004003,no_interface=0x80004002,not_implemented=0x80004001;
constexpr Word no_memory=0x8007000e,invalid=0x80070057,not_initialized=0x800401f0;
constexpr Word cant_open=0x800401d0,bad_data=0x800401d3;
constexpr Word bad_format=0x80040064,bad_device=0x80040065,bad_index=0x80040068;
constexpr Word bad_medium=0x80040069,bad_aspect=0x8004006b,medium_full=0x80030070;
constexpr Word max_formats=1024;
constexpr std::string_view prefix="COM.Data.";

// Win64 FORMATETC and STGMEDIUM. All holes are explicit to ensure generated
// records never include unspecified host bytes.
struct Format {
    std::uint16_t format{},pad16{};
    Word pad32{};
    Va target{};
    Word aspect{1};
    std::int32_t index{-1};
    Word media{1},pad{};
};
struct Medium {
    Word kind{},pad{};
    Va object{},release{};
};
static_assert(sizeof(Format)==32 && offsetof(Format,target)==8 && offsetof(Format,media)==24);
static_assert(sizeof(Medium)==24 && offsetof(Medium,object)==8);
struct Entry {
    Format record;
    Bytes device;
};
using Formats=std::vector<Entry>;

struct Scratch {
    VirtualMemory& vm;
    Va address;
    explicit Scratch(VirtualMemory& vm) : vm(vm),address(vm.allocate(64,true)) {
        if (!address) throw std::bad_alloc();
    }
    ~Scratch() { vm.release(address); }
};

bool global_format(Word format) {
    // GDI handles, enhanced metafiles and CF_METAFILEPICT require their own
    // ownership rules. Never reinterpret one as a guest HGLOBAL.
    return format && format<=0xffff && format!=2 && format!=3 && format!=9 && format!=14 &&
           format!=0x80 && format!=0x82 && format!=0x83 && format!=0x8e &&
           !(format>=0x300 && format<=0x3ff);
}

template<class... Args> Word method(Call& c,Va self,unsigned slot,Args... args) {
    const auto table=c.memory.read<Va>(self);
    if (!table || table>UINT64_MAX-8*slot) return bad_pointer;
    const auto target=c.memory.read<Va>(table+8*slot);
    return target ? Word(c.callback(target,std::array<Va,1+sizeof...(Args)>{self,Va(args)...})) : bad_pointer;
}

template<class Run,class Release> Word balanced(Run run,Release release) {
    Word status;
    try { status=run(); }
    catch (...) {
        release();
        throw;
    }
    release();
    return status;
}
} // namespace

// Both interfaces support arbitrary guest callers. Only the clipboard adapter
// is restricted to TYMED_HGLOBAL. SHCreateStdEnumFmtEtc preserves arbitrary
// media masks and independent target-device records for other data objects.
// https://learn.microsoft.com/windows/win32/api/shlobj_core/nf-shlobj_core-shcreatestdenumfmtetc
// https://learn.microsoft.com/windows/win32/api/objidl/nn-objidl-ienumformatetc
struct Com::Transfer {
    Com& owner;
    std::array<Va,12> methods{};
    std::mutex mutex;
    struct Object {
        VirtualMemory& vm;
        Va address{},generation{};
        Word refs{1},position{};
        std::shared_ptr<const Formats> formats;
        explicit Object(VirtualMemory& vm) : vm(vm) {}
        ~Object() { if (address) vm.release(address); }
    };
    std::map<Va,std::shared_ptr<Object>> objects;
    explicit Transfer(Com& com) : owner(com) {}

    Word create(Memory& m,Va output,std::shared_ptr<const Formats> list,Va generation=0,Word position=0) {
        if (!output) return bad_pointer;
        m.write<Va>(output,0);
        const auto count=generation ? methods.size() : 7;
        auto object=std::make_shared<Object>(owner.vm_);
        object->generation=generation;
        object->formats=std::move(list);
        object->position=position;
        const auto address=object->address=owner.vm_.allocate(8+count*8);
        if (!address) return no_memory;
        m.write(address,address+8);
        m.write(address+8,methods.data(),count*8);
        objects.emplace(address,std::move(object));
        try { m.write(output,address); }
        catch (...) { objects.erase(address); throw; }
        return 0;
    }

    Word standard(Call& c) {
        auto& m=c.memory;
        const auto count=Word(c.arg(0));
        const auto source=c.arg(1),out=c.arg(2);
        if (!out) return bad_pointer;
        m.write<Va>(out,0);
        if (count>max_formats || (count && (!source || source>UINT64_MAX-count*sizeof(Format)))) return invalid;
        auto list=std::make_shared<Formats>();
        list->reserve(count);
        std::size_t device_bytes{};
        for (Word i=0;i<count;++i) {
            auto record=m.read<Format>(source+i*sizeof(Format));
            Bytes device;
            if (record.target) {
                const auto size=m.read<Word>(record.target);
                if (size<12 || size>65536 || (device_bytes+=size)>(4u<<20)) return bad_device;
                device.resize(size);
                m.read(record.target,device.data(),size);
                for (Word off=4;off<12;off+=2) {
                    const auto value=unsigned(device[off])|(unsigned(device[off+1])<<8);
                    if (value && (value<12 || value>=size)) return bad_device;
                }
                record.target=0;
            }
            list->push_back({record,std::move(device)});
        }
        std::lock_guard lock(mutex);
        return create(m,out,std::move(list));
    }

    Word enumerate(Call& c,Object& object,unsigned slot) {
        auto& m=c.memory;
        const auto left=Word(object.formats->size())-object.position;
        if (slot==5) { object.position=0; return 0; }
        if (slot==6) return create(m,c.arg(1),object.formats,0,object.position);
        const auto count=Word(c.arg(1)),take=std::min(count,left);
        if (slot==4) { object.position+=take; return take==count ? 0u : 1u; }
        if (slot!=3) return invalid;
        const auto out=c.arg(2),fetched=c.arg(3);
        if (fetched) m.write<Word>(fetched,0);
        if ((!fetched && count!=1) || (count && !out)) return bad_pointer;
        if (take) {
            m.check_write(out,take*sizeof(Format));
            std::vector<Format> records(take);
            std::lock_guard lock(owner.native_mutex_);
            try {
                for (Word i=0;i<take;++i) {
                    const auto& entry=object.formats->at(object.position+i);
                    auto& record=records[i];
                    record=entry.record;
                    if (entry.device.empty()) continue;
                    record.target=owner.resize_task(m,0,entry.device.size());
                    if (!record.target) throw std::bad_alloc();
                    m.write(record.target,entry.device.data(),entry.device.size());
                }
                m.write(out,records.data(),take*sizeof(Format));
                if (fetched) m.write(fetched,take);
            } catch (...) {
                for (const auto& record : records) if (record.target) owner.resize_task(m,record.target,0);
                throw;
            }
            object.position+=take;
        }
        return take==count ? 0u : 1u;
    }

    void free_global(Memory& m,Va handle) {
        const std::array args{handle};
        Call nested(m,args);
        owner.vm_.dispatch("GlobalFree",nested);
    }

    // https://learn.microsoft.com/windows/win32/api/objidl/nf-objidl-idataobject-getdata
    Word data(Call& c,Va thread,const Object& object,unsigned slot,std::unique_lock<std::mutex>& lock) {
        auto& m=c.memory;
        if (slot==8) {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            if (Word(c.arg(1))!=1) return not_implemented;
            return create(m,c.arg(2),object.formats);
        }
        if (slot>=9) return 0x80040003; // OLE_E_ADVISENOTSUPPORTED
        if (slot==7) return not_implemented;
        if (!c.arg(1)) return bad_pointer;
        auto format=m.read<Format>(c.arg(1));
        if (slot==6) {
            if (!c.arg(2)) return bad_pointer;
            format.target=0;
            m.write(c.arg(2),format);
            return 0x40130; // DATA_S_SAMEFORMATETC
        }
        if (format.aspect!=1) return bad_aspect;
        if (format.index!=-1) return bad_index;
        if (!(format.media&1)) return bad_medium;
        if (format.target) return bad_device;
        if (!std::ranges::any_of(*object.formats,[&](const auto& entry) {
            return entry.record.format==format.format;
        })) return bad_format;
        if (slot==5) return 0;
        const auto output=c.arg(2);
        if (!output) return bad_pointer;
        Medium here;
        if (slot==4) {
            here=m.read<Medium>(output);
            if (here.kind!=1 || !here.object) return bad_medium;
        } else m.check_write(output,sizeof(Medium));
        // A provider can release this wrapper, empty the clipboard or request
        // another format while rendering. The caller pins Object, not a map
        // iterator, until this operation finishes.
        lock.unlock();
        Bytes bytes;
        auto& clipboard=*owner.clipboard_;
        if (const auto hr=clipboard.read(c,thread,object.generation,format.format,bytes)) return hr;
        if (slot==4) return clipboard.write_global(m,here.object,bytes) ? 0u : medium_full;
        const auto handle=clipboard.store_global(m,bytes);
        if (!handle) return no_memory;
        try { m.write(output,Medium{1,0,handle,0}); }
        catch (...) { free_global(m,handle); throw; }
        return 0;
    }

    Word invoke(std::string_view name,Call& c,Va thread) {
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto end=name.data()+name.size();
        auto parsed=std::from_chars(name.data(),end,slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end || slot>=methods.size()) return invalid;
        std::unique_lock lock(mutex);
        auto it=objects.find(c.arg(0));
        if (it==objects.end()) return invalid;
        auto object=it->second;
        if (!slot) {
            const auto out=c.arg(2);
            if (!out) return bad_pointer;
            c.memory.write<Va>(out,0);
            if (!c.arg(1)) return bad_pointer;
            const auto iid=c.memory.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=(object->generation ? iid_data : iid_enum)) return no_interface;
            c.memory.write(out,object->address);
            ++object->refs;
            return 0;
        }
        if (slot==1) return ++object->refs;
        if (slot==2) {
            if (!--object->refs) objects.erase(it);
            return object->refs;
        }
        return object->generation ? data(c,thread,*object,slot,lock) : enumerate(c,*object,slot);
    }

    Word collect(Call& c,Va source,std::vector<unsigned>& formats) {
        auto& m=c.memory;
        Scratch scratch(owner.vm_);
        const auto address=scratch.address;
        if (const auto hr=method(c,source,8,1,address)) return hr;
        const auto cursor=m.read<Va>(address);
        if (!cursor) return bad_data;
        return balanced([&]() -> Word {
            std::set<unsigned> seen;
            for (Word i=0;i<=max_formats;++i) {
                m.write(address,Format{});
                m.write<Word>(address+32,0);
                const auto hr=method(c,cursor,3,1,address,address+32);
                if (hr==1) return formats.empty() ? bad_format : 0u;
                if (hr) return hr;
                const auto record=m.read<Format>(address);
                if (record.target) {
                    std::lock_guard lock(owner.native_mutex_);
                    owner.resize_task(m,record.target,0);
                }
                if (i==max_formats || m.read<Word>(address+32)!=1) return bad_data;
                if (record.target || record.aspect!=1 || record.index!=-1 || !(record.media&1)) continue;
                if (global_format(record.format) && seen.insert(record.format).second)
                    formats.push_back(record.format);
            }
            return bad_data;
        },[&] { method(c,cursor,2); });
    }

    Word render(Call& c,Va source,unsigned id,Bytes& bytes) {
        auto& m=c.memory;
        Scratch scratch(owner.vm_);
        const auto address=scratch.address;
        m.write(address,Format{std::uint16_t(id)});
        const auto hr=method(c,source,3,address,address+32);
        if (hr) return hr;
        const auto medium=m.read<Medium>(address+32);
        return balanced([&]() -> Word {
            if (medium.kind!=1) return bad_medium;
            return owner.clipboard_->load_global(m,medium.object,bytes) ? 0u : bad_data;
        },[&] {
            if (medium.release) method(c,medium.release,2);
            else if (medium.object && medium.kind==1) free_global(m,medium.object);
            else if (medium.object && (medium.kind==4 || medium.kind==8)) method(c,medium.object,2);
        });
    }

    // https://learn.microsoft.com/windows/win32/api/ole2/nf-ole2-olesetclipboard
    // Enumerate before publication. A failing provider or reentrant replacement
    // cannot destroy a newer offer, and each accepted provider owns one ref.
    Word set(Call& c,Va thread,Va source,Va generation) {
        auto& clipboard=*owner.clipboard_;
        if (!source) return clipboard.publish(c,thread,generation,{},{});
        auto offer=std::make_shared<Clipboard::Offer>();
        offer->object=source;
        offer->thread=thread;
        offer->render=[this,source](Call& call,unsigned id,Bytes& bytes) -> Word {
            try { return render(call,source,id,bytes); }
            catch (const MemoryFault&) { return bad_pointer; }
            catch (const std::bad_alloc&) { return no_memory; }
        };
        offer->release=[source](Call& call) { method(call,source,2); };
        if (method(c,source,1)==bad_pointer) return bad_pointer;
        return balanced([&]() -> Word {
            std::vector<unsigned> formats;
            if (const auto hr=collect(c,source,formats)) return hr;
            {
                std::lock_guard lock(owner.mutex_);
                auto it=owner.apartments_.find(thread);
                if (it==owner.apartments_.end() || !it->second.ole) return not_initialized;
            }
            return clipboard.publish(c,thread,generation,offer,std::move(formats));
        },[&] { if (!offer->published) offer->release(c); });
    }

    Va call(std::string_view name,Call& c,Va thread) {
        if (name.starts_with(prefix)) return invoke(name,c,thread);
        if (name=="SHCreateStdEnumFmtEtc") return standard(c);
        if (!owner.clipboard_) return name=="OleDuplicateData" ? 0u : not_implemented;
        auto& clipboard=*owner.clipboard_;
        if (name=="OleDuplicateData") {
            Bytes bytes;
            if (!global_format(std::uint16_t(c.arg(1))) || !clipboard.load_global(c.memory,c.arg(0),bytes)) return 0;
            const auto flags=Word(c.arg(2));
            return clipboard.store_global(c.memory,bytes,flags ? flags : 2);
        }
        if (name=="OleIsCurrentClipboard") return c.arg(0) && clipboard.snapshot().object==c.arg(0) ? 0u : 1u;
        if (name=="OleGetClipboard") {
            if (!c.arg(0)) return bad_pointer;
            c.memory.write<Va>(c.arg(0),0);
        }
        {
            std::lock_guard lock(owner.mutex_);
            auto it=owner.apartments_.find(thread);
            if (it==owner.apartments_.end() || !it->second.ole) return not_initialized;
        }
        if (name=="OleFlushClipboard") return clipboard.flush(c,thread);
        const auto state=clipboard.snapshot();
        if (state.open) return cant_open;
        if (name=="OleSetClipboard") return set(c,thread,c.arg(0),state.generation);
        if (name!="OleGetClipboard") return not_implemented;
        auto list=std::make_shared<Formats>();
        for (auto id : state.formats) {
            if (global_format(id)) list->push_back({Format{std::uint16_t(id)},{}});
        }
        std::lock_guard lock(mutex);
        return create(c.memory,c.arg(0),std::move(list),state.generation);
    }
};

void Com::bind_transfer(const RegisterService& service) {
    transfer_=std::make_shared<Transfer>(*this);
    for (unsigned i=0;i<transfer_->methods.size();++i)
        transfer_->methods[i]=service(std::string(prefix)+std::to_string(i));
}

Va Com::clipboard_call(std::string_view name,Call& c,Va thread) {
    if (!transfer_) return name=="OleDuplicateData" ? 0u : not_implemented;
    try { return transfer_->call(name,c,thread); }
    catch (const MemoryFault&) { return name=="OleDuplicateData" ? 0u : bad_pointer; }
    catch (const std::bad_alloc&) { return name=="OleDuplicateData" ? 0u : no_memory; }
}

void Com::detach_clipboard(Call* cleanup,Va thread) {
    if (clipboard_) clipboard_->detach(cleanup,thread);
}

} // namespace transmute::win64
