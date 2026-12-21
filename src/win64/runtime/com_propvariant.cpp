#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <vector>

// PROPVARIANT ownership. VARIANT-compatible values use the VARIANT rules;
// the property-only types own CoTaskMemAlloc blocks or interface
// references.
// https://learn.microsoft.com/windows/win32/api/propidl/ns-propidl-propvariant
// https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-propvariantclear

namespace transmute::win64 {
namespace {
constexpr unsigned bad_type=0x80020008, no_memory=0x8007000e, invalid=0x80070057;
constexpr std::uint16_t vector=0x1000, array=0x2000, byref=0x4000;

// Element size inside a VT_VECTOR counted array, or 0 when not allowed.
unsigned vector_width(std::uint16_t type) {
    switch (type) {
    case 16: case 17: return 1;
    case 2: case 11: case 18: return 2;
    case 3: case 4: case 10: case 19: return 4;
    case 5: case 6: case 7: case 20: case 21: case 64: case 8: case 30: case 31: return 8;
    case 71: case 72: return 16; // CLIPDATA and CLSID are stored inline
    case 12: return 24;
    default: return 0;
    }
}

bool property_type(std::uint16_t type) {
    switch (type) {
    case 30: case 31: case 64: case 65: case 66: case 67: case 68: case 69: case 70: case 71: case 72: return true;
    default: return false;
    }
}
} // namespace

unsigned Automation::prop_clear(Call& c,Va pv) {
    auto& m=c.memory;
    const auto type=m.read<std::uint16_t>(pv);
    auto free=[&](Va address) {
        if (address && task_memory_) task_memory_("CoTaskMemFree",m,std::array<Va,1>{address});
    };
    auto zero=[&] {
        const std::array<std::uint8_t,24> blank{};
        m.write(pv,blank.data(),blank.size());
    };
    auto release_interface=[&](Va self) {
        if (!self) return;
        const auto table=m.read<Va>(self);
        if (const auto target=table ? m.read<Va>(table+16) : 0) c.callback(target,std::array<Va,1>{self});
    };
    constexpr unsigned invalid_parameter=0x80030057;
    // References own nothing; every outcome leaves the value VT_EMPTY.
    if ((type&(byref|array)) && ((type&vector) || !valid(type))) { zero(); return invalid_parameter; }
    if (type&byref) { zero(); return 0; }
    if (type&array) {
        const auto descriptor=m.read<Va>(pv+8);
        zero();
        if (!descriptor) return 0;
        return destroy_array(c,descriptor);
    }
    if (type&vector) {
        const auto base=std::uint16_t(type&0xfff);
        const auto width=vector_width(base);
        if (!width || (type&0xe000)) { zero(); return invalid_parameter; }
        const auto count=m.read<std::uint32_t>(pv+8);
        const auto elements=m.read<Va>(pv+16);
        for (std::uint32_t i=0;elements && i<count;++i) {
            const auto at=elements+Va(i)*width;
            switch (base) {
            case 30: case 31: free(m.read<Va>(at)); break;
            case 8: free_string(m,m.read<Va>(at)); break;
            case 71: free(m.read<Va>(at+8)); break;
            case 12: prop_clear(c,at); break;
            default: break;
            }
        }
        free(elements);
        zero();
        return 0;
    }
    switch (type) {
    case 30: case 31: case 72: free(m.read<Va>(pv+8)); break;
    case 65: case 70: free(m.read<Va>(pv+16)); break;
    case 71: {
        const auto clip=m.read<Va>(pv+8);
        if (clip) free(m.read<Va>(clip+8));
        free(clip);
        break;
    }
    case 66: case 67: case 68: case 69: release_interface(m.read<Va>(pv+8)); break;
    case 64: break;
    case 14: break;
    default:
        if (type==12 || !valid(type,true)) { zero(); return invalid_parameter; }
        if (const auto hr=clear(c,pv,12,true)) return hr;
        break;
    }
    zero();
    return 0;
}

unsigned Automation::prop_copy(Call& c,Va destination,Va source) {
    auto& m=c.memory;
    std::array<std::uint8_t,24> raw;
    m.read(source,raw.data(),raw.size());
    const auto type=m.read<std::uint16_t>(source);
    auto alloc=[&](Va bytes) -> Va {
        return task_memory_ ? task_memory_("CoTaskMemAlloc",m,std::array<Va,1>{bytes ? bytes : 1}) : 0;
    };
    auto duplicate_block=[&](Va from,Va bytes) -> Va {
        if (!from) return 0;
        const auto to=alloc(bytes);
        if (!to) throw std::bad_alloc();
        std::vector<std::uint8_t> data(bytes);
        if (bytes) {
            m.read(from,data.data(),bytes);
            m.write(to,data.data(),bytes);
        }
        return to;
    };
    auto narrow_length=[&](Va p) { Va n=0; while (m.read<std::uint8_t>(p+n)) ++n; return n+1; };
    auto wide_length=[&](Va p) { Va n=0; while (m.read<std::uint16_t>(p+2*n)) ++n; return 2*(n+1); };
    auto add_ref=[&](Va self) {
        if (!self) return;
        const auto table=m.read<Va>(self);
        if (const auto target=table ? m.read<Va>(table+8) : 0) c.callback(target,std::array<Va,1>{self});
    };
    // Copy one inline element or payload at `from` into `to`.
    auto copy_item=[&](std::uint16_t base,Va from,Va to) -> unsigned {
        switch (base) {
        case 30: { const auto p=m.read<Va>(from); m.write(to,p ? duplicate_block(p,narrow_length(p)) : 0); return 0; }
        case 31: { const auto p=m.read<Va>(from); m.write(to,p ? duplicate_block(p,wide_length(p)) : 0); return 0; }
        case 8: {
            const auto p=m.read<Va>(from);
            const auto fresh=p ? alloc_string(m,p,m.read<std::uint32_t>(p-4)) : 0;
            if (p && !fresh) return no_memory;
            m.write(to,fresh);
            return 0;
        }
        case 71: {
            const auto size=m.read<std::uint32_t>(from);
            m.write<std::uint32_t>(to,size);
            m.write(to+4,m.read<std::uint32_t>(from+4));
            m.write(to+8,duplicate_block(m.read<Va>(from+8),size>4 ? size-4 : 0));
            return 0;
        }
        case 12: return prop_copy(c,to,from);
        default: {
            std::array<std::uint8_t,16> bytes{};
            const auto width=vector_width(base);
            m.read(from,bytes.data(),width);
            m.write(to,bytes.data(),width);
            return 0;
        }
        }
    };
    if (type&vector) {
        const auto base=std::uint16_t(type&0xfff);
        const auto width=vector_width(base);
        if (!width || (type&(array|byref))) return bad_type;
        const auto count=m.read<std::uint32_t>(source+8);
        const auto elements=m.read<Va>(source+16);
        const auto copy=count ? alloc(Va(count)*width) : 0;
        if (count && !copy) return no_memory;
        const std::vector<std::uint8_t> blank(std::size_t(count)*width);
        if (count) m.write(copy,blank.data(),blank.size());
        for (std::uint32_t i=0;i<count;++i)
            if (const auto hr=copy_item(base,elements+Va(i)*width,copy+Va(i)*width)) return hr;
        m.write(destination,raw.data(),raw.size());
        m.write(destination+16,copy);
        return 0;
    }
    if (property_type(type)) {
        m.write(destination,raw.data(),raw.size());
        switch (type) {
        case 30: case 31: copy_item(type,source+8,destination+8); break;
        case 72: m.write(destination+8,duplicate_block(m.read<Va>(source+8),16)); break;
        case 65: case 70:
            m.write(destination+16,duplicate_block(m.read<Va>(source+16),m.read<std::uint32_t>(source+8)));
            break;
        case 71: {
            const auto clip=m.read<Va>(source+8);
            Va copy=0;
            if (clip) {
                copy=alloc(16);
                if (!copy) return no_memory;
                copy_item(71,clip,copy);
            }
            m.write(destination+8,copy);
            break;
        }
        case 66: case 67: case 68: case 69: add_ref(m.read<Va>(source+8)); break;
        default: break;
        }
        return 0;
    }
    if (type==14) { // DECIMAL fills the whole value
        m.write(destination,raw.data(),raw.size());
        return 0;
    }
    if (!valid(type,true)) return bad_type;
    auto value=m.read<Value>(source);
    if (const auto hr=duplicate(c,value)) return hr;
    m.write(destination,value);
    return 0;
}

// https://learn.microsoft.com/windows/win32/api/propidl/nf-propidl-propvariantcopy
// https://learn.microsoft.com/windows/win32/api/propidl/nf-propidl-freepropvariantarray
Va Automation::prop_api(std::string_view name,Call& c) {
    try {
        if (name=="PropVariantClear") return c.arg(0) ? prop_clear(c,c.arg(0)) : 0;
        if (name=="FreePropVariantArray") {
            const auto count=std::uint32_t(c.arg(0));
            const auto values=c.arg(1);
            if (!values) return invalid;
            for (std::uint32_t i=0;i<count;++i) prop_clear(c,values+24*Va(i));
            return 0;
        }
        const auto destination=c.arg(0), source=c.arg(1);
        if (!destination || !source) return invalid;
        return prop_copy(c,destination,source);
    } catch (const MemoryFault&) { return invalid; }
      catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
