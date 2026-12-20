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

Word width(Short type) {
    switch (type) {
    case 16: case 17: return 1; // I1, UI1
    case 2: case 11: case 18: return 2; // I2, BOOL, UI2
    case 3: case 4: case 10: case 19: case 22: case 23: return 4;
    case 5: case 6: case 7: case 20: case 21: return 8;
    case 14: return 16; // DECIMAL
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
    Header header{};
    std::vector<Bound> bounds;
    explicit Array(VirtualMemory& vm) : vm(vm) {}
    ~Array() {
        if (header.data) vm.release(header.data);
        if (descriptor) vm.release(descriptor-16);
    }

    bool valid(Memory& m) const {
        if (m.read<Header>(descriptor)!=header ||
            vm.allocation_size(header.data)!=bytes ||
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
    Word redim(Memory& m,Bound shape) {
        if (header.locks) return locked;
        if (header.features&fixed) return invalid;
        auto next=bounds;
        next.back()=shape;
        const auto size=product(next,header.width);
        if (!size) return invalid;
        Block data{vm,vm.allocate(*size,true)};
        if (!data.address) return no_memory;
        transfer(m,data.address,header.data,std::min(bytes,*size));
        struct Change { Va data; Bound bound; };
        m.write(descriptor+offsetof(Header,data),Change{data.address,shape});
        std::swap(header.data,data.address);
        bytes=*size;
        bounds=std::move(next);
        return 0;
    }
};
} // namespace

struct Automation::Arrays {
    VirtualMemory& vm;
    std::mutex mutex;
    std::map<Va,std::shared_ptr<Array>> objects;

    explicit Arrays(VirtualMemory& vm) : vm(vm) {}
    std::shared_ptr<Array> create(Memory& m,Short type,std::vector<Bound> bounds,bool vector) {
        const auto bytes=width(type);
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
        header={rank,Short(has_vartype|(vector?fixed:0)),bytes,0,0,vm.allocate(*size,true)};
        if (!header.data) return {};
        m.write(array->descriptor-4,Word(type));
        m.write(array->descriptor,header);
        for (unsigned n=0;n<rank;++n)
            m.write(array->descriptor+sizeof(Header)+n*sizeof(Bound),array->bounds[rank-1-n]);
        return array;
    }

    Va invoke(std::string_view name,Call& c) {
        auto& m=c.memory;
        const auto address=c.arg(0);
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
        if (name=="SafeArrayCopy") {
            if (!c.arg(1)) return invalid;
            m.write<Va>(c.arg(1),0);
            if (!address) return 0;
        }
        if (!address && name=="SafeArrayDestroy") return 0;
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
        if (name=="SafeArrayDestroy") {
            if (h.locks) return locked;
            objects.erase(it);
            return 0;
        }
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
            return array->redim(m,m.read<Bound>(c.arg(1)));
        }
        if (name=="SafeArrayCopy") {
            const auto result=create(m,array->type,array->bounds,h.features&fixed);
            if (!result) return no_memory;
            transfer(m,result->header.data,h.data,array->bytes);
            objects.emplace(result->descriptor,result);
            try { m.write(c.arg(1),result->descriptor); }
            catch (...) { objects.erase(result->descriptor); throw; }
            return 0;
        }
        if (!c.arg(1) || !c.arg(2)) return invalid;
        const auto element=array->element(m,c.arg(1));
        if (!element) return bad_index;
        if (name=="SafeArrayPtrOfIndex") m.write(c.arg(2),element);
        else if (name=="SafeArrayGetElement") transfer(m,c.arg(2),element,h.width);
        else if (name=="SafeArrayPutElement") transfer(m,element,c.arg(2),h.width);
        else return invalid;
        return 0;
    }
};

Automation::Automation(VirtualMemory& vm) : vm_(vm), arrays_(std::make_unique<Arrays>(vm)) {}
Automation::~Automation() = default;

Va Automation::array_api(std::string_view name,Call& c) {
    const bool pointer=name=="SafeArrayCreate" || name=="SafeArrayCreateVector" ||
                       name=="SafeArrayGetDim" || name=="SafeArrayGetElemsize";
    try { return arrays_->invoke(name,c); }
    catch (const MemoryFault&) { return pointer ? 0u : invalid; }
    catch (const std::bad_alloc&) { return pointer ? 0u : no_memory; }
}

} // namespace transmute::win64
