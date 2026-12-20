#include "win64/x64/binary80.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace transmute::win64::x87 {
namespace {

using U16 = std::uint16_t;
using U64 = std::uint64_t;
using U128 = __uint128_t;
constexpr int bias = 16383;
constexpr U64 quiet = integer_bit >> 1;
constexpr U16 sign = 0x8000;

bool negative(Binary80 x) { return x.sign_exponent & sign; }
int exponent(Binary80 x) { return x.sign_exponent & 0x7fff; }
bool unsupported(Binary80 x) { return exponent(x) && !(x.significand & integer_bit); }

Binary80 make(U64 significand, int exponent, bool minus) {
    return {significand,static_cast<U16>(exponent | (minus ? sign : 0))};
}

Binary80 integer(U64 magnitude, bool minus) {
    if (!magnitude) return make(0,0,minus);
    const auto shift = std::countl_zero(magnitude);
    return make(magnitude << shift,63 - shift + bias,minus);
}

struct Rounded {
    U128 value;
    bool lost{}, incremented{};
    unsigned status() const { return (lost ? inexact : 0u) | (incremented ? c1 : 0u); }
};

// The first discarded bit decides halfway cases. No host FP mode or
// narrowing cast participates, including when every source bit is lost.
Rounded round_right(U128 value, unsigned count, bool minus, unsigned mode) {
    if (!count) return {value};
    const auto kept = count < 128 ? value >> count : 0;
    const auto lost = count < 128 ? value & ((U128{1} << count) - 1) : value;
    if (!lost) return {kept};
    bool increment = false;
    if (!mode && count <= 128) {
        const auto half = U128{1} << (count-1);
        increment = lost > half || (lost == half && (kept & 1));
    } else if (mode == 1) increment = minus;
    else if (mode == 2) increment = !minus;
    return {kept + increment,true,increment};
}

} // namespace

Binary80 Arithmetic::constant(unsigned index) const {
    // Floor significands of 1, log2(10), log2(e), pi, log10(2), ln(2), 0.
    // The irrational values have a nonzero residue. Only log2(10) lies
    // below its halfway point. Loading a constant never raises precision.
    constexpr Binary80 lower[]{
        {integer_bit,0x3fff},{0xd49a784bcd1b8afe,0x4000},{0xb8aa3b295c17f0bb,0x3fff},
        {0xc90fdaa22168c234,0x4000},{0x9a209a84fbcff798,0x3ffd},{0xb17217f7d1cf79ab,0x3ffe},{}
    };
    if (index >= 7) throw std::logic_error("x87 constant index");
    auto result = lower[index];
    if (index && index < 6 && (rounding() == 2 || (!rounding() && index != 1))) ++result.significand;
    return result;
}

Binary80 Arithmetic::load_integer(U64 raw, unsigned width) const {
    const auto mask = UINT64_MAX >> (64-width);
    const bool minus = (raw >> (width-1)) & 1;
    return integer((minus ? 0-raw : raw) & mask,minus);
}

Binary80 Arithmetic::load_real(U64 raw, unsigned width) {
    const unsigned fraction = width == 32 ? 23 : 52;
    const int source_bias = width == 32 ? 127 : 1023;
    const bool minus = (raw >> (width-1)) & 1;
    const U64 mantissa = raw & ((U64{1} << fraction)-1);
    const int e = (raw >> fraction) & (2 * source_bias + 1);
    U64 sig = mantissa << (63-fraction);
    if (!e) {
        if (!sig) return make(0,0,minus);
        flags |= denormal;
        const auto shift = std::countl_zero(sig);
        return make(sig << shift,bias + 1 - source_bias - shift,minus);
    }
    if (e == 2 * source_bias + 1) {
        if (sig && !(sig & quiet)) {
            flags |= invalid;
            sig |= quiet;
        }
        return make(sig | integer_bit,0x7fff,minus);
    }
    return make(sig | integer_bit,bias + e - source_bias,minus);
}

U64 Arithmetic::store_integer(Binary80 value, unsigned width, bool truncate) {
    const auto limit = U64{1} << (width-1);
    const auto minus = negative(value);
    const int e = std::max(1,exponent(value)) - bias;
    if (unsupported(value) || e > 63) {
        flags |= invalid;
        return limit;
    }
    const auto rounded = round_right(value.significand,63-e,minus,truncate ? 3 : rounding());
    if (rounded.value > limit || (rounded.value == limit && !minus)) {
        flags |= invalid;
        return limit;
    }
    flags |= rounded.status();
    const auto magnitude = static_cast<U64>(rounded.value);
    return (minus ? 0-magnitude : magnitude) & (UINT64_MAX >> (64-width));
}

Binary80 Arithmetic::round_integer(Binary80 value) {
    if (unsupported(value)) {
        flags |= invalid;
        return indefinite;
    }
    if (exponent(value) == 0x7fff) {
        if (value.significand != integer_bit && !(value.significand & quiet)) {
            flags |= invalid;
            value.significand |= quiet;
        }
        return value;
    }
    if (!exponent(value) && value.significand) flags |= denormal;
    const auto e = std::max(1,exponent(value)) - bias;
    if (e >= 63) return value;
    const auto rounded = round_right(value.significand,63-e,negative(value),rounding());
    flags |= rounded.status();
    return integer(static_cast<U64>(rounded.value),negative(value));
}

U64 Arithmetic::store_real(Binary80 value, unsigned width) {
    const unsigned fraction = width == 32 ? 23 : 52;
    const int target_bias = width == 32 ? 127 : 1023;
    const U64 infinity = U64(2 * target_bias + 1) << fraction;
    const U64 leading = U64{1} << fraction;
    if (unsupported(value)) {
        flags |= invalid;
        value = indefinite;
    }
    const auto minus = negative(value);
    const auto sign_bit = U64(minus) << (width-1);
    if (exponent(value) == 0x7fff) {
        if (value.significand == integer_bit) return sign_bit | infinity;
        if (!(value.significand & quiet)) flags |= invalid;
        const auto payload = ((value.significand | quiet) >> (63-fraction)) & (leading-1);
        return sign_bit | infinity | payload;
    }
    if (!value.significand) return sign_bit;
    int e = std::max(1,exponent(value)) - bias + target_bias;
    const auto distance = 63-fraction + static_cast<unsigned>(std::max(0,1-e));
    auto rounded = round_right(value.significand,distance,minus,rounding());
    auto magnitude = static_cast<U64>(rounded.value);
    if (magnitude == 2 * leading) {
        magnitude >>= 1;
        ++e;
    }
    if (e >= 2 * target_bias + 1) {
        const bool to_infinity = rounding() == 0 || rounding() == (minus ? 1u : 2u);
        flags |= overflow | inexact | (to_infinity ? c1 : 0u);
        return sign_bit | (to_infinity ? infinity : infinity-1);
    }
    flags |= rounded.status();
    if (e <= 0) {
        if (rounded.lost) flags |= underflow;
        return sign_bit | magnitude; // May have rounded to the minimum normal.
    }
    return sign_bit | (U64(e) << fraction) | (magnitude & (leading-1));
}

} // namespace transmute::win64::x87
