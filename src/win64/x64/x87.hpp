#pragma once

#include "win64/x64/x64.hpp"

#include <array>

namespace transmute::win64::x87 {

// Decoded::variant selects a primitive at translation time. aux.imm
// supplies the encoded x87 opcode, operand size and address format.
enum class Action : std::uint16_t {
    Init, Clear, StatusAx, StoreStatus, StoreControl, LoadControl,
    Save, Restore, Wait, Count
};
inline constexpr unsigned wide_pointer = 1u << 20;
inline constexpr auto count = static_cast<unsigned>(Action::Count);
using Primitive = void (*)(Cpu&, Memory&, Va address, unsigned controls);
extern const std::array<Primitive,count> primitives;

} // namespace transmute::win64::x87
