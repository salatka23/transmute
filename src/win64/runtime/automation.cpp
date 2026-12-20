#include "win64/runtime/automation.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>

namespace transmute::win64 {

bool Automation::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "SysAllocString","SysAllocStringLen","SysAllocStringByteLen","SysFreeString",
        "SysStringLen","SysStringByteLen","VariantInit","VariantCopy","VariantClear","PropVariantClear",
        "SafeArrayCreate","SafeArrayCreateVector","SafeArrayDestroy","SafeArrayGetDim",
        "SafeArrayGetElemsize","SafeArrayGetLBound","SafeArrayGetUBound","SafeArrayGetVartype",
        "SafeArrayAccessData","SafeArrayUnaccessData","SafeArrayLock","SafeArrayUnlock",
        "SafeArrayGetElement","SafeArrayPutElement","SafeArrayPtrOfIndex","SafeArrayCopy","SafeArrayRedim"
    };
    return std::ranges::find(api,name) != std::end(api);
}

std::optional<Va> Automation::dispatch(std::string_view name, Call& c) {
    if (name.starts_with("SafeArray") && supports(name)) return array_api(name,c);
    const auto p = c.arg(0);
    auto& m = c.memory;
    auto free_string = [&](Va bstr) {
        if (bstr && !vm_.release(bstr-8)) throw std::runtime_error("invalid guest BSTR");
    };
    auto alloc_string = [&](Va src, Va bytes) -> Va {
        if (bytes > UINT32_MAX-10) return 0;
        // The pointer addresses the data. A 32-bit byte count precedes it,
        // followed by exactly the requested payload and a 16-bit terminator.
        const auto base = vm_.allocate(bytes+10,true);
        if (!base) return 0;
        try {
            m.write<unsigned>(base+4,bytes);
            std::array<std::uint8_t,4096> data;
            for (Va i=0; src && i<bytes; i+=data.size()) {
                auto chunk = std::min<Va>(bytes-i,data.size());
                m.read(src+i,data.data(),chunk);
                m.write(base+8+i,data.data(),chunk);
            }
        } catch (...) {
            vm_.release(base);
            throw;
        }
        return base+8;
    };
    if (name == "SysAllocString" || name == "SysAllocStringLen" || name == "SysAllocStringByteLen") {
        if (name == "SysAllocString" && !p) return 0;
        const Va n = name == "SysAllocString" ? c.wide(p,1<<24).size() : static_cast<unsigned>(c.arg(1));
        return alloc_string(p,name == "SysAllocStringByteLen" ? n : 2*n);
    }
    if (name == "SysFreeString") { free_string(p); return 0; }
    if (name == "SysStringLen" || name == "SysStringByteLen")
        return p ? m.read<unsigned>(p-4) / (name == "SysStringLen" ? 2 : 1) : 0;
    if (name == "VariantInit") { m.write<std::uint16_t>(p,0); return 0; }
    if (name == "VariantCopy") {
        const auto source = c.arg(1);
        if (!p || !source) return 0x80070057u;
        if (p == source) return 0;
        auto value = m.read<std::array<Va,3>>(source);
        const auto type = static_cast<std::uint16_t>(value[0]);
        if (!(type & 0x4000) && (type > 23 || type == 12 || type == 15)) return 0x80020008u;
        const auto hr = *dispatch("VariantClear",c);
        if (hr) return hr;
        if (type == 8 && value[1]) {
            value[1] = alloc_string(value[1],m.read<unsigned>(value[1]-4));
            if (!value[1]) return 0x8007000eu;
        } else if ((type == 9 || type == 13) && value[1]) {
            const auto vtable = m.read<Va>(value[1]);
            c.callback(m.read<Va>(vtable+8),std::array<Va,1>{value[1]});
        }
        m.write(p,value);
        return 0;
    }
    if (name == "VariantClear" || name == "PropVariantClear") {
        if (!p) return 0x80070057u;
        const auto type = m.read<std::uint16_t>(p);
        if (!(type & 0x4000)) { // VT_BYREF leaves storage owned by the caller
            const auto payload = m.read<Va>(p+8);
            switch (type) {
            case 8: free_string(payload); break;
            case 9: case 13: // IDispatch and IUnknown release through the guest vtable
                if (payload) {
                    const auto vt = m.read<Va>(payload);
                    c.callback(m.read<Va>(vt+16),std::array<Va,1>{payload});
                }
                break;
            case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7:
            case 10: case 11: case 14: case 16: case 17: case 18: case 19:
            case 20: case 21: case 22: case 23: break;
            case 64: if (name == "PropVariantClear") break; [[fallthrough]];
            default: return 0x80020008u; // DISP_E_BADVARTYPE
            }
        }
        m.write<std::uint16_t>(p,0);
        return 0;
    }
    return std::nullopt;
}

} // namespace transmute::win64
