#pragma once

#include "win64/host/darwin/guard_faults.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <exception>
#include <optional>
#include <span>
#include <vector>

namespace transmute::win64::a64 { class Code; }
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
// Up to `count` ascending iterations of REP MOVS, or of REP STOS if `fill`,
// where `from` is the value. Returns how many it did, which is as many as the
// access table allows without a check, and zero if the first one needs one.
Va repeat_string(Frame*, Va to, Va from, Va count, unsigned bytes, unsigned fill) noexcept;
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

// Where accesses go that the test inside a block refuses. It wants a single
// page. These look at both pages of the operand and use it directly if they
// are plain memory. Only the others call C++, through ArenaStubs. All keep
// everything but x0, x1, x16, x17, x30, v0 and v1.
struct AccessStubs {
    // As ArenaStubs::flat_slow.
    std::array<const void*,24> scalar{};
    // As ArenaStubs::vector_slow. x0 also has ordered_vector for such memory.
    const void* vector{};
    // The same without the call, for loads. x16 is not zero if it takes one.
    const void* try_vector{};
    // x16 = the host address of x1, or zero unless all bytes up to x1 + x16 are
    // plain memory for reads, for writes or for both. Keeps x0 and x1.
    std::array<const void*,3> window{};
};
inline constexpr unsigned ordered_vector = 0x1000;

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
    decltype(&repeat_string) repeat{repeat_string};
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
    Va saved[4]{}; // window/spare registers and NZCV during exact FP replay
    const AccessStubs* access{};
    // Load the table and the mask with one LDP, in either order. Index by
    // NZCV and the result byte. The second pair includes AF for a unit step.
    struct StatusPair {
        const void* add{};
        Va mask{0x8d5};
        const void* sub{};
    };
    std::array<StatusPair,2> status{};

    // Inside a native chain a non-null entry acquires the corresponding
    // register bank on first use. While null the pins are live across links.
    const void* enter_high{};
    const void* enter_vectors{};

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

// For block and loop exits with live NZCV. Produces RFLAGS in x9,
// clobbering x10,x16,x17. Non-unit arithmetic still needs to insert AF.
// An explicit carry overrides C (x9 means the incoming RFLAGS).
void emit_status_bits(a64::Code&, unsigned cpu, unsigned frame, unsigned result, bool subtract,
                      bool unit, std::optional<unsigned> carry);

// The chain marker is metadata and never copied into executable memory.
// A self-contained loop or standalone entry starts with an ARM64 prologue.
inline constexpr std::uint32_t chain_meta_magic = 0x54e10000u;
inline constexpr std::uint32_t chain_meta_direct = 1u;
inline constexpr std::uint32_t chain_meta_site_lookup = 2u;
inline constexpr std::uint32_t chain_meta_returns = 4u;
inline constexpr std::uint32_t chain_meta_guard_shift = 3u; // two bits, a Guard
inline constexpr std::uint32_t chain_meta_traces = 32u;
// Do not dispatch persistent blocks compiled for the ten-pin ABI.
inline constexpr std::uint32_t chain_meta_extended_pins = 64u;
inline constexpr std::uint32_t chain_meta_lazy_pins = 128u;
inline constexpr std::uint32_t chain_meta_options = 255u;
inline constexpr std::uint32_t chain_meta_exit_shift = 8u; // eight bits, the number of direct exits

// Linked code with plain accesses may use guest memory without a look at the
// access table, through the alias at guard_window. The caller has to prove the
// range below 1 << guard_bits and the page after it, see
// Memory::guard_contains(). An access that the table might refuse faults there.
inline constexpr Va guard_window = Va{1} << 44, guard_margin = 65536;
inline constexpr unsigned guard_bits = 36;
enum class Guard : unsigned {
    Off,
    On,
    Avoid, // the alias is there, but an access of this block faulted
};

// How linked blocks reach each other without the shared dispatcher. The
// environment turns each off for measurement, separated by commas:
// TRANSMUTE_WIN64_OPT=nodirect,nositeic,noras,notrace
struct LinkOptions {
    bool direct{true};      // patched branches for constant JMP, Jcc and CALL targets
    bool site_lookup{true}; // a link table lookup at each indirect JMP, CALL and RET
    bool returns{true};     // RET takes the host address that the matching CALL left
    bool traces{true};      // blocks go on after a forward JMP or Jcc, see continues()
    std::uint32_t meta() const {
        return chain_meta_extended_pins | chain_meta_lazy_pins |
               (direct ? chain_meta_direct : 0u) | (site_lookup ? chain_meta_site_lookup : 0u) |
               (returns ? chain_meta_returns : 0u) | (traces ? chain_meta_traces : 0u);
    }
};
const LinkOptions& link_options() noexcept;

// An exit to a constant guest PC. Offsets are bytes from the start of the
// published code. The owner may patch a branch to the target's entry over
// `offset`: a B, a BL if `call`, or a B.cond if `conditional`. If the B.cond
// cannot reach, the word at `fallback_offset`, where it leads, takes a B.
// Unpatched, the exit stores the guest PC and dispatches or ends the
// chain directly if there can be neither a link nor a service.
struct DirectExit {
    Va target{};
    std::uint32_t offset{};
    std::uint32_t fallback_offset{};
    bool conditional{};
    bool call{};
};

// Linked code starts with a guard that falls into the entry:
//   guard: movz x17,#index     the code revision must be the one in slot index of
//          ...                 ChainContext::direct_revisions, and hops must be left
//   entry: sub, tbnz, add      charge the block and count it only if it fits
// The guard is dead until index is patched. Image code is entered directly,
// guest-generated code always through its guard.
inline constexpr std::size_t guard_words = 9, guard_index_word = 0;

// The parts of linked words. Only the code is published. The guarded accesses
// follow it, in ascending order, with where each continues after a fault. They
// must be registered with the host before the code can run. The exits are last.
struct LinkedBlock {
    std::span<const std::uint32_t> code;
    std::vector<DirectExit> exits;
    std::vector<host::GuardFaultSite> faults;
};
bool has_chain_meta(std::span<const std::uint32_t> words) noexcept;
LinkedBlock linked_block(std::span<const std::uint32_t> words);
// False for persistent words lowered under other link options or without a
// use of the alias that `guard` allows.
bool matches_link_options(std::span<const std::uint32_t> words, Guard guard = Guard::Off) noexcept;

bool supported(const Decoded& d);
bool ends_block(const Decoded& d);
bool ends_block(const Decoded& d, bool private_rx);
// Whether linked code may go on after this end of a block: at the target of a
// JMP, and after a Jcc, which then leaves from the middle if it is taken.
bool continues(const Decoded& d);
// `ordered` emits TSO-preserving LDAPR/STLR for guest memory accesses.
// `guest` marks code from guest allocations. Direct entries and lookups never
// cross between it and image code, which are counted apart.
// `careful` asks for the slower code that otherwise only blocks get which do
// not fit the usual way. Tests use it.
std::vector<std::uint32_t> lower(std::span<const Decoded> block, bool linked=false, bool ordered=false,
                                 bool guest=false, Guard guard=Guard::Off, bool careful=false);
void lower_into(std::span<const Decoded> block, std::vector<std::uint32_t>& out,
                bool linked=false, bool ordered=false, bool guest=false, Guard guard=Guard::Off,
                bool careful=false);

} // namespace transmute::win64::jit
