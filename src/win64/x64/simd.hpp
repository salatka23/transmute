#pragma once

#include "win64/x64/x64.hpp"

namespace transmute::win64 {

inline unsigned blend_lane_bytes(const Decoded& d) {
    if (d.simd_map == 2) {
        if (d.variant == 0x6610) return 1;
        if (d.variant == 0x6614 || d.variant == 0x6615) return d.variant & 1 ? 8 : 4;
    } else if (d.simd_map == 3) {
        switch (d.variant) {
        case 0x664c: return 1;
        case 0x660e: return 2;
        case 0x6602: case 0x660c: case 0x664a: return 4;
        case 0x660d: case 0x664b: return 8;
        }
    }
    return 0;
}

inline bool vector_permute(const Decoded& d) {
    if (d.simd_map == 2) return d.variant == 0x660c || d.variant == 0x660d ||
        d.variant == 0x6616 || d.variant == 0x6636;
    if (d.simd_map == 3) return d.variant == 0x6600 || d.variant == 0x6601 ||
        d.variant == 0x6604 || d.variant == 0x6605 || d.variant == 0x6606 || d.variant == 0x6646;
    return false;
}

inline bool vector_test(const Decoded& d) {
    return d.simd_map == 2 && (d.variant == 0x6617 || d.variant == 0x660e || d.variant == 0x660f);
}

inline bool vector_half(const Decoded& d) {
    return d.vex && ((d.simd_map == 2 && d.variant == 0x6613) ||
                     (d.simd_map == 3 && d.variant == 0x661d));
}

inline bool vector_gather(const Decoded& d) {
    return d.vex && d.simd_map == 2 && d.variant >= 0x6690 && d.variant <= 0x6693;
}

inline unsigned masked_lane_bytes(const Decoded& d) {
    if (d.simd_map == 1 && (d.variant == 0x66f7 || d.variant == 0xf7)) return 1;
    if (d.simd_map != 2 || !d.vex) return 0;
    if (d.variant == 0x668c || d.variant == 0x668e) return d.rex_w ? 8 : 4;
    if (d.variant >= 0x662c && d.variant <= 0x662f) return d.variant & 1 ? 8 : 4;
    return 0;
}

void interpret_simd(Cpu& cpu, Memory& memory, const Decoded& instruction);

} // namespace transmute::win64
