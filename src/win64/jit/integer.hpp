#pragma once

#include "win64/jit/a64.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/regs.hpp"

namespace transmute::win64::jit {

// Shared register assignments for ordinary blocks, see regs.hpp. Integer
// emitters receive the checked (zero-extended) source operand in rhs. They
// need current status flags in Cpu::rflags and change x9..x15. No methods are
// virtual.
class IntegerCode : public a64::Code {
protected:
    static constexpr U cpu = regs::cpu, frame = regs::frame, lhs = 21, rhs = 22, result = 23, aux = 24;
    static constexpr U flags_at = offsetof(Cpu, rflags), rip_at = offsetof(Cpu, rip);
    static constexpr U reg(U guest) { return offsetof(Cpu, gpr) + 8 * guest; }

    // The pins a block uses, one bit per guest register. A standalone entry
    // has to load the first and store the second.
    U pins_read{}, pins_written{};

    // The register that holds a guest GPR. R10..R15 are loaded into scratch.
    U guest_reg(U guest, U scratch) {
        if (regs::pinned(guest)) {
            pins_read |= 1u << guest;
            return regs::pin(guest);
        }
        load(scratch, cpu, reg(guest));
        return scratch;
    }
    void guest_load(U rd, U guest) { mov(rd, guest_reg(guest, rd)); }
    void guest_store(U rs, U guest) {
        if (regs::pinned(guest)) {
            pins_written |= 1u << guest;
            mov(regs::pin(guest), rs);
        } else store(rs, cpu, reg(guest));
    }

    // Call a function of Frame through its trampoline in ArenaStubs. A pure
    // call takes x0, x1, x9..x14 and cannot see guest registers. A Cpu call
    // takes x9..x11 after Frame and Cpu, call_cpu() with the function in x16.
    void trampoline(std::size_t stub);
    void pure_call(std::size_t function);
    void cpu_call(std::size_t function);
    void call_cpu();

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
    void count_test(const Decoded& d);
    void write_part(U index, U bits, U value);

private:
    void write_pair(U bits);
};

} // namespace transmute::win64::jit
