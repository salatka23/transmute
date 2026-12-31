#pragma once

#include "win64/x64/x64.hpp"

#include <cstdint>

namespace transmute::win64::a64 { class Code; }

namespace transmute::win64::jit {

bool neon_fp(const Decoded& d);
void emit_neon_fp(a64::Code& code, const Decoded& d, unsigned cpu, unsigned frame);
bool neon_supported(const Decoded& d);
bool simd_touches_flags(const Decoded& d);
bool is_pure_vector_move(const Decoded& d);
unsigned vector_access(const Decoded& d, const Operand& memory);
void emit_vector_mask(a64::Code& code, const Decoded& d, unsigned cpu);
void emit_neon(a64::Code& code, const Decoded& d, unsigned cpu, unsigned frame);
void emit_neon(a64::Code& code, const Decoded& d, unsigned cpu, unsigned frame,
               std::uint16_t& ymm_hi_zero);

} // namespace transmute::win64::jit
