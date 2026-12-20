#pragma once

#include "win64/x64/x87_state.hpp"

namespace transmute::win64::x87 {

inline constexpr std::uint64_t integer_bit = std::uint64_t{1} << 63;
inline constexpr Binary80 indefinite{0xc000000000000000,0xffff};
enum Status : unsigned {
    invalid = 1, denormal = 2, divide_by_zero = 4, overflow = 8, underflow = 16,
    inexact = 32, stack_fault = 64, c0 = 0x100, c1 = 0x200, c2 = 0x400, c3 = 0x4000
};

enum class Circular { Sine, Cosine, Tangent, SineCosine };
enum class Math { Add, Subtract, Multiply, Divide };

// Each operation accumulates only its own flags. The architectural stack
// applies the exception masks before committing a destination or popping.
struct Arithmetic {
    unsigned control;
    unsigned flags{};

    explicit Arithmetic(unsigned cw) : control(cw) {}
    unsigned rounding() const { return (control >> 10) & 3; }
    Binary80 constant(unsigned index) const;
    Binary80 load_real(std::uint64_t raw, unsigned width);
    Binary80 load_integer(std::uint64_t raw, unsigned width) const;
    std::uint64_t store_real(Binary80 value, unsigned width);
    std::uint64_t store_integer(Binary80 value, unsigned width, bool truncate);
    Binary80 round_integer(Binary80 value);
    Binary80 binary(Math op, Binary80 x, Binary80 y);
    struct Parts { Binary80 significand, exponent; };
    Parts extract(Binary80 value);
    Binary80 scale(Binary80 value, Binary80 by);
    Binary80 exp_minus_one(Binary80 value);
    Binary80 log_product(Binary80 value, Binary80 multiplier, bool plus_one);
    struct CircularResult { Binary80 result, pushed; };
    CircularResult circular(Circular op, Binary80 value);
    Binary80 angle(Binary80 x, Binary80 y);
    Binary80 square_root(Binary80 value);
    Binary80 remainder(Binary80 dividend, Binary80 divisor, bool nearest);
    unsigned compare(Binary80 x, Binary80 y, bool unordered);
};

} // namespace transmute::win64::x87
