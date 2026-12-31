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
using Entry = std::uint64_t (*)(Cpu*, Frame*);
using FlagFn = Va (*)(Va, unsigned, Va, Va, Va);
using ConditionFn = bool (*)(Va, std::uint8_t);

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
    // zero, so every site takes the checked path through flat_slow.
    std::byte* flat_base{};
    const std::uint8_t* flat_table{};
    std::array<const void*, 12> flat_slow{};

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

// Deferred status-flag state held in x28 across chained blocks. Kept separate
// from Frame and Cpu so serialized blocks embed no host pointers or extra state.
struct ChainState {
    Va flag_tag{};    // 0 = cpu.rflags current; nonzero = (Op<<8)|bits
    Va flag_lhs{};
    Va flag_rhs{};
    Va flag_result{};
};

// The chain marker is metadata and never copied into executable memory.
// A self-contained loop or standalone entry starts with an ARM64 prologue.
inline constexpr std::uint32_t chain_meta_magic = 0x54e00000u;
inline constexpr std::uint32_t chain_meta_needs_rflags = 1u;
inline constexpr std::uint32_t chain_meta_direct = 2u;
inline constexpr std::uint32_t chain_meta_site_lookup = 4u;
inline constexpr std::uint32_t chain_meta_options = chain_meta_direct | chain_meta_site_lookup;
inline constexpr std::uint32_t chain_meta_exit_shift = 4u; // two bits, the number of direct exits

// How linked blocks reach each other without the shared dispatcher. The
// environment turns either off for measurement, separated by commas:
// TRANSMUTE_WIN64_OPT=nodirect,nositeic
struct LinkOptions {
    bool direct{true};      // patched branches for constant JMP and Jcc targets
    bool site_lookup{true}; // a link table lookup at each indirect JMP and CALL
    std::uint32_t meta() const {
        return (direct ? chain_meta_direct : 0u) | (site_lookup ? chain_meta_site_lookup : 0u);
    }
};
const LinkOptions& link_options() noexcept;

// An exit to a constant guest PC. Offsets are bytes from the start of the
// published code. The owner may patch a branch to the target's direct entry
// over `offset`. If that is a B.cond which cannot reach it, the NOP at
// `fallback_offset`, where the B.cond leads, takes an unconditional branch.
// Unpatched, both store the guest PC and return to the dispatcher.
struct DirectExit {
    Va target{};
    std::uint32_t offset{};
    std::uint32_t fallback_offset{};
    bool conditional{};
};

// With either option on, linked code starts with a direct entry that does the
// dispatcher's checks and accounting for the previous block (retired count in
// x0) and then falls into the block. A failed check changes nothing. It stores
// the block's own PC and returns to the dispatcher in x30, as if the previous
// block had exited there. The direct entry never materializes deferred flags.
inline constexpr std::size_t direct_entry_words = 14;
// MOVZ x13, #index. The entry is dead until index names a slot of
// ChainContext::direct_revisions that holds the current code revision.
inline constexpr std::size_t direct_index_word = 2;
// A block that ignores the incoming flags has this many NOPs to skip.
inline constexpr std::size_t direct_entry_padding = 2;

// The parts of linked words. Exits follow the code and are never published.
struct LinkedBlock {
    std::span<const std::uint32_t> code;
    bool needs_rflags{}, direct_entry{};
    std::array<DirectExit,2> exits{};
    unsigned exit_count{};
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
