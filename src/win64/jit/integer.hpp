#pragma once

#include "win64/jit/a64.hpp"
#include "win64/jit/block.hpp"

namespace transmute::win64::jit {

// Shared register assignments for ordinary blocks. Integer emitters receive
// the checked (zero-extended) source operand in rhs. No methods are virtual.
class IntegerCode : public a64::Code {
protected:
    static constexpr U cpu = 19, frame = 20, lhs = 21, rhs = 22, result = 23, aux = 24;
    static constexpr U flags_at = offsetof(Cpu, rflags), rip_at = offsetof(Cpu, rip);
    static constexpr U reg(U guest) { return offsetof(Cpu, gpr) + 8 * guest; }

    void rotate(const Decoded& d);
    void rotate_carry(const Decoded& d);
    void double_shift(const Decoded& d);
    void bit_manipulation(const Decoded& d);
    void scan(const Decoded& d);
    void wide_product(const Decoded& d);
    void division(const Decoded& d);
    void descriptor_query(const Decoded& d);
    void cpuid();
    void status_transfer(const Decoded& d);
    void count_branch(const Decoded& d);
    void write_part(U index, U bits, U value);

private:
    void write_pair(U bits);
};

} // namespace transmute::win64::jit
