// Process-wide guest pc -> host entry lookup table read by stub_indirect.
//
// Direct-mapped, 2^kLookupIndexBits 8-byte slots. A slot packs the pc tag
// (pc >> kLookupTagShift, compared as a full 64-bit value so non-canonical
// pcs never alias) in the high half and the entry's offset from the arena base
// in the low half. Slots are written with single aligned 8-byte stores, so a
// reader sees either the old or the new entry, never a torn mix. Writers hold
// the region map lock (shared for re-installs after a miss, exclusive for
// removal), so a removal can never race with a re-install of the same entry.

#include "fx/runtime/runtime_internal.hpp"
#include "fx/host/vm.hpp"

#include <atomic>

namespace transmute::fx::rt {

LookupStorage g_lookup;

namespace {

// Both generated probes index from the low dword and the full shifted tag.
// The live probe rejects zero as a whole word before checking the tag, so
// only encode() may publish a nonempty entry, always at a nonzero offset.
static_assert(kLookupIndexBits + 2 <= 32 && kArenaReserve <= (1ull << 32));

bool encode(std::uint64_t pc, const void* host, std::uint64_t& value) noexcept {
    const auto tag = pc >> kLookupTagShift;
    const auto offset = reinterpret_cast<std::uint64_t>(host) - reinterpret_cast<std::uint64_t>(g_lookup.base);
    if ((pc & 3) != 0 || tag > 0xffffffffULL || offset == 0 || offset >= kArenaReserve) return false;
    value = (tag << 32) | offset;
    return true;
}

} // namespace

void lookup_initialize() {
    g_lookup.base = arena_base();
    g_lookup.table = static_cast<std::uint64_t*>(
        host::vm::allocate(nullptr, (kLookupMask + 1) * sizeof(std::uint64_t), host::vm::kReadWrite));
    if (!g_lookup.table) fatal("fx runtime: cannot allocate the lookup table");
}

void lookup_install(std::uint64_t pc, const void* host) noexcept {
    std::uint64_t value;
    if (encode(pc, host, value)) lookup_slot(pc).store(value, std::memory_order_release);
}

void lookup_remove_noscrub(std::uint64_t pc, const void* host) noexcept {
    table_shadow_scrub(host);   // every path that drops an entry comes here
    std::uint64_t value;
    if (encode(pc, host, value)) {
        auto s = lookup_slot(pc);
        std::uint64_t expected = value;
        // Full fence so both refill_live and indirect fills either get
        // scrubbed by the caller or observe the removal on their re-check.
        s.compare_exchange_strong(expected, 0, std::memory_order_seq_cst, std::memory_order_relaxed);
    }
}

void lookup_remove(std::uint64_t pc, const void* host) noexcept {
    lookup_remove_noscrub(pc, host);
    fast_lookup_scrub(pc);
}

} // namespace transmute::fx::rt
