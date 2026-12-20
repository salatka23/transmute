#pragma once

#include "win64/x64/x64.hpp"

namespace transmute::win64 {

inline unsigned masked_lane_bytes(const Decoded& d) {
    if (d.simd_map != 2 || !d.vex) return 0;
    if (d.variant == 0x668c || d.variant == 0x668e) return d.rex_w ? 8 : 4;
    if (d.variant >= 0x662c && d.variant <= 0x662f) return d.variant & 1 ? 8 : 4;
    return 0;
}

void interpret_simd(Cpu& cpu, Memory& memory, const Decoded& instruction);

} // namespace transmute::win64
