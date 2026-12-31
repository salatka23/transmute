#pragma once

#include "win64/jit/block.hpp"

#include <array>

namespace transmute::win64::jit {

// Private ABI between the native dispatcher and position-independent
// blocks. The link table is owned by a single translator. Keys include
// the full guest PC and the last validated private code revision.
constexpr std::size_t fast_table_bits = 13;
constexpr std::size_t fast_table_size = std::size_t{1} << fast_table_bits;
constexpr std::size_t read_tlb_bits = 8;
constexpr std::size_t read_tlb_size = std::size_t{1} << read_tlb_bits;
constexpr std::size_t write_tlb_bits = 7;
constexpr std::size_t write_tlb_size = std::size_t{1} << write_tlb_bits;

inline std::size_t link_index(Va pc) noexcept {
    return (pc ^ (pc >> 11)) & (fast_table_size - 1);
}

// FastLink::flags and ChainContext::first_flags.
constexpr std::uint32_t link_needs_rflags = 1;
constexpr std::uint32_t link_guest_code = 2; // retired instructions also count as guest-generated

struct FastLink {
    Va pc{};
    const void* entry{};
    Va revision{};
    std::uint32_t length{};
    std::uint32_t flags{};
};
static_assert(sizeof(FastLink) == 32);
static_assert(offsetof(FastLink, pc) == 0);
static_assert(offsetof(FastLink, entry) == 8);
static_assert(offsetof(FastLink, revision) == 16);
static_assert(offsetof(FastLink, length) == 24);
static_assert(offsetof(FastLink, flags) == 28);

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

struct ChainContext {
    ChainState state{};      // +0..31 (x28 points here)
    const FastLink* table{};      // +32
    const std::atomic<Va>* rev{}; // +40
    Va service_limit{};           // +48
    Va remaining{};               // +56
    Va hops{};                    // +64
    Va total_insns{};             // +72
    Va total_blocks{};            // +80
    const void* first_entry{};    // +88
    std::uint32_t first_flags{};  // +96
    std::uint32_t pad{};          // +100
    TlbEntry* read_tlb{};         // +104
    TlbEntry* write_tlb{};        // +112
    Va tlb_tag_hi{};              // +120
    SlowLoadFn slow_load{};       // +128
    SlowStoreFn slow_store{};     // +136
    Va guest_insns{};             // +144, the part of total_insns from link_guest_code blocks
};
static_assert(offsetof(ChainContext, state) == 0);
static_assert(offsetof(ChainContext, table) == 32);
static_assert(offsetof(ChainContext, rev) == 40);
static_assert(offsetof(ChainContext, service_limit) == 48);
static_assert(offsetof(ChainContext, remaining) == 56);
static_assert(offsetof(ChainContext, hops) == 64);
static_assert(offsetof(ChainContext, total_insns) == 72);
static_assert(offsetof(ChainContext, total_blocks) == 80);
static_assert(offsetof(ChainContext, first_entry) == 88);
static_assert(offsetof(ChainContext, first_flags) == 96);
static_assert(offsetof(ChainContext, read_tlb) == 104);
static_assert(offsetof(ChainContext, write_tlb) == 112);
static_assert(offsetof(ChainContext, tlb_tag_hi) == 120);
static_assert(offsetof(ChainContext, slow_load) == 128);
static_assert(offsetof(ChainContext, slow_store) == 136);
static_assert(offsetof(ChainContext, guest_insns) == 144);

using ChainRunner = void (*)(Cpu*, Frame*, ChainContext*);

struct ArenaStubs {
    ChainRunner chain_runner{};
    FastLoadFn fast_load{};
    FastStoreFn fast_store{};
    // [0..3] loads of 1/2/4/8 bytes, [4..7] the same for RMW, [8..11] stores.
    std::array<const void*, 12> flat_slow{};
};

const ArenaStubs& chain_stubs();
Va slow_load_fill(Frame*, Va, unsigned, ChainContext*) noexcept;
void slow_store_fill(Frame*, Va, Va, unsigned, ChainContext*) noexcept;

} // namespace transmute::win64::jit
