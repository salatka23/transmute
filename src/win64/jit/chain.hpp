#pragma once

#include "win64/jit/block.hpp"
#include "win64/jit/regs.hpp"

#include <array>

namespace transmute::win64::jit {

// Private ABI between the native dispatcher and position-independent
// blocks. The link table is owned by a single translator. Keys include
// the full guest PC. The register assignment is in regs.hpp.
// Both the hub and in-block probes use one UBFIZ for the mask and scale.
// Keep way zero contiguous so the in-block probe and its stride stay the
// same. Its miss already goes to the hub, which probes both ways.
constexpr std::size_t fast_table_bits = 15;
constexpr std::size_t fast_sets = std::size_t{1} << fast_table_bits;
constexpr std::size_t fast_table_size = 2 * fast_sets;
constexpr std::size_t read_tlb_bits = 8;
constexpr std::size_t read_tlb_size = std::size_t{1} << read_tlb_bits;
constexpr std::size_t write_tlb_bits = 7;
constexpr std::size_t write_tlb_size = std::size_t{1} << write_tlb_bits;

constexpr std::size_t link_index(Va pc) noexcept {
    return (pc ^ (pc >> 11)) & (fast_sets - 1);
}

// Canonical user PCs leave these bits clear. The first marks a key as
// guest-generated code, whose retired instructions are counted apart. An
// indirect branch looks up only keys of its own kind, so just the dispatcher
// goes from one kind to the other. No key matches an empty slot.
constexpr unsigned link_guest_bit = 62;
constexpr Va link_guest = Va{1} << link_guest_bit;
constexpr Va empty_link = Va{1} << 63;

struct FastLink {
    Va key{empty_link};
    const void* entry{}; // or the guard, if the code can change while it runs
};
static_assert(sizeof(FastLink) == 16);

struct TlbEntry {
    Va tag{};
    std::byte* host{};
};
static_assert(sizeof(TlbEntry) == 16);

struct ChainContext;
using SlowLoadFn = Va (*)(Frame*, Va, unsigned, ChainContext*) noexcept;
using SlowStoreFn = void (*)(Frame*, Va, Va, unsigned, ChainContext*) noexcept;
using FastLoadFn = Va (*)(Frame*, Va, unsigned);
using FastStoreFn = void (*)(Frame*, Va, Va, unsigned);
using ServiceDispatch = Va (*)(void*, Cpu*, Va) noexcept;

// A guest return address (its key) and the host code for it, which is the
// word after the BL of the CALL that pushed them.
struct ReturnEntry {
    Va key{empty_link};
    const void* host{};
};

struct ChainContext {
    // Set by the runner. Blocks jump to hub with the next PC in Cpu::rip, and
    // to leave after a fault or a refused entry.
    const void* hub{};
    const void* leave{};
    const FastLink* table{};
    const std::atomic<Va>* rev{};
    // The revision that each guard was last validated for, or zero.
    const Va* direct_revisions{};
    Va hop_limit{};  // guards refuse a block after this many
    Va return_top{}; // byte offset of the newest entry, modulo the size
    Va guest{};      // whether the running block is guest-generated,
    Va guest_start{};// and the budget when the dispatcher entered this kind
    Va guest_insns{};// retired by guest-generated code
    std::array<ReturnEntry,16> returns{};
    // x28: (instructions left << 20) | blocks entered. A block subtracts its
    // whole length on entry. Leaving it early gives the rest back.
    Va budget{};
    const void* first_entry{};
    Va first_guest{};
    TlbEntry* read_tlb{};
    TlbEntry* write_tlb{};
    Va tlb_tag_hi{};
    SlowLoadFn slow_load{};
    SlowStoreFn slow_store{};
    // The PC of the last block with a guarded access that faulted, or zero.
    // The budget is then in `withheld`, so that no other block is entered.
    Va guard_fault{};
    Va withheld{}; // instructions
    // On a table miss at or above direct_limit, an optional leaf service
    // may complete the call and resume at Cpu::rip. Zero leaves the runner.
    Va direct_limit{};
    ServiceDispatch service_dispatch{};
    void* service_ctx{};
};
static_assert(sizeof(ChainContext::returns) == 256); // return_top wraps as a byte

// What x20 points to in linked code. Standalone code only has a Frame.
struct NativeFrame {
    Frame frame;
    alignas(16) ChainContext chain;
};
constexpr std::uint32_t chain_at(std::size_t offset) {
    return static_cast<std::uint32_t>(offsetof(NativeFrame,chain) + offset);
}
static_assert(offsetof(NativeFrame,frame) == 0);
static_assert(chain_at(offsetof(ChainContext,returns)) <= 504); // LDP and STP offsets

using ChainRunner = void (*)(Cpu*, NativeFrame*);

// Position-independent code shared by all engines. x19 is the Cpu and x20 the
// Frame. "Keeps all" means everything but x0, x1, x16, x17 and x30.
struct ArenaStubs {
    ChainRunner chain_runner{};
    FastLoadFn fast_load{};
    FastStoreFn fast_store{};
    // Call x16(x0, x1, x9..x14). Keeps x2..x8 and NZCV. No other register that
    // AAPCS64 lets a callee change survives.
    const void* pure_call{};
    // Call x16(Frame, Cpu, x9, x10, x11) with all guest registers in Cpu.
    const void* cpu_call{};
    // Checked scalar access to x1. The value is in x0 and Frame::failed in x16.
    // [0..3] loads of 1/2/4/8 bytes, [4..7] the same for RMW, [8..11] stores,
    // and 12 more for ordered memory. Keeps all.
    std::array<const void*,24> flat_slow{};
    // Frame::vector_io(x1, x0 = access, x17 = rip), x16 as above. Keeps all.
    const void* vector_slow{};
    const void* settle{};     // apply Frame::state to Cpu::rflags. Keeps all.
    const void* fp_sync{};    // FPCR, FPSR and fp_allowed from MXCSR. Changes x9, x10.
    const void* fp_inexact{}; // set MXCSR.PE and allow IXC from now on. Changes x9, x10.
    // A guarded access of the block whose PC is in x17 faulted. Makes the next
    // block entry leave. Keeps x0 and x1 too.
    const void* guard_miss{};
};

const ArenaStubs& chain_stubs();
Va slow_load_fill(Frame*, Va, unsigned, ChainContext*) noexcept;
void slow_store_fill(Frame*, Va, Va, unsigned, ChainContext*) noexcept;

} // namespace transmute::win64::jit
