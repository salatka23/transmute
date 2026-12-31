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

bool supported(const Decoded& d);
bool ends_block(const Decoded& d);
bool ends_block(const Decoded& d, bool private_rx);
// `ordered` emits TSO-preserving LDAPR/STLR for guest memory accesses.
std::vector<std::uint32_t> lower(std::span<const Decoded> block, bool linked=false, bool ordered=false);
void lower_into(std::span<const Decoded> block, std::vector<std::uint32_t>& out,
                bool linked=false, bool ordered=false);

} // namespace transmute::win64::jit
