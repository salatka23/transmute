#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <utility>

namespace transmute::win64 {
namespace {
using Word = std::uint32_t;
using Guid = std::array<std::uint8_t,16>;
constexpr Guid ipersiststream{9,1,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Word bad_pointer=0x80004003, invalid=0x80070057, unexpected=0x8000ffff;
constexpr Word no_memory=0x8007000e, read_fault=0x8003001e, write_fault=0x8003001d;
constexpr bool failed(Word hr) { return hr>>31; }

struct Scratch {
    VirtualMemory& vm;
    Va base;
    ~Scratch() { if (base) vm.release(base); }
};

struct BadInterface {};

Va method(Call& c, Va self, unsigned slot) {
    if (!self) throw BadInterface{};
    const auto table=c.memory.read<Va>(self);
    if (!table) throw BadInterface{};
    const auto target=c.memory.read<Va>(table+sizeof(Va)*slot);
    if (!target) throw BadInterface{};
    return target;
}

// Hold a real guest interface until it is transferred to the caller. Even a
// callback that revokes the output page must not leak its successful AddRef.
struct Reference {
    Call& call;
    Va value{};
    void release() {
        if (const auto object=std::exchange(value,0))
            call.callback(method(call,object,2),std::array{object});
    }
    ~Reference() {
        try { release(); }
        catch (...) { /* Preserve an earlier exception from the guest. */ }
    }
};

// ReadClassStm and WriteClassStm transfer exactly the Win64 GUID record.
// Never try activation from a truncated CLSID, even for an S_OK short read.
Word transfer(Call& c, Va stream, Va id, Va count, bool write) {
    c.memory.write<Word>(count,0);
    const auto target=method(c,stream,write ? 4 : 3);
    const std::array<Va,4> args{stream,id,sizeof(Guid),count};
    const auto result=Word(c.callback(target,args));
    if (failed(result)) return result;
    if (c.memory.read<Word>(count)!=sizeof(Guid)) return write ? write_fault : read_fault;
    return result;
}
} // namespace

// https://learn.microsoft.com/windows/win32/api/ole2/nf-ole2-olesavetostream
// https://learn.microsoft.com/windows/win32/api/ole2/nf-ole2-oleloadfromstream
Va Com::persist(std::string_view name,Call& c) try {
    const bool load=name=="OleLoadFromStream", save=name=="OleSaveToStream";
    const auto first=c.arg(0), second=c.arg(1), out=load ? c.arg(2) : 0;
    auto& memory=c.memory;
    if (load) {
        if (!out) return bad_pointer;
        memory.write<Va>(out,0);
    }
    if (!first || !second) return invalid;
    Scratch scratch{vm_,vm_.allocate(64,true)};
    const auto clsid=scratch.base;
    if (!clsid) return no_memory;
    const Va iid=clsid+16, requested=clsid+32, cell=clsid+48, count=clsid+56;
    if (save) {
        // IPersist::GetClassID, then IPersistStream::Save(clearDirty=TRUE).
        Word hr=Word(c.callback(method(c,first,3),std::array{first,clsid}));
        if (failed(hr)) return hr;
        hr=transfer(c,second,clsid,count,true);
        if (failed(hr)) return hr;
        return Word(c.callback(method(c,first,6),std::array<Va,3>{first,second,1}));
    }
    if (!load) {
        const auto write=name=="WriteClassStm";
        if (write) memory.write(clsid,memory.read<Guid>(second));
        else memory.check_write(second,sizeof(Guid));
        const auto hr=transfer(c,first,clsid,count,write);
        if (!write && !failed(hr)) memory.write(second,memory.read<Guid>(clsid));
        return hr;
    }
    memory.write(requested,memory.read<Guid>(second));
    Word hr=transfer(c,first,clsid,count,false);
    if (failed(hr)) return hr;
    if (memory.read<Guid>(clsid)==Guid{}) return 0;
    if (!create_instance_) return unexpected;
    // Use the ordinary apartment/registry/loader path. Only local guest
    // activation contexts are requested. No COM lock spans these callbacks.
    memory.write(iid,ipersiststream);
    hr=Word(c.callback(create_instance_,std::array<Va,5>{clsid,0,7,iid,cell}));
    if (failed(hr)) return hr;
    Reference object{c,memory.read<Va>(cell)};
    if (!object.value) return unexpected;
    hr=Word(c.callback(method(c,object.value,5),std::array{object.value,first}));
    if (failed(hr)) return hr;
    memory.write<Va>(cell,0);
    hr=Word(c.callback(method(c,object.value,0),std::array{object.value,requested,cell}));
    if (failed(hr)) return hr;
    Reference result{c,memory.read<Va>(cell)};
    if (!result.value) return unexpected;
    object.release();
    memory.write(out,result.value);
    result.value=0;
    return hr;
} catch (const MemoryFault&) { return bad_pointer; }
  catch (const BadInterface&) { return bad_pointer; }
  catch (const std::bad_alloc&) { return no_memory; }

} // namespace transmute::win64
