#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace transmute::win64::a64 {

// Small A64 assembler for the generated AAPCS64 blocks. All offsets are
// bytes except for PC-relative branches, which are indices in words.
class Code {
public:
    using U = std::uint32_t;
    static constexpr U zr = 31;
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
        bool emitted = false;
        for (U shift = 0; shift < 64; shift += 16) {
            U chunk = (value >> shift) & 0xffff;
            if (chunk || (!shift && !value)) {
                emit((emitted ? 0xf2800000 : 0xd2800000) | (shift / 16 << 21) | (chunk << 5) | rd);
                emitted = true;
            }
        }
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
    void and_mask(U rd, U rn, U low_bits) {
        if (!low_bits || low_bits >= 64) throw std::logic_error("A64 bitmask width");
        emit(0x92400000u | ((low_bits - 1) << 10) | (rn << 5) | rd);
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

} // namespace transmute::win64::a64
