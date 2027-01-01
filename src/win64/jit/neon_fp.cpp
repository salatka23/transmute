#include "win64/jit/neon.hpp"

#include "win64/jit/a64.hpp"
#include "win64/jit/chain.hpp"
#include "win64/x64/simd.hpp"

#include <bit>
#include <cstring>

namespace transmute::win64::jit {
namespace {

using U = std::uint32_t;
using Byte = std::uint8_t;
using Code = a64::Code;

// The integer-only status helper sees the original operands and the
// generated NEON result. It never evaluates a floating-point operation.
enum Format : U {
    scalar = 1u << 12, binary64 = 1u << 13, ymm = 1u << 14, vex = 1u << 15,
    memory_operand = 1u << 16, square_root = 1u << 17,
    from_integer = 1u << 18, to_integer = 1u << 19, integer64 = 1u << 20,
    compare = 1u << 21, change_precision = 1u << 22,
    minmax = 1u << 23, lane_compare = 1u << 24, signal_quiet_nan = 1u << 25,
    round_integral = 1u << 26, fused = 1u << 27,
    order_132 = 1u << 28, order_213 = 1u << 29,
    packed_integer = 1u << 30, horizontal = 1u << 31,
    // These FMA orders are mutually exclusive. Together they identify
    // the staged product and pair sums for DPPS/DPPD.
    dot_product = order_132 | order_213,
    // F16C alone combines a precision change with immediate rounding.
    // It has no VEX.vvvv source, so bit 4 selects the narrowing direction
    // and bits 5..7 hold the rounding control.
    binary16 = change_precision | round_integral,
    pack_half = 1u << 4,
    // Outside lane comparisons and FMA the signaling bit denotes DIV.
    division = signal_quiet_nan,
    // These tags are disjoint by operation. FMA needs the sign of
    // the product relative to the addend for tininess after rounding.
    multiply = order_132, opposite_first = signal_quiet_nan, alternating = integer64,
    truncate_packed = order_132
};

U descriptor(const Decoded& d) {
    const auto p = d.variant >> 8;
    const auto op = d.variant & 255;
    const bool cmp = op == 0x2e || op == 0x2f;
    const unsigned lhs = d.vex && !cmp ? d.vvvv : d.dst.reg;
    U tag = d.dst.reg | (lhs << 4) | (d.src.reg << 8);
    if (vector_half(d)) {
        tag |= binary16;
        if (d.simd_map == 3) tag |= pack_half | ((d.aux.imm & 7) << 5);
        if (d.dst.kind == Kind::Mem) tag |= memory_operand;
    } else if (d.simd_map == 2) {
        tag |= fused;
        if (op < 0xa0) tag |= order_132;
        else if (op < 0xb0) tag |= order_213;
        const unsigned form = op & 15;
        if (form >= 8 && (form & 1)) tag |= scalar;
        if (form < 8) tag |= alternating;
        const bool subtract = form < 8 ? !(form & 1) : form & 2;
        if ((form >= 12) != subtract) tag |= opposite_first;
        if (d.rex_w) tag |= binary64;
    } else if (d.simd_map == 3) {
        if (op == 0x40 || op == 0x41) tag |= dot_product;
        else {
            tag |= round_integral;
            if (op >= 10) tag |= scalar;
        }
        if (op & 1) tag |= binary64;
    } else if (op == 0x7c || op == 0x7d || op == 0xd0) {
        if (op != 0xd0) tag |= horizontal;
        if (p == 0x66) tag |= binary64;
    } else if ((op == 0x5b && p) || (op == 0xe6 && p != 0xf3)) {
        tag |= packed_integer;
        if (op == 0xe6) tag |= binary64;
    } else {
        if ((p == 0xf2 || p == 0xf3) && op != 0xe6) tag |= scalar;
        if (p == 0xf2 || p == 0x66) tag |= binary64;
    }
    if (d.vector_bits == 256) tag |= ymm;
    if (d.vex) tag |= vex;
    if (d.src.kind == Kind::Mem) tag |= memory_operand;
    if (op == 0x51) tag |= square_root;
    if (op == 0x5e) tag |= division;
    if (op == 0x59) tag |= multiply;
    if (op == 0x2a || d.variant == 0x005b) tag |= from_integer;
    if (d.variant == 0xf3e6) tag |= from_integer | binary64;
    if (op == 0x5a) tag |= change_precision;
    if (op == 0x2c || op == 0x2d) tag |= d.mmx() ? packed_integer : to_integer;
    if ((tag & packed_integer) &&
        (d.variant == 0x66e6 || d.variant == 0xf35b || (d.mmx() && op == 0x2c)))
        tag |= truncate_packed;
    // The integer operand can be one 64-bit scalar or two packed
    // dwords in a single MMX register. Ignore REX.W on packed forms.
    if (d.mmx() || (d.rex_w && (tag & scalar) && !(tag & fused))) tag |= integer64;
    if (cmp) tag |= compare | scalar;
    if (op == 0x5d || op == 0x5f) tag |= minmax;
    if (op == 0xc2) {
        const auto predicate = d.aux.imm & (d.vex ? 31 : 7);
        tag |= lane_compare;
        if (std::popcount(predicate & 0x13) & 1) tag |= signal_quiet_nan;
    }
    return tag;
}

constexpr unsigned vector_at(unsigned reg, unsigned half) {
    return (half == 0 ? offsetof(Cpu,xmm) : offsetof(Cpu,ymm_hi)) + 16 * reg;
}

// ARM's flush-to-zero bit combines input and output treatment. x64 has
// separate DAZ and FTZ controls. With FPCR.FZ clear, strip the mantissa
// from exponent-zero inputs for DAZ, preserving the original sign bit.
void denormals_are_zero(Code& a, bool wide, U vector) {
    a.emit((wide ? 0x4f415402 : 0x4f215402) | (vector << 5)); // SHL v2,vN,#1
    a.emit(wide ? 0x6f4b0442 : 0x6f280442); // USHR v2,v2,#53/24
    a.emit(wide ? 0x4ee09842 : 0x4ea09842); // CMEQ v2,v2,#0
    a.emit(wide ? 0x6f7f0442 : 0x6f3f0442); // USHR v2,v2,#1
    a.emit(0x4e621c00 | (vector << 5) | vector); // BIC vN.16B,vN.16B,v2.16B
}

// SSE predicates select the same four relations under either quiet or
// signaling NaN handling. Compute all masks in NEON. The status helper
// separately applies Intel's signaling policy to the original inputs.
void select_lanes(Code& a, const Decoded& d, U tag) {
    constexpr U eq = 0x4e20e400, ge = 0x6e20e400, gt = 0x6ea0e400;
    const U format = (tag & scalar ? 1u << 28 : 0) | (tag & binary64 ? 1u << 22 : 0);
    const auto test = [&](U op, U dst, U x, U y) {
        a.emit(op | format | (y << 16) | (x << 5) | dst);
    };
    if (tag & minmax) {
        const bool minimum = (d.variant & 255) == 0x5d;
        test(gt,2,minimum ? 1 : 0,minimum ? 0 : 1);
        a.emit(0x6e611c02); // BSL v2,v0,v1 selects the second source on equality or NaN.
        return;
    }
    const U predicate = d.aux.imm & (d.vex ? 15 : 7);
    switch (predicate) {
    case 0: case 4: test(eq,2,0,1); break;
    case 1: case 5: test(gt,2,1,0); break;
    case 2: case 6: test(ge,2,1,0); break;
    case 3: case 7:
        test(eq,2,0,0);
        test(eq,3,1,1);
        a.emit(0x4e231c42); // AND, both ordered
        break;
    case 8: case 12:
        test(gt,2,0,1);
        test(gt,3,1,0);
        a.emit(0x4ea31c42); // ORR, ordered and unequal
        break;
    case 9: case 13: test(ge,2,0,1); break;
    case 10: case 14: test(gt,2,0,1); break;
    case 11: case 15: a.emit(0x4f00e402); break; // MOVI v2.16B,#0
    }
    if ((predicate >= 3 && predicate <= 6) || (predicate >= 8 && predicate <= 10) || predicate == 15)
        a.emit(0x6e205842); // MVN
}

// v3 is the old destination, v0 is VEX.vvvv and v1 is ModRM.r/m.
// Keep one destination register v2 for both scalar and vector results.
void multiply_add(Code& a, const Decoded& d, U tag) {
    const U x = tag & order_132 ? 3 : 0;
    const U y = tag & order_213 ? 3 : 1;
    const U z = tag & order_132 ? 0 : tag & order_213 ? 1 : 3;
    const U format = tag & binary64 ? 1u << 22 : 0;
    const U form = d.variant & 15;
    const auto negate = [&](U v) { a.emit(0x6ea0f800 | format | (v << 5) | v); }; // FNEG
    if (form >= 12) negate(x);
    if (form < 8) { // ADDSUB and SUBADD alternate sign bits in the addend.
        const U shift = (tag & binary64) || (form & 1) ? 63 : 31;
        a.imm(9,Va{1} << shift);
        a.emit(0x6f00e404); // MOVI v4.2D,#0
        if (tag & binary64) a.emit(0x4e081d24 | ((form & 1) << 20)); // INS v4.d[lane],x9
        else a.emit(0x4e080d24); // DUP v4.2D,x9
        a.emit(0x6e241c00 | (z << 5) | z); // EOR vZ,vZ,v4
    } else if (form & 2) negate(z);
    if (tag & scalar) a.emit(0x1f000002 | format | (y << 16) | (z << 10) | (x << 5)); // FMADD
    else {
        a.emit(0x4ea01c02 | (z << 16) | (z << 5)); // MOV v2,vZ
        a.emit(0x4e20cc02 | format | (y << 16) | (x << 5)); // FMLA
    }
}

// Vector packed FP-to-int32 conversion (CVTTPS2DQ/CVTPS2DQ/CVTTPD2DQ/CVTPD2DQ
// and MMX equivalents). Normal in-range lanes run purely in NEON without
// per-lane MSR/MRS FPSR serialization. If any lane raises IOC or (for doubles)
// overflows int32, commit_fp runs an exact integer-only per-lane fixup that
// substitutes 0x80000000 and suppresses inexact on invalid lanes.
void packed_convert(Code& a, U tag, U half) {
    const bool wide = (tag & binary64) != 0;
    const bool truncate = (tag & truncate_packed) != 0;
    if (!wide) {
        if (!truncate) {
            a.emit(0x6e219820u); // FRINTX v0.4S, v1.4S
            a.emit(0x4ea1b800u); // FCVTZS v0.4S, v0.4S
        } else {
            a.emit(0x4ea1b820u); // FCVTZS v0.4S, v1.4S
        }
        a.mem(0x3d800000u, 0, 31, 16 * half, 16);
    } else {
        if (!truncate) a.emit(0x6e619821u); // FRINTX v1.2D, v1.2D
        a.emit(0x4ee1b820u); // FCVTZS v0.2D, v1.2D
        a.emit(0x0ea12802u); // XTN    v2.2S, v0.2D
        a.emit(0x0f20a443u); // SXTL   v3.2D, v2.2S (SSHLL #0)
        // Check that every int64 lane round-trips cleanly through int32.
        if (half == 0) {
            a.emit(0x6ee08c65u); // CMEQ v5.2D, v3.2D, v0.2D
        } else {
            a.emit(0x6ee08c63u); // CMEQ v3.2D, v3.2D, v0.2D
            a.emit(0x4e231ca5u); // AND  v5.16B, v5.16B, v3.16B
        }
        a.mem(0xfd000000u, 2, 31, 8 * half, 8);
    }
}

// fp_status(Frame, Cpu, tag, x10, sp + result) with the guest registers in Cpu.
void call_status(Code& a, U tag, U result, U frame) {
    a.imm(9,tag);
    a.offset(11,31,result);
    a.load(16,frame,offsetof(Frame,fp_status));
    a.load(17,frame,offsetof(Frame,stubs));
    a.load(17,17,offsetof(ArenaStubs,cpu_call));
    a.call(17);
}

// The dot-product temporary contains results, products, first pair sums
// (32 bytes each) and an immediate. Nothing is visible before commit_fp.
constexpr unsigned product_at = 32, pairs_at = 64, mask_at = 96;
void dot_multiply(Code& a, const Decoded& d, bool wide, U half) {
    // Clear BOTH inactive operands before multiplication, so even an
    // infinity or signaling NaN in a deselected lane cannot raise IOC.
    for (U i = 0; i < (wide ? 2u : 4u); ++i) if (!(d.aux.imm & (0x10u << i))) {
        const auto clear = wide ? 0x4e081fe0 | (i << 20) : 0x4e041fe0 | (i << 19);
        a.emit(clear); // INS v0.S[i],wzr or v0.D[i],xzr
        a.emit(clear | 1);
    }
    a.emit(wide ? 0x6e61dc00 : 0x6e21dc00); // FMUL v0,v0,v1
    a.mem(0x3d800000,0,31,product_at+half*16,16);
}
void dot_add(Code& a, U tag, U frame) {
    const bool wide = tag & binary64;
    const auto intermediate = [&] {
        const auto skip = a.mark();
        a.emit(0xb400000f); // CBZ x15,skip (neither DAZ nor FTZ)
        denormals_are_zero(a,wide,0);
        a.fix19(skip,a.mark());
    };
    // If ARM observed underflow, a product equal to the smallest normal
    // can still require FTZ before FADDP. Correct just those products
    // through the integer status helper, preserving the guest and host
    // FP environments and the live DAZ/FTZ controls around the call.
    a.emit(0xd53b4430); // MRS x16,FPSR
    a.extract(9,16,1,3);
    const auto ordinary = a.mark();
    a.emit(0xb4000009); // CBZ x9,ordinary
    a.emit(0xa9bd2fea); // STP x10,x11,[sp,#-48]!
    a.emit(0xa90143ec); // STP x12,x16,[sp,#16]
    a.store(15,31,32);
    a.emit(0xd51b440a); // MSR FPCR,x10
    a.emit(0xd51b442b); // MSR FPSR,x11
    a.mov(10,16);
    call_status(a,tag | fused,48,frame); // private pre-addition phase
    a.load(15,31,32);
    a.emit(0xa94143ec); // LDP x12,x16,[sp,#16]
    a.emit(0xa8c32fea); // LDP x10,x11,[sp],#48
    a.emit(0xd51b440c); // MSR FPCR,x12
    a.emit(0xd51b4430); // MSR FPSR,x16
    a.fix19(ordinary,a.mark());
    for (U half = 0; half < (tag & ymm ? 2u : 1u); ++half) {
        a.mem(0x3dc00000,0,31,product_at+half*16,16);
        intermediate();
        a.emit(wide ? 0x6e60d400 : 0x6e20d400); // FADDP v0,v0,v0
        if (!wide) {
            a.mem(0x3d800000,0,31,pairs_at+half*16,16);
            intermediate();
            a.emit(0x6e20d400); // FADDP v0.4S,v0.4S,v0.4S
        }
        a.mem(0x3d800000,0,31,half*16,16);
    }
}

U fp_word(const Decoded& d, U tag) {
    const bool one = tag & scalar;
    U op;
    switch (d.variant & 255) {
    case 8: case 9: case 10: case 11:
        // FRINTI suppresses precision and FRINTX reports it.
        if (d.aux.imm & 8) op = one ? 0x1e27c022 : 0x6ea19820;
        else op = one ? 0x1e274022 : 0x6e219820;
        break;
    case 0x2a:
        op = d.mmx() ? 0x4e21d820 : 0x1e220122 | (tag & integer64 ? 1u << 31 : 0);
        break; // SCVTF v0,v1 or SCVTF s2,w9
    case 0x2c: case 0x2d:
        op = 0x1e380029 | (tag & integer64 ? 1u << 31 : 0); break; // FCVTZS w9,s1
    case 0x2e: op = 0x1e212000; break; // FCMP s0,s1
    case 0x2f: op = 0x1e212010; break; // FCMPE s0,s1
    case 0x51: op = one ? 0x1e21c022 : 0x6ea1f820; break; // FSQRT
    case 0x58: op = one ? 0x1e212802 : 0x4e21d400; break; // FADD
    case 0x59: op = one ? 0x1e210802 : 0x6e21dc00; break; // FMUL
    case 0x5a:
        if (one) return tag & binary64 ? 0x1e624022 : 0x1e22c022; // FCVT s2,d1 or d2,s1
        return tag & binary64 ? 0x0e616820 : 0x0e617820; // FCVTN or FCVTL
    case 0x7c: op = 0x4e21d440; break; // FADD v0,v2,v1 after even/odd separation
    case 0x7d: op = 0x4ea1d440; break; // FSUB v0,v2,v1
    case 0xd0: op = 0x4e21d400; break; // FADD v0,v0,v1 after alternating signs
    case 0x5b: case 0xe6: op = 0x4e21d820; break; // SCVTF .4S or .2D
    case 0x5c: op = one ? 0x1e213802 : 0x4ea1d400; break; // FSUB
    case 0x5e: op = one ? 0x1e211802 : 0x6e21fc00; break; // FDIV
    default: throw std::logic_error("unhandled NEON FP operation");
    }
    return op | (tag & binary64 ? 1u << 22 : 0);
}

template<class T> T bits(const Byte* src) {
    T value;
    std::memcpy(&value,src,sizeof(value));
    return value;
}

// Pure-integer exact IEEE-754 -> int32 conversion used only when hardware
// reports IOC or a double->int32 range overflow, preserving exact x86
// indefinite (0x80000000) and per-lane IE/PE exception semantics.
template<class T>
unsigned packed_integer_fixup(Frame* f, const Cpu* cpu, unsigned tag, Byte* result) {
    constexpr unsigned frac_bits = sizeof(T) == 4 ? 23 : 52;
    constexpr int bias = sizeof(T) == 4 ? 127 : 1023;
    constexpr unsigned exp_mask = sizeof(T) == 4 ? 0xffu : 0x7ffu;
    constexpr T sign_bit = T{1} << (8 * sizeof(T) - 1);
    constexpr T frac_mask = (T{1} << frac_bits) - 1;
    const unsigned source = (tag >> 8) & 15;
    const bool truncate = (tag & truncate_packed) != 0;
    const unsigned mode = truncate ? 3u : ((cpu->mxcsr >> 13) & 3u);
    const bool daz = (cpu->mxcsr & 64) != 0;
    const unsigned count = (tag & integer64) ? 2u :
                           (tag & binary64) ? (tag & ymm ? 4u : 2u) :
                           (tag & ymm ? 8u : 4u);
    unsigned raised = 0;
    for (unsigned lane = 0; lane < count; ++lane) {
        const unsigned off = lane * sizeof(T);
        const Byte* src = (tag & memory_operand) ? f->vector_scratch + off :
                          (off < 16 ? cpu->xmm[source] : cpu->ymm_hi[source]) + (off & 15);
        const T raw = bits<T>(src);
        const bool neg = (raw & sign_bit) != 0;
        const unsigned exp = static_cast<unsigned>((raw >> frac_bits) & exp_mask);
        const T frac = raw & frac_mask;
        auto put_lane = [&](U v) { std::memcpy(result + 4 * lane, &v, 4); };

        if (exp == exp_mask) {
            raised |= 1;
            put_lane(0x80000000u);
            continue;
        }
        if (exp == 0 && (frac == 0 || daz)) {
            put_lane(0);
            continue;
        }
        const T sig = exp == 0 ? frac : (T{1} << frac_bits) | frac;
        const int power = (exp == 0 ? 1 : static_cast<int>(exp)) - bias - static_cast<int>(frac_bits);
        std::uint64_t mag = 0;
        bool inexact = false;
        const std::uint64_t limit = neg ? 0x80000000ULL : 0x7fffffffULL;
        if (power >= 0) {
            if (power + static_cast<int>(frac_bits) >= 32 || (static_cast<std::uint64_t>(sig) << power) > limit) {
                raised |= 1;
                put_lane(0x80000000u);
                continue;
            }
            mag = static_cast<std::uint64_t>(sig) << power;
        } else {
            const unsigned shift = static_cast<unsigned>(-power);
            const std::uint64_t usig = static_cast<std::uint64_t>(sig);
            mag = shift >= 64 ? 0ULL : (usig >> shift);
            const std::uint64_t rem = shift >= 64 ? usig : (usig & ((1ULL << shift) - 1));
            if (rem != 0) {
                inexact = true;
                bool inc = false;
                if (mode == 0) {
                    if (shift < 64) {
                        const std::uint64_t half_bit = 1ULL << (shift - 1);
                        inc = rem > half_bit || (rem == half_bit && (mag & 1ULL));
                    }
                } else if (mode == 1) {
                    inc = neg;
                } else if (mode == 2) {
                    inc = !neg;
                }
                if (inc) ++mag;
            }
            if (mag > limit) {
                raised |= 1;
                put_lane(0x80000000u);
                continue;
            }
        }
        if (inexact) raised |= 32;
        const U out = neg ? static_cast<U>(0u - static_cast<U>(mag)) : static_cast<U>(mag);
        put_lane(out);
    }
    return raised;
}

template<class T> constexpr bool subnormal(T value) {
    constexpr T sign = T{1} << (8 * sizeof(T) - 1);
    constexpr T min_normal = T{1} << (sizeof(T) == 4 ? 23 : 52);
    const T magnitude = value & ~sign;
    return magnitude && magnitude < min_normal;
}

// FTZ applies only to masked underflow. Otherwise an exact denormal
// result also traps, even when ARM reports neither UFC nor IXC.
template<class T> T tiny_result(T value, unsigned mxcsr, unsigned& raised) {
    if (!subnormal(value)) return value;
    if (!(mxcsr & 0x800)) raised |= 16;
    else if (mxcsr & 0x8000) {
        raised |= 16 | 32;
        return value & (T{1} << (8*sizeof(T)-1));
    }
    return value;
}

// ARM reports underflow before rounding. Intel SDM Vol. 1 §4.9.1.5
// tests the magnitude rounded to the target precision with unbounded
// exponent. Reconstruct the x64 exception from the original lane bits.
// Returns true if the rounded result is tiny (including exact results).
template<class In>
bool tiny_conversion(In raw, unsigned mode, unsigned mxcsr, unsigned& raised) {
    constexpr unsigned source = sizeof(In) == 8 ? 52 : 23;
    constexpr unsigned target = sizeof(In) == 8 ? 23 : 10;
    constexpr unsigned limit = sizeof(In) == 8 ? 1023-126 : 127-14;
    constexpr In sign = In{1} << (8*sizeof(In)-1);
    constexpr In normal = In{limit} << source;
    constexpr In step = In{1} << (source-target);
    const In mag = raw & ~sign;
    if (!mag || mag >= normal) return false;
    if (subnormal(raw)) {
        if (mxcsr & 64) return false;
        raised |= 2;
    }
    const bool away = mode == (raw & sign ? 1u : 2u);
    if ((!mode && mag >= normal-step/2) || (away && mag > normal-step)) return false;
    // Exact subnormal multiples lose no low bits in the destination.
    const auto exponent = unsigned(mag >> source);
    if (!(mxcsr & 0x800) || exponent < limit-target ||
        (mag & ((In{1} << (source + limit - target - exponent))-1))) raised |= 16;
    return true;
}

// A widening input spans one half as many bytes as its result. A narrow
// conversion reverses this, so its denormal and FTZ checks cannot use the
// same element size. FCVT preserves the representable NaN payload bits.
template<class In, class Out>
unsigned conversion_status(Frame* f, const Cpu* cpu, unsigned tag, Byte* result) {
    const unsigned source = (tag >> 8) & 15;
    const unsigned count = tag & scalar ? 1 : tag & ymm ? 4 : 2;
    unsigned raised = 0;
    for (unsigned lane = 0; lane < count; ++lane) {
        const unsigned offset = lane * sizeof(In);
        const auto src = tag & memory_operand ? f->vector_scratch + offset :
                         (offset < 16 ? cpu->xmm[source] : cpu->ymm_hi[source]) + (offset & 15);
        const auto raw = bits<In>(src);
        if constexpr (sizeof(In) == 8) {
            if (tiny_conversion(raw,(cpu->mxcsr >> 13) & 3,cpu->mxcsr,raised) &&
                (cpu->mxcsr & 0x8800) == 0x8800) {
                const Out zero = raw >> 32 & 0x80000000;
                std::memcpy(result+lane*sizeof(Out),&zero,sizeof(Out));
                raised |= 16 | 32;
            }
        } else if (!(cpu->mxcsr & 64) && subnormal(raw)) raised |= 2;
    }
    if (!(tag & scalar) && sizeof(Out) == 4) {
        const auto bytes = count * sizeof(Out);
        std::memset(result + bytes,0,32 - bytes);
    }
    return raised;
}

// Intel SDM Vol. 1 §4.9.1.5. Only inspect the exact product when
// hardware reports an underflow. Measure it in units of the smallest
// subnormal. The third input of an FMA is already an exact integer in
// those units. Its addition can change the integer part and the sign,
// but never the fractional bits used to decide tininess.
template<class T>
bool inexact_tiny(T x, T y, T z, bool opposite, T value, unsigned mxcsr) {
    constexpr int fraction = sizeof(T) == 4 ? 23 : 52;
    constexpr int bias = sizeof(T) == 4 ? 127 : 1023;
    constexpr T sign = T{1} << (8 * sizeof(T) - 1);
    constexpr T normal = T{1} << fraction;
    const auto exponent = [](T v) { return int((v & ~sign) >> fraction); };
    const auto significand = [&](T v) {
        if (exponent(v)) return normal | (v & (normal-1));
        return mxcsr & 64 ? T{} : v & ~sign;
    };
    const auto power = [&](T v) { return exponent(v) ? exponent(v)-1 : 0; };
    const int shift = bias+fraction-1-power(x)-power(y);
    if (shift <= 0) return false; // exact multiple of the gradual spacing
    const auto product = __uint128_t{significand(x)} * significand(y);
    const auto whole = shift < 128 ? product >> shift : 0;
    const auto remainder = shift < 128 ? product-(whole << shift) : product;
    if (!remainder) return false;
    // At most 106 product bits are in play. A larger addend could
    // not cancel to within one ULP of the normal boundary.
    if (power(z) > fraction+2) return false;
    const auto addend = __int128_t{significand(z)} << power(z);
    const bool subtract = bool((x ^ y ^ z) & sign) != opposite;
    const auto sum = __int128_t(whole) + (subtract ? -addend : addend);
    // A negative integer plus a nonzero fraction f has magnitude
    // (-integer - 1) + (1 - f).
    const auto units = sum < 0 ? -sum-1 : sum;
    if (units != normal-1) return units < normal;
    const auto mode = (mxcsr >> 13) & 3;
    const bool away = mode == (value & sign ? 1u : 2u);
    if (mode && !away) return true;
    if (shift > 108) return sum >= 0;
    const auto denominator = __uint128_t{1} << shift;
    const auto part = sum < 0 ? denominator-remainder : remainder;
    // Immediately below the boundary the unbounded ULP is 1/2.
    // Nearest-even crosses at 3/4, rounding away crosses above 1/2.
    return away ? 2*part <= denominator : 4*part < 3*denominator;
}

// Distinguish an exact minimum-normal quotient from one rounded up
// by the gradual store, even with other underflowing lanes present.
template<class T>
bool quotient_below_normal(T x, T y) {
    constexpr int fraction = sizeof(T) == 4 ? 23 : 52;
    constexpr int bias = sizeof(T) == 4 ? 127 : 1023;
    constexpr T sign = T{1} << (8 * sizeof(T) - 1);
    constexpr T normal = T{1} << fraction;
    const T a = x & ~sign, b = y & ~sign;
    const int ea = a >> fraction, eb = b >> fraction;
    const int power = (ea ? ea : 1) - (eb ? eb : 1) + bias-1;
    if (power > fraction) return false;
    if (power < -fraction) return true;
    const auto left = __uint128_t{ea ? normal | (a & (normal-1)) : a};
    const auto right = __uint128_t{eb ? normal | (b & (normal-1)) : b};
    return power >= 0 ? (left << power) < right : left < (right << -power);
}

// Pre-addition phase for a dot-product half. The final status pass
// reconstructs UE from the original operands, even if an intermediate
// was replaced by a signed zero here.
template<class T>
void dot_flush(Frame* f, const Cpu* cpu, unsigned tag, unsigned half, Byte* result) {
    constexpr T sign = T{1} << (8 * sizeof(T) - 1);
    constexpr T normal = T{1} << (sizeof(T) == 4 ? 23 : 52);
    if ((cpu->mxcsr & 0x8800) != 0x8800) return;
    const auto src = [&](unsigned reg) { return half ? cpu->ymm_hi[reg] : cpu->xmm[reg]; };
    const auto lhs = src((tag >> 4) & 15);
    const auto rhs = tag & memory_operand ? f->vector_scratch + half*16 : src((tag >> 8) & 15);
    auto* products = result+product_at+16*half;
    for (unsigned i = 0; i < 16; i += sizeof(T)) {
        const auto value = bits<T>(products+i);
        if ((value & ~sign) == normal &&
            inexact_tiny(bits<T>(lhs+i),bits<T>(rhs+i),T{0},false,value,cpu->mxcsr)) {
            const T zero = value & sign;
            std::memcpy(products+i,&zero,sizeof(zero));
        }
    }
}

// Process integer representations only. Hardware performed all multiplies
// and adds. Reconstruct the x86 indefinite NaN and use deterministic left
// precedence when horizontal NaN propagation is implementation dependent.
template<class T>
unsigned dot_status(Frame* f, const Cpu* cpu, unsigned tag, Byte* result, bool underflow) {
    constexpr T sign = T{1} << (8 * sizeof(T) - 1);
    constexpr T quiet = T{1} << (sizeof(T) == 4 ? 22 : 51);
    constexpr T exponent = sign - 2*quiet;
    constexpr unsigned count = 16/sizeof(T);
    const auto control = result[mask_at];
    unsigned raised{};
    const auto stage = [&](T x, T y, T value) -> T {
        const auto nan = [](T v) { return (v & ~sign) > exponent; };
        if (nan(value)) return nan(x) ? x | quiet : nan(y) ? y | quiet : sign | exponent | quiet;
        if (!(cpu->mxcsr & 64) && (subnormal(x) || subnormal(y))) raised |= 2;
        return tiny_result(value,cpu->mxcsr,raised);
    };
    for (unsigned base = 0; base < (tag & ymm ? 32u : 16u); base += 16) {
        const auto src = [&](unsigned reg) { return base ? cpu->ymm_hi[reg] : cpu->xmm[reg]; };
        const auto lhs = src((tag >> 4) & 15);
        const auto rhs = tag & memory_operand ? f->vector_scratch + base : src((tag >> 8) & 15);
        T v[count]{};
        for (unsigned i = 0; i < count; ++i) if (control & (0x10u << i)) {
            const auto offset = i*sizeof(T);
            const auto x = bits<T>(lhs+offset), y = bits<T>(rhs+offset);
            const auto product = bits<T>(result+product_at+base+offset);
            if (underflow && (product & ~sign) <= 2*quiet &&
                inexact_tiny(x,y,T{0},false,product,cpu->mxcsr)) raised |= 16;
            v[i] = stage(x,y,product);
        }
        if constexpr (count == 4) {
            v[0] = stage(v[0],v[1],bits<T>(result+pairs_at+base));
            v[1] = stage(v[2],v[3],bits<T>(result+pairs_at+base+sizeof(T)));
        }
        const auto value = stage(v[0],v[1],bits<T>(result+base));
        for (unsigned i = 0; i < count; ++i) {
            const T out = control & (1u << i) ? value : 0;
            std::memcpy(result+base+i*sizeof(T),&out,sizeof(T));
        }
    }
    return raised;
}

// x86 and ARM use different NaN propagation and indefinite NaN encodings.
// Translate them without disturbing the live Darwin FP exception state.
template<class T>
unsigned normalize(Frame* f, const Cpu* cpu, unsigned tag, Byte* result, bool underflow) {
    constexpr T sign = T{1} << (8 * sizeof(T) - 1);
    constexpr T quiet = T{1} << (sizeof(T) == 4 ? 22 : 51);
    constexpr T exponent = sign - 2*quiet;
    constexpr T mantissa = 2*quiet - 1;
    const auto nan = [](T v) { return (v & exponent) == exponent && (v & mantissa); };
    const auto first = (tag >> 4) & 15, second = (tag >> 8) & 15;
    const unsigned bytes = tag & scalar ? sizeof(T) : tag & ymm ? 32 : 16;
    unsigned raised = 0;
    for (unsigned i = 0; i < bytes; i += sizeof(T)) {
        const auto src = [&](unsigned reg) { return (i < 16 ? cpu->xmm[reg] : cpu->ymm_hi[reg]) + (i & 15); };
        const auto right = tag & memory_operand ? f->vector_scratch + i : src(second);
        T x, y;
        if (tag & horizontal) {
            const auto group = (i & 8) ? right : src(first);
            const auto pair = group - (i & 15) + ((2*i) & 15);
            x = bits<T>(pair);
            y = bits<T>(pair+sizeof(T));
        } else {
            x = tag & square_root ? 0 : bits<T>(src(first));
            y = bits<T>(right);
        }
        if (tag & fused) {
            const T dest = bits<T>(src(tag & 15));
            if (nan(x) || nan(y) || nan(dest)) {
                if ((nan(x) && !(x & quiet)) || (nan(y) && !(y & quiet)) ||
                    (nan(dest) && !(dest & quiet))) raised |= 1;
                // FMA propagation follows multiplicand, multiplier, addend.
                const T left = tag & order_132 ? dest : x;
                const T right = tag & order_213 ? dest : y;
                const T addend = tag & order_132 ? x : tag & order_213 ? y : dest;
                const T value = (nan(left) ? left : nan(right) ? right : addend) | quiet;
                std::memcpy(result + i,&value,sizeof(T));
                continue;
            }
            if (nan(bits<T>(result+i))) {
                // Invalid takes priority over a denormal operand in this
                // lane, including the third input of 0*infinity + z.
                raised |= 1;
                const T indefinite = sign | exponent | quiet;
                std::memcpy(result+i,&indefinite,sizeof(T));
                continue;
            }
            if (!(cpu->mxcsr & 64) && subnormal(dest)) raised |= 2;
        }
        if (!(cpu->mxcsr & 64) && (subnormal(x) || subnormal(y))) {
            const bool negative_root = (tag & square_root) && (y & sign);
            const bool zero_divisor = (tag & (division | lane_compare | fused)) == division && !(y & ~sign);
            if (!nan(x) && !nan(y) && !negative_root && !zero_divisor) raised |= 2;
        }
        if (tag & compare) continue; // The generated result contains NZCV.
        if (tag & (minmax | lane_compare)) {
            const bool signal = tag & (minmax | signal_quiet_nan);
            if ((nan(x) && (signal || !(x & quiet))) || (nan(y) && (signal || !(y & quiet)))) raised |= 1;
            continue; // Neither a comparison mask nor a selected payload is an arithmetic NaN.
        }
        T value = bits<T>(result + i);
        if (nan(value)) {
            value = nan(x) ? x | quiet : nan(y) ? y | quiet : sign | exponent | quiet;
        } else {
            if (underflow && (value & ~sign) <= 2*quiet) {
                if (tag & (multiply | fused)) {
                    const T dest = bits<T>(src(tag & 15));
                    const T left = (tag & fused) && (tag & order_132) ? dest : x;
                    const T right = tag & order_213 ? dest : y;
                    const T z = !(tag & fused) ? 0 : tag & order_132 ? x : tag & order_213 ? y : dest;
                    const bool flip = bool(tag & opposite_first) !=
                                      bool((tag & alternating) && ((i/sizeof(T)) & 1));
                    if (inexact_tiny(left,right,z,flip,value,cpu->mxcsr)) {
                        raised |= 16;
                        if ((cpu->mxcsr & 0x8800) == 0x8800) value &= sign;
                    }
                } else if ((tag & division) && (cpu->mxcsr & 0x8800) == 0x8800 &&
                           (value & ~sign) == 2*quiet && quotient_below_normal(x,y)) value &= sign;
            }
            value = tiny_result(value,cpu->mxcsr,raised);
        }
        std::memcpy(result + i,&value,sizeof(T));
    }
    return raised;
}

} // namespace

bool fp_direct(const Decoded& d) {
    return neon_fp(d) && !d.mmx() && !vector_half(d);
}

FpShape fp_shape(const Decoded& d) {
    const auto tag = descriptor(d);
    FpShape s;
    s.scalar = tag & scalar;
    s.wide = tag & binary64;
    s.wide_result = tag & change_precision ? !s.wide : s.wide;
    s.fused = tag & fused;
    if (s.fused && !(tag & (scalar | alternating)) && !(d.variant & 2))
        s.addend = tag & order_132 ? 1 : tag & order_213 ? 2 : 3;
    s.compares = tag & compare;
    s.reads_first = !(tag & (square_root | to_integer | from_integer | change_precision |
                             round_integral | packed_integer));
    s.to_gpr = tag & to_integer;
    s.from_gpr = (tag & from_integer) && s.scalar && d.src.kind != Kind::Mem;
    s.gpr64 = tag & integer64;
    s.half_source = d.variant == 0x005a || d.variant == 0xf3e6;
    s.half_result = !s.scalar && s.wide && (tag & (packed_integer | change_precision));
    s.never_raises = d.variant == 0xf3e6 || ((tag & from_integer) && s.scalar && s.wide && !s.gpr64);
    s.checks_nan = s.fused || (tag & dot_product) == dot_product || (d.variant & 255) == 0xd0;
    return s;
}

void emit_fp_direct(Code& a, const Decoded& d, const FpOperands& v) {
    const auto tag = descriptor(d);
    const auto op = d.variant & 255;
    const bool one = tag & scalar, wide = tag & binary64;
    const U type = wide ? 1u << 22 : 0;
    const auto unary = [&](U word, U rd, U rn) { a.emit(word | type | (rn << 5) | rd); };
    const auto binary = [&](U word, U rd, U rn, U rm) { a.emit(word | type | (rm << 16) | (rn << 5) | rd); };
    // Temporaries that no cached value occupies.
    constexpr U t0 = 16, t1 = 17;

    // Alternate the sign of the addend. NaN payloads, including their
    // original signs, are handled by replaying the group on a NaN result.
    const auto alternate = [&](U source, bool odd) {
        a.imm(9,Va{1} << (wide || odd ? 63 : 31));
        if (!wide) a.emit(0x4e080d20 | v.rd); // DUP Vd.2D,x9
        else if (!odd) a.fmov_to_vector(v.rd,9);
        else {
            a.zero_v(v.rd);
            a.emit(0x4e181d20 | v.rd); // INS Vd.D[1],x9
        }
        a.emit(0x6e201c00 | (source << 16) | (v.rd << 5) | v.rd);
    };
    if ((tag & dot_product) == dot_product) {
        // Do not evaluate disabled products, even for an infinity or sNaN.
        // Match the x86 reduction tree, independently in each YMM half.
        const U lanes = wide ? 2 : 4;
        const auto clear = [&](U r, U i) {
            a.emit((wide ? 0x4e081fe0 | (i << 20) : 0x4e041fe0 | (i << 19)) | r);
        };
        U x = v.first, y = v.second;
        for (U i = 0; i < lanes; ++i) if (!(d.aux.imm & (0x10u << i))) {
            if (x != t0) {
                a.mov_v(t0,x);
                a.mov_v(t1,y);
                x = t0;
                y = t1;
            }
            clear(x,i);
            clear(y,i);
        }
        binary(0x6e20dc00,v.rd,x,y);
        binary(0x6e20d400,v.rd,v.rd,v.rd);
        if (!wide) binary(0x6e20d400,v.rd,v.rd,v.rd);
        for (U i = 0; i < lanes; ++i) if (!(d.aux.imm & (1u << i))) clear(v.rd,i);
        return;
    }
    if (op == 0xd0) {
        alternate(v.second,false);
        return binary(0x4e20d400,v.rd,v.first,v.rd);
    }

    if (tag & fused) {
        const U x = tag & order_132 ? v.third : v.first;
        const U y = tag & order_213 ? v.third : v.second;
        const U z = tag & order_132 ? v.first : tag & order_213 ? v.second : v.third;
        const bool minus_product = (d.variant & 15) >= 12, minus_addend = d.variant & 2;
        if (one) { // FMADD, FMSUB (z - xy), FNMADD (-z - xy) or FNMSUB (xy - z)
            const U word = 0x1f000000 | (minus_addend ? 1u << 21 : 0) |
                (minus_product != minus_addend ? 1u << 15 : 0);
            return binary(word | (z << 10), v.rd, x, y);
        }
        if (tag & alternating) alternate(z,d.variant & 1);
        else if (minus_addend) unary(0x6ea0f800,v.rd,z); // FNEG
        else a.mov_v(v.rd,z);
        return binary(minus_product ? 0x4ea0cc00 : 0x4e20cc00,v.rd,x,y); // FMLS or FMLA
    }
    if (tag & round_integral) {
        constexpr U scalars[]{0x1e244000,0x1e254000,0x1e24c000,0x1e25c000}; // FRINTN, M, P, Z
        constexpr U vectors[]{0x4e218800,0x4e219800,0x4ea18800,0x4ea19800};
        const bool quiet = d.aux.imm & 8, nearest = (d.aux.imm & 4) || !(d.aux.imm & 3);
        if (!quiet) {
            // FRINTM/P/Z do not report precision. Whether an input is
            // integral is independent of the rounding direction, so let
            // FRINTX supply IXC even when we need a different result.
            unary(one ? 0x1e274000 : 0x6e219800,nearest ? v.rd : t0,v.second);
            if (nearest) return;
        }
        return unary((one ? scalars : vectors)[nearest ? 0 : d.aux.imm & 3],v.rd,v.second);
    }
    if (tag & lane_compare) {
        constexpr U eq = 0x4e20e400, ge = 0x6e20e400, gt = 0x6ea0e400;
        const U form = one ? 1u << 28 : 0;
        const U predicate = d.aux.imm & (d.vex ? 15 : 7);
        const U x = v.first, y = v.second;
        // Even a constant predicate observes exceptional operands. A
        // signaling equality also needs an ordered test since FCMEQ alone
        // leaves IOC clear for qNaNs. Exact replay settles any exceptions.
        const bool signal = tag & signal_quiet_nan;
        const bool equality = !(predicate & 8) && ((predicate & 3) == 0 || (predicate & 3) == 3);
        if (one && v.scratch_nzcv && (predicate >= 3 || (signal && equality))) {
            // FCMP(E) has the desired signaling behavior even for constant
            // predicates. MI/LS exclude unordered, LT/LE include it.
            binary(signal ? 0x1e202010 : 0x1e202000,0,x,y);
            if (predicate == 11) return a.zero_v(v.rd);
            if (predicate == 15) a.imm(9,~Va{0});
            else {
                constexpr U zr = 31, cond[]{0,4,9,6,1,5,8,7,0,11,13,0,1,10,12,0};
                a.rr(0x5a800000 | ((cond[predicate] ^ 1) << 12),9,zr,zr,wide); // CSETM
                if (predicate == 8) a.rr(0x5a807000,9,9,zr,wide); // unordered or equal
                if (predicate == 12) a.csel(9,9,zr,7,wide);      // ordered and not equal
            }
            return a.fmov_to_vector(v.rd,9,wide);
        }
        if ((predicate & 11) == 11 || (signal && equality))
            binary((signal ? ge : eq) | form,t0,x,y);
        switch (predicate) {
        case 0: case 4: binary(eq | form,v.rd,x,y); break;
        case 1: case 5: binary(gt | form,v.rd,y,x); break;
        case 2: case 6: binary(ge | form,v.rd,y,x); break;
        case 3: case 7:
            binary(eq | form,t0,x,x);
            binary(eq | form,t1,y,y);
            a.emit(0x4e201c00 | (t1 << 16) | (t0 << 5) | v.rd); // AND, both ordered
            break;
        case 8: case 12:
            binary(gt | form,t0,x,y);
            binary(gt | form,t1,y,x);
            a.emit(0x4ea01c00 | (t1 << 16) | (t0 << 5) | v.rd); // ORR, ordered and unequal
            break;
        case 9: case 13: binary(ge | form,v.rd,x,y); break;
        case 11: case 15: a.zero_v(v.rd); break;
        default: binary(gt | form,v.rd,x,y); break; // 10, 14
        }
        if ((predicate >= 3 && predicate <= 6) || (predicate >= 8 && predicate <= 10) || predicate == 15) {
            a.emit(0x6e205800 | (v.rd << 5) | v.rd); // MVN
            if (one) unary(0x1e204000,v.rd,v.rd); // scalar FMOV clears the other lanes
        }
        return;
    }
    if (tag & minmax) { // BSL selects the second source on equality
        const bool minimum = op == 0x5d;
        binary(0x6ea0e400 | (one ? 1u << 28 : 0),v.rd,minimum ? v.second : v.first,minimum ? v.first : v.second);
        a.emit(0x6e601c00 | (v.second << 16) | (v.first << 5) | v.rd);
        if (one) unary(0x1e204000,v.rd,v.rd);
        return;
    }
    if (tag & compare) return binary(op == 0x2f ? 0x1e202010 : 0x1e202000,0,v.first,v.second);
    if (tag & to_integer) {
        U source = v.second;
        if (op == 0x2d) {
            unary(0x1e274000,t0,source); // FRINTX rounds and reports precision
            source = t0;
        }
        return unary(0x1e380000 | (tag & integer64 ? 1u << 31 : 0),v.rd,source); // FCVTZS
    }
    if (tag & from_integer) {
        if (one && d.src.kind != Kind::Mem)
            return unary(0x1e220000 | (tag & integer64 ? 1u << 31 : 0),v.rd,v.second); // SCVTF from a GPR
        if (one) { // an integer from memory, already in the vector register
            if (bool(tag & integer64) == wide) return unary(0x5e21d800,v.rd,v.second);
            a.fmov_from_vector(9,v.second,tag & integer64);
            return unary(0x1e220000 | (tag & integer64 ? 1u << 31 : 0),v.rd,9);
        }
        U source = v.second;
        if (d.variant == 0xf3e6) { // SSHLL or SSHLL2
            a.emit((v.half ? 0x4f20a400 : 0x0f20a400) | (source << 5) | v.rd);
            source = v.rd;
        }
        return unary(0x4e21d800,v.rd,source);
    }
    if (tag & packed_integer) {
        U source = v.second;
        if (!(tag & truncate_packed)) {
            unary(0x6e219800,t0,source); // FRINTX
            source = t0;
        }
        unary(0x4ea1b800,v.rd,source); // FCVTZS
        // SQXTN reports a doubleword that does not fit through FPSR.QC.
        if (wide) a.emit(0x0ea14800 | (v.rd << 5) | v.rd);
        return;
    }
    if (tag & change_precision) {
        if (one) return a.emit((wide ? 0x1e624000 : 0x1e22c000) | (v.second << 5) | v.rd); // FCVT
        if (wide) return a.emit(0x0e616800 | (v.second << 5) | v.rd); // FCVTN
        return a.emit((v.half ? 0x4e617800 : 0x0e617800) | (v.second << 5) | v.rd); // FCVTL or FCVTL2
    }
    if (tag & square_root) return unary(one ? 0x1e21c000 : 0x6ea1f800,v.rd,v.second);
    if (tag & horizontal) {
        if (op == 0x7c) return binary(0x6e20d400,v.rd,v.first,v.second); // FADDP
        binary(0x4e801800,t0,v.first,v.second); // UZP1, even elements
        binary(0x4e805800,t1,v.first,v.second); // UZP2
        return binary(0x4ea0d400,v.rd,t0,t1); // FSUB
    }
    switch (op) {
    case 0x58: return binary(one ? 0x1e202800 : 0x4e20d400,v.rd,v.first,v.second);
    case 0x59: return binary(one ? 0x1e200800 : 0x6e20dc00,v.rd,v.first,v.second);
    case 0x5c: return binary(one ? 0x1e203800 : 0x4ea0d400,v.rd,v.first,v.second);
    case 0x5e: return binary(one ? 0x1e201800 : 0x6e20fc00,v.rd,v.first,v.second);
    default: throw std::logic_error("unhandled direct FP operation");
    }
}

bool neon_fp(const Decoded& d) {
    if (vector_half(d)) return true;
    if (d.simd_map == 2) return d.vex && d.variant >= 0x6696 && d.variant <= 0x66bf &&
        (d.variant & 15) >= 6;
    if (d.simd_map == 3 && (d.variant == 0x6640 || d.variant == 0x6641)) return true;
    if (d.simd_map == 3) return d.variant >= 0x6608 && d.variant <= 0x660b &&
        (d.variant < 0x660a || d.vector_bits == 128);
    if (d.simd_map != 1) return false;
    switch (d.variant & 255) {
    case 0x2a: case 0x2c: case 0x2d: return d.mmx() || d.vector_bits == 128;
    case 0x2e: case 0x2f: return d.vector_bits == 128;
    case 0x5b: case 0xe6: case 0x7c: case 0x7d: case 0xd0: return true;
    case 0x51: case 0x58: case 0x59: case 0x5a: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0xc2:
        return d.vector_bits == 128 || (d.variant >> 8) < 0xf2;
    default: return false;
    }
}

void emit_neon_fp(Code& a, const Decoded& d, U cpu, U frame) {
    const auto tag = descriptor(d);
    const bool select = tag & (minmax | lane_compare);
    const bool is_dot = (tag & dot_product) == dot_product;
    const bool narrow = vector_half(d) && d.simd_map == 3;
    const bool expand = vector_half(d) && d.simd_map == 2;
    const auto word = narrow ? 0x0e216820u : expand ? 0x0e217820u : // FCVTN .4H / FCVTL .4S
        select || is_dot || (tag & (fused | packed_integer)) ? 0 : fp_word(d,tag);
    const auto first = (tag >> 4) & 15;
    const int temporary = is_dot ? 112 : 32;
    a.mem(0xb9400000,13,cpu,offsetof(Cpu,mxcsr),4);
    a.emit(0xd53b440a); // MRS x10,FPCR
    a.emit(0xd53b442b); // MRS x11,FPSR
    a.offset(31,31,-temporary); // 16-byte aligned, independent of the guest stack.
    if ((tag & round_integral) && !(d.aux.imm & 4)) {
        const auto mode = d.aux.imm;
        a.imm(12,((mode & 1) << 23) | ((mode & 2) << 21));
    } else {
        // MXCSR 13:14 select RD/RU in the opposite order from FPCR 22:23.
        a.extract(12,13,1,13);
        a.extract(14,13,1,14);
        a.emit(0xaa0c5fec); // ORR x12,xzr,x12,LSL #23
        a.emit(0xaa0e598c); // ORR x12,x12,x14,LSL #22
    }
    a.emit(0xd51b440c); // MSR FPCR,x12
    a.emit(0xd51b443f); // MSR FPSR,xzr
    a.extract(14,13,1,6);
    if (is_dot) {
        a.imm(9,d.aux.imm);
        a.mem(0x39000000,9,31,mask_at,1);
        a.extract(15,13,1,15); // FTZ
        a.rr(0x2a000000,15,15,14); // intermediate output FTZ or next input DAZ
    }
    for (U half = 0; half < (tag & ymm ? 2u : 1u); ++half) {
        const bool memory = !narrow && (tag & memory_operand);
        const U source = memory ? frame : cpu;
        if ((tag & from_integer) && (tag & scalar)) {
            const U offset = memory ? offsetof(Frame,vector_scratch) : offsetof(Cpu,gpr) + 8*d.src.reg;
            if (!memory && regs::pinned(d.src.reg)) a.mov(9,regs::pin(d.src.reg),tag & integer64);
            else if (tag & integer64) a.load(9,source,offset);
            else a.mem(0xb9400000,9,source,offset,4);
            a.emit(word);
            a.mem(0x3d800000,2,31,0,16);
            continue;
        }
        const bool binary = !(tag & (square_root | to_integer | from_integer | change_precision | round_integral | packed_integer));
        if (binary) a.mem(0x3dc00000,0,cpu,vector_at(first,half),16);
        if (tag & fused) a.mem(0x3dc00000,3,cpu,vector_at(d.dst.reg,half),16);
        const bool widen = expand || d.variant == 0x005a || d.variant == 0xf3e6 ||
                           (d.mmx() && d.variant == 0x662a);
        const unsigned offset = memory ? offsetof(Frame,vector_scratch) + half*(widen ? 8 : 16) :
            d.src.kind == Kind::Mmx ? offsetof(Cpu,x87) + offsetof(X87State,regs) + sizeof(Binary80)*d.src.reg :
            widen ? vector_at(d.src.reg,0) + 8*half : vector_at(d.src.reg,half);
        if (widen || (d.mmx() && d.src.width == 64) || ((tag & scalar) && (tag & binary64)))
            a.mem(0xfd400000,1,source,offset,8);
        else if (tag & scalar) a.mem(0xbd400000,1,source,offset,4);
        else a.mem(0x3dc00000,1,source,offset,16);
        if (tag & from_integer) {
            if (widen) a.emit(0x0f20a421); // SSHLL v1.2D,v1.2S,#0
        } else if (!expand) { // Half inputs ignore DAZ.
            const auto skip = a.mark();
            a.emit(0xb400000e); // CBZ x14,skip
            if (binary) denormals_are_zero(a,tag & binary64,0);
            if (tag & fused) denormals_are_zero(a,tag & binary64,3);
            denormals_are_zero(a,tag & binary64,1);
            a.fix19(skip,a.mark());
        }
        if (is_dot) {
            dot_multiply(a,d,tag & binary64,half);
            continue;
        }
        if (tag & packed_integer) {
            packed_convert(a,tag,half);
            continue;
        }
        if (tag & horizontal) {
            const U format = tag & binary64 ? 1u << 22 : 0;
            a.emit(0x4e811802 | format); // UZP1 v2,v0,v1 (even)
            a.emit(0x4e815801 | format); // UZP2 v1,v0,v1 (odd)
        } else if ((d.variant & 255) == 0xd0) {
            a.imm(9,Va{1} << (tag & binary64 ? 63 : 31));
            a.emit(tag & binary64 ? 0x9e670122 : 0x4e080d22); // FMOV D2 or DUP V2.2D
            a.emit(0x6e221c21); // EOR toggles the even elements' sign bits.
        }
        // FCVTZS truncates regardless of FPCR. CVT (without the second
        // T) must first round under MXCSR and record precision via FRINTX.
        if ((d.variant & 255) == 0x2d) a.emit(tag & binary64 ? 0x1e674021 : 0x1e274021);
        if (tag & fused) multiply_add(a,d,tag);
        else if (select) select_lanes(a,d,tag);
        else a.emit(word);
        if (tag & compare) a.emit(0xd53b4209); // MRS x9,NZCV
        if (tag & (to_integer | compare)) a.store(9,31,0);
        else if (narrow || d.variant == 0x665a) a.mem(0xfd000000,0,31,8 * half,8);
        else a.mem(0x3d800000,select || (tag & (scalar | fused)) ? 2 : 0,31,16 * half,16);
    }
    if (is_dot) dot_add(a,tag,frame);
    a.emit(0xd53b4431); // MRS x17,FPSR
    if ((tag & packed_integer) && (tag & binary64)) {
        // Set bit 0 (IOC) if any double lane overflowed int32 range.
        a.emit(0x6eb1a8a3u); // UMINV s3, v5.4S
        a.emit(0x1e260069u); // FMOV  w9, s3
        a.add_imm(9, 9, 1, false); // w9 = 0 if all fit (0xffffffff+1), else 1
        a.rr(0x2a000000u, 17, 17, 9); // ORR x17, x17, x9
    }
    a.emit(0xd51b440a); // MSR FPCR,x10
    a.emit(0xd51b442b); // MSR FPSR,x11
    a.mov(10,17);
    call_status(a,tag,0,frame);
    if (tag & compare) {
        // commit_fp reads the saved FCMP flags without modifying them.
        a.load(9,31,0);
        a.write_nzcv(9);
    }
    a.offset(31,31,temporary);
}

void commit_fp(Frame* f, Cpu* cpu, unsigned tag, unsigned fpsr, Byte* result) noexcept {
    // ARM IOC,DZC,OFC,UFC,IXC map to x86 IE,ZE,OE,UE,PE. x86 DE has
    // no direct equivalent when the hardware FPCR.FZ control is clear.
    unsigned raised = (fpsr & 1) | ((fpsr & 0x1e) << 1);
    if (tag & (minmax | lane_compare | fused)) raised &= ~1u;
    const bool narrow = (tag & binary16) == binary16 && (tag & pack_half);
    if ((tag & binary16) == binary16) {
        if (narrow) {
            const unsigned lanes = tag & ymm ? 8 : 4;
            const auto source = (tag >> 8) & 15;
            const auto control = (tag >> 5) & 7;
            const auto mode = (control & 4 ? cpu->mxcsr >> 13 : control) & 3;
            raised &= ~16u;
            for (unsigned i = 0; i < lanes; ++i) {
                const auto* src = i < 4 ? cpu->xmm[source] : cpu->ymm_hi[source];
                tiny_conversion(bits<U>(src+4*(i & 3)),mode,cpu->mxcsr,raised);
            }
            std::memset(result+2*lanes,0,32-2*lanes);
        }
    } else if ((tag & dot_product) == dot_product) {
        if (tag & fused) { // still between the multiply and add stages
            for (unsigned half = 0; half < (tag & ymm ? 2u : 1u); ++half) {
                if (tag & binary64) dot_flush<Va>(f,cpu,tag,half,result);
                else dot_flush<U>(f,cpu,tag,half,result);
            }
            return;
        }
        const bool underflow = raised & 16;
        raised &= ~16u;
        raised |= tag & binary64 ? dot_status<Va>(f,cpu,tag,result,underflow) :
                                   dot_status<U>(f,cpu,tag,result,underflow);
    } else if (tag & packed_integer) {
        if (fpsr & 1) {
            raised = (tag & binary64) ? packed_integer_fixup<Va>(f, cpu, tag, result)
                                      : packed_integer_fixup<U>(f, cpu, tag, result);
        }
        if (tag & binary64) {
            const unsigned bytes = tag & ymm ? 16 : 8;
            std::memset(result + bytes,0,32 - bytes);
        }
    } else if (tag & change_precision) {
        raised &= ~16u;
        raised |= tag & binary64 ? conversion_status<Va,U>(f,cpu,tag,result) :
                                   conversion_status<U,Va>(f,cpu,tag,result);
    } else if (!(tag & (from_integer | to_integer | round_integral))) {
        const bool underflow = raised & 16;
        if (tag & (multiply | fused)) raised &= ~16u;
        raised |= tag & binary64 ? normalize<Va>(f,cpu,tag,result,underflow) :
                                   normalize<U>(f,cpu,tag,result,underflow);
    }
    // A rounded out-of-range conversion raises only invalid, even if the
    // intermediate FRINTX also raised precision.
    if ((tag & to_integer) && (raised & 1)) raised = 1;
    // MXCSR reports all pre-computation exceptions together. Once an
    // unmasked one traps, ARM post-computation flags cannot be committed.
    if (raised & 7 & ~(cpu->mxcsr >> 7)) raised &= 7;
    const auto trap = raised & ~(cpu->mxcsr >> 7);
    if (narrow && (tag & memory_operand)) {
        const auto address = bits<Va>(f->vector_scratch);
        const auto bytes = tag & ymm ? 16 : 8;
        try {
            if (trap) f->ordinary().check_write(address,bytes);
            else f->write(address,result,bytes);
        } catch (...) {
            *f->error = std::current_exception();
            f->failed = 1;
            return;
        }
        if (!trap) {
            cpu->mxcsr |= raised;
            return;
        }
    }
    cpu->mxcsr |= raised;
    if (trap) {
        constexpr unsigned codes[]{0xc0000090,0xc000008d,0xc000008e,0xc0000091,0xc0000093,0xc000008f};
        try {
            throw CpuFault(codes[std::countr_zero(trap)], cpu->rip, "x64 SIMD floating-point exception");
        } catch (...) {
            *f->error = std::current_exception();
            f->failed = 1;
        }
        return;
    }
    const auto dest = tag & 15;
    if ((tag & integer64) && (tag & packed_integer)) {
        cpu->x87.regs[dest] = {bits<Va>(result),0xffff};
        return;
    }
    if ((tag & integer64) && (tag & from_integer) && !(tag & (scalar | binary64))) {
        // CVTPI2PS writes just the low pair. The old high lanes must
        // survive even when they contain signaling NaNs.
        std::memcpy(cpu->xmm[dest],result,8);
        return;
    }
    if (tag & to_integer) {
        // ARM saturates unrepresentable integers, while x64 writes its
        // signed indefinite value. W9 has already zero-extended a dword.
        cpu->gpr[dest] = raised & 1 ? Va{1} << (tag & integer64 ? 63 : 31) : bits<Va>(result);
        return;
    }
    if (tag & compare) {
        const auto nzcv = bits<Va>(result) >> 28;
        const Va flags = nzcv & 1 ? 0x45 : nzcv & 4 ? 0x40 : nzcv & 8 ? 1 : 0;
        cpu->rflags = (cpu->rflags & ~Va{0x8d5}) | flags;
        return;
    }
    if (tag & scalar) {
        const unsigned n = bool(tag & binary64) != bool(tag & change_precision) ? 8 : 4;
        const auto merge = tag & fused ? dest : (tag >> 4) & 15;
        std::memcpy(result + n,cpu->xmm[merge] + n,16 - n);
    }
    std::memcpy(cpu->xmm[dest],result,16);
    if (tag & ymm) std::memcpy(cpu->ymm_hi[dest],result + 16,16);
    else if (tag & vex) std::memset(cpu->ymm_hi[dest],0,16);
}

} // namespace transmute::win64::jit
