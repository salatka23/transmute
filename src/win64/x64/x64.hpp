#pragma once

#include "win64/cpu.hpp"
#include "win64/memory.hpp"

#include <cstdint>
#include <stdexcept>

namespace transmute::win64 {

// The guest uses four-level paging, with bit 47 extended through bit 63.
constexpr bool canonical_address(Va address) {
    constexpr Va limit = Va{1} << 47;
    return address < limit || address >= -limit;
}

struct CpuFault : std::runtime_error {
    std::uint32_t code;
    std::uint64_t address;
    CpuFault(std::uint32_t code, std::uint64_t address, const char* message)
        : std::runtime_error(message), code(code), address(address) {}
};

// Operand widths are in bits. Register indices follow the ModR/M encoding.
// High 8-bit registers use the underlying index (AH => 0) with high set.
enum class Kind : std::uint8_t { None, Reg, Imm, Mem, Xmm, Mmx };
inline constexpr std::uint8_t no_reg = 0xff;

struct Address {
    std::uint8_t base{no_reg}, index{no_reg}, scale{1};
    SegmentRegister segment{SegmentRegister::Ds};
    bool rip_relative{}, addr32{};
    std::int64_t disp{};

    bool segmented() const { return segment == SegmentRegister::Fs || segment == SegmentRegister::Gs; }
    std::uint64_t segment_base(const Cpu& cpu) const {
        return segment == SegmentRegister::Fs ? cpu.fs_base : segment == SegmentRegister::Gs ? cpu.gs_base : 0;
    }
};

struct Operand {
    Kind kind{};
    std::uint8_t reg{};
    std::uint16_t width{};
    bool high{};
    std::uint64_t imm{};
    Address mem{};
};

enum class Op : std::uint16_t {
    Nop, Mov, Movzx, Movsx, Lea, Xchg,
    Add, Adc, Sub, Sbb, Cmp, Test, And, Or, Xor, Not, Neg, Inc, Dec,
    Imul, Mul, Div, Idiv, Shl, Shr, Sar, Rol, Ror, Rcl, Rcr, Shld, Shrd,
    Push, Pop, Call, Ret, Jmp, Jcc, Setcc, Cmov, Leave, Pushf, Popf,
    Cbw, Cwd, Bswap, Bsf, Bsr, Bt, Bts, Btr, Btc, Tzcnt, Lzcnt, Popcnt,
    Xadd, Cmpxchg, Clc, Stc, Cmc, Cld, Std, Lahf, Sahf,
    Movs, Cmps, Stos, Lods, Scas, Loop, Jcxz,
    Cpuid, Rdtsc, Fence, Int3, Ud2,
    // More SIMD operations share the integer address decoder. Lowerers can
    // decline a variant without treating it as an integer move or no-op.
    Simd, X87,
    Movbe, Adcx, Adox, Andn, Bextr, Blsi, Blsmsk, Blsr,
    Bzhi, Mulx, Pdep, Pext, Rorx, Sarx, Shlx, Shrx, Clflush, CmpxchgPair, Crc32,
    Privileged, FastFail, Enter, Xlat, Rdtscp, Rdpid, Lar, Lsl, Verr, Verw
};

struct Decoded {
    Op op{};
    std::uint64_t rip{}, next{};
    Operand dst{}, src{}, aux{};
    std::uint8_t cc{};
    bool lock{}, addr32{};
    std::uint8_t rep{}; // 0, 0xf2 or 0xf3
    // SIMD variant = mandatory prefix in the high byte + opcode. Map
    // 1/2/3 selects 0F, 0F 38 or 0F 3A respectively. VEX.vvvv carries
    // the explicit first vector source, otherwise the destination is read.
    std::uint16_t variant{}, vector_bits{128};
    std::uint8_t simd_map{1}, vvvv{no_reg};
    bool vex{}, rex_w{};

    // MMX operands refer to physical x87 registers, regardless of TOP.
    // EMMS also uses a 64-bit vector length and has no explicit operand.
    bool mmx() const { return op == Op::Simd && vector_bits == 64; }
    bool enters_mmx() const {
        // CVTPI2PD xmm,m64 is exempt from the x87/MMX transition.
        return mmx() && !(variant == 0x662a && src.kind == Kind::Mem);
    }
};

// Binary operations use dst <- dst OP src. Three-operand IMUL uses
// dst <- src * aux. One-operand MUL/IMUL and DIV/IDIV use src only.
// BMI uses src for r/m and aux for VEX.vvvv or an immediate count.
// MULX writes aux (low) then dst (high). BLS* writes VEX.vvvv as dst.
// Branches and PUSH use dst. A direct branch has an absolute Imm target.
// RET has an optional Imm in src. RIP-relative addresses are based on next.
// ENTER writes dst (BP or RBP), allocates src bytes and takes nesting from aux.
// XLAT uses an unsigned AL index in the otherwise ordinary source address.
Decoded decode(const Memory& memory, std::uint64_t rip);
void interpret(Cpu& cpu, Memory& memory, const Decoded& instruction);
std::uint64_t effective_address(const Cpu& cpu, const Decoded& instruction, const Operand& operand);
bool condition(std::uint64_t rflags, std::uint8_t cc);
// The synthetic TSC counts monotonic nanoseconds, independent of host DVFS.
std::uint64_t read_tsc() noexcept;

} // namespace transmute::win64
