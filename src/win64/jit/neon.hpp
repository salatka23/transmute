#pragma once

#include "win64/x64/x64.hpp"

#include <cstdint>

namespace transmute::win64::a64 { class Code; }

namespace transmute::win64::jit {

bool neon_fp(const Decoded& d);
// The exact sequence for any MXCSR, which ends in Frame::fp_status. All guest
// vectors must be in Cpu. Changes x9..x17, v0..v7, v16..v31 and NZCV.
void emit_neon_fp(a64::Code& code, const Decoded& d, unsigned cpu, unsigned frame);

// Native arithmetic for one 128-bit half (or scalar), in the environment set
// up by ArenaStubs::fp_sync. A result is only valid if FPSR has no bits but
// those in Frame::fp_allowed afterwards. The registers are not guest state:
// first is VEX.vvvv or the old destination, second is ModRM.r/m, third the
// old destination of an FMA. They may be equal. rd must differ from all
// unless the operation can update its addend in place (including its aliases).
struct FpOperands {
    unsigned rd{}, first{}, second{}, third{}, half{};
    bool scratch_nzcv{};
};
bool fp_direct(const Decoded& d);
void emit_fp_direct(a64::Code& code, const Decoded& d, const FpOperands& v);
// How an operation uses its operands and what it needs.
struct FpShape {
    bool scalar{}, wide{};       // element of the source
    bool wide_result{};          // element of the result
    bool reads_first{}, fused{}; // sources besides second
    unsigned addend{};           // operand 1..3 that FMLA/FMLS can update in place, or zero
    bool compares{};             // sets NZCV and has no result
    bool to_gpr{}, from_gpr{}, gpr64{};
    bool half_source{};          // each half of the result needs only 64 bits of the source
    bool half_result{};          // each half of the source makes 64 bits of the result
    bool never_raises{};         // cannot change FPSR
    bool checks_nan{};           // a NaN result needs the exact sequence, too
};
FpShape fp_shape(const Decoded& d);

// The instruction with Rd = v0, Rn or Rm = v0 (first source) and v1 (second)
// for operations that are a single one. Otherwise zero.
unsigned vector_word(const Decoded& d);
// Whether emit_neon reaches all guest vector state through Code::vectors.
bool keeps_vectors(const Decoded& d);
// Cached emitters preserve the checked windows in x11..x13.
bool changes_nzcv(const Decoded& d);
bool neon_supported(const Decoded& d);
bool simd_touches_flags(const Decoded& d);
bool is_pure_vector_move(const Decoded& d);
unsigned vector_access(const Decoded& d, const Operand& memory);
void emit_vector_mask(a64::Code& code, const Decoded& d, unsigned cpu);
void emit_neon(a64::Code& code, const Decoded& d, unsigned cpu, unsigned frame);
void emit_neon(a64::Code& code, const Decoded& d, unsigned cpu, unsigned frame,
               std::uint16_t& ymm_hi_zero, bool compared = false, bool native_fp = false);

} // namespace transmute::win64::jit
