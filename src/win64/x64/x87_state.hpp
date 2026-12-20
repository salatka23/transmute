#pragma once

#include <cstdint>

namespace transmute::win64 {

// The guest has an explicit integer bit and a 15-bit exponent. Darwin
// arm64 long double is binary64 and cannot preserve this representation.
struct alignas(16) Binary80 {
    std::uint64_t significand{};
    std::uint16_t sign_exponent{};
    bool operator==(const Binary80&) const = default;
};

struct X87State {
    std::uint16_t control{0x037f}, status{}, tags{0xffff}, opcode{};
    std::uint64_t ip{}, dp{};
    std::uint16_t ip_selector{}, dp_selector{}; // protected-mode environment images
    Binary80 regs[8]{}; // Physical R0..R7; TOP selects the logical ST(0).
    bool operator==(const X87State&) const = default;
};

} // namespace transmute::win64
