#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Short = std::uint16_t;
using Word = std::uint32_t;
using Long = std::int32_t;
constexpr Word invalid=0x80070057, bad_index=0x8002000b, locked=0x8002000d;
constexpr Word no_memory=0x8007000e, unexpected=0x8000ffff, bad_type=0x80020008;
// FADF_* feature flags.
constexpr Short fadf_automatic=0x1, fadf_fixed_storage=0x2, fadf_embedded=0x4, fadf_fixed=0x10, fadf_record=0x20, fadf_has_iid=0x40,
                fadf_has_vartype=0x80, fadf_bstr=0x100, fadf_unknown=0x200, fadf_dispatch=0x400, fadf_variant=0x800;
constexpr Short fadf_not_owned=fadf_automatic|fadf_fixed_storage|fadf_embedded;
constexpr Short vt_record=36;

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
};
static_assert(sizeof(Bound)==8 && sizeof(Header)==24 && offsetof(Header,data)==16);
constexpr Va locks_at=offsetof(Header,locks), data_at=offsetof(Header,data);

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

constexpr std::array<std::uint8_t,16> ole_iid(std::uint8_t first) {
    return {first,0x00,0x02,0x00,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
}
constexpr std::array<std::uint8_t,16> iid_unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
} // namespace

// https://learn.microsoft.com/windows/win32/api/oaidl/ns-oaidl-safearray
// https://learn.microsoft.com/openspecs/windows_protocols/ms-oaut/2e87a537-9305-41c6-a88b-b79809b3703a
// The guest descriptor is the array: callers may build one themselves
// (FADF_AUTO, FADF_STATIC) or fill one from SafeArrayAllocDescriptor. The
// 16 bytes before it hold the VARTYPE (at -4), the IRecordInfo (at -8) or
// the interface IID (at -16). The Win64 descriptor stores bounds in reverse
// API order, and the first API index changes fastest in pvData.
struct Automation::Arrays {
    Automation& owner;
    VirtualMemory& vm;
    explicit Arrays(Automation& owner) : owner(owner), vm(owner.vm_) {}

    struct View {
        Va address{};
        Header header{};
        std::vector<Bound> bounds; // API order
    };
    static View load(Memory& m,Va address) {
        View v;
        v.address=address;
        v.header=m.read<Header>(address);
        v.bounds.resize(v.header.dimensions);
        for (unsigned n=0;n<v.header.dimensions;++n)
            v.bounds[v.header.dimensions-1-n]=m.read<Bound>(address+sizeof(Header)+n*sizeof(Bound));
        return v;
    }
    static Short element_type(Short features) {
        if (features&fadf_variant) return 12;
        if (features&fadf_bstr) return 8;
        if (features&fadf_dispatch) return 9;
        if (features&fadf_unknown) return 13;
        if (features&fadf_record) return vt_record;
        return 0;
    }
    static Short features_of(Short type) {
        switch (type) {
        case 8: return fadf_bstr|fadf_has_vartype;
        case 13: return fadf_unknown|fadf_has_iid;
        case 9: return fadf_dispatch|fadf_has_iid;
        case 12: return fadf_variant|fadf_has_vartype;
        case vt_record: return fadf_record;
        default: return fadf_has_vartype;
        }
    }
    static Word width_of(Short type) {
        if (type==vt_record) return 0;
        if (type==22 || type==23 || type==10) return 4;
        if (type==37 || type==38) return 8; // INT_PTR, UINT_PTR
        return Automation::width(type);
    }
    Va record_info(Memory& m,const View& v) const { return v.header.features&fadf_record ? m.read<Va>(v.address-8) : 0; }
    static Va slot(Memory& m,Va self,unsigned index) {
        const auto table=m.read<Va>(self);
        return table ? m.read<Va>(table+8*index) : 0;
    }
    Va call(Call& c,Va self,unsigned index,std::initializer_list<Va> rest={}) {
        const auto target=slot(c.memory,self,index);
        if (!target) return invalid;
        std::vector<Va> args{self};
        args.insert(args.end(),rest);
        return c.callback(target,args);
    }

    // Clear a range of elements, by element type.
    Word clear_range(Call& c,const View& v,Va first,Va end) {
        const auto type=element_type(v.header.features);
        const auto width=v.header.width;
        if (!type || !v.header.data || !width) return 0;
        if (type==12) {
            for (Va at=first;at<end;at+=width) {
                const auto value=c.memory.read<Value>(v.header.data+at);
                if (!Automation::valid(value.type)) return bad_type;
                if ((value.type&0x6000)==0x2000 && value.payload &&
                    c.memory.read<Word>(value.payload+locks_at)) return locked;
            }
        }
        const auto info=record_info(c.memory,v);
        for (Va at=first;at<end;at+=width) {
            if (type==vt_record) {
                if (info) call(c,info,4,{v.header.data+at}); // IRecordInfo::RecordClear
            } else if (const auto hr=owner.clear(c,v.header.data+at,type)) return hr;
        }
        return 0;
    }
    // Copy one element into zeroed or cleared storage.
    Word copy_element(Call& c,Short type,Va info,Va to,Va from,Word width) {
        auto& m=c.memory;
        if (!type) { transfer(m,to,from,width); return 0; }
        if (type==vt_record) {
            if (!info) return invalid;
            return Word(call(c,info,5,{from,to})); // IRecordInfo::RecordCopy
        }
        const auto value=type==12 ? m.read<Value>(from) : Value{type,{},m.read<Va>(from)};
        return owner.assign(c,to,value,type,false);
    }

    Va allocate_descriptor(Memory& m,Word dimensions) {
        const auto base=vm.allocate(16+sizeof(Header)+sizeof(Bound)*dimensions,true);
        if (!base) return 0;
        m.write<Short>(base+16,Short(dimensions));
        return base+16;
    }
    void free_descriptor(Va address) {
        if (vm.allocation_size(address-16)) vm.release(address-16);
    }

    // SafeArrayAllocDescriptorEx and the descriptor part of SafeArrayCreateEx.
    Word describe(Call& c,Short type,Word dimensions,Va extra,Va& out,bool strict=true) {
        auto& m=c.memory;
        out=0;
        if (!dimensions || dimensions>UINT16_MAX) return invalid;
        const auto features=features_of(type);
        Word width=width_of(type);
        // SafeArrayAllocDescriptorEx describes any VARTYPE; creation needs a size.
        if (strict && type!=vt_record && !width) return bad_type;
        if (type==vt_record && extra) {
            const auto size_out=vm.allocate(8,true);
            if (!size_out) return no_memory;
            const auto hr=call(c,extra,8,{size_out}); // IRecordInfo::GetSize
            width=m.read<Word>(size_out);
            vm.release(size_out);
            if (hr) return Word(hr);
        }
        const auto address=allocate_descriptor(m,dimensions);
        if (!address) return no_memory;
        m.write<Short>(address+2,features);
        m.write<Word>(address+4,width);
        if (features&fadf_has_vartype) m.write<Word>(address-4,type);
        if (features&fadf_has_iid) {
            const auto iid=extra ? m.read<std::array<std::uint8_t,16>>(extra) :
                                   (type==9 ? ole_iid(0) : iid_unknown);
            m.write(address-16,iid);
        }
        if (type==vt_record && extra) {
            m.write<Va>(address-8,extra);
            call(c,extra,1); // AddRef
        }
        out=address;
        return 0;
    }
    Word allocate_data(Memory& m,Va address) {
        auto v=load(m,address);
        const auto size=product(v.bounds,v.header.width);
        if (!size) return invalid;
        const auto data=vm.allocate(std::max<Va>(*size,1),true);
        if (!data) return no_memory;
        m.write<Va>(address+data_at,data);
        return 0;
    }
    Va create(Call& c,Short type,const std::vector<Bound>& bounds,Va extra,bool vector) {
        auto& m=c.memory;
        if (type==vt_record && !extra) return 0;
        if (!product(bounds,std::max<Word>(1,width_of(type)))) return 0;
        Va address{};
        if (describe(c,type,Word(bounds.size()),extra,address)) return 0;
        for (std::size_t n=0;n<bounds.size();++n)
            m.write(address+sizeof(Header)+n*sizeof(Bound),bounds[bounds.size()-1-n]);
        if (vector) m.write<Short>(address+2,Short(m.read<Short>(address+2)|fadf_fixed));
        if (allocate_data(m,address)) {
            free_descriptor(address);
            return 0;
        }
        return address;
    }

    Word destroy_data(Call& c,Va address) {
        if (!address) return invalid;
        auto v=load(c.memory,address);
        if (v.header.locks) return locked;
        if (!v.header.data) return 0;
        const auto size=product(v.bounds,v.header.width).value_or(0);
        if (const auto hr=clear_range(c,v,0,size)) return hr;
        if (!(v.header.features&fadf_not_owned)) {
            if (vm.allocation_size(v.header.data)) vm.release(v.header.data);
            c.memory.write<Va>(address+data_at,0);
        } else {
            // Static storage stays, zeroed like freshly cleared elements.
            std::vector<std::uint8_t> zero(std::min<Va>(size,1<<20));
            for (Va at=0;at<size;at+=zero.size())
                c.memory.write(v.header.data+at,zero.data(),std::min<Va>(zero.size(),size-at));
        }
        return 0;
    }
    Word destroy_descriptor(Call& c,Va address) {
        if (!address) return invalid;
        auto v=load(c.memory,address);
        if (v.header.locks) return locked;
        if (const auto info=record_info(c.memory,v)) {
            c.memory.write<Va>(address-8,0);
            call(c,info,2); // Release
        }
        if (!(v.header.features&fadf_not_owned)) free_descriptor(address);
        return 0;
    }
    Word destroy(Call& c,Va address) {
        if (!address) return 0;
        auto v=load(c.memory,address);
        if (!v.header.dimensions) return invalid;
        if (v.header.locks) return locked;
        if (const auto hr=destroy_data(c,address)) return hr;
        return destroy_descriptor(c,address);
    }

    Word copy_data(Call& c,const View& from,const View& to) {
        const auto size=product(from.bounds,from.header.width);
        if (!size) return invalid;
        const auto type=element_type(from.header.features);
        if (!type) {
            transfer(c.memory,to.header.data,from.header.data,*size);
            return 0;
        }
        const auto info=record_info(c.memory,from);
        for (Va at=0;at<*size;at+=from.header.width) {
            if (const auto hr=copy_element(c,type,info,to.header.data+at,from.header.data+at,from.header.width)) {
                clear_range(c,to,0,at);
                return hr;
            }
        }
        return 0;
    }

    Word copy(Call& c,Va source,Va& out) {
        auto& m=c.memory;
        out=0;
        if (!source) return 0;
        const auto v=load(m,source);
        const auto address=allocate_descriptor(m,v.header.dimensions);
        if (!address) return no_memory;
        std::array<std::uint8_t,16> prefix;
        m.read(source-16,prefix.data(),16);
        m.write(address-16,prefix.data(),16);
        m.write<Short>(address+2,Short(v.header.features&~(fadf_not_owned|fadf_fixed)));
        m.write<Word>(address+4,v.header.width);
        for (unsigned n=0;n<v.header.dimensions;++n)
            m.write(address+sizeof(Header)+n*sizeof(Bound),m.read<Bound>(source+sizeof(Header)+n*sizeof(Bound)));
        if (const auto info=record_info(m,v)) call(c,info,1);
        if (v.header.data) {
            if (const auto hr=allocate_data(m,address)) { destroy_descriptor(c,address); return hr; }
            const auto copy=load(m,address);
            if (const auto hr=copy_data(c,v,copy)) { destroy(c,address); return hr; }
        }
        out=address;
        return 0;
    }

    static Va element(Memory& m,const View& v,Va indices) {
        Va offset=0, stride=v.header.width;
        for (const auto& bound : v.bounds) {
            const auto index=m.read<Long>(indices);
            if (index<bound.lower || index>bound.upper()) return 0;
            offset+=(std::int64_t(index)-bound.lower)*stride;
            stride*=bound.count;
            indices+=sizeof(Long);
        }
        return v.header.data+offset;
    }

    struct Pin {
        Memory& m;
        Va address;
        Pin(Memory& memory,Va a) : m(memory),address(a) { m.write<Word>(address+locks_at,m.read<Word>(address+locks_at)+1); }
        ~Pin() {
            try { m.write<Word>(address+locks_at,m.read<Word>(address+locks_at)-1); }
            catch (const MemoryFault&) { /* A callback revoked the descriptor. */ }
        }
    };

    Va invoke(std::string_view name,Call& c) {
        auto& m=c.memory;
        const auto address=c.arg(0);
        if (name=="SafeArrayCreate" || name=="SafeArrayCreateEx") {
            const auto rank=Word(c.arg(1));
            if (!rank || rank>UINT16_MAX || !c.arg(2)) return 0;
            std::vector<Bound> bounds(rank);
            m.read(c.arg(2),bounds.data(),sizeof(Bound)*rank);
            return create(c,Short(address),bounds,name=="SafeArrayCreateEx" ? c.arg(3) : 0,false);
        }
        if (name=="SafeArrayCreateVector" || name=="SafeArrayCreateVectorEx")
            return create(c,Short(address),{{Word(c.arg(2)),Long(c.arg(1))}},
                          name=="SafeArrayCreateVectorEx" ? c.arg(3) : 0,true);
        if (name=="SafeArrayAllocDescriptor" || name=="SafeArrayAllocDescriptorEx") {
            const bool ex=name=="SafeArrayAllocDescriptorEx";
            const auto dimensions=Word(c.arg(ex ? 1 : 0));
            const auto out=c.arg(ex ? 2 : 1);
            if (!out || !dimensions || dimensions>UINT16_MAX) return invalid;
            if (!ex) {
                const auto descriptor=allocate_descriptor(m,dimensions);
                if (!descriptor) return no_memory;
                m.write<Va>(out,descriptor);
                return 0;
            }
            Va descriptor{};
            if (const auto hr=describe(c,Short(address),dimensions,0,descriptor,false)) return hr;
            m.write<Va>(out,descriptor);
            return 0;
        }
        if (name=="SafeArrayGetDim") return address ? m.read<Short>(address) : 0;
        if (name=="SafeArrayGetElemsize") return address ? m.read<Word>(address+4) : 0;
        if (name=="SafeArrayDestroy") return destroy(c,address);
        if (name=="SafeArrayDestroyData") return destroy_data(c,address);
        if (name=="SafeArrayDestroyDescriptor") return destroy_descriptor(c,address);
        if (name=="SafeArrayCopy") {
            const auto out=c.arg(1);
            if (!out) return invalid;
            m.write<Va>(out,0);
            Va result{};
            if (const auto hr=copy(c,address,result)) return hr;
            m.write(out,result);
            return 0;
        }
        if (!address) return invalid;
        auto v=load(m,address);
        auto& h=v.header;
        if (!h.dimensions) return invalid; // not a descriptor
        if (name=="SafeArrayAllocData") {
            if (!h.dimensions) return invalid;
            return allocate_data(m,address);
        }
        if (name=="SafeArrayCopyData") {
            const auto target=c.arg(1);
            if (!target) return invalid;
            auto to=load(m,target);
            if (to.bounds!=v.bounds || to.header.width!=h.width || !to.header.data || !h.data) return invalid;
            const auto size=product(v.bounds,h.width).value_or(0);
            if (const auto hr=clear_range(c,to,0,size)) return hr;
            return copy_data(c,v,to);
        }
        if (name=="SafeArrayGetVartype") {
            const auto out=c.arg(1);
            if (!out) return invalid;
            Short type;
            if (h.features&fadf_has_vartype) type=Short(m.read<Word>(address-4));
            else if (h.features&fadf_record) type=vt_record;
            else if (h.features&fadf_dispatch) type=9;
            else if (h.features&(fadf_unknown|fadf_has_iid)) type=13;
            else if (h.features&fadf_variant) type=12;
            else if (h.features&fadf_bstr) type=8;
            else return invalid;
            m.write(out,type);
            return 0;
        }
        if (name=="SafeArraySetIID" || name=="SafeArrayGetIID") {
            if (!c.arg(1) || !(h.features&fadf_has_iid)) return invalid;
            std::array<std::uint8_t,16> iid;
            if (name=="SafeArraySetIID") { m.read(c.arg(1),iid.data(),16); m.write(address-16,iid.data(),16); }
            else { m.read(address-16,iid.data(),16); m.write(c.arg(1),iid.data(),16); }
            return 0;
        }
        if (name=="SafeArraySetRecordInfo") {
            if (!(h.features&fadf_record)) return invalid;
            const auto next=c.arg(1),previous=m.read<Va>(address-8);
            if (next) call(c,next,1);
            m.write<Va>(address-8,next);
            if (previous) call(c,previous,2);
            return 0;
        }
        if (name=="SafeArrayGetRecordInfo") {
            if (!c.arg(1)) return invalid;
            if (!(h.features&fadf_record)) return invalid;
            const auto info=m.read<Va>(address-8);
            if (info) call(c,info,1);
            m.write<Va>(c.arg(1),info);
            return 0;
        }
        if (name=="SafeArrayGetLBound" || name=="SafeArrayGetUBound") {
            const auto dimension=Word(c.arg(1));
            if (!dimension || dimension>h.dimensions) return bad_index;
            if (!c.arg(2)) return invalid;
            const auto& bound=v.bounds[dimension-1];
            m.write(c.arg(2),name=="SafeArrayGetLBound" ? bound.lower : Long(bound.upper()));
            return 0;
        }
        if (name=="SafeArrayLock" || name=="SafeArrayAccessData" || name=="SafeArrayAddRef") {
            const auto out=name=="SafeArrayLock" ? 0 : c.arg(1);
            if (name!="SafeArrayLock" && !out) return invalid;
            if (h.locks>=0xffff) return unexpected;
            if (out) m.check_write(out,sizeof(Va));
            m.write<Word>(address+locks_at,h.locks+1);
            if (out) m.write(out,h.data);
            return 0;
        }
        if (name=="SafeArrayUnlock" || name=="SafeArrayUnaccessData" || name=="SafeArrayReleaseData") {
            if (!h.locks) return unexpected;
            m.write<Word>(address+locks_at,h.locks-1);
            return 0;
        }
        if (name=="SafeArrayReleaseDescriptor") return 0;
        if (name=="SafeArrayRedim") {
            if (!c.arg(1) || !h.dimensions) return invalid;
            if (h.locks) return locked;
            if (h.features&fadf_fixed) return invalid;
            const auto shape=m.read<Bound>(c.arg(1));
            auto next=v.bounds;
            next.back()=shape;
            const auto old_size=product(v.bounds,h.width).value_or(0);
            const auto size=product(next,h.width);
            if (!size) return invalid;
            if (*size<old_size) {
                Pin pin(m,address);
                if (const auto hr=clear_range(c,v,*size,old_size)) return hr;
            }
            Va data=h.data;
            if (*size!=old_size || !data) {
                data=vm.allocate(std::max<Va>(*size,1),true);
                if (!data) return no_memory;
                if (h.data) transfer(m,data,h.data,std::min(old_size,*size));
                if (h.data && !(h.features&fadf_not_owned) && vm.allocation_size(h.data)) vm.release(h.data);
            }
            m.write<Va>(address+data_at,data);
            m.write(address+sizeof(Header),shape); // the last API dimension is stored first
            return 0;
        }
        const auto indices=c.arg(1), value=c.arg(2);
        if (!indices) return invalid;
        if (!h.data) return invalid;
        const auto slot_address=element(m,v,indices);
        if (!slot_address) return bad_index;
        if (name=="SafeArrayPtrOfIndex") {
            if (!value) return invalid;
            m.write(value,slot_address);
            return 0;
        }
        const auto type=element_type(h.features);
        const bool put=name=="SafeArrayPutElement";
        const bool by_value=type==8 || type==9 || type==13;
        if (!value && !(put && by_value)) return invalid;
        if (h.locks>=0xffff) return unexpected;
        Pin pin(m,address);
        if (!type) {
            if (put) transfer(m,slot_address,value,h.width);
            else transfer(m,value,slot_address,h.width);
            return 0;
        }
        if (type==vt_record) {
            const auto info=record_info(m,v);
            if (!info) return invalid;
            if (put) call(c,info,4,{slot_address});
            return Word(call(c,info,5,put ? std::initializer_list<Va>{value,slot_address}
                                          : std::initializer_list<Va>{slot_address,value}));
        }
        if (put) {
            const auto input=by_value ? Value{type,{},value} : m.read<Value>(value);
            return owner.assign(c,slot_address,input,type,true);
        }
        const auto input=type==12 ? m.read<Value>(slot_address) : Value{type,{},m.read<Va>(slot_address)};
        return owner.assign(c,value,input,type,false);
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
                       name=="SafeArrayCreateEx" || name=="SafeArrayCreateVectorEx" ||
                       name=="SafeArrayGetDim" || name=="SafeArrayGetElemsize";
    try { return arrays_->invoke(name,c); }
    catch (const MemoryFault&) { return pointer ? 0u : invalid; }
    catch (const std::bad_alloc&) { return pointer ? 0u : no_memory; }
}

} // namespace transmute::win64
