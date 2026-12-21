#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>

namespace transmute::win64 {
namespace {
constexpr unsigned invalid=0x80070057, bad_type=0x80020008, no_memory=0x8007000e;
constexpr std::uint16_t byref=0x4000, array=0x2000, variant=12;

unsigned reference(Call& c,Va self,unsigned slot) {
    const auto table=c.memory.read<Va>(self);
    if (!table) return invalid;
    const auto target=c.memory.read<Va>(table+slot*sizeof(Va));
    if (!target) return invalid;
    c.callback(target,std::array{self});
    return 0;
}
} // namespace

bool Automation::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "SysAllocString","SysAllocStringLen","SysAllocStringByteLen","SysFreeString",
        "SysReAllocString","SysReAllocStringLen",
        "SysStringLen","SysStringByteLen","VariantInit","VariantCopy","VariantCopyInd","VariantClear","PropVariantClear",
        "PropVariantCopy","FreePropVariantArray",
        "VariantChangeType","VariantChangeTypeEx","DispGetParam","DispGetIDsOfNames","DispInvoke",
        "CreateDispTypeInfo","CreateStdDispatch","CreateErrorInfo","SetErrorInfo","GetErrorInfo",
        "SafeArrayCreate","SafeArrayCreateVector","SafeArrayDestroy","SafeArrayGetDim",
        "SafeArrayGetElemsize","SafeArrayGetLBound","SafeArrayGetUBound","SafeArrayGetVartype",
        "SafeArrayAccessData","SafeArrayUnaccessData","SafeArrayLock","SafeArrayUnlock",
        "SafeArrayGetElement","SafeArrayPutElement","SafeArrayPtrOfIndex","SafeArrayCopy","SafeArrayRedim","SafeArrayDestroyData","SafeArrayAllocData",
        "SafeArrayAllocDescriptor","SafeArrayAllocDescriptorEx","SafeArrayDestroyDescriptor","SafeArrayCreateEx",
        "SafeArrayCreateVectorEx","SafeArrayCopyData","SafeArraySetIID","SafeArrayGetIID","SafeArraySetRecordInfo",
        "SafeArrayGetRecordInfo","SafeArrayAddRef","SafeArrayReleaseData","SafeArrayReleaseDescriptor"
    };
    return std::ranges::find(api,name)!=std::end(api) || variant_supports(name) || typelib_supports(name);
}

unsigned Automation::width(std::uint16_t type) {
    switch (type) {
    case 16: case 17: return 1; // I1, UI1
    case 2: case 11: case 18: return 2; // I2, BOOL, UI2
    case 3: case 4: case 10: case 19: case 22: case 23: return 4;
    case 5: case 6: case 7: case 8: case 9: case 13: case 20: case 21: return 8;
    case 14: return 16; // DECIMAL
    case 12: return sizeof(Value);
    default: return 0;
    }
}

bool Automation::valid(std::uint16_t type,bool property) {
    if (type<=1 || (property && type==64)) return true;
    if (type==variant) return false; // VT_VARIANT needs an array or by-reference wrapper
    return width(type&~(byref|array))!=0;
}

Va Automation::alloc_string(Memory& memory,Va source,Va bytes) {
    if (bytes>UINT32_MAX-10) return 0;
    // The pointer addresses the data. A 32-bit byte count precedes it,
    // followed by exactly the requested payload and a 16-bit terminator.
    const auto base=vm_.allocate(bytes+10,true);
    if (!base) return 0;
    try {
        memory.write<unsigned>(base+4,bytes);
        std::array<std::uint8_t,4096> data;
        for (Va i=0;source && i<bytes;i+=data.size()) {
            const auto chunk=std::min<Va>(bytes-i,data.size());
            memory.read(source+i,data.data(),chunk);
            memory.write(base+8+i,data.data(),chunk);
        }
    } catch (...) {
        vm_.release(base);
        throw;
    }
    return base+8;
}

bool Automation::free_string(Memory& memory,Va address) {
    if (!address) return true;
    const auto bytes=vm_.allocation_size(address-8);
    return bytes!=UINT64_MAX && bytes>=10 && bytes-10==memory.read<unsigned>(address-4) &&
           vm_.release(address-8);
}

// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-variantcopy
// Only by-value payloads transfer ownership. Arrays of VARIANT share this
// same logic with ordinary VariantCopy and VariantCopyInd arguments.
unsigned Automation::duplicate(Call& c,Value& value) {
    if (!valid(value.type)) return bad_type;
    if ((value.type&byref) || !value.payload) return 0;
    if (value.type&array) return copy_array(c,value.payload,value.payload);
    if (value.type==8) {
        value.payload=alloc_string(c.memory,value.payload,c.memory.read<unsigned>(value.payload-4));
        if (!value.payload) return no_memory;
    } else if (value.type==9 || value.type==13) return reference(c,value.payload,1);
    return 0;
}

unsigned Automation::release(Call& c,const Value& value) {
    if ((value.type&byref) || !value.payload) return 0;
    if (value.type&array) return destroy_array(c,value.payload);
    if (value.type==8 && !free_string(c.memory,value.payload)) return invalid;
    if (value.type==9 || value.type==13) return reference(c,value.payload,2);
    return 0;
}

unsigned Automation::clear(Call& c,Va out,std::uint16_t element,bool property) {
    auto& m=c.memory;
    const bool full=element==variant;
    const auto value=full ? m.read<Value>(out) : Value{element,{},m.read<Va>(out)};
    if (!valid(value.type,property)) return bad_type;
    // Disarm a releasing interface before a possible reentrant callback.
    if (full) m.write<std::uint16_t>(out,0);
    else m.write<Va>(out,0);
    const auto hr=release(c,value);
    if (hr) {
        if (full) m.write(out,value.type);
        else m.write(out,value.payload);
    }
    return hr;
}

unsigned Automation::assign(Call& c,Va out,Value value,std::uint16_t element,bool replace) {
    auto& m=c.memory;
    m.check_write(out,element==variant ? sizeof(Value) : sizeof(Va));
    if (const auto hr=duplicate(c,value)) return hr;
    return commit(c,out,value,element,replace);
}

// Publish an already-owned value. Release it if a guest callback made the
// output invalid or the previous owner cannot yet be cleared.
unsigned Automation::commit(Call& c,Va out,Value value,std::uint16_t element,bool replace) {
    auto& m=c.memory;
    unsigned status{};
    try {
        if (replace) status=clear(c,out,element);
        if (!status) {
            if (element==variant) m.write(out,value);
            else m.write(out,value.payload);
        }
    } catch (...) {
        try { release(c,value); } catch (...) { /* Preserve the original fault. */ }
        throw;
    }
    if (status) release(c,value);
    return status;
}

// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-variantcopyind
unsigned Automation::dereference(Memory& m,Value& value) {
    std::array<Va,64> seen{};
    unsigned depth{};
    while (value.type&byref) {
        if (!valid(value.type)) return bad_type;
        const auto pointer=value.payload;
        if (!pointer || depth==seen.size() || std::ranges::find(seen,pointer)!=seen.end()) return invalid;
        seen[depth++]=pointer;
        const auto type=std::uint16_t(value.type&~byref);
        if (type==variant) {
            value=m.read<Value>(pointer);
            continue;
        }
        value={};
        if (type==14) m.read(pointer,&value,16); // DECIMAL overlays the reserved fields
        else m.read(pointer,&value.payload,type&array ? sizeof(Va) : width(type));
        value.type=type;
    }
    return 0;
}

std::optional<Va> Automation::dispatch(std::string_view name,Call& c,Va teb) try {
    if (name=="CreateErrorInfo" || name=="SetErrorInfo" || name=="GetErrorInfo" || name.starts_with("AUTO.Error."))
        return error_api(name,c,teb);
    if (name.starts_with("AUTO.TL.") || typelib_supports(name)) return typelib_api(name,c,teb);
    if (name=="CreateDispTypeInfo" || name=="CreateStdDispatch" || name.starts_with("AUTO."))
        return type_api(name,c,teb);
    if (name=="VariantChangeType" || name=="VariantChangeTypeEx" || name=="DispGetParam" ||
        name=="DispGetIDsOfNames" || name=="DispInvoke") return dispatch_api(name,c);
    if (name.starts_with("SafeArray") && supports(name)) return array_api(name,c);
    if (variant_supports(name)) return variant_api(name,c);
    const auto p=c.arg(0);
    auto& m=c.memory;
    if (name=="SysAllocString" || name=="SysAllocStringLen" || name=="SysAllocStringByteLen") {
        if (name=="SysAllocString" && !p) return 0;
        const Va n=name=="SysAllocString" ? c.wide(p,1<<24).size() : static_cast<unsigned>(c.arg(1));
        return alloc_string(m,p,name=="SysAllocStringByteLen" ? n : 2*n);
    }
    if (name=="SysReAllocString" || name=="SysReAllocStringLen") {
        // The source may lie inside the old string: copy before freeing.
        if (!p) return 0;
        const auto source=c.arg(1);
        if (name=="SysReAllocString" && !source) return 0;
        const Va n=name=="SysReAllocString" ? c.wide(source,1<<24).size() : static_cast<unsigned>(c.arg(2));
        const auto fresh=alloc_string(m,source,2*n);
        if (!fresh) return 0;
        free_string(m,m.read<Va>(p));
        m.write<Va>(p,fresh);
        return 1;
    }
    if (name=="SysFreeString") { free_string(m,p); return 0; }
    if (name=="SysStringLen" || name=="SysStringByteLen")
        return p ? m.read<unsigned>(p-4)/(name=="SysStringLen" ? 2 : 1) : 0;
    if (name=="VariantInit") { m.write<std::uint16_t>(p,0); return 0; }
    if (name=="PropVariantClear" || name=="PropVariantCopy" || name=="FreePropVariantArray") return prop_api(name,c);
    if (name=="VariantClear") return p ? clear(c,p,variant) : invalid;
    if (name!="VariantCopy" && name!="VariantCopyInd") return std::nullopt;
    const auto source=c.arg(1);
    if (!p || !source) return invalid;
    auto value=m.read<Value>(source);
    if (p==source && (name=="VariantCopy" || !(value.type&byref))) return 0;
    if (name=="VariantCopyInd") {
        if (const auto hr=dereference(m,value)) return hr;
    }
    return assign(c,p,value,variant,true);
} catch (const MemoryFault&) { return name.starts_with("Sys") ? 0u : invalid; }
  catch (const std::bad_alloc&) { return name.starts_with("Sys") ? 0u : no_memory; }

} // namespace transmute::win64
