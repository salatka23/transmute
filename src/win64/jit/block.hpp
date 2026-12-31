#pragma once

#include "win64/x64/x64.hpp"

#include <array>
#include <exception>
#include <span>
#include <vector>

namespace transmute::win64::jit {

// OR this bit into the scalar load byte count for an unlocked RMW destination.
inline constexpr unsigned load_for_update = 0x100;

struct Frame;
using X87Entry = void (*)(Frame*, Cpu*, Va, unsigned) noexcept;
const X87Entry* x87_entries() noexcept;
void vector_memory(Frame*, Va address, unsigned access, Va rip) noexcept;
void commit_fp(Frame*, Cpu*, unsigned descriptor, unsigned fpsr, std::uint8_t* result) noexcept;
void divide_wide(Frame*, Cpu*, unsigned tag, Va divisor) noexcept;
Va atomic_update(Frame*, Va at, unsigned tag, Va value, Va accumulator, Va carry) noexcept;
void guest_trap(Frame*, Cpu*, unsigned code) noexcept;
void flush_line(Frame*, Va address) noexcept;
void probe_stack(Frame*, Va address) noexcept;
Memory::Pair compare_pair(Frame*, Va address, unsigned bytes, Va low, Va high,
                          Va new_low, Va new_high, Va rip) noexcept;
void settle_flags(Frame*, Cpu*) noexcept;
using Entry = std::uint64_t (*)(Cpu*, Frame*);
using FlagFn = Va (*)(Va, unsigned, Va, Va, Va);
using ConditionFn = bool (*)(Va, std::uint8_t);

// Status flags that generated code left for later. While tag is zero, the
// status bits in Cpu::rflags are current. Otherwise the operation in tag
// changes them, after the one in base_tag if that is nonzero.
struct ChainState {
    Va tag{}, lhs{}, rhs{};
    Va base_tag{}, base_lhs{}, base_rhs{}, base_carry{};
};

// The layout of a tag. Bits 16..47 hold rhs if flag_immediate is set.
inline constexpr unsigned flag_width = 3;        // log2 of the operand bytes
inline constexpr unsigned flag_form = 3u << 2;   // what lhs and rhs are:
inline constexpr unsigned flag_operands = 0;     // both operands
inline constexpr unsigned flag_result = 1u << 2; // the result and the second operand. ROL and ROR: and the count.
inline constexpr unsigned flag_only = 2u << 2;   // the result. MUL: its high half. BT: CF.
inline constexpr unsigned flag_immediate = 1u << 4;
inline constexpr unsigned flag_carry = 1u << 5;  // CF in rflags is stale
inline constexpr unsigned flag_based = 1u << 6;  // base_tag comes first
inline constexpr unsigned flag_op = 8;           // shift of the Op. Op::Simd: lhs is the NZCV of an FCMP.

struct ArenaStubs;

// Generated blocks are position independent. Helper addresses are provided
// by the runner, never embedded in or loaded from the guest address space.
struct Frame {
    Memory* address_space;
    std::exception_ptr* error;
    Va (*load)(Frame*, Va, unsigned);
    void (*store)(Frame*, Va, Va, unsigned);
    FlagFn flags;
    ConditionFn test;
    Va failed{};
    Va budget{};
    void (*vector_io)(Frame*, Va, unsigned, Va){vector_memory};
    void (*fp_status)(Frame*, Cpu*, unsigned, unsigned, std::uint8_t*){commit_fp};
    alignas(16) std::uint8_t vector_scratch[32]{};
    void (*divide)(Frame*, Cpu*, unsigned, Va){divide_wide};
    Va (*atomic)(Frame*, Va, unsigned, Va, Va, Va){atomic_update};
    void (*trap)(Frame*, Cpu*, unsigned){guest_trap};
    const X87Entry* x87{x87_entries()};
    const std::byte* read_window{};
    Va (*timestamp)() noexcept{read_tsc};
    void (*flush)(Frame*,Va) noexcept{flush_line};
    decltype(&compare_pair) compare_exchange{compare_pair};
    std::byte* call_slot{};
    decltype(&probe_stack) check_stack{probe_stack};
    Memory::Batch* batch{};
    // Inline flat-memory sites. A null base never matters: its table is all
    // zero, so every site takes the checked path through a trampoline.
    std::byte* flat_base{};
    const std::uint8_t* flat_table{};
    // Every call out of a block goes through one of these trampolines, which
    // know the pinned registers (regs.hpp).
    const ArenaStubs* stubs{};
    void (*settle)(Frame*, Cpu*) noexcept {settle_flags};
    ChainState state{};
    // Host FPSR bits that native guest arithmetic may leave set: IXC once
    // MXCSR.PE is set. See emit_fp_direct.
    Va fp_allowed{};
    Va saved[6]{}; // x11..x15 and NZCV while a block runs vector code again

    // Only the two operand operations below can retain a lock. All
    // other helpers must go through ordinary() to allow VM reentry.
    void reset_fast_io() noexcept;
    Memory& ordinary() {
        if (batch) {
            batch->release();
            reset_fast_io();
        }
        return *address_space;
    }
    void read(Va address,void* data,std::size_t bytes,bool update=false) {
        if (batch) batch->read(address,data,bytes,update);
        else if (update) address_space->read_for_update(address,data,bytes);
        else address_space->read(address,data,bytes);
    }
    void write(Va address,const void* data,std::size_t bytes) {
        if (batch) batch->write(address,data,bytes);
        else address_space->write(address,data,bytes);
    }
};

Frame frame(Memory& memory, std::exception_ptr& error, Va budget);

// The chain marker is metadata and never copied into executable memory.
// A self-contained loop or standalone entry starts with an ARM64 prologue.
inline constexpr std::uint32_t chain_meta_magic = 0x54e10000u;
inline constexpr std::uint32_t chain_meta_direct = 1u;
inline constexpr std::uint32_t chain_meta_site_lookup = 2u;
inline constexpr std::uint32_t chain_meta_returns = 4u;
inline constexpr std::uint32_t chain_meta_options = 7u;
inline constexpr std::uint32_t chain_meta_exit_shift = 8u; // eight bits, the number of direct exits

// How linked blocks reach each other without the shared dispatcher. The
// environment turns each off for measurement, separated by commas:
// TRANSMUTE_WIN64_OPT=nodirect,nositeic,noras
struct LinkOptions {
    bool direct{true};      // patched branches for constant JMP, Jcc and CALL targets
    bool site_lookup{true}; // a link table lookup at each indirect JMP, CALL and RET
    bool returns{true};     // RET takes the host address that the matching CALL left
    std::uint32_t meta() const {
        return (direct ? chain_meta_direct : 0u) | (site_lookup ? chain_meta_site_lookup : 0u) |
               (returns ? chain_meta_returns : 0u);
    }
};
const LinkOptions& link_options() noexcept;

// An exit to a constant guest PC. Offsets are bytes from the start of the
// published code. The owner may patch a branch to the target's entry over
// `offset`: a B, a BL if `call`, or a B.cond if `conditional`. If the B.cond
// cannot reach, the word at `fallback_offset`, where it leads, takes a B.
// Unpatched, the exit stores the guest PC and enters the dispatcher.
struct DirectExit {
    Va target{};
    std::uint32_t offset{};
    std::uint32_t fallback_offset{};
    bool conditional{};
    bool call{};
};

// Linked code starts with a guard that falls into the entry:
//   guard: movz x13,#index     the code revision must be the one in slot index of
//          ...                 ChainContext::direct_revisions, and hops must be left
//   entry: sub, add, tbnz      take the whole block from the budget in x28
// The guard is dead until index is patched. Image code is entered directly,
// guest-generated code always through its guard.
inline constexpr std::size_t guard_words = 8, guard_index_word = 0;

// The parts of linked words. Exits follow the code and are never published.
struct LinkedBlock {
    std::span<const std::uint32_t> code;
    std::vector<DirectExit> exits;
};
bool has_chain_meta(std::span<const std::uint32_t> words) noexcept;
LinkedBlock linked_block(std::span<const std::uint32_t> words);
// False for persistent words lowered under other link options.
bool matches_link_options(std::span<const std::uint32_t> words) noexcept;

bool supported(const Decoded& d);
bool ends_block(const Decoded& d);
bool ends_block(const Decoded& d, bool private_rx);
// `ordered` emits TSO-preserving LDAPR/STLR for guest memory accesses.
// `guest` marks code from guest allocations. Direct entries and lookups never
// cross between it and image code, which are counted apart.
std::vector<std::uint32_t> lower(std::span<const Decoded> block, bool linked=false, bool ordered=false,
                                 bool guest=false);
void lower_into(std::span<const Decoded> block, std::vector<std::uint32_t>& out,
                bool linked=false, bool ordered=false, bool guest=false);

} // namespace transmute::win64::jit
