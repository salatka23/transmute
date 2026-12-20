#include "win64/x64/simd.hpp"
#include "win64/x64/x87.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstring>
#include <limits>
#include <sstream>

#pragma STDC FENV_ACCESS ON

namespace transmute::win64 {
namespace {

using Byte = std::uint8_t;
using Word = std::uint64_t;
struct Vector {
    std::array<Byte,32> bytes{};

    template<class T> T get(unsigned lane = 0) const {
        T result;
        std::memcpy(&result, bytes.data() + lane * sizeof(T), sizeof(T));
        return result;
    }

    template<class T> void put(T value, unsigned lane = 0) {
        std::memcpy(bytes.data() + lane * sizeof(T), &value, sizeof(T));
    }
};

Vector vector_register(const Cpu& cpu, unsigned reg) {
    Vector result;
    std::memcpy(result.bytes.data(), cpu.xmm[reg], 16);
    std::memcpy(result.bytes.data() + 16, cpu.ymm_hi[reg], 16);
    return result;
}

Va memory_address(const Cpu& cpu, const Decoded& d, const Operand& o) {
    const auto address = effective_address(cpu, d, o);
    // Packed legacy arithmetic has aligned memory operands. VEX arithmetic
    // generally permits unaligned access. Explicitly aligned moves still
    // check the entire 16- or 32-byte alignment before accessing any bytes.
    const bool always = (d.simd_map == 2 && d.variant == 0x662a) || (d.simd_map == 1 &&
        (d.variant == 0x28 || d.variant == 0x29 || d.variant == 0x6628 || d.variant == 0x6629 ||
         d.variant == 0x666f || d.variant == 0x667f || d.variant == 0x66e7 ||
         d.variant == 0x2b || d.variant == 0x662b));
    const bool unaligned_move = d.simd_map == 1 &&
        (d.variant == 0x10 || d.variant == 0x11 || d.variant == 0x6610 || d.variant == 0x6611 ||
         d.variant == 0xf36f || d.variant == 0xf37f || d.variant == 0xf2f0);
    const bool string = d.simd_map == 3 && d.variant >= 0x6660 && d.variant <= 0x6663;
    if (o.width >= 128 && (always || (!d.vex && !unaligned_move && !string)) && (address & (o.width / 8 - 1)))
        throw CpuFault(0xc0000005, d.rip, "x64 misaligned SIMD operand");
    return address;
}

Vector read(const Cpu& cpu, const Memory& memory, const Decoded& d, const Operand& o) {
    if (o.kind == Kind::Xmm) return vector_register(cpu, o.reg);
    Vector value;
    if (o.kind == Kind::Mmx) {
        value.put<Word>(cpu.x87.regs[o.reg].significand);
    } else if (o.kind == Kind::Reg) {
        value.put<Word>(cpu.gpr[o.reg] & (UINT64_MAX >> (64 - o.width)));
    } else if (o.kind == Kind::Mem) {
        memory.read(memory_address(cpu, d, o), value.bytes.data(), o.width / 8);
    } else throw std::logic_error("x64 invalid SIMD source");
    return value;
}

void write(Cpu& cpu, Memory& memory, const Decoded& d, const Vector& value) {
    const auto& dst = d.dst;
    if (dst.kind == Kind::Xmm) {
        std::memcpy(cpu.xmm[dst.reg], value.bytes.data(), 16);
        if (d.vex) {
            if (d.vector_bits == 256) std::memcpy(cpu.ymm_hi[dst.reg], value.bytes.data() + 16, 16);
            else std::memset(cpu.ymm_hi[dst.reg], 0, 16);
        }
    } else if (dst.kind == Kind::Mmx) {
        cpu.x87.regs[dst.reg] = {value.get<Word>(),0xffff};
    } else if (dst.kind == Kind::Reg) {
        cpu.gpr[dst.reg] = value.get<Word>() & (UINT64_MAX >> (64 - dst.width));
    } else if (dst.kind == Kind::Mem) {
        memory.write(memory_address(cpu, d, dst), value.bytes.data(), dst.width / 8);
    } else throw std::logic_error("x64 invalid SIMD destination");
}

[[noreturn]] void unsupported(const Decoded& d) {
    std::ostringstream s;
    s << "x64 unsupported " << (d.vex ? "VEX" : "SSE") << " map " << unsigned(d.simd_map)
      << " opcode 0x" << std::hex << d.variant << " at 0x" << d.rip;
    throw std::runtime_error(s.str());
}

template<class T> T clamp(std::int64_t n) {
    return static_cast<T>(std::clamp<std::int64_t>(n, std::numeric_limits<T>::min(), std::numeric_limits<T>::max()));
}

template<class T, class F>
Vector binary(const Vector& a, const Vector& b, unsigned bytes, F fn) {
    Vector out;
    for (unsigned i = 0; i < bytes / sizeof(T); ++i) out.put<T>(fn(a.get<T>(i), b.get<T>(i)), i);
    return out;
}

template<class T>
Vector integer_lanes(const Decoded& d, const Vector& a, const Vector& b) {
    using S = std::make_signed_t<T>;
    const Byte op = d.variant;
    auto operation = [&](T x, T y) -> T {
        const auto sx = std::bit_cast<S>(x);
        const auto sy = std::bit_cast<S>(y);
        if (d.simd_map == 2) {
            switch (op) {
            case 8: case 9: case 10: return sy < 0 ? T(0 - x) : sy ? x : T{};
            case 0x0b: return (std::int64_t(sx) * sy + 0x4000) >> 15;
            case 0x1c: case 0x1d: case 0x1e: return sy < 0 ? T(0 - y) : y;
            case 0x29: return x == y ? T(-1) : 0;
            case 0x37: return sx > sy ? T(-1) : 0;
            case 0x38: case 0x39: return std::min(sx, sy);
            case 0x3a: case 0x3b: return std::min(x, y);
            case 0x3c: case 0x3d: return std::max(sx, sy);
            case 0x3e: case 0x3f: return std::max(x, y);
            case 0x40: return Word{x} * y;
            default: unsupported(d);
            }
        }
        switch (op) {
        case 0xfc: case 0xfd: case 0xfe: case 0xd4: return x + y;
        case 0xf8: case 0xf9: case 0xfa: case 0xfb: return x - y;
        case 0x74: case 0x75: case 0x76: return x == y ? T(-1) : 0;
        case 0x64: case 0x65: case 0x66: return sx > sy ? T(-1) : 0;
        case 0xd8: case 0xd9: return x > y ? x - y : 0;
        case 0xdc: case 0xdd: return clamp<T>(std::int64_t(x) + y);
        case 0xe8: case 0xe9: return clamp<S>(std::int64_t(sx) - sy);
        case 0xec: case 0xed: return clamp<S>(std::int64_t(sx) + sy);
        case 0xda: return std::min(x, y);
        case 0xde: return std::max(x, y);
        case 0xea: return std::min(sx, sy);
        case 0xee: return std::max(sx, sy);
        case 0xe0: case 0xe3: return (x + y + 1) >> 1;
        case 0xd5: return Word{x} * y;
        case 0xe4: return (Word{x} * y) >> 16;
        case 0xe5: return (std::int64_t(sx) * sy) >> 16;
        default: unsupported(d);
        }
    };
    return binary<T>(a, b, d.vector_bits / 8, operation);
}

template<class To, class From>
Vector widen(const Vector& src, unsigned bytes) {
    Vector result;
    for (unsigned i = 0; i < bytes / sizeof(To); ++i) result.put<To>(src.get<From>(i), i);
    return result;
}

template<class From, class To>
Vector pack(const Vector& a, const Vector& b, unsigned bytes) {
    Vector result;
    const unsigned block = std::min(bytes,16u);
    const unsigned lanes = block / sizeof(From);
    for (unsigned half = 0; half < bytes / block; ++half) {
        for (unsigned i = 0; i < lanes; ++i) {
            result.put<To>(clamp<To>(a.get<From>(half * lanes + i)), half * lanes * 2 + i);
            result.put<To>(clamp<To>(b.get<From>(half * lanes + i)), half * lanes * 2 + lanes + i);
        }
    }
    return result;
}

Vector unpack(const Vector& a, const Vector& b, unsigned bytes, unsigned width, bool high) {
    Vector result;
    const auto count = std::min(bytes,16u)/2;
    for (unsigned half = 0; half < bytes; half += 16) {
        const auto start = half + (high ? count : 0);
        for (unsigned i = 0; i < count; i += width) {
            std::memcpy(&result.bytes[half + 2*i], &a.bytes[start + i], width);
            std::memcpy(&result.bytes[half + 2*i + width], &b.bytes[start + i], width);
        }
    }
    return result;
}

template<class U>
Vector packed_shift(const Vector& v, unsigned bytes, Word count, unsigned mode) {
    Vector result;
    constexpr unsigned width = sizeof(U) * 8;
    for (unsigned i = 0; i < bytes / sizeof(U); ++i) {
        const U value = v.get<U>(i);
        if (mode == 4) {
            const auto s = std::bit_cast<std::make_signed_t<U>>(value);
            result.put<U>(s >> std::min<Word>(count, width - 1), i);
        } else if (count < width) {
            result.put<U>(mode == 6 ? Word{value} << count : value >> count, i);
        }
    }
    return result;
}

template<class T>
Vector variable_shift(const Decoded& d, const Vector& a, const Vector& b) {
    return binary<T>(a,b,d.vector_bits/8,[op = d.variant](T value, T count) -> T {
        constexpr unsigned width = sizeof(T) * 8;
        if (op == 0x6646) {
            auto signed_value = std::bit_cast<std::make_signed_t<T>>(value);
            return signed_value >> std::min<T>(count,width-1);
        }
        if (count >= width) return 0;
        return op == 0x6647 ? value << count : value >> count;
    });
}

template<class S>
Vector horizontal(const Decoded& d, const Vector& a, const Vector& b) {
    const unsigned lanes = (d.mmx() ? 8 : 16) / sizeof(S);
    const bool subtract = d.variant & 4;
    const bool saturate = (d.variant & 3) == 3;
    Vector out;
    for (unsigned base = 0; base < d.vector_bits / 8 / sizeof(S); base += lanes) {
        for (unsigned i = 0; i < lanes; ++i) {
            const auto& source = i < lanes / 2 ? a : b;
            const auto index = base + (2 * i) % lanes;
            const std::int64_t x = source.get<S>(index), y = source.get<S>(index+1);
            const auto value = subtract ? x - y : x + y;
            out.put<std::make_unsigned_t<S>>(saturate ? clamp<S>(value) : value,base+i);
        }
    }
    return out;
}

Vector integer_vector(const Decoded& d, const Vector& a, const Vector& b) {
    const unsigned n = d.vector_bits / 8;
    const Byte op = d.variant;
    Vector out;
    if (d.simd_map == 2) {
        switch (op) {
        case 0:
            for (unsigned i = 0; i < n; ++i) {
                const auto mask = b.bytes[i];
                const unsigned index_mask = d.mmx() ? 7 : 15;
                out.bytes[i] = mask & 128 ? 0 : a.bytes[(i & ~index_mask) | (mask & index_mask)];
            }
            return out;
        case 1: case 3: case 5: case 7: return horizontal<std::int16_t>(d,a,b);
        case 2: case 6: return horizontal<std::int32_t>(d,a,b);
        case 4: // PMADDUBSW widens the first input unsigned and the second signed.
            for (unsigned i = 0; i < n; i += 2) {
                const auto sum = a.bytes[i] * b.get<std::int8_t>(i) +
                                 a.bytes[i+1] * b.get<std::int8_t>(i+1);
                out.put<std::int16_t>(clamp<std::int16_t>(sum),i/2);
            }
            return out;
        case 8: return integer_lanes<Byte>(d,a,b);
        case 9: case 11: return integer_lanes<std::uint16_t>(d,a,b);
        case 10: return integer_lanes<std::uint32_t>(d,a,b);
        case 0x28: // PMULDQ
            for (unsigned i = 0; i < n/8; ++i)
                out.put<Word>(std::int64_t(a.get<int>(2*i)) * b.get<int>(2*i),i);
            return out;
        case 0x2b: return pack<std::int32_t,std::uint16_t>(a,b,n);
        case 0x45: case 0x46: case 0x47:
            return d.rex_w ? variable_shift<Word>(d,a,b) : variable_shift<unsigned>(d,a,b);
        case 0x20: return widen<std::int16_t,std::int8_t>(b,n);
        case 0x21: return widen<std::int32_t,std::int8_t>(b,n);
        case 0x22: return widen<std::int64_t,std::int8_t>(b,n);
        case 0x23: return widen<std::int32_t,std::int16_t>(b,n);
        case 0x24: return widen<std::int64_t,std::int16_t>(b,n);
        case 0x25: return widen<std::int64_t,std::int32_t>(b,n);
        case 0x30: return widen<std::uint16_t,Byte>(b,n);
        case 0x31: return widen<std::uint32_t,Byte>(b,n);
        case 0x32: return widen<std::uint64_t,Byte>(b,n);
        case 0x33: return widen<std::uint32_t,std::uint16_t>(b,n);
        case 0x34: return widen<std::uint64_t,std::uint16_t>(b,n);
        case 0x35: return widen<std::uint64_t,std::uint32_t>(b,n);
        case 0x1c: case 0x38: case 0x3c: return integer_lanes<Byte>(d,a,b);
        case 0x1d: case 0x3a: case 0x3e: return integer_lanes<std::uint16_t>(d,a,b);
        case 0x1e: case 0x39: case 0x3b: case 0x3d: case 0x3f: case 0x40:
            return integer_lanes<std::uint32_t>(d,a,b);
        case 0x29: case 0x37: return integer_lanes<Word>(d,a,b);
        default: unsupported(d);
        }
    }
    switch (op) {
    case 0x60: case 0x61: case 0x62: case 0x68: case 0x69: case 0x6a:
        return unpack(a,b,n,1u << (op & 3),op & 8);
    case 0x6c: case 0x6d: return unpack(a,b,n,8,op & 1);
    case 0x63: return pack<std::int16_t,std::int8_t>(a,b,n);
    case 0x67: return pack<std::int16_t,Byte>(a,b,n);
    case 0x6b: return pack<std::int32_t,std::int16_t>(a,b,n);
    case 0x71: case 0x72: case 0x73: case 0xd1: case 0xd2: case 0xd3:
    case 0xe1: case 0xe2: case 0xf1: case 0xf2: case 0xf3: {
        const unsigned mode = op < 0x80 ? d.cc : op < 0xe0 ? 2 : op < 0xf0 ? 4 : 6;
        const Word count = op < 0x80 ? d.aux.imm : b.get<Word>();
        const auto& value = op < 0x80 ? b : a;
        if ((op & 3) == 1) return packed_shift<std::uint16_t>(value, n, count, mode);
        if ((op & 3) == 2) return packed_shift<std::uint32_t>(value, n, count, mode);
        if (mode == 3 || mode == 7) {
            for (unsigned half = 0; half < n; half += 16) {
                for (unsigned i = 0; i + count < 16; ++i) {
                    out.bytes[half + i + (mode == 7 ? count : 0)] =
                        value.bytes[half + i + (mode == 3 ? count : 0)];
                }
            }
            return out;
        }
        return packed_shift<Word>(value,n,count,mode);
    }
    case 0xf4: // PMULUDQ multiplies only the even dwords.
        for (unsigned i = 0; i < n / 8; ++i)
            out.put<Word>(Word{a.get<unsigned>(i*2)} * b.get<unsigned>(i*2), i);
        return out;
    case 0xf5: // PMADDWD
        for (unsigned i = 0; i < n / 4; ++i) {
            const auto product = [&](unsigned j) { return std::int64_t(a.get<std::int16_t>(j)) * b.get<std::int16_t>(j); };
            out.put<unsigned>(product(2*i) + product(2*i+1), i);
        }
        return out;
    case 0xf6: // PSADBW
        for (unsigned i = 0; i < n; ++i) {
            const auto sum = out.get<Word>(i / 8) + std::abs(int(a.bytes[i]) - b.bytes[i]);
            out.put<Word>(sum, i / 8);
        }
        return out;
    case 0x64: case 0x74: case 0xd8: case 0xda: case 0xdc: case 0xde: case 0xe0:
    case 0xe8: case 0xec: case 0xf8: case 0xfc: return integer_lanes<Byte>(d,a,b);
    case 0x65: case 0x75: case 0xd5: case 0xd9: case 0xdd: case 0xe3: case 0xe4: case 0xe5:
    case 0xe9: case 0xea: case 0xed: case 0xee: case 0xf9: case 0xfd:
        return integer_lanes<std::uint16_t>(d,a,b);
    case 0x66: case 0x76: case 0xfa: case 0xfe: return integer_lanes<unsigned>(d,a,b);
    case 0xd4: case 0xfb: return integer_lanes<Word>(d,a,b);
    default: unsupported(d);
    }
}
void commit_status(Cpu& cpu, const Decoded& d, unsigned raised) {
    // An unmasked pre-computation exception stops all lanes before
    // overflow, underflow or precision can update the sticky bits.
    if (raised & 7 & ~(cpu.mxcsr >> 7)) raised &= 7;
    cpu.mxcsr |= raised;
    const auto trap = raised & ~(cpu.mxcsr >> 7);
    if (trap) {
        constexpr unsigned codes[]{0xc0000090, 0xc000008d, 0xc000008e, 0xc0000091, 0xc0000093, 0xc000008f};
        throw CpuFault(codes[std::countr_zero(trap)], d.rip, "x64 SIMD floating-point exception");
    }
}

// Intel SDM Vol. 2, F16C. Use integer arithmetic for the reference
// conversions. In particular neither Darwin's FPCR nor its half-precision
// ABI determines the rounding, tininess or NaN rules seen by the guest.
unsigned expand_half(unsigned h, unsigned& raised) {
    const unsigned sign = (h & 0x8000) << 16;
    const unsigned exponent = (h >> 10) & 31, fraction = h & 1023;
    if (exponent == 31) {
        if (!fraction) return sign | 0x7f800000;
        if (!(fraction & 512)) raised |= 1;
        return sign | 0x7fc00000 | (fraction << 13);
    }
    if (exponent) return sign | ((exponent+112) << 23) | (fraction << 13);
    if (!fraction) return sign;
    // Half subnormals are multiples of 2^-24. DAZ does not apply.
    const auto top = std::bit_width(fraction)-1;
    return sign | ((103+top) << 23) | ((fraction ^ (1u << top)) << (23-top));
}

unsigned pack_half(unsigned value, unsigned mode, unsigned mxcsr, unsigned& raised) {
    const unsigned sign = (value >> 16) & 0x8000, magnitude = value & 0x7fffffff;
    const unsigned exponent = magnitude >> 23, fraction = magnitude & 0x7fffff;
    if (exponent == 255) {
        if (!fraction) return sign | 0x7c00;
        if (!(fraction & 0x400000)) raised |= 1;
        return sign | 0x7e00 | (fraction >> 13);
    }
    if (!exponent) {
        if (!fraction || (mxcsr & 64)) return sign;
        raised |= 2;
    }
    const bool away = mode == (sign ? 1u : 2u);
    const bool tiny = exponent < 113;
    // For magnitudes below 2^-25 all significand bits are sticky. Cap
    // the shift one bit beyond the longest possible tie.
    const unsigned shift = tiny ? std::min(126-exponent,25u) : 13;
    const unsigned significand = fraction | (exponent ? 0x800000 : 0);
    unsigned result = (tiny ? 0 : (exponent-113) << 10) + (significand >> shift);
    const unsigned half = 1u << (shift-1), remainder = significand & (2*half-1);
    if (remainder) {
        raised |= 32;
        if (away || (!mode && (remainder > half || (remainder == half && (result & 1))))) ++result;
    }
    if (result >= 0x7c00) {
        raised |= 8 | 32;
        return sign | (!mode || away ? 0x7c00 : 0x7bff);
    }
    // Evaluate tininess at the destination precision with unbounded
    // exponent. A value just below 2^-14 can round up to a normal first.
    if (tiny && (remainder || !(mxcsr & 0x800))) {
        const unsigned retained = significand >> 13, lost = significand & 8191;
        const bool increment = lost && (away || (!mode && (lost > 4096 || (lost == 4096 && (retained & 1)))));
        if (exponent < 112 || retained + increment < 2048) raised |= 16;
    }
    return sign | result; // F16C ignores FTZ even for inexact subnormals.
}

void half_conversion(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto src = read(cpu,memory,d,d.src);
    const unsigned mode = (d.aux.imm & 4 ? cpu.mxcsr >> 13 : d.aux.imm) & 3;
    unsigned raised = 0;
    Vector result;
    for (unsigned i = 0; i < d.vector_bits/32u; ++i) {
        if (d.simd_map == 2) result.put<unsigned>(expand_half(src.get<std::uint16_t>(i),raised),i);
        else result.put<std::uint16_t>(pack_half(src.get<unsigned>(i),mode,cpu.mxcsr,raised),i);
    }
    const bool store = d.dst.kind == Kind::Mem;
    if (store) {
        // A faulting destination suppresses both the write and MXCSR
        // changes. Even an unmasked #XM must check the memory operand.
        if (raised & ~(cpu.mxcsr >> 7))
            memory.check_write(memory_address(cpu,d,d.dst),d.dst.width/8);
        else write(cpu,memory,d,result);
    }
    commit_status(cpu,d,raised);
    if (!store) write(cpu,memory,d,result);
}

// FP exception flags and rounding modes are guest state. Preserve the
// caller's environment even on unmasked exceptions and early exits.
class FP {
    std::fenv_t saved_{};
    unsigned mxcsr_;
    unsigned exceptions_{};
public:
    explicit FP(unsigned mxcsr) : mxcsr_(mxcsr) {
        // feholdexcept leaves ARM FPCR.FZ and FPCR.DN intact. Native
        // callbacks can set either one independently of guest MXCSR.
        std::fegetenv(&saved_);
        std::fesetenv(FE_DFL_ENV);
        round(mxcsr >> 13);
    }
    ~FP() { std::fesetenv(&saved_); }
    void round(unsigned mode) {
        constexpr int modes[]{FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
        std::fesetround(modes[mode & 3]);
    }
    void signal(unsigned bits) { exceptions_ |= bits; }

    // FP-to-integer conversions honor DAZ but only report invalid and
    // precision. Arithmetic and compares can also signal denormal input.
    template<class T> T input(T value, bool signal_denormal = true) {
        if (std::fpclassify(value) == FP_SUBNORMAL) {
            if (mxcsr_ & 64) return std::copysign(T{0}, value); // DAZ
            if (signal_denormal) signal(2);
        }
        return value;
    }

    template<class T> bool operands(T& x, T& y, Byte op) {
        // Intel SDM vol. 1 §4.9.2. In one lane, a NaN, invalid operation
        // or divide by zero preempts a denormal-operand exception.
        const bool unordered = std::isnan(x) || std::isnan(y);
        const bool priority = unordered || (op == 0x51 && y < 0) || (op == 0x5e && y == 0);
        x = input(x,!priority);
        y = input(y,!priority);
        return unordered;
    }

    template<class T> T output(T value) {
        if (std::fpclassify(value) != FP_SUBNORMAL) return value;
        if (!(mxcsr_ & 0x800)) signal(16); // unmasked tiny result, including exact
        else if (mxcsr_ & 0x8000) {
            signal(16 | 32);
            return std::copysign(T{0}, value);
        }
        return value;
    }

    // ARM diagnoses underflow before rounding. Capture it per lane so
    // a product that actually rounds into the normal range cannot erase
    // a real underflow from another lane. If the gradual result is the
    // very first normal, scale the entire FMA by 2^-emin and round once
    // near one, where the full target precision is available.
    template<class T> T product(T value, T x, T y, T z = 0, bool quotient = false) {
        constexpr auto normal = std::numeric_limits<T>::min();
        if (std::abs(value) <= normal && std::fetestexcept(FE_UNDERFLOW)) {
            std::feclearexcept(FE_UNDERFLOW);
            if (std::abs(value) == normal && !quotient) {
                constexpr int scale = 1 - std::numeric_limits<T>::min_exponent;
                int a, b;
                const T left = std::frexp(x,&a), right = std::frexp(y,&b);
                // A product much smaller than the trailing bit can
                // affect directed rounding but cannot change a tie.
                const int shift = std::max(a+b+scale,-std::numeric_limits<T>::digits-2);
                const T scaled = std::fma(std::ldexp(left,shift),right,std::ldexp(z,scale));
                if (std::abs(scaled) >= 1) return value;
            }
            // No ratio of two p-bit significands lies strictly between
            // 1-2^-p and 1. An inexact quotient below the normal boundary
            // therefore remains tiny even with an unbounded exponent.
            signal(16);
            if ((mxcsr_ & 0x8800) == 0x8800) return std::copysign(T{0},value);
        }
        return output(value);
    }

    float narrow(double value) {
        // Intel SDM Vol. 1 §4.9.1.5. Within one binade of the normal
        // boundary, scale into [0.5,1) before rounding to 24 bits. Avoid
        // ARM's before-rounding underflow when that rounds up to 1.
        const auto magnitude = std::bit_cast<Word>(value) & (UINT64_MAX >> 1);
        if (magnitude >= (Word{1023-127} << 52) && magnitude < (Word{1023-126} << 52)) {
            const auto scaled = static_cast<float>(value * 0x1p126);
            if (std::abs(scaled) == 1) return std::copysign(0x1p-126f,scaled);
            if (!(mxcsr_ & 0x800)) signal(16);
            else if (mxcsr_ & 0x8000) {
                signal(16 | 32);
                return std::copysign(0.0f,scaled);
            }
        }
        return output(static_cast<float>(value));
    }

    void finish(Cpu& cpu, const Decoded& d) {
        const auto raised = std::fetestexcept(FE_ALL_EXCEPT);
        if (raised & FE_INVALID) signal(1);
        if (raised & FE_DIVBYZERO) signal(4);
        if (raised & FE_OVERFLOW) signal(8);
        if (raised & FE_UNDERFLOW) signal(16);
        if (raised & FE_INEXACT) signal(32);
        commit_status(cpu,d,exceptions_);
    }
};

template<class T> using Raw = std::conditional_t<sizeof(T) == 4, std::uint32_t, Word>;
template<class T> constexpr auto quiet_bit = Raw<T>{1} << (std::numeric_limits<T>::digits - 2);

template<class T> bool signaling(T n) {
    return std::isnan(n) && !(std::bit_cast<Raw<T>>(n) & quiet_bit<T>);
}

template<class T> T quiet(T n) {
    return std::bit_cast<T>(std::bit_cast<Raw<T>>(n) | quiet_bit<T>);
}

template<class T>
Word to_integer(FP& fp, T value, unsigned bits, bool truncate) {
    const auto rounded = truncate ? std::trunc(value) : std::nearbyint(value);
    const auto bound = std::ldexp(T{1}, static_cast<int>(bits) - 1);
    // Never use an out-of-range C++ cast. The masked x86 result is the
    // integer indefinite value, including for infinities and NaNs.
    if (!std::isfinite(value) || rounded >= bound || rounded < -bound) {
        fp.signal(1);
        return Word{1} << (bits - 1);
    }
    if (value != rounded) fp.signal(32);
    return static_cast<std::int64_t>(rounded);
}

template<class T>
T calculate(FP& fp, Byte op, T x, T y, unsigned predicate) {
    using U = Raw<T>;
    const bool unordered = fp.operands(x,y,op);
    if (signaling(x) || signaling(y)) fp.signal(1);
    if (op == 0xc2) { // compare packed or scalar, including AVX predicates
        constexpr unsigned signal_mask = 0x99996666u;
        if (unordered && ((signal_mask >> predicate) & 1)) fp.signal(1);
        const bool eq = !unordered && x == y;
        const bool lt = !unordered && x < y;
        const bool gt = !unordered && x > y;
        const bool table[]{eq, lt, lt || eq, unordered, !eq, !lt, !(lt || eq), !unordered,
                           eq || unordered, !(gt || eq), !gt, false, !unordered && !eq, gt || eq, gt, true};
        return std::bit_cast<T>(U(table[predicate & 15] ? ~U{} : 0));
    }
    if (op == 0x5d || op == 0x5f) {
        // MIN/MAX select the second source for either NaN or equal zeros.
        if (unordered) { fp.signal(1); return y; }
        return (op == 0x5d ? x < y : x > y) ? x : y;
    }
    if (unordered) return quiet(std::isnan(x) ? x : y);
    T result;
    switch (op) {
    case 0x51: result = std::sqrt(y); break;
    case 0x58: result = x + y; break;
    case 0x59: result = x * y; break;
    case 0x5c: result = x - y; break;
    case 0x5e: result = x / y; break;
    default: throw std::logic_error("x64 invalid floating-point operation");
    }
    // Invalid operations with no NaN source generate the negative x86
    // indefinite quiet NaN, independent of Darwin's default NaN sign.
    if (std::isnan(result)) return -std::numeric_limits<T>::quiet_NaN();
    if (op == 0x59) return fp.product(result,x,y);
    if (op == 0x5e) return fp.product(result,x,y,T{0},true);
    return fp.output(result);
}

// Intel SDM vol. 1 table 14-17 gives priority to the first NaN in
// arithmetic order x*y+z. Negations never change propagated NaN signs.
template<class T>
Vector fused(Cpu& cpu, const Decoded& d, const Vector& second, const Vector& third) {
    FP fp(cpu.mxcsr);
    Vector out = vector_register(cpu,d.dst.reg);
    const auto op = d.variant & 15;
    const auto order = (d.variant >> 4) & 15;
    const bool scalar = op >= 8 && (op & 1);
    const auto count = scalar ? 1u : d.vector_bits / 8 / sizeof(T);
    for (unsigned i = 0; i < count; ++i) {
        const auto first = out.get<T>(i);
        const auto x = order == 9 ? first : second.get<T>(i);
        const auto y = order == 10 ? first : third.get<T>(i);
        const auto z = order == 9 ? second.get<T>(i) : order == 10 ? third.get<T>(i) : first;
        if (signaling(x) || signaling(y) || signaling(z)) fp.signal(1);
        if (std::isnan(x) || std::isnan(y) || std::isnan(z)) {
            out.put<T>(quiet(std::isnan(x) ? x : std::isnan(y) ? y : z),i);
            continue;
        }
        const bool subtract = op < 8 ? (op & 1) == (i & 1) : op & 2;
        // FMA can have a denormal third operand even when infinity
        // times zero is invalid. Delay DE until the lane is known valid.
        const T a = fp.input(x,false), b = fp.input(y,false), c = fp.input(z,false);
        const auto value = std::fma(op >= 12 ? -a : a,b,subtract ? -c : c);
        if (std::isnan(value)) {
            fp.signal(1);
            out.put<T>(-std::numeric_limits<T>::quiet_NaN(),i);
            continue;
        }
        if (std::fpclassify(a) == FP_SUBNORMAL || std::fpclassify(b) == FP_SUBNORMAL ||
            std::fpclassify(c) == FP_SUBNORMAL) fp.signal(2);
        out.put<T>(fp.product(value,op >= 12 ? -a : a,b,subtract ? -c : c),i);
    }
    fp.finish(cpu,d);
    return out;
}

template<class T>
Vector floating(Cpu& cpu, const Decoded& d, Vector a, const Vector& b) {
    FP fp(cpu.mxcsr);
    const Byte op = d.variant;
    const auto prefix = d.variant >> 8;
    const bool scalar = prefix == 0xf2 || prefix == 0xf3;
    const unsigned lanes = d.vector_bits / 8 / sizeof(T);
    Vector out;
    if (d.simd_map == 3 && (op == 0x40 || op == 0x41)) {
        // DPPS/DPPD evaluate selected multiplies and a pairwise tree of
        // separately rounded additions. The output mask is applied last.
        constexpr unsigned count = 16/sizeof(T);
        const auto control = d.aux.imm;
        for (unsigned base = 0; base < lanes; base += count) {
            T values[count]{};
            for (unsigned i = 0; i < count; ++i) {
                if (!(control & (0x10u << i))) continue;
                values[i] = calculate(fp,0x59,a.get<T>(base+i),b.get<T>(base+i),0);
            }
            for (unsigned n = count; n > 1; n /= 2) {
                for (unsigned i = 0; i < n/2; ++i)
                    values[i] = calculate(fp,0x58,values[2*i],values[2*i+1],0);
            }
            for (unsigned i = 0; i < count; ++i)
                if (control & (1u << i)) out.put<T>(values[0],base+i);
        }
    } else if (d.simd_map == 3) {
        const auto mode = d.aux.imm;
        if (!(mode & 4)) fp.round(mode & 3);
        out = a;
        for (unsigned i = 0; i < (op >= 10 ? 1u : lanes); ++i) {
            // ROUND honors DAZ, but never signals a denormal operand.
            const auto v = fp.input(b.get<T>(i),false);
            if (signaling(v)) fp.signal(1);
            const auto rounded = std::nearbyint(v);
            if (!(mode & 8) && !std::isnan(v) && rounded != v) fp.signal(32);
            out.put<T>(rounded, i);
        }
    } else if (op == 0x7c || op == 0x7d || op == 0xd0) {
        constexpr unsigned per_half = 16 / sizeof(T);
        for (unsigned base = 0; base < lanes; base += per_half) {
            for (unsigned i = 0; i < per_half; ++i) {
                const bool pair = op != 0xd0;
                const bool sub = pair ? op == 0x7d : !(i & 1);
                const auto& group = i < per_half/2 ? a : b;
                const auto index = base + (2*i) % per_half;
                const auto x = pair ? group.get<T>(index) : a.get<T>(base+i);
                const auto y = pair ? group.get<T>(index+1) : b.get<T>(base+i);
                out.put<T>(calculate(fp,sub ? 0x5c : 0x58,x,y,0),base+i);
            }
        }
    } else if (op == 0x2e || op == 0x2f) {
        auto x = a.get<T>(), y = b.get<T>();
        const bool unordered = fp.operands(x,y,op);
        if (signaling(x) || signaling(y) || (op == 0x2f && unordered)) fp.signal(1);
        const Word flags = unordered ? 0x45 : x == y ? 0x40 : x < y ? 1 : 0;
        fp.finish(cpu,d);
        cpu.rflags = (cpu.rflags & ~Word{0x8d5}) | flags;
        return {};
    } else if (d.mmx()) {
        // CVTPI2PS merges the old high quadword. The double-precision
        // form overwrites both lanes. FP-to-PI converts exactly two lanes.
        if (op == 0x2a) out = a;
        for (unsigned i = 0; i < 2; ++i) {
            if (op == 0x2a) out.put<T>(static_cast<T>(b.get<std::int32_t>(i)),i);
            else out.put<unsigned>(to_integer(fp,fp.input(b.get<T>(i),false),32,op == 0x2c),i);
        }
    } else if (op == 0x2c || op == 0x2d) {
        out.put<Word>(to_integer(fp,fp.input(b.get<T>(),false),d.dst.width,op == 0x2c));
    } else if (op == 0x2a) {
        out = a;
        const std::int64_t integer = d.src.width == 64 ? b.get<std::int64_t>() : b.get<std::int32_t>();
        out.put<T>(static_cast<T>(integer));
    } else if (op == 0x5a) {
        if (scalar) out = a;
        const auto count = scalar ? 1u : d.vector_bits / 64u;
        using To = std::conditional_t<sizeof(T) == 4, double, float>;
        for (unsigned i = 0; i < count; ++i) {
            const auto input = fp.input(b.get<T>(i));
            if (signaling(input)) fp.signal(1);
            if constexpr (sizeof(T) == 8) out.put<To>(fp.narrow(input),i);
            else out.put<To>(static_cast<To>(input),i);
        }
    } else if (op == 0x5b || op == 0xe6) {
        for (unsigned i = 0; i < lanes; ++i) {
            if (d.variant == 0x5b || d.variant == 0xf3e6) {
                out.put<T>(static_cast<T>(b.get<std::int32_t>(i)), i);
            } else {
                const bool truncate = d.variant == 0xf35b || d.variant == 0x66e6;
                out.put<unsigned>(to_integer(fp,fp.input(b.get<T>(i),false),32,truncate), i);
            }
        }
    } else {
        out = a;
        const unsigned predicate = d.aux.imm & (d.vex ? 31 : 7);
        for (unsigned i = 0; i < (scalar ? 1u : lanes); ++i) {
            const auto x = op == 0x51 ? T{} : a.get<T>(i);
            out.put<T>(calculate(fp, op, x, b.get<T>(i), predicate), i);
        }
    }
    fp.finish(cpu,d);
    return out;
}
Vector shuffle(const Decoded& d, const Vector& a, const Vector& b) {
    Vector out;
    const unsigned n = d.vector_bits / 8;
    const unsigned imm = d.aux.imm;
    for (unsigned base = 0; base < n; base += 16) {
        switch (d.variant) {
        case 0x6670: case 0x00c6:
            for (unsigned i = 0; i < 4; ++i) {
                const auto& src = d.variant == 0x00c6 && i < 2 ? a : b;
                const auto index = (imm >> (2*i)) & 3;
                out.put<unsigned>(src.get<unsigned>(base/4 + index), base/4 + i);
            }
            break;
        case 0x66c6:
            for (unsigned i = 0; i < 2; ++i) {
                const auto index = (imm >> (base/8 + i)) & 1;
                out.put<Word>((i ? b : a).get<Word>(base/8 + index), base/8 + i);
            }
            break;
        case 0x70: case 0xf270: case 0xf370:
            for (unsigned i = 0; i < (d.mmx() ? 4u : 8u); ++i) {
                const auto index = ((i >= 4) == (d.variant == 0xf370)) ?
                    (i & 4) | ((imm >> (2*(i & 3))) & 3) : i;
                out.put<std::uint16_t>(b.get<std::uint16_t>(base/2 + index), base/2 + i);
            }
            break;
        case 0x000f: case 0x660f: { // PALIGNR shifts a concatenated pair.
            const auto part = d.mmx() ? 8u : 16u;
            for (unsigned i = 0; i < part; ++i) {
                const auto index = imm + i;
                if (index < part*2) out.bytes[base+i] = (index < part ? b : a).bytes[base + (index % part)];
            }
            break;
        }
        default: unsupported(d);
        }
    }
    return out;
}

Vector insert_extract(const Decoded& d, Vector a, const Vector& b) {
    const Byte op = d.variant;
    const auto width = d.simd_map == 1 || op == 0x15 ? 2u : op == 0x14 || op == 0x20 ? 1u :
        op != 0x17 && d.rex_w ? 8u : 4u;
    const unsigned offset = (d.aux.imm & ((d.mmx() ? 8 : 16) / width - 1)) * width;
    if (op == 0xc4 || op == 0x20 || op == 0x22) {
        std::memcpy(&a.bytes[offset], b.bytes.data(), width);
        return a;
    }
    Vector result;
    std::memcpy(result.bytes.data(), &b.bytes[offset], width);
    return result;
}

// SSE4.2 packed strings. The first operand supplies the pattern, and
// the second supplies the text. Explicit lengths count elements rather
// than bytes, and their unsigned magnitude saturates at vector capacity.
void packed_strings(Cpu& cpu, const Decoded& d, const Vector& pattern, const Vector& text) {
    const auto control = static_cast<unsigned>(d.aux.imm);
    const bool words = control & 1, sign = control & 2;
    const unsigned size = words ? 8 : 16;
    const auto element = [&](const Vector& v, unsigned i) -> int {
        if (words) return sign ? v.get<std::int16_t>(i) : v.get<std::uint16_t>(i);
        return sign ? v.get<std::int8_t>(i) : v.get<Byte>(i);
    };
    const auto length = [&](const Vector& v, unsigned reg) -> unsigned {
        if (d.variant & 2) {
            unsigned i = 0;
            while (i < size && element(v,i)) ++i;
            return i;
        }
        Word value = cpu.gpr[reg];
        if (!d.rex_w) value = std::bit_cast<std::int32_t>(static_cast<unsigned>(value));
        if (value >> 63) value = -value;
        return std::min<Word>(value,size);
    };
    const auto na = length(pattern,Rax), nb = length(text,Rdx);
    unsigned bits = 0;
    for (unsigned j = 0; j < size; ++j) {
        bool hit = false;
        switch ((control >> 2) & 3) {
        case 0: // equal any
            for (unsigned i = 0; i < na && j < nb; ++i) hit |= element(pattern,i) == element(text,j);
            break;
        case 1: // inclusive ranges, requiring both endpoints
            for (unsigned i = 0; i + 1 < na && j < nb; i += 2)
                hit |= element(pattern,i) <= element(text,j) && element(text,j) <= element(pattern,i+1);
            break;
        case 2: // equal each, including pairs of invalid elements
            hit = j >= na || j >= nb ? j >= na && j >= nb : element(pattern,j) == element(text,j);
            break;
        case 3: // equal ordered, permitting a partial match at vector end
            hit = true;
            for (unsigned i = 0; i < na && j+i < size; ++i)
                hit &= j+i < nb && element(pattern,i) == element(text,j+i);
            break;
        }
        if ((control & 16) && (!(control & 32) || j < nb)) hit = !hit;
        bits |= static_cast<unsigned>(hit) << j;
    }
    cpu.rflags = (cpu.rflags & ~Word{0x8d5}) | (bits ? 1 : 0) | (nb < size ? 0x40 : 0) |
                 (na < size ? 0x80 : 0) | ((bits & 1) << 11);
    if (d.variant & 1) {
        cpu.gpr[Rcx] = !bits ? size : control & 64 ? std::bit_width(bits) - 1 : std::countr_zero(bits);
    } else {
        std::memset(cpu.xmm[0],0,16);
        if (control & 64) {
            for (unsigned i = 0; i < 16; ++i)
                cpu.xmm[0][i] = (bits >> (words ? i/2 : i)) & 1 ? 255 : 0;
        } else std::memcpy(cpu.xmm[0],&bits,sizeof(bits));
        if (d.vex) std::memset(cpu.ymm_hi[0],0,16);
    }
}

Vector blend(const Cpu& cpu, const Decoded& d, Vector a, const Vector& b, unsigned width) {
    const bool variable = d.simd_map == 2 || d.variant >= 0x664a;
    const auto mask = variable ? vector_register(cpu,d.vex ? d.aux.imm >> 4 : 0) : Vector{};
    for (unsigned off = 0; off < d.vector_bits / 8u; off += width) {
        const auto lane = off / width;
        const bool second = variable ? mask.bytes[off+width-1] & 0x80 : (d.aux.imm >> (lane & 7)) & 1;
        if (second) std::memcpy(a.bytes.data()+off,b.bytes.data()+off,width);
    }
    return a;
}

Vector permute(const Decoded& d, const Vector& a, const Vector& b) {
    Vector out;
    const auto op = d.variant & 255;
    const auto imm = d.aux.imm;
    const unsigned size = d.vector_bits / 8;
    if (d.simd_map == 2 && (op == 0x16 || op == 0x36)) { // VPERMPS/D
        for (unsigned i = 0; i < 8; ++i) out.put<unsigned>(b.get<unsigned>(a.get<unsigned>(i) & 7),i);
    } else if (d.simd_map == 3 && op < 2) { // VPERMQ/PD
        for (unsigned i = 0; i < 4; ++i) out.put<Word>(b.get<Word>((imm >> (2*i)) & 3),i);
    } else if (d.simd_map == 3 && (op == 6 || op == 0x46)) { // VPERM2F128/I128
        for (unsigned half = 0; half < 2; ++half) {
            const auto select = imm >> (4*half);
            if (!(select & 8)) {
                const auto& src = select & 2 ? b : a;
                std::memcpy(out.bytes.data()+16*half,src.bytes.data()+16*(select & 1),16);
            }
        }
    } else {
        // VPERMIL is confined to each 128-bit half. Variable QWORD
        // controls use bit one, whereas immediate controls use one bit.
        const bool variable = d.simd_map == 2;
        const auto& data = variable ? a : b;
        if (op & 1) {
            for (unsigned i = 0; i < size / 8; ++i) {
                const auto bit = variable ? b.get<Word>(i) >> 1 : imm >> i;
                out.put<Word>(data.get<Word>((i & ~1u) | (bit & 1)),i);
            }
        } else {
            for (unsigned i = 0; i < size / 4; ++i) {
                const auto index = variable ? b.get<unsigned>(i) : imm >> (2*(i & 3));
                out.put<unsigned>(data.get<unsigned>((i & ~3u) | (index & 3)),i);
            }
        }
    }
    return out;
}

Vector reciprocal(const Decoded& d, Vector result, const Vector& source) {
    // The ISA permits a bounded approximation. A binary32 division with
    // fixed nearest-even rounding comfortably meets that bound. RCP/RSQRT
    // never report exceptions and always treat subnormals as signed zero.
    FP environment(0x9fc0);
    const bool root = (d.variant & 255) == 0x52;
    const unsigned lanes = d.variant >> 8 ? 1 : d.vector_bits/32;
    for (unsigned i = 0; i < lanes; ++i) {
        const auto raw = source.get<unsigned>(i);
        const auto magnitude = raw & 0x7fffffffu, sign = raw & 0x80000000u;
        unsigned value;
        if (magnitude < 0x00800000u) value = sign | 0x7f800000u;
        else if (magnitude > 0x7f800000u) value = raw | 0x00400000u;
        else if (root && sign) value = 0xffc00000u;
        else {
            const auto x = std::bit_cast<float>(raw);
            value = std::bit_cast<unsigned>(1.0f / (root ? std::sqrt(x) : x));
            if ((value & 0x7fffffffu) < 0x00800000u) value = sign;
        }
        result.put<unsigned>(value,i);
    }
    return result;
}

Vector operations(Cpu& cpu, const Decoded& d, const Vector& a, const Vector& b) {
    if (const auto width = blend_lane_bytes(d)) return blend(cpu,d,a,b,width);
    if (vector_permute(d)) return permute(d,a,b);
    const Byte op = d.variant;
    const unsigned n = d.vector_bits / 8;
    const auto p = d.variant >> 8;
    Vector out;
    if (d.simd_map == 3) {
        if (op == 0x18 || op == 0x38) { // VINSERTF128, VINSERTI128
            out = a;
            std::memcpy(&out.bytes[16 * (d.aux.imm & 1)],b.bytes.data(),16);
            return out;
        }
        if (op == 0x19 || op == 0x39) { // VEXTRACTF128, VEXTRACTI128
            std::memcpy(out.bytes.data(),&b.bytes[16 * (d.aux.imm & 1)],16);
            return out;
        }
        if (op == 0x21) { // INSERTPS does no floating-point arithmetic.
            out = a;
            const auto control = d.aux.imm;
            const auto index = d.src.kind == Kind::Mem ? 0 : control >> 6;
            out.put<unsigned>(b.get<unsigned>(index),(control >> 4) & 3);
            for (unsigned i = 0; i < 4; ++i) if (control & (1u << i)) out.put<unsigned>(0,i);
            return out;
        }
        if (op == 0x42) { // MPSADBW
            for (unsigned base = 0; base < n; base += 16) {
                const auto control = d.aux.imm >> (base ? 3 : 0);
                const auto window = base + (control & 4), block = base + 4*(control & 3);
                for (unsigned i = 0; i < 8; ++i) {
                    unsigned sum{};
                    for (unsigned j = 0; j < 4; ++j)
                        sum += std::abs(int(a.bytes[window+i+j]) - int(b.bytes[block+j]));
                    out.put<std::uint16_t>(sum,base/2+i);
                }
            }
            return out;
        }
        if (op == 0x0f) return shuffle(d,a,b);
        if ((op >= 8 && op <= 11) || op == 0x40 || op == 0x41)
            return op & 1 ? floating<double>(cpu,d,a,b) : floating<float>(cpu,d,a,b);
        return insert_extract(d,a,b);
    }
    if (d.simd_map == 2) {
        if (op >= 0x96 && op <= 0xbf && (op & 15) >= 6)
            return d.rex_w ? fused<double>(cpu,d,a,b) : fused<float>(cpu,d,a,b);
        if ((op >= 0x18 && op <= 0x1a) || (op >= 0x58 && op <= 0x5a) || op == 0x78 || op == 0x79) {
            const unsigned bytes = d.src.width / 8;
            for (unsigned i = 0; i < n; i += bytes) std::memcpy(&out.bytes[i],b.bytes.data(),bytes);
            return out;
        }
        if (op == 0x2a) return b; // MOVNTDQA
        if (op == 0x41) { // PHMINPOSUW
            unsigned first{};
            for (unsigned i = 1; i < 8; ++i)
                if (b.get<std::uint16_t>(i) < b.get<std::uint16_t>(first)) first = i;
            out.put<std::uint16_t>(b.get<std::uint16_t>(first));
            out.put<std::uint16_t>(first,1);
            return out;
        }
        if (vector_test(d)) {
            // VTESTPS/PD only examine sign bits, unlike PTEST.
            const unsigned stride = op == 0x17 ? 1 : op == 0x0e ? 4 : 8;
            Word both{}, other{};
            for (unsigned i = stride-1; i < n; i += stride) {
                const auto selected = b.bytes[i] & (stride == 1 ? 0xff : 0x80);
                both |= a.bytes[i] & selected;
                other |= ~a.bytes[i] & selected;
            }
            cpu.rflags = (cpu.rflags & ~Word{0x8d5}) | (both ? 0 : 0x40) | (other ? 0 : 1);
            return {};
        }
        return integer_vector(d,a,b);
    }
    switch (op) {
    case 0x52: case 0x53: return reciprocal(d,a,b);
    case 0x7c: case 0x7d: case 0xd0:
        return p == 0x66 ? floating<double>(cpu,d,a,b) : floating<float>(cpu,d,a,b);
    case 0x10: case 0x11:
        if ((p == 0xf2 || p == 0xf3) && d.src.kind == Kind::Xmm && d.dst.kind == Kind::Xmm) {
            out = a;
            std::memcpy(out.bytes.data(), b.bytes.data(), d.src.width / 8);
            return out;
        }
        return b;
    case 0x12: case 0x16:
        if (p == 0xf2) {
            for (unsigned i = 0; i < n / 8; ++i) out.put<Word>(b.get<Word>(i & ~1u), i);
        } else if (p == 0xf3) {
            for (unsigned i = 0; i < n / 4; ++i) out.put<unsigned>(b.get<unsigned>((i & ~1u) + (op == 0x16)), i);
        } else {
            out = a;
            const auto part = op == 0x12 && d.src.kind == Kind::Xmm;
            out.put<Word>(b.get<Word>(part), op == 0x16);
        }
        return out;
    case 0x13: case 0x17: out.put<Word>(b.get<Word>(op == 0x17)); return out;
    case 0x14: case 0x15: return unpack(a,b,n, p == 0x66 ? 8 : 4, op == 0x15);
    case 0x28: case 0x29: case 0x2b: case 0x6f: case 0x7f: case 0xe7: case 0xf0: return b;
    case 0x50: case 0xd7: {
        const auto step = op == 0xd7 ? 1u : p == 0x66 ? 8u : 4u;
        unsigned bits{};
        for (unsigned i = 0; i < n / step; ++i) bits |= unsigned(b.bytes[(i+1)*step - 1] >> 7) << i;
        out.put<unsigned>(bits);
        return out;
    }
    case 0x54: case 0xdb: return binary<Word>(a,b,n,[](Word x, Word y) { return x & y; });
    case 0x55: case 0xdf: return binary<Word>(a,b,n,[](Word x, Word y) { return ~x & y; });
    case 0x56: case 0xeb: return binary<Word>(a,b,n,[](Word x, Word y) { return x | y; });
    case 0x57: case 0xef: return binary<Word>(a,b,n,[](Word x, Word y) { return x ^ y; });
    case 0x2a: case 0x2c: case 0x2d: case 0x2e: case 0x2f: case 0x51: case 0x58: case 0x59:
    case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0xc2: case 0xe6:
        if (op == 0xe6 || (op != 0x5b && (p == 0x66 || p == 0xf2))) return floating<double>(cpu,d,a,b);
        return floating<float>(cpu,d,a,b);
    case 0x6e: case 0x7e: case 0xd6:
        out.put<Word>(b.get<Word>());
        return out;
    case 0x70: case 0xc6: return shuffle(d,a,b);
    case 0xc4: case 0xc5: return insert_extract(d,a,b);
    default: return integer_vector(d,a,b);
    }
}

void gather(Cpu& cpu, const Memory& memory, const Decoded& d) {
    const unsigned width = d.src.width/8;
    const unsigned count = d.vector_bits/std::max(d.src.width,d.aux.width);
    const auto index = vector_register(cpu,d.aux.reg);
    auto lane = [&](unsigned reg, unsigned offset) {
        return (offset < 16 ? cpu.xmm[reg] : cpu.ymm_hi[reg]) + (offset & 15);
    };

    // Canonicalize the whole mask before the first faultable read. Each
    // completed lane is then independently visible to exception handlers.
    for (unsigned off = 0; off < 32; off += width) {
        auto* mask = lane(d.vvvv,off);
        const bool active = off < count*width && (mask[width-1] & 0x80);
        std::memset(mask,active ? 0xff : 0,width);
    }
    const auto& a = d.src.mem;
    const Word base = Word(a.disp) + (a.base == no_reg ? 0 : cpu.gpr[a.base]);
    for (unsigned i = 0; i < count; ++i) {
        auto* mask = lane(d.vvvv,i*width);
        if (!*mask) continue;
        const Word delta = d.aux.width == 64 ? index.get<Word>(i) : Word(index.get<std::int32_t>(i));
        Word address = base + delta*a.scale;
        if (a.addr32) address = std::uint32_t(address);
        if (a.gs) address += cpu.gs_base;
        Word value{};
        memory.read(address,&value,width);
        std::memcpy(lane(d.dst.reg,i*width),&value,width);
        std::memset(mask,0,width);
    }
    for (unsigned off = count*width; off < 32; off += 8)
        std::memset(lane(d.dst.reg,off),0,8);
}

void execute_vector(Cpu& cpu, Memory& memory, const Decoded& d) {
    if (vector_gather(d)) return gather(cpu,memory,d);
    if (vector_half(d)) return half_conversion(cpu,memory,d);
    if (const auto width = masked_lane_bytes(d)) {
        const auto mask = width == 1 ? read(cpu,memory,d,d.aux) : vector_register(cpu,d.vvvv);
        const bool store = d.dst.kind == Kind::Mem;
        const auto address = effective_address(cpu,d,store ? d.dst : d.src);
        unsigned selected{};
        Vector result;
        for (unsigned i = 0; i < d.vector_bits / 8u; i += width) {
            if (!(mask.bytes[i+width-1] & 0x80)) continue;
            selected |= 1u << (i/width);
            if (!store) {
                if (i > UINT64_MAX - address) throw MemoryFault(address,Read);
                memory.read(address+i,result.bytes.data()+i,width);
            }
        }
        if (store) {
            const auto source = read(cpu,memory,d,d.src);
            memory.write_masked(address,source.bytes.data(),width,selected);
        } else write(cpu,memory,d,result);
        return;
    }
    if (d.simd_map == 1 && d.variant == 0x77) {
        if (d.vector_bits == 256) std::memset(cpu.xmm, 0, sizeof(cpu.xmm));
        std::memset(cpu.ymm_hi, 0, sizeof(cpu.ymm_hi));
        return;
    }
    if (d.simd_map == 1 && d.variant == 0xae) {
        if (d.cc == 2) {
            const auto value = read(cpu,memory,d,d.src).get<unsigned>();
            if (value > 0xffff) throw CpuFault(0xc0000005, d.rip, "x64 reserved MXCSR bits");
            cpu.mxcsr = value;
        } else {
            Vector value;
            value.put<unsigned>(cpu.mxcsr);
            write(cpu,memory,d,value);
        }
        return;
    }
    const auto op = d.variant & 255;
    if (d.simd_map == 3 && op >= 0x60 && op <= 0x63) {
        packed_strings(cpu,d,vector_register(cpu,d.dst.reg),read(cpu,memory,d,d.src));
        return;
    }
    const bool flags_only = (d.simd_map == 1 && (op == 0x2e || op == 0x2f)) ||
                            vector_test(d);
    const auto first = d.vex && !flags_only ? d.vvvv : d.dst.reg;
    const auto a = d.dst.kind == Kind::Xmm ? vector_register(cpu,first) :
                   d.dst.kind == Kind::Mmx ? read(cpu,memory,d,d.dst) : Vector{};
    const auto b = read(cpu,memory,d,d.src);
    const auto result = operations(cpu,d,a,b);
    if (!flags_only) write(cpu,memory,d,result);
}

} // namespace

void interpret_simd(Cpu& cpu, Memory& memory, const Decoded& d) {
    if (!d.enters_mmx()) return execute_vector(cpu,memory,d);
    x87::primitives[unsigned(x87::Action::Wait)](cpu,memory,0,0);
    if (d.variant == 0x77) {
        cpu.x87.tags = 0xffff;
    } else {
        execute_vector(cpu,memory,d);
        // Delay the mode transition until any memory fault has been ruled out.
        cpu.x87.status &= ~0x3800;
        cpu.x87.tags = 0;
    }
}

} // namespace transmute::win64
