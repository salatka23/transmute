#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace transmute::win64::a64 {

// The N:immr:imms field of a logical immediate, already at bit 10. No value
// if this is not a repeated, rotated run of ones.
inline std::optional<std::uint32_t> logical_immediate(std::uint64_t value, bool wide = true) {
    if (!wide) value = (value & 0xffffffffu) | (value << 32);
    if (!value || !~value) return {};
    unsigned size = 64;
    while (size > 2) {
        const auto half = size / 2;
        const auto mask = (std::uint64_t{1} << half) - 1;
        if ((value & mask) != ((value >> half) & mask)) break;
        size = half;
    }
    const auto mask = size == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << size) - 1;
    // The start of the run fixes the rotation, even when it wraps
    // around bit zero. The top element is a copy of the bottom one.
    const unsigned rotate = value & 1 ? static_cast<unsigned>(std::countl_one(value))
                                      : size - static_cast<unsigned>(std::countr_zero(value));
    const auto run = std::rotl(value,static_cast<int>(rotate)) & mask;
    if (run & (run + 1)) return {};
    const unsigned ones = static_cast<unsigned>(std::countr_one(run));
    const unsigned n = size == 64 ? 1 : 0;
    const unsigned s = ((~(2 * size - 1)) & 0x3f) | (ones - 1);
    return (n << 22) | (rotate << 16) | (s << 10);
}

// Small A64 assembler for the generated AAPCS64 blocks. All offsets are
// bytes except for PC-relative branches, which are indices in words.
class Code {
public:
    using U = std::uint32_t;
    static constexpr U zr = 31;
    // A cache of vector state in memory. Each function returns false if it
    // does not hold base + offset, which is then accessed as usual. A store
    // takes the whole register.
    struct Vectors {
        virtual bool load(U v, U base, U offset) = 0;
        virtual bool store(U v, U base, U offset) = 0;
        virtual void constant(U v, const std::array<std::uint8_t,16>& bytes) = 0;
    protected:
        ~Vectors() = default;
    };
    Vectors* vectors{};
    std::vector<U> words;
    bool calls_helper{};

    void emit(U instruction) { words.push_back(instruction); }
    std::size_t mark() const { return words.size(); }
    void reset_code() {
        words.clear();
        if (words.capacity() > 16384) std::vector<U>{}.swap(words);
        calls_helper = false;
    }

    void imm(U rd, std::uint64_t value) {
        if (value <= 0xffff) return emit(0xd2800000u | (static_cast<U>(value) << 5) | rd);
        if (~value <= 0xffff) return emit(0x92800000u | (static_cast<U>(~value) << 5) | rd);
        // MOVZ or MOVN with a MOVK for each other halfword that differs from
        // the background, unless one ORR has the whole value.
        U zeros = 0, ones = 0;
        for (U shift = 0; shift < 64; shift += 16) {
            const U chunk = (value >> shift) & 0xffff;
            zeros += chunk == 0;
            ones += chunk == 0xffff;
        }
        const U skip = ones > zeros ? 0xffff : 0;
        if (std::max(zeros, ones) < 3)
            if (const auto field = logical_immediate(value)) return emit(0xb20003e0u | *field | rd);
        bool emitted = false;
        for (U shift = 0; shift < 64; shift += 16) {
            const U chunk = (value >> shift) & 0xffff;
            if (chunk == skip) continue;
            const U move = emitted ? 0xf2800000u : skip ? 0x92800000u : 0xd2800000u;
            emit(move | (shift / 16 << 21) | ((!emitted && skip ? chunk ^ 0xffff : chunk) << 5) | rd);
            emitted = true;
        }
        if (!emitted) emit((skip ? 0x92800000u : 0xd2800000u) | rd);
    }
    void rr(U op, U rd, U rn, U rm, bool wide = true) {
        emit((wide ? 0x80000000u : 0u) | op | (rm << 16) | (rn << 5) | rd);
    }
    void mov(U rd, U rn, bool wide = true) {
        if (rd != rn || !wide) rr(0x2a000000, rd, zr, rn, wide);
    }
    void add(U rd, U rn, U rm, U shift = 0, bool wide = true) {
        rr(0x0b000000 | (shift << 10), rd, rn, rm, wide);
    }
    void add_imm(U rd, U rn, U imm12, bool wide = true, bool flags = false) {
        if (imm12 >= 4096 || (rd == zr && !flags)) throw std::logic_error("A64 add immediate");
        emit((wide ? 0x91000000u : 0x11000000u) | (flags ? 0x20000000u : 0u) |
             (imm12 << 10) | (rn << 5) | rd);
    }
    void sub_imm(U rd, U rn, U imm12, bool wide = true, bool flags = false) {
        if (imm12 >= 4096 || (rd == zr && !flags)) throw std::logic_error("A64 sub immediate");
        emit((wide ? 0xd1000000u : 0x51000000u) | (flags ? 0x20000000u : 0u) |
             (imm12 << 10) | (rn << 5) | rd);
    }
    void offset(U rd, U rn, std::int64_t amount, U scratch = 15) {
        if (amount >= -4095 && amount <= 4095) {
            emit((amount < 0 ? 0xd1000000 : 0x91000000) |
                 (static_cast<U>(amount < 0 ? -amount : amount) << 10) | (rn << 5) | rd);
        } else {
            imm(scratch, amount);
            add(rd, rn, scratch);
        }
    }
    void mem(U base, U rt, U rn, U offset, U size) {
        if (offset % size || offset / size >= 4096) throw std::logic_error("A64 addressing offset");
        emit(base | (offset / size << 10) | (rn << 5) | rt);
    }
    void load(U rt, U rn, U offset) { mem(0xf9400000, rt, rn, offset, 8); }
    void store(U rt, U rn, U offset) { mem(0xf9000000, rt, rn, offset, 8); }
    void ldp(U rt1, U rt2, U rn, int byte_off) {
        if (byte_off % 8 || byte_off < -512 || byte_off > 504)
            throw std::logic_error("A64 ldp offset");
        emit(0xa9400000u | ((static_cast<U>(byte_off / 8) & 0x7fu) << 15) | (rt2 << 10) | (rn << 5) | rt1);
    }
    void stp(U rt1, U rt2, U rn, int byte_off) {
        if (byte_off % 8 || byte_off < -512 || byte_off > 504)
            throw std::logic_error("A64 stp offset");
        emit(0xa9000000u | ((static_cast<U>(byte_off / 8) & 0x7fu) << 15) | (rt2 << 10) | (rn << 5) | rt1);
    }
    void ldp_q(U qt1, U qt2, U rn, int byte_off = 0) {
        if (byte_off % 16 || byte_off < -1024 || byte_off > 1008)
            throw std::logic_error("A64 ldp_q offset");
        emit(0xad400000u | ((static_cast<U>(byte_off / 16) & 0x7fu) << 15) | (qt2 << 10) | (rn << 5) | qt1);
    }
    void stp_q(U qt1, U qt2, U rn, int byte_off = 0) {
        if (byte_off % 16 || byte_off < -1024 || byte_off > 1008)
            throw std::logic_error("A64 stp_q offset");
        emit(0xad000000u | ((static_cast<U>(byte_off / 16) & 0x7fu) << 15) | (qt2 << 10) | (rn << 5) | qt1);
    }
    void ldr_v_reg(U vt, U rn, U rm, U bytes) {
        U op = 0;
        switch (bytes) {
        case 1: op = 0x3c606800u; break;
        case 2: op = 0x7c606800u; break;
        case 4: op = 0xbc606800u; break;
        case 8: op = 0xfc606800u; break;
        case 16: op = 0x3ce06800u; break;
        default: throw std::logic_error("A64 vector reg-load width");
        }
        emit(op | (rm << 16) | (rn << 5) | vt);
    }
    void str_v_reg(U vt, U rn, U rm, U bytes) {
        U op = 0;
        switch (bytes) {
        case 1: op = 0x3c206800u; break;
        case 2: op = 0x7c206800u; break;
        case 4: op = 0xbc206800u; break;
        case 8: op = 0xfc206800u; break;
        case 16: op = 0x3ca06800u; break;
        default: throw std::logic_error("A64 vector reg-store width");
        }
        emit(op | (rm << 16) | (rn << 5) | vt);
    }
    void dmb_ishld() { emit(0xd50339bfu); }
    void dmb_ish() { emit(0xd5033bbfu); }
    void ldar(U rt, U rn) { emit(0xc8dffc00u | (rn << 5) | rt); }
    void adr(U rd, std::int32_t byte_off) {
        emit(0x10000000u | ((static_cast<U>(byte_off) & 3u) << 29) |
             (((static_cast<U>(byte_off) >> 2) & 0x7ffffu) << 5) | rd);
    }
    void lsl(U rd, U rn, U shift, bool wide = true) {
        const U bits = wide ? 64u : 32u;
        if (!shift) return mov(rd, rn, wide);
        if (shift >= bits) throw std::logic_error("A64 lsl immediate");
        emit((wide ? 0xd3400000u : 0x53000000u) | (((bits - shift) & (bits - 1)) << 16) |
             ((bits - 1 - shift) << 10) | (rn << 5) | rd);
    }
    void lsr(U rd, U rn, U shift, bool wide = true) {
        const U bits = wide ? 64u : 32u;
        if (!shift) return mov(rd, rn, wide);
        if (shift >= bits) throw std::logic_error("A64 lsr immediate");
        emit((wide ? 0xd340fc00u : 0x53007c00u) | (shift << 16) | (rn << 5) | rd);
    }
    void asr(U rd, U rn, U shift, bool wide = true) {
        const U bits = wide ? 64u : 32u;
        if (!shift) return mov(rd, rn, wide);
        if (shift >= bits) throw std::logic_error("A64 asr immediate");
        emit((wide ? 0x9340fc00u : 0x13007c00u) | (shift << 16) | (rn << 5) | rd);
    }
    // Low word of (high:low) >> shift. Equal sources encode ROR.
    void extr(U rd, U high, U low, U shift, bool wide = true) {
        if (shift >= (wide ? 64u : 32u)) throw std::logic_error("A64 extract shift");
        rr((wide ? 0x13c00000u : 0x13800000u) | (shift << 10), rd, high, low, wide);
    }
    // CMP Xn, Wm, {U,S}XT{B,H,W}. Comparing a register with its own
    // extension tests whether the value fits the narrower type.
    void cmp_extended(U rn, U rm, U bits, bool sign) {
        if (bits != 8 && bits != 16 && bits != 32) throw std::logic_error("A64 compare extension");
        const U option = (sign ? 4u : 0u) | (bits == 32 ? 2u : bits == 16 ? 1u : 0u);
        rr(0x6b200000u | (option << 13),zr,rn,rm);
    }
    void and_mask(U rd, U rn, U low_bits) {
        if (!low_bits || low_bits >= 64) throw std::logic_error("A64 bitmask width");
        emit(0x92400000u | ((low_bits - 1) << 10) | (rn << 5) | rd);
    }
    void and_imm(U rd, U rn, std::uint64_t value, bool wide = true) {
        const auto field = logical_immediate(value, wide);
        if (!field) throw std::logic_error("A64 logical immediate");
        emit((wide ? 0x92000000u : 0x12000000u) | *field | (rn << 5) | rd);
    }
    // AND Xd, Xn, #(0xffffc00000000000ULL | ((1ULL << low_bits) - 1))
    // Keeps high-address bits [63:46] together with low_bits [low_bits-1:0].
    void and_hi_low(U rd, U rn, U low_bits) {
        if (low_bits > 45) throw std::logic_error("A64 hi/low bitmask width");
        emit(0x92400000u | (18u << 16) | ((17u + low_bits) << 10) | (rn << 5) | rd);
    }
    void extract(U rd, U rn, U bits, U lsb = 0, bool sign = false) {
        if (bits == 64) return mov(rd, rn);
        emit((sign ? 0x93400000 : 0xd3400000) | (lsb << 16) | ((lsb + bits - 1) << 10) | (rn << 5) | rd);
    }
    void insert(U rd, U rn, U bits, U lsb) {
        emit(0xb3400000 | (((64 - lsb) % 64) << 16) | ((bits - 1) << 10) | (rn << 5) | rd);
    }
    void fix14(std::size_t at, std::size_t target) {
        auto delta = static_cast<std::int64_t>(target) - static_cast<std::int64_t>(at);
        if (delta < -(1 << 13) || delta >= (1 << 13)) throw std::logic_error("A64 tbz branch distance");
        words.at(at) |= (static_cast<U>(delta) & 0x3fffu) << 5;
    }
    void fix19(std::size_t at, std::size_t target) {
        auto delta = static_cast<std::int64_t>(target) - static_cast<std::int64_t>(at);
        if (delta < -(1 << 18) || delta >= (1 << 18)) throw std::logic_error("A64 branch distance");
        words.at(at) |= (static_cast<U>(delta) & 0x7ffff) << 5;
    }
    void fix26(std::size_t at, std::size_t target) {
        auto delta = static_cast<std::int64_t>(target) - static_cast<std::int64_t>(at);
        if (delta < -(1 << 25) || delta >= (1 << 25)) throw std::logic_error("A64 unconditional branch distance");
        words.at(at) |= static_cast<U>(delta) & 0x03ffffffu;
    }
    // Conditional compares. If cond holds, NZCV is that of rn - operand,
    // otherwise it is the given constant (N=8, Z=4, C=2, V=1).
    void ccmp(U rn, U rm, U nzcv, U cond) {
        emit(0xfa400000u | (rm << 16) | (cond << 12) | (rn << 5) | nzcv);
    }
    void ccmp_imm(U rn, U imm5, U nzcv, U cond) {
        if (imm5 >= 32) throw std::logic_error("A64 ccmp immediate");
        emit(0xfa400800u | (imm5 << 16) | (cond << 12) | (rn << 5) | nzcv);
    }
    void ldr_index(U rt, U rn, U rm) { emit(0xf8607800u | (rm << 16) | (rn << 5) | rt); } // [rn, rm, lsl #3]
    void stp_pre(U rt1, U rt2, U rn, int byte_off) { stp(rt1, rt2, rn, byte_off); words.back() += 0x00800000u; }
    void ldp_post(U rt1, U rt2, U rn, int byte_off) { ldp(rt1, rt2, rn, byte_off); words.back() -= 0x00800000u; }
    // Insert the low bits of rn at lsb and clear all others.
    void insert_zero(U rd, U rn, U bits, U lsb) {
        emit(0xd3400000u | (((64 - lsb) % 64) << 16) | ((bits - 1) << 10) | (rn << 5) | rd);
    }
    // Conditional branches to be patched. Condition numbers are those of A64.
    std::size_t jump(U opcode) { emit(opcode); return words.size() - 1; }
    std::size_t b() { return jump(0x14000000u); }
    std::size_t b_cond(U cond) { return jump(0x54000000u | cond); }
    std::size_t cbz(U rt) { return jump(0xb4000000u | rt); }
    std::size_t cbnz(U rt) { return jump(0xb5000000u | rt); }
    std::size_t tbz(U rt, U bit) { return jump(0x36000000u | ((bit & 32) << 26) | ((bit & 31) << 19) | rt); }
    std::size_t tbnz(U rt, U bit) { return jump(0x37000000u | ((bit & 32) << 26) | ((bit & 31) << 19) | rt); }
    void csel(U rd, U yes, U no, U cond, bool wide = true) {
        rr(0x1a800000u | (cond << 12), rd, yes, no, wide);
    }
    void cset(U rd, U cond) { rr(0x1a800400u | ((cond ^ 1) << 12), rd, zr, zr); }
    void read_nzcv(U rd) { emit(0xd53b4200u | rd); }
    void write_nzcv(U rn) { emit(0xd51b4200u | rn); }
    void fmov_to_vector(U vd, U rn, bool wide = true) { emit((wide ? 0x9e670000u : 0x1e270000u) | (rn << 5) | vd); }
    void fmov_from_vector(U rd, U vn, bool wide = true) { emit((wide ? 0x9e660000u : 0x1e260000u) | (vn << 5) | rd); }
    void mov_v(U vd, U vn) { if (vd != vn) emit(0x4ea01c00u | (vn << 16) | (vn << 5) | vd); }
    void zero_v(U vd) { emit(0x6f00e400u | vd); }
    void call(U reg) { calls_helper = true; emit(0xd63f0000 | (reg << 5)); }
    void ret() { emit(0xd65f03c0); }
    void br(U reg) { emit(0xd61f0000 | (reg << 5)); }
};

inline constexpr std::uint32_t nop = 0xd503201fu;

// Encodings for patching a published branch. The distance is in words, and
// no value means that the target is out of range (128 MiB and 1 MiB).
inline std::optional<std::uint32_t> branch_to(std::int64_t distance) {
    if (distance < -(1 << 25) || distance >= (1 << 25)) return {};
    return 0x14000000u | (static_cast<std::uint32_t>(distance) & 0x03ffffffu);
}
inline std::optional<std::uint32_t> branch_to(std::uint32_t cond, std::int64_t distance) {
    if (distance < -(1 << 18) || distance >= (1 << 18)) return {};
    return 0x54000000u | ((static_cast<std::uint32_t>(distance) & 0x7ffffu) << 5) | cond;
}

// The same B as a BL.
inline std::uint32_t with_link(std::uint32_t branch) { return branch | 0x80000000u; }

} // namespace transmute::win64::a64
