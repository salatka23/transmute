#pragma once

#include "win64/cpu.hpp"

#include <array>

namespace transmute::win64 {

// The guest has a flat GDT subset and no LDT. All three descriptors are
// present, accessed, readable at CPL3 and span the full 32-bit limit.
// The FS/GS bases used for long-mode addressing live separately in Cpu.
struct FlatDescriptor {
    std::uint16_t selector;
    bool code;

    // Intel SDM Vol. 2, LAR. G=1, DPL=3, S=1. Code has L=1 and D=0,
    // data has D/B=1. Choose zero for undefined bits 19:16.
    constexpr std::uint32_t access_rights() const {
        return code ? 0x00a0fb00 : 0x00c0f300;
    }
};

inline constexpr std::array flat_descriptors{
    FlatDescriptor{guest_selector(SegmentRegister::Cs),true},
    FlatDescriptor{guest_selector(SegmentRegister::Ds),false},
    FlatDescriptor{guest_selector(SegmentRegister::Fs),false}
};

} // namespace transmute::win64
