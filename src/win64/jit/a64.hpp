#pragma once

#include <cstddef>
#include <cstdint>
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

    void emit(U instruction) { words.push_back(instruction); }
    std::size_t mark() const { return words.size(); }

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
    void extract(U rd, U rn, U bits, U lsb = 0, bool sign = false) {
        if (bits == 64) return mov(rd, rn);
        emit((sign ? 0x93400000 : 0xd3400000) | (lsb << 16) | ((lsb + bits - 1) << 10) | (rn << 5) | rd);
    }
    void insert(U rd, U rn, U bits, U lsb) {
        emit(0xb3400000 | (((64 - lsb) % 64) << 16) | ((bits - 1) << 10) | (rn << 5) | rd);
    }
    void fix19(std::size_t at, std::size_t target) {
        auto delta = static_cast<std::int64_t>(target) - static_cast<std::int64_t>(at);
        if (delta < -(1 << 18) || delta >= (1 << 18)) throw std::logic_error("A64 branch distance");
        words.at(at) |= (static_cast<U>(delta) & 0x7ffff) << 5;
    }
    void call(U reg) { emit(0xd63f0000 | (reg << 5)); }
    void ret() { emit(0xd65f03c0); }
};

} // namespace transmute::win64::a64
