#pragma once

#include "win64/x64/x64.hpp"

#include <array>

namespace transmute::win64::x87 {

// FXSAVE fields through XMM15, with 32-bit instruction/data offsets and
// selectors. AMD64 CONTEXT carries its authoritative MXCSR separately.
using LegacyRegisters = std::array<std::uint8_t,416>;
LegacyRegisters legacy_registers(const Cpu& cpu);
void restore_legacy_registers(Cpu& cpu, const LegacyRegisters& registers);

// Decoded::variant selects a primitive at translation time. aux.imm
// supplies the encoded x87 opcode, operand size and address format.
enum class Action : std::uint16_t {
    Init, Clear, StatusAx, StoreStatus, StoreControl, LoadControl,
    Save, Restore, Wait, Noop,
    LoadReal, StoreReal, PopReal, LoadInteger, StoreInteger, PopInteger, TruncateInteger,
    LoadReg, StoreReg, PopReg, LoadConstant, Exchange, Free, IncTop, DecTop,
    Abs, ChangeSign, Examine, Round, SquareRoot,
    Add, Multiply, Subtract, ReverseSubtract, Divide, ReverseDivide,
    Compare, ComparePop, ComparePopTwice, CompareQuiet, CompareQuietPop, CompareQuietPopTwice,
    CompareFlags, CompareFlagsPop, CompareQuietFlags, CompareQuietFlagsPop, TestZero, ConditionalMove,
    Remainder, IeeeRemainder,
    StoreEnvironment, LoadEnvironment, SaveLegacy, RestoreLegacy,
    SaveExtended, RestoreExtended, ReadXcr, WriteXcr,
    Extract, Scale, LoadDecimal, PopDecimal, FreePop, ExpMinusOne, Log, LogOnePlus,
    Sine, Cosine, Tangent, SineCosine, Arctangent, Count
};
inline constexpr unsigned wide_pointer = 1u << 20;
inline constexpr unsigned optimize_init = 1u << 21;
inline constexpr unsigned compact_layout = 1u << 22;
inline constexpr unsigned xstate_size = 832;
inline constexpr std::uint64_t xcr0 = 7; // x87, XMM and YMM upper halves
inline constexpr auto count = static_cast<unsigned>(Action::Count);
using Primitive = void (*)(Cpu&, Memory&, Va address, unsigned controls);
extern const std::array<Primitive,count> primitives;

} // namespace transmute::win64::x87
