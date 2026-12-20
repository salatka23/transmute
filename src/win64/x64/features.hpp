#pragma once

#include <array>
#include <cstdint>

namespace transmute::win64 {

// Synthetic, host-independent user-mode profile. The baseline has x87, MMX,
// SSE through SSE4.2, AVX/AVX2, F16C and standard XSAVE state components 0..2.
// FMA3, MOVBE, BMI1/2, ADX, RDTSCP and RDPID are enabled. MONITOR stays disabled.
// Each row gives EAX, EBX, ECX, EDX. Indexed leaves also check ECX on input.
struct FeatureLeaf {
    std::uint32_t selector;
    std::array<std::uint32_t,4> values;
    std::uint32_t subleaf{};
};
constexpr bool indexed_feature_leaf(std::uint32_t leaf) {
    return leaf == 7 || leaf == 0xd;
}

inline constexpr std::array feature_leaves{
    FeatureLeaf{0, {0xd, 0x756e6547, 0x6c65746e, 0x49656e69}},
    FeatureLeaf{1, {0x600, 8u << 8, // CLFLUSH granule in units of 8 bytes
        (1u << 0) | (1u << 9) | (1u << 19) | (1u << 20) | // SSE3, SSSE3, SSE4.1, SSE4.2
        (1u << 12) | (1u << 13) | (1u << 22) | (1u << 23) | // FMA, CMPXCHG16B, MOVBE, POPCNT
        (1u << 26) | (1u << 27) | (1u << 28) | (1u << 29), // XSAVE, OSXSAVE, AVX, F16C
        1u | (1u << 4) | (1u << 8) | (1u << 15) | // x87, TSC, CMPXCHG8B, CMOV
        (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26)}}, // CLFSH, MMX, FXSR, SSE, SSE2
    // CPUID advertises UMIP support. This guest keeps CR4.UMIP enabled.
    FeatureLeaf{7, {0, (1u << 3) | (1u << 5) | (1u << 8) | (1u << 19) | // BMI1, AVX2, BMI2, ADX
        (1u << 23) | (1u << 24), // CLFLUSHOPT, CLWB
        (1u << 2) | (1u << 22), 0}, 0}, // UMIP, RDPID
    FeatureLeaf{0xd, {7, 832, 832, 0}, 0}, // XCR0 bits, enabled size, maximal size
    FeatureLeaf{0xd, {7, 832, 0, 0}, 1}, // XSAVEOPT, XSAVEC, XGETBV(1), compacted size
    FeatureLeaf{0xd, {256, 576, 0, 0}, 2}, // YMM high halves in standard layout
    FeatureLeaf{0x80000000, {0x80000001, 0, 0, 0}},
    FeatureLeaf{0x80000001, {0, 0, (1 << 5) | 1, (1 << 27) | (1 << 29)}}, // ABM, LAHF/SAHF, RDTSCP, long mode
};

} // namespace transmute::win64
