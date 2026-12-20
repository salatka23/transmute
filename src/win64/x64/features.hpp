#pragma once

#include <array>
#include <cstdint>

namespace transmute::win64 {

// Synthetic, host-independent user-mode profile. The baseline has MMX,
// SSE through SSE4.2, AVX and standard XSAVE state components 0..2.
// AVX2, FMA, MONITOR and dedicated accelerators remain unadvertised.
// Each row gives EAX, EBX, ECX, EDX. Leaf 0xD also checks ECX on input.
struct FeatureLeaf {
    std::uint32_t selector;
    std::array<std::uint32_t,4> values;
    std::uint32_t subleaf{};
};
inline constexpr std::array feature_leaves{
    FeatureLeaf{0, {0xd, 0x756e6547, 0x6c65746e, 0x49656e69}},
    FeatureLeaf{1, {0x600, 0,
        (1u << 0) | (1u << 9) | (1u << 19) | (1u << 20) | // SSE3, SSSE3, SSE4.1, SSE4.2
        (1u << 13) | (1u << 23) | // CMPXCHG16B, POPCNT
        (1u << 26) | (1u << 27) | (1u << 28), // XSAVE, OSXSAVE, AVX
        (1u << 4) | (1u << 8) | (1u << 15) | // TSC, CMPXCHG8B, CMOV
        (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26)}}, // MMX, FXSR, SSE, SSE2
    FeatureLeaf{0xd, {7, 832, 832, 0}, 0}, // XCR0 bits, enabled size, maximal size
    FeatureLeaf{0xd, {256, 576, 0, 0}, 2}, // YMM high halves in standard layout
    FeatureLeaf{0x80000000, {0x80000001, 0, 0, 0}},
    FeatureLeaf{0x80000001, {0, 0, (1 << 5) | 1, 1 << 29}}, // ABM, LAHF/SAHF, long mode
};

} // namespace transmute::win64
