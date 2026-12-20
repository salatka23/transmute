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
        // A memory arithmetic operand retains its signaling bit until
        // NaN selection. FLD quiets its source when committing the push.
        if (sig && !(sig & quiet)) flags |= invalid;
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
    // First round to the destination precision with an unbounded
    // exponent. A carry may turn a tiny value into the minimum normal.
    const int initial_e = std::max(1,exponent(value)) - bias + target_bias;
    int e = initial_e;
    auto rounded = round_right(value.significand,63-fraction,minus,rounding());
    if (rounded.value == 2 * leading) {
        rounded.value >>= 1;
        ++e;
    }
    // Intel SDM vol. 1 §8.5.6. For an unmasked memory-store range
    // exception the caller suppresses the write and pop. Neither PE nor
    // C1 is generated, and exact tiny results still signal underflow.
    if (e >= 2 * target_bias + 1) {
        flags |= overflow;
        if (!(control & overflow)) return 0;
        const bool to_infinity = rounding() == 0 || rounding() == (minus ? 1u : 2u);
        flags |= inexact | (to_infinity ? c1 : 0u);
        return sign_bit | (to_infinity ? infinity : infinity-1);
    }
    if (e <= 0) {
        if (!(control & underflow)) {
            flags |= underflow;
            return 0;
        }
        // Round the original value directly to avoid double rounding.
        const auto distance = 63-fraction + static_cast<unsigned>(1-initial_e);
        rounded = round_right(value.significand,distance,minus,rounding());
        flags |= rounded.status();
        if (rounded.lost) flags |= underflow;
        return sign_bit | static_cast<U64>(rounded.value);
    }
    flags |= rounded.status();
    return sign_bit | (U64(e) << fraction) | (static_cast<U64>(rounded.value) & (leading-1));
}

namespace {

struct Finite {
    U64 sig;
    int e;
    bool minus;
};

bool is_nan(Binary80 value) { return exponent(value) == 0x7fff && value.significand != integer_bit; }
bool signaling_nan(Binary80 value) { return is_nan(value) && !(value.significand & quiet); }
bool is_infinite(Binary80 value) { return exponent(value) == 0x7fff && value.significand == integer_bit; }
bool tiny_input(Binary80 value) { return !exponent(value) && value.significand; }

Binary80 nan_result(Arithmetic& env, Binary80 x, Binary80 y) {
    // x87 prioritizes a quiet operand, then the greater significand.
    // The quiet bit already sorts every quiet payload after every sNaN.
    if (signaling_nan(x) || signaling_nan(y)) env.flags |= invalid;
    const bool take_x = is_nan(x) && (!is_nan(y) || x.significand > y.significand ||
                        (x.significand == y.significand && !negative(x)));
    auto out = take_x ? x : y;
    out.significand |= quiet;
    return out;
}

Finite unpack(Binary80 value) {
    if (!value.significand) return {0,0,negative(value)};
    const auto distance = std::countl_zero(value.significand);
    return {value.significand << distance,std::max(1,exponent(value))-bias-distance,negative(value)};
}

unsigned leading_zeros(U128 x) {
    const auto high = static_cast<U64>(x >> 64);
    return high ? std::countl_zero(high) : 64 + std::countl_zero(static_cast<U64>(x));
}

// Normalize an unsigned significand whose nominal leading bit is bit 127,
// then apply the x87 precision control. Even PC=24/53 retains the extended
// exponent range. Unmasked range exceptions deliver a scaled stack result.
Binary80 finish(Arithmetic& env, U128 value, int e, bool minus) {
    if (!value) return make(0,0,minus);
    const auto distance = leading_zeros(value);
    value <<= distance;
    e -= static_cast<int>(distance);
    const auto pc = (env.control >> 8) & 3;
    const unsigned precision = pc == 0 ? 24 : pc == 2 ? 53 : 64;
    constexpr int min_e = 1-bias, max_e = bias;
    const int initial_e = e;
    auto rounded = round_right(value,128-precision,minus,env.rounding());
    if (rounded.value == (U128{1} << precision)) {
        rounded.value >>= 1;
        ++e;
    }
    if (e > max_e) {
        env.flags |= overflow;
        if (!(env.control & overflow)) e -= 24576;
        else {
            const bool infinity = env.rounding() == 0 || env.rounding() == (minus ? 1u : 2u);
            env.flags |= inexact | (infinity ? c1 : 0u);
            return infinity ? make(integer_bit,0x7fff,minus) : make(UINT64_MAX << (64-precision),0x7ffe,minus);
        }
    }
    if (e < min_e) {
        if (!(env.control & underflow)) {
            env.flags |= underflow;
            e += 24576;
        } else {
            // Return to the unrounded significand, avoiding double rounding
            // when the result crosses into the subnormal range.
            rounded = round_right(value,128-precision+static_cast<unsigned>(min_e-initial_e),minus,env.rounding());
            if (rounded.lost) env.flags |= underflow;
            e = min_e;
        }
    }
    env.flags |= rounded.status();
    const auto result = static_cast<U64>(rounded.value) << (64-precision);
    return make(result,result & integer_bit ? e+bias : 0,minus);
}

U128 shift_sticky(U128 value, unsigned distance) {
    if (!distance) return value;
    if (distance >= 128) return value != 0;
    return (value >> distance) | ((value << (128-distance)) != 0);
}

Binary80 add(Arithmetic& env, Finite x, Finite y) {
    if (!x.sig && !y.sig)
        return make(0,0,x.minus == y.minus ? x.minus : env.rounding() == 1);
    if (!x.sig || (y.sig && (x.e < y.e || (x.e == y.e && x.sig < y.sig)))) std::swap(x,y);
    // Leave bit 127 available for a carry. Cancellation can lose many
    // leading bits only when exponents are close, so sticky alignment is
    // exact through every retained bit even after subtraction.
    const U128 a = U128{x.sig} << 63;
    const U128 b = y.sig ? shift_sticky(U128{y.sig} << 63,x.e-y.e) : 0;
    const auto result = x.minus == y.minus ? a+b : a-b;
    return finish(env,result,x.e+1,result ? x.minus : env.rounding() == 1);
}

Binary80 quotient(Arithmetic& env, Finite x, Finite y) {
    const bool below = x.sig < y.sig;
    const U128 numerator = U128{x.sig} << (below ? 64 : 63);
    const auto integer = numerator / y.sig;
    auto remainder = (numerator % y.sig) << 1;
    const bool guard = remainder >= y.sig;
    if (guard) remainder -= y.sig;
    const U128 result = (integer << 64) | (U128{guard} << 63) | (remainder != 0);
    return finish(env,result,x.e - y.e - below,x.minus != y.minus);
}

} // namespace

Binary80 Arithmetic::binary(Math op, Binary80 x, Binary80 y) {
    if (unsupported(x) || unsupported(y)) {
        flags |= invalid;
        return indefinite;
    }
    if (is_nan(x) || is_nan(y)) {
        flags &= ~denormal; // NaN handling precedes a memory operand's DE.
        return nan_result(*this,x,y);
    }
    if (op == Math::Subtract) y.sign_exponent ^= sign;
    const bool x_inf = is_infinite(x), y_inf = is_infinite(y);
    const bool minus = negative(x) != negative(y);
    const bool sum = op == Math::Add || op == Math::Subtract;
    if ((sum && x_inf && y_inf && minus) ||
        (op == Math::Multiply && ((x_inf && !y.significand) || (y_inf && !x.significand))) ||
        (op == Math::Divide && ((x_inf && y_inf) || (!x.significand && !y.significand)))) {
        flags |= invalid;
        return indefinite;
    }
    if (op == Math::Divide && !y.significand && !x_inf) {
        flags = (flags & ~denormal) | divide_by_zero;
        return make(integer_bit,0x7fff,minus);
    }
    if (tiny_input(x) || tiny_input(y)) flags |= denormal;
    if (sum) {
        if (x_inf || y_inf) return x_inf ? x : y;
        return add(*this,unpack(x),unpack(y));
    }
    if (x_inf || (op == Math::Multiply && y_inf)) return make(integer_bit,0x7fff,minus);
    if (!x.significand || !y.significand || y_inf) return make(0,0,minus);
    const auto a = unpack(x), b = unpack(y);
    if (op == Math::Divide) return quotient(*this,a,b);
    return finish(*this,U128{a.sig} * b.sig,a.e + b.e + 1,minus);
}

Arithmetic::Parts Arithmetic::extract(Binary80 value) {
    if (unsupported(value)) {
        flags |= invalid;
        return {indefinite,indefinite};
    }
    if (is_nan(value)) {
        const auto result = nan_result(*this,value,{});
        return {result,result};
    }
    if (is_infinite(value)) return {value,make(integer_bit,0x7fff,false)};
    if (!value.significand) {
        flags |= divide_by_zero;
        return {value,make(integer_bit,0x7fff,true)};
    }
    if (tiny_input(value)) flags |= denormal;
    const auto x = unpack(value);
    return {make(x.sig,bias,x.minus),integer(x.e < 0 ? -x.e : x.e,x.e < 0)};
}

Binary80 Arithmetic::scale(Binary80 value, Binary80 by) {
    // Intel SDM Vol. 2, Table 3-43. Infinite scale factors are special
    // operands, not finite exponent shifts causing a range exception.
    if (unsupported(value) || unsupported(by)) {
        flags |= invalid;
        return indefinite;
    }
    if (is_nan(value) || is_nan(by)) return nan_result(*this,value,by);
    if (tiny_input(value) || tiny_input(by)) flags |= denormal;
    if (is_infinite(by)) {
        if (negative(by) ? is_infinite(value) : !value.significand) {
            flags |= invalid;
            return indefinite;
        }
        return negative(by) ? make(0,0,negative(value)) : make(integer_bit,0x7fff,negative(value));
    }
    if (!value.significand || is_infinite(value)) return value;

    // Truncation toward zero is independent of RC and raises no #P.
    // 2^16 suffices to exceed even the bias-adjusted result range.
    const auto x = unpack(value), y = unpack(by);
    const int magnitude = y.e < 0 ? 0 : y.e >= 16 ? 65536 : int(y.sig >> (63-y.e));
    const auto e = x.e + (y.minus ? -magnitude : magnitude);
    if (!(control & overflow) && e-24576 > bias) {
        flags |= overflow;
        return make(integer_bit,0x7fff,x.minus);
    }
    if (!(control & underflow) && e+24576 < 1-bias) {
        flags |= underflow;
        return make(0,0,x.minus);
    }
    // FSCALE retains the complete significand regardless of PC. The
    // ordinary range logic still applies when gradual rounding is needed.
    Arithmetic exact(control | 0x300);
    const auto result = finish(exact,U128{x.sig} << 64,e,x.minus);
    flags |= exact.flags;
    return result;
}

Binary80 Arithmetic::square_root(Binary80 value) {
    if (unsupported(value) || (negative(value) && value.significand && !is_nan(value))) {
        flags |= invalid;
        return indefinite;
    }
    if (is_nan(value)) return nan_result(*this,value,{});
    if (is_infinite(value) || !value.significand) return value;
    if (tiny_input(value)) flags |= denormal;
    const auto x = unpack(value);
    const U128 n = U128{x.sig} << (63 + (x.e & 1));
    U64 root{};
    for (U64 bit = integer_bit; bit; bit >>= 1) {
        const auto candidate = root | bit;
        if (U128{candidate} * candidate <= n) root = candidate;
    }
    // n and root are integral. sqrt(n) > root + 1/2 iff
    // n - root^2 > root. A nonzero remainder also supplies a sticky bit.
    const U128 remainder = n - U128{root} * root;
    const auto sig = (U128{root} << 64) | (U128{remainder > root} << 63) | (remainder != 0);
    return finish(*this,sig,x.e >> 1,false);
}

Binary80 Arithmetic::remainder(Binary80 dividend, Binary80 divisor, bool nearest) {
    if (unsupported(dividend) || unsupported(divisor)) {
        flags |= invalid;
        return indefinite;
    }
    if (is_nan(dividend) || is_nan(divisor)) return nan_result(*this,dividend,divisor);
    if (is_infinite(dividend) || !divisor.significand) {
        flags |= invalid;
        return indefinite;
    }
    if (tiny_input(dividend) || tiny_input(divisor)) flags |= denormal;
    if (!dividend.significand || is_infinite(divisor)) return dividend;
    const auto a = unpack(dividend), b = unpack(divisor);
    const int distance = a.e-b.e;
    if (distance < -1 || (distance == -1 && (!nearest || a.sig <= b.sig))) return dividend;
    // FPREM permits a reduction step of 32..63 positions. Leave an
    // integral number of 32-bit groups for later iterations so partial
    // reductions cannot disturb the final low three quotient bits.
    const bool partial = distance >= 64;
    const int step = partial ? 32 + (distance & 31) : distance;
    const auto numerator = U128{a.sig} << std::max(0,step);
    const auto denominator = U128{b.sig} << (step == -1);
    auto quotient = numerator / denominator;
    auto residue = numerator % denominator;
    bool minus = a.minus;
    if (partial) flags |= c2;
    else {
        if (nearest && (2*residue > denominator || (2*residue == denominator && (quotient & 1)))) {
            ++quotient;
            residue = denominator-residue;
            minus = !minus;
        }
        if (quotient & 4) flags |= c0;
        if (quotient & 2) flags |= c3;
        if (quotient & 1) flags |= c1;
    }
    // Both instructions produce exact remainders regardless of RC/PC.
    Arithmetic exact(control | 0x300);
    const auto result = finish(exact,residue << 64,a.e - std::max(0,step),minus);
    flags |= exact.flags;
    return result;
}

unsigned Arithmetic::compare(Binary80 x, Binary80 y, bool unordered) {
    if (unsupported(x) || unsupported(y) || is_nan(x) || is_nan(y)) {
        if (!unordered || unsupported(x) || unsupported(y) || signaling_nan(x) || signaling_nan(y))
            flags |= invalid;
        return 0x45;
    }
    if (tiny_input(x) || tiny_input(y)) flags |= denormal;
    if (!x.significand && !y.significand) return 0x40;
    if (negative(x) != negative(y)) return negative(x) ? 1 : 0;
    const int ex = std::max(1,exponent(x)), ey = std::max(1,exponent(y));
    if (ex == ey && x.significand == y.significand) return 0x40;
    const bool smaller = ex == ey ? x.significand < y.significand : ex < ey;
    return smaller != negative(x) ? 1 : 0;
}

} // namespace transmute::win64::x87
