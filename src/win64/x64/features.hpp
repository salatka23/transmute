#pragma once

#include <array>
#include <cstdint>

namespace transmute::win64 {

// Synthetic, host-independent user-mode profile. A few implemented SSE
// or VEX instructions do not imply a complete extension. In particular,
// keep OSXSAVE, AVX, SIMD extension families and accelerator bits clear.
// Unsupported leaves read as zero. Each row gives EAX, EBX, ECX, EDX.
struct FeatureLeaf {
    std::uint32_t selector;
    std::array<std::uint32_t,4> values;
};
inline constexpr std::array feature_leaves{
    FeatureLeaf{0, {1, 0x756e6547, 0x6c65746e, 0x49656e69}},
    FeatureLeaf{1, {0x600, 0, 1 << 23, (1 << 4) | (1 << 15)}}, // POPCNT, TSC, CMOV
    FeatureLeaf{0x80000000, {0x80000001, 0, 0, 0}},
    FeatureLeaf{0x80000001, {0, 0, (1 << 5) | 1, 1 << 29}}, // ABM, LAHF/SAHF, long mode
};

} // namespace transmute::win64
