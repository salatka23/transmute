#pragma once

#include <cstdint>

namespace transmute::win64::jit::regs {

// The register contract between the native dispatcher (chain.cpp), its
// trampolines and every block that Emitter lowers (block.cpp). loop.cpp and
// calls.cpp emit self-contained AAPCS64 functions and keep their own.
//
//   x0, x1       arguments and results of a trampoline, scratch otherwise
//   x2..x8       RAX RCX RDX RBX RSP RBP RSI
//   x9..x11      scratch. The memory trampolines preserve x2..x15.
//   x12, x13     R14, R15
//   x14, x15     flat table (borrowable) and flat base at every link
//   x16, x17, x30  scratch that every trampoline may change
//   x18, x29     never touched
//   x19          Cpu*
//   x20          Frame*, in linked code the start of a NativeFrame
//   x21..x24     R10..R13
//   x25..x27     RDI R8 R9
//   x28          linked code: (instructions left << 20) | blocks entered
//
// The first ten pins also form the ABI of the fixed-register integer and
// NEON emitters and the Cpu helper trampoline. Linked entries and exits
// extend it to all sixteen on first use. Blocks borrowing high registers
// without using those guest GPRs preserve the incoming bank on the stack.
// Frame::enter_high and enter_vectors are null once their bank is live.
inline constexpr std::uint32_t borrowed_at = 240, runner_bytes = borrowed_at + 48;
inline constexpr std::uint32_t cpu = 19, frame = 20, budget = 28;
inline constexpr std::uint32_t pinned_count = 10;
inline constexpr std::uint32_t caller_saved_pins = 7; // the first ones, x2..x8

constexpr bool pinned(std::uint32_t guest) { return guest < pinned_count; }
constexpr std::uint32_t pin(std::uint32_t guest) { return guest < caller_saved_pins ? 2 + guest : 18 + guest; }
static_assert(pin(6) == 8 && pin(7) == 25 && pin(9) == 27);

inline constexpr std::uint32_t chain_pins = 16;
constexpr std::uint32_t chain_pin(std::uint32_t guest) {
    return pinned(guest) ? pin(guest) : guest < 14 ? guest + 11 : guest - 2;
}
static_assert(chain_pin(10) == 21 && chain_pin(13) == 24 && chain_pin(14) == 12 && chain_pin(15) == 13);

// x28 is negative once a block does not fit. Count only accepted entries.
inline constexpr std::uint32_t budget_shift = 20;
inline constexpr std::uint64_t max_chain_blocks = (std::uint64_t{1} << budget_shift) - 1;
inline constexpr std::uint64_t default_chain_limit = 524288;
static_assert(default_chain_limit <= max_chain_blocks);

// Vector registers. The single-instruction emitters use v0..v7 and v16..v18.
// v8..v15 back XMM0..7 across links. AAPCS64 only preserves their low
// halves, so the memory trampolines save the entire Q registers.
// v19..v31 cache renamed halves and temporaries within a block.
inline constexpr std::uint32_t first_xmm = 8, xmm_pins = 8;
inline constexpr std::uint32_t first_cached_vector = 19, cached_vectors = 13;

} // namespace transmute::win64::jit::regs
