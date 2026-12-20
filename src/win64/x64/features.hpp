#pragma once

#include <array>
#include <cstdint>

namespace transmute::win64 {

// Synthetic, host-independent user-mode profile. The baseline has MMX,
// FXSAVE/FXRSTOR, MXCSR, SSE and SSE2. Later SIMD families, OSXSAVE,
// AVX and accelerator bits remain clear despite some later instructions
// being directly available. Each row gives EAX, EBX, ECX, EDX.
struct FeatureLeaf {
    std::uint32_t selector;
    std::array<std::uint32_t,4> values;
};
inline constexpr std::array feature_leaves{
    FeatureLeaf{0, {1, 0x756e6547, 0x6c65746e, 0x49656e69}},
    FeatureLeaf{1, {0x600, 0,
        (1u << 13) | (1u << 23), // CMPXCHG16B, POPCNT
        (1u << 4) | (1u << 8) | (1u << 15) | // TSC, CMPXCHG8B, CMOV
        (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26)}}, // MMX, FXSR, SSE, SSE2
    FeatureLeaf{0x80000000, {0x80000001, 0, 0, 0}},
    FeatureLeaf{0x80000001, {0, 0, (1 << 5) | 1, 1 << 29}}, // ABM, LAHF/SAHF, long mode
};

} // namespace transmute::win64
