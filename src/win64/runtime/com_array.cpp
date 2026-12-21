#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Short = std::uint16_t;
using Word = std::uint32_t;
using Long = std::int32_t;
constexpr Word invalid=0x80070057, bad_index=0x8002000b, locked=0x8002000d;
constexpr Word no_memory=0x8007000e, unexpected=0x8000ffff;
constexpr Short fixed=0x10, has_vartype=0x80;

struct Bound {
    Word count;
    Long lower;
    bool operator==(const Bound&) const = default;
    std::int64_t upper() const { return std::int64_t(lower)+count-1; }
};
struct Header {
    Short dimensions,features;
    Word width,locks,pad;
    Va data;
    bool operator==(const Header&) const = default;
};
static_assert(sizeof(Bound)==8 && sizeof(Header)==24 && offsetof(Header,data)==16);

Short features(Short type) {
    switch (type) {
    case 8: return 0x100; // FADF_BSTR
    case 13: return 0x200; // FADF_UNKNOWN
    case 9: return 0x400; // FADF_DISPATCH
    case 12: return 0x800; // FADF_VARIANT
    default: return 0;
    }
}

std::optional<Va> product(const std::vector<Bound>& bounds, Word bytes) {
    Va size=bytes;
    for (const auto& bound : bounds) {
        if (bound.upper()>INT32_MAX || bound.upper()<INT32_MIN) return std::nullopt;
        if (bound.count && size>UINT32_MAX/bound.count) return std::nullopt;
        size*=bound.count;
    }
    return size;
}

void transfer(Memory& memory,Va to,Va from,Va bytes) {
    std::array<std::uint8_t,4096> buffer;
    while (bytes) {
        const auto n=std::min<Va>(bytes,buffer.size());
        memory.read(from,buffer.data(),n);
        memory.write(to,buffer.data(),n);
        from+=n;
        to+=n;
        bytes-=n;
    }
}

struct Block {
    VirtualMemory& vm;
    Va address;
    ~Block() { if (address) vm.release(address); }
};

// https://learn.microsoft.com/windows/win32/api/oaidl/ns-oaidl-safearray
// https://learn.microsoft.com/openspecs/windows_protocols/ms-oaut/2e87a537-9305-41c6-a88b-b79809b3703a
// Store API dimension 1 first in the host metadata. The Win64 descriptor
// reverses this order, and the first API index changes fastest in pvData.
struct Array {
    VirtualMemory& vm;
    Va descriptor{},bytes{};
    Short type{};
    bool busy{};
    Header header{};
    std::vector<Bound> bounds;
    explicit Array(VirtualMemory& vm) : vm(vm) {}
    ~Array() {
        if (header.data) vm.release(header.data);
        if (descriptor) vm.release(descriptor-16);
    }

    bool valid(Memory& m) const {
        // SafeArrayDestroyData leaves a descriptor without data.
        if (m.read<Header>(descriptor)!=header ||
            (header.data ? vm.allocation_size(header.data)!=bytes : bytes!=0) ||
            vm.allocation_size(descriptor-16)!=16+sizeof(Header)+sizeof(Bound)*bounds.size())
            return false;
        for (std::size_t n=0;n<bounds.size();++n)
            if (m.read<Bound>(descriptor+sizeof(Header)+n*sizeof(Bound))!=bounds[bounds.size()-1-n])
                return false;
        return true;
    }

    Va element(Memory& m, Va indices) const {
        Va offset=0, stride=header.width;
        for (const auto& bound : bounds) {
            const auto index=m.read<Long>(indices);
            if (index<bound.lower || index>bound.upper()) return 0;
            offset+=(std::int64_t(index)-bound.lower)*stride;
            stride*=bound.count;
            indices+=sizeof(Long);
        }
        return header.data+offset;
    }

    void set_locks(Memory& m,Word count) {
        m.write(descriptor+offsetof(Header,locks),count);
        header.locks=count;
    }
    template<class Cleanup> Word redim(Memory& m,Bound shape,Cleanup cleanup) {
        if (header.locks) return locked;
        if (header.features&fixed) return invalid;
        auto next=bounds;
        next.back()=shape;
        const auto size=product(next,header.width);
        if (!size) return invalid;
        Block data{vm,vm.allocate(*size,true)};
        if (!data.address) return no_memory;
        m.check_write(descriptor+offsetof(Header,data),sizeof(Va)+sizeof(Bound));
        transfer(m,data.address,header.data,std::min(bytes,*size));
        if (*size<bytes) {
            if (const auto hr=cleanup(*size)) return hr;
        }
        struct Change { Va data; Bound bound; };
        m.write(descriptor+offsetof(Header,data),Change{data.address,shape});
        std::swap(header.data,data.address);
        bytes=*size;
        bounds=std::move(next);
        return 0;
    }
};

// Do not hold the native table mutex while invoking guest AddRef or Release.
// A borrowed array stays pinned, and reentrant metadata queries remain safe.
struct Borrow {
    std::unique_lock<std::mutex>& lock;
    Array& array;
    Memory& memory;
    static inline thread_local unsigned depth{};
    Borrow(std::unique_lock<std::mutex>& lock,Array& array,Memory& memory)
        : lock(lock),array(array),memory(memory) {
        if (depth>=64 || array.header.locks==UINT32_MAX) throw std::bad_alloc{};
        array.set_locks(memory,array.header.locks+1);
        ++depth;
        array.busy=true;
        lock.unlock();
    }
    ~Borrow() {
        lock.lock();
        --depth;
        array.busy=false;
        --array.header.locks;
        try { memory.write(array.descriptor+offsetof(Header,locks),array.header.locks); }
        catch (const MemoryFault&) { /* A callback revoked the descriptor. */ }
    }
};
} // namespace

struct Automation::Arrays {
    Automation& owner;
    VirtualMemory& vm;
    std::mutex mutex;
    std::map<Va,std::shared_ptr<Array>> objects;

    explicit Arrays(Automation& owner) : owner(owner), vm(owner.vm_) {}
    std::shared_ptr<Array> create(Memory& m,Short type,std::vector<Bound> bounds,bool vector) {
        const auto bytes=Automation::width(type);
        if (!bytes || bounds.empty() || bounds.size()>UINT16_MAX) return {};
        const auto size=product(bounds,bytes);
        if (!size) return {};
        auto array=std::make_shared<Array>(vm);
        array->type=type;
        array->bounds=std::move(bounds);
        array->bytes=*size;
        const auto rank=Short(array->bounds.size());
        const auto base=vm.allocate(16+sizeof(Header)+sizeof(Bound)*rank,true);
        if (!base) return {};
        array->descriptor=base+16;
        auto& header=array->header;
        header={rank,Short(has_vartype|features(type)|(vector?fixed:0)),bytes,0,0,vm.allocate(*size,true)};
        if (!header.data) return {};
        m.write(array->descriptor-4,Word(type));
        m.write(array->descriptor,header);
        for (unsigned n=0;n<rank;++n)
            m.write(array->descriptor+sizeof(Header)+n*sizeof(Bound),array->bounds[rank-1-n]);
        return array;
    }

    static Value element(Memory& m,Short type,Va address) {
        return type==12 ? m.read<Value>(address) : Value{type,{},m.read<Va>(address)};
    }

    Word clear_range(Call& c,Array& array,Va first,Va end) {
        const auto width=array.header.width;
        const auto base=array.header.data;
        // A locked child must leave the parent and its earlier siblings intact.
        if (array.type==12) {
            for (Va at=first;at<end;at+=width) {
                const auto value=c.memory.read<Value>(base+at);
                if (!Automation::valid(value.type)) return 0x80020008;
                if ((value.type&0x6000)==0x2000 && value.payload &&
                    c.memory.read<Word>(value.payload+offsetof(Header,locks))) return locked;
            }
        }
        for (Va at=first;at<end;at+=width) {
            if (const auto hr=owner.clear(c,base+at,array.type)) return hr;
        }
        return 0;
    }

    Word destroy(Call& c,Va address) {
        if (!address) return 0;
        std::unique_lock lock(mutex);
        const auto it=objects.find(address);
        if (it==objects.end() || !it->second->valid(c.memory)) return invalid;
        const auto array=it->second;
        if (array->busy || array->header.locks) return locked;
        if (features(array->type)) {
            Borrow pin(lock,*array,c.memory);
            if (const auto hr=clear_range(c,*array,0,array->bytes)) return hr;
        }
        objects.erase(it);
        return 0;
    }

    // SafeArrayDestroyData frees the elements and keeps the descriptor;
    // SafeArrayAllocData gives such a descriptor zeroed data again.
    Word data_lifetime(Call& c,Va address,bool allocate) {
        if (!address) return invalid;
        std::unique_lock lock(mutex);
        const auto it=objects.find(address);
        if (it==objects.end() || !it->second->valid(c.memory)) return invalid;
        const auto array=it->second;
        if (array->busy || array->header.locks) return locked;
        auto& h=array->header;
        if (allocate) {
            if (h.data) return 0;
            const auto size=product(array->bounds,h.width);
            if (!size) return invalid;
            const auto data=vm.allocate(*size,true);
            if (!data) return no_memory;
            c.memory.write<Va>(array->descriptor+offsetof(Header,data),data);
            h.data=data;
            array->bytes=*size;
            return 0;
        }
        if (!h.data) return 0;
        if (features(array->type)) {
            Borrow pin(lock,*array,c.memory);
            if (const auto hr=clear_range(c,*array,0,array->bytes)) return hr;
        }
        c.memory.write<Va>(array->descriptor+offsetof(Header,data),0);
        vm.release(h.data);
        h.data=0;
        array->bytes=0;
        return 0;
    }

    Word copy(Call& c,Va source,Va& out) {
        auto& m=c.memory;
        out=0;
        if (!source) return 0;
        std::unique_lock lock(mutex);
        const auto it=objects.find(source);
        if (it==objects.end() || !it->second->valid(m)) return invalid;
        const auto array=it->second;
        if (array->busy) return locked;
        const auto& h=array->header;
        const auto result=create(m,array->type,array->bounds,h.features&fixed);
        if (!result) return no_memory;
        if (features(array->type)) {
            Borrow pin(lock,*array,m);
            Va position{};
            try {
                for (;position<array->bytes;position+=h.width) {
                    const auto value=element(m,array->type,h.data+position);
                    const auto hr=owner.assign(c,result->header.data+position,value,array->type,false);
                    if (hr) {
                        clear_range(c,*result,0,position);
                        return hr;
                    }
                }
            } catch (...) {
                try { clear_range(c,*result,0,position); } catch (...) { /* Preserve original fault. */ }
                throw;
            }
        } else transfer(m,result->header.data,h.data,array->bytes);
        try { objects.emplace(result->descriptor,result); }
        catch (...) {
            lock.unlock();
            if (features(array->type)) clear_range(c,*result,0,result->bytes);
            throw;
        }
        out=result->descriptor;
        return 0;
    }

    Va invoke(std::string_view name,Call& c) {
        auto& m=c.memory;
        const auto address=c.arg(0);
        if (name=="SafeArrayDestroy") return destroy(c,address);
        if (name=="SafeArrayDestroyData" || name=="SafeArrayAllocData")
            return data_lifetime(c,address,name=="SafeArrayAllocData");
        if (name=="SafeArrayCopy") {
            const auto out=c.arg(1);
            if (!out) return invalid;
            m.write<Va>(out,0);
            Va result{};
            if (const auto hr=copy(c,address,result)) return hr;
            try { m.write(out,result); }
            catch (...) { destroy(c,result); throw; }
            return 0;
        }
        std::unique_lock lock(mutex);
        if (name=="SafeArrayCreate" || name=="SafeArrayCreateVector") {
            const bool vector=name=="SafeArrayCreateVector";
            std::vector<Bound> bounds;
            if (vector) bounds.push_back({Word(c.arg(2)),Long(c.arg(1))});
            else {
                const auto rank=Word(c.arg(1));
                if (!rank || rank>UINT16_MAX || !c.arg(2)) return 0;
                bounds.resize(rank);
                m.read(c.arg(2),bounds.data(),sizeof(Bound)*rank);
            }
            const auto array=create(m,Short(address),std::move(bounds),vector);
            if (!array) return 0;
            objects.emplace(array->descriptor,array);
            return array->descriptor;
        }
        const auto it=objects.find(address);
        if (it==objects.end() || !it->second->valid(m))
            return name=="SafeArrayGetDim" || name=="SafeArrayGetElemsize" ? 0u : invalid;
        const auto array=it->second;
        auto& h=array->header;
        if (name=="SafeArrayGetDim") return h.dimensions;
        if (name=="SafeArrayGetElemsize") return h.width;
        if (name=="SafeArrayGetVartype") {
            if (!c.arg(1)) return invalid;
            m.write(c.arg(1),array->type);
            return 0;
        }
        if (name=="SafeArrayGetLBound" || name=="SafeArrayGetUBound") {
            const auto dimension=Word(c.arg(1));
            if (!dimension || dimension>h.dimensions) return bad_index;
            if (!c.arg(2)) return invalid;
            const auto& bound=array->bounds[dimension-1];
            m.write(c.arg(2),name=="SafeArrayGetLBound" ? bound.lower : Long(bound.upper()));
            return 0;
        }
        if (array->busy) return locked;
        if (name=="SafeArrayLock" || name=="SafeArrayAccessData") {
            const bool access=name=="SafeArrayAccessData";
            if (h.locks==UINT32_MAX) return unexpected;
            if (access) {
                if (!c.arg(1)) return invalid;
                m.check_write(c.arg(1),sizeof(Va));
            }
            array->set_locks(m,h.locks+1);
            try { if (access) m.write(c.arg(1),h.data); }
            catch (...) { array->set_locks(m,h.locks-1); throw; }
            return 0;
        }
        if (name=="SafeArrayUnlock" || name=="SafeArrayUnaccessData") {
            if (!h.locks) return unexpected;
            array->set_locks(m,h.locks-1);
            return 0;
        }
        if (name=="SafeArrayRedim") {
            if (!c.arg(1)) return invalid;
            return array->redim(m,m.read<Bound>(c.arg(1)),[&](Va first) -> Word {
                if (!features(array->type)) return 0;
                Borrow pin(lock,*array,m);
                return clear_range(c,*array,first,array->bytes);
            });
        }
        const auto indices=c.arg(1), value=c.arg(2);
        const bool put=name=="SafeArrayPutElement";
        const bool pointer=features(array->type) && array->type!=12;
        if (!indices || (!value && !(put && pointer))) return invalid;
        const auto slot=array->element(m,indices);
        if (!slot) return bad_index;
        if (name=="SafeArrayPtrOfIndex") m.write(value,slot);
        else if (features(array->type)) {
            Borrow pin(lock,*array,m);
            const auto input=put && pointer ? Value{array->type,{},value} :
                             element(m,array->type,put ? value : slot);
            return owner.assign(c,put ? slot : value,input,array->type,put);
        } else if (name=="SafeArrayGetElement") transfer(m,value,slot,h.width);
        else if (put) transfer(m,slot,value,h.width);
        else return invalid;
        return 0;
    }
};

Automation::Automation(VirtualMemory& vm) : vm_(vm), arrays_(std::make_unique<Arrays>(*this)) {}
Automation::~Automation() = default;

unsigned Automation::copy_array(Call& c,Va source,Va& out) {
    return arrays_->copy(c,source,out);
}

unsigned Automation::destroy_array(Call& c,Va source) {
    return arrays_->destroy(c,source);
}

Va Automation::array_api(std::string_view name,Call& c) {
    const bool pointer=name=="SafeArrayCreate" || name=="SafeArrayCreateVector" ||
                       name=="SafeArrayGetDim" || name=="SafeArrayGetElemsize";
    try { return arrays_->invoke(name,c); }
    catch (const MemoryFault&) { return pointer ? 0u : invalid; }
    catch (const std::bad_alloc&) { return pointer ? 0u : no_memory; }
}

} // namespace transmute::win64
