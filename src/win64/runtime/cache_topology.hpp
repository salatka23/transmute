#pragma once

#include <cstdint>

namespace transmute::win64 {

// The caches of the virtual AMD64 processor. The 64-byte line agrees with the
// CLFLUSH granule in CPUID and with the size x64 programs are compiled for,
// not with the 128-byte lines of the host. Each core has its own first two
// levels and the package shares the third.
struct CacheLevel {
    std::uint8_t level, associativity;
    std::uint16_t line;
    std::uint32_t size, type; // CacheUnified, CacheInstruction, CacheData
    bool shared;
};
inline constexpr CacheLevel cache_levels[]{
    {1,8,64,32u << 10,2,false},
    {1,8,64,32u << 10,1,false},
    {2,8,64,512u << 10,0,false},
    {3,16,64,8u << 20,0,true},
};

} // namespace transmute::win64
