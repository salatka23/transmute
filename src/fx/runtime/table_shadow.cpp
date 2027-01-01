// Table shadows (GuestContext::table_shadow, runtime.hpp): per (thread, guest
// table base), the targets its BRs took and their host entries, so a BR through
// an interpreter's dispatch table or JIT dispatch table (e.g. V8's Ignition
// and JSDispatchTable) finds its host entry by the table index instead of
// hashing into the 8 MiB lookup table.
//
// Each thread owns its own shadow arrays (only that thread reads pcs[i] and
// calls table_shadow_miss), so a slot whose guest table entry changes (e.g. V8
// function tier-up from CompileLazy/Ignition to TurboFan) can safely update its
// (host, pc) up to kMaxSlotUpdates times before falling back to lookup. Host
// entries are filled under the region map's shared lock (with_map_entry) and
// scrubbed back to the miss stub under its exclusive lock when the entry dies
// (lookup_remove), so after a kill nothing here reaches the dead region.

#include "fx/runtime/runtime_internal.hpp"
#include "fx/host/vm.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

namespace transmute::fx::rt {
namespace {

constexpr std::size_t kSlots = kTableShadowSlots;
constexpr std::size_t kMaxShadowsPerThread = 64;   // further tables take the lookup
constexpr std::size_t kMaxTotalShadows = 512;
constexpr std::uint8_t kMaxSlotUpdates = 8;        // updates allowed per slot (handles V8 tier-ups)
constexpr std::uint32_t kNone = UINT32_MAX;

struct ShadowKey {
    const GuestContext* owner;
    std::uint64_t base;
    bool operator==(const ShadowKey&) const noexcept = default;
};

struct ShadowKeyHash {
    std::size_t operator()(const ShadowKey& k) const noexcept {
        const auto a = reinterpret_cast<std::uintptr_t>(k.owner);
        return std::hash<std::uint64_t>{}(static_cast<std::uint64_t>(a) ^ (k.base * 0x9e3779b97f4a7c15ull));
    }
};

struct ShadowEntry {
    std::uint64_t* pcs{};
    // Owner-thread only. All of a context's shadows live until teardown,
    // so alternating between two tables needs no global registry lookup.
    ShadowEntry* previous{};
    // Only mutable tables need a reverse index. A dispatch table can have
    // thousands of slots sharing a handler: walking its host list on each
    // replacement would be quadratic while holding the global fill lock.
    struct SlotState {
        std::uint32_t node{kNone};
        std::uint8_t updates{};
    };
    std::vector<SlotState> slots;
    std::uint32_t reg_head{kNone};       // doubly-linked list of filled slots in this shadow
};

// Pooled registration node linking a filled shadow slot both to its host entry
// (for O(k) table_shadow_scrub) and to its owning ShadowEntry (for O(filled)
// teardown without scanning all kTableShadowSlots entries).
struct SlotReg {
    const void* host{};
    std::uint64_t* slot{};
    ShadowEntry* shadow{};
    std::uint32_t host_prev{kNone};
    std::uint32_t host_next{kNone};
    std::uint32_t shadow_prev{kNone};
    std::uint32_t shadow_next{kNone};
};

std::mutex g_mutex;   // the maps (fills run concurrently under the shared map lock)
std::unordered_map<ShadowKey, ShadowEntry, ShadowKeyHash> g_shadows;
std::unordered_map<const void*, std::uint32_t> g_host_heads;   // host entry -> head SlotReg index
std::vector<SlotReg> g_reg_nodes;
std::uint32_t g_reg_free = kNone;
std::size_t g_live_regs = 0;
std::atomic<std::size_t> g_slot_count{0};
std::uint64_t* g_disabled{};   // shared until a thread selects a table, and for tables past the limit

std::atomic_ref<std::uint64_t> word(std::uint64_t& w) noexcept { return std::atomic_ref<std::uint64_t>(w); }
std::uint64_t address(const void* p) noexcept { return reinterpret_cast<std::uint64_t>(p); }

constexpr std::uint64_t kDisabledPc = 1u;   // impossible aligned A64 PC -> site's own inline lookup

// Header (4 qwords = 32 bytes, keeps entries 16-byte aligned and fits in the
// same 33-page allocation as 2 qwords):
//   w[0] = 0 (padding)
//   w[1] = entries[-3] = ShadowEntry* (0 for g_disabled)
//   w[2] = entries[-2] = guest table base (0 for g_disabled)
//   w[3] = entries[-1] = table_shadow_miss stub (ABI contract: [rax - 8])
//   w[4..] = {pc, host}[kSlots]; returns &entries[0].pc.
std::uint64_t* make_shadow(std::uint64_t initial_pc, std::uint64_t base = 0) {
    constexpr std::size_t words = 4 + 2 * kSlots;
    auto* w = static_cast<std::uint64_t*>(host::vm::allocate(nullptr, words * sizeof(std::uint64_t), host::vm::kReadWrite));
    if (!w) throw std::bad_alloc();
    const auto miss_addr = address(g_stubs.table_shadow_miss);
    w[0] = 0;
    w[1] = 0;
    w[2] = base;
    w[3] = miss_addr;
    auto* entries = w + 4;
    for (std::size_t i = 0; i < kSlots; ++i) {
        entries[2 * i] = initial_pc;
        entries[2 * i + 1] = miss_addr;
    }
    return entries;
}

void unlink_reg_node(std::uint32_t node, bool unlink_host, bool unlink_shadow) noexcept {
    SlotReg& r = g_reg_nodes[node];
    if (unlink_host) {
        if (r.host_prev != kNone) {
            g_reg_nodes[r.host_prev].host_next = r.host_next;
        } else {
            const auto it = g_host_heads.find(r.host);
            if (it != g_host_heads.end() && it->second == node) {
                if (r.host_next == kNone) g_host_heads.erase(it);
                else it->second = r.host_next;
            }
        }
        if (r.host_next != kNone) g_reg_nodes[r.host_next].host_prev = r.host_prev;
    }
    if (unlink_shadow) {
        if (r.shadow_prev != kNone) {
            g_reg_nodes[r.shadow_prev].shadow_next = r.shadow_next;
        } else if (r.shadow->reg_head == node) {
            r.shadow->reg_head = r.shadow_next;
        }
        if (r.shadow_next != kNone) g_reg_nodes[r.shadow_next].shadow_prev = r.shadow_prev;
    }
    r = SlotReg{};
    r.host_next = g_reg_free;
    g_reg_free = node;
    --g_live_regs;
}

std::uint32_t link_slot_reg(const void* host, std::uint64_t* slot, ShadowEntry* shadow) {
    // Wide dispatch tables often repeat the same handler hundreds of
    // times. try_emplace avoids allocating a throwaway node for each hit.
    // Finish any allocating work before changing either intrusive list.
    if (g_reg_free == kNone && g_reg_nodes.size() == g_reg_nodes.capacity())
        g_reg_nodes.reserve(g_reg_nodes.empty() ? 4096 : 2 * g_reg_nodes.size());
    if (g_host_heads.empty()) g_host_heads.reserve(2048);
    auto it = g_host_heads.try_emplace(host, kNone).first;
    std::uint32_t node = g_reg_free;
    if (node != kNone) {
        g_reg_free = g_reg_nodes[node].host_next;
    } else {
        node = static_cast<std::uint32_t>(g_reg_nodes.size());
        g_reg_nodes.push_back({});
    }
    SlotReg& r = g_reg_nodes[node];
    r.host = host;
    r.slot = slot;
    r.shadow = shadow;
    r.host_prev = kNone;
    r.host_next = it->second;
    if (r.host_next != kNone) g_reg_nodes[r.host_next].host_prev = node;
    it->second = node;
    r.shadow_prev = kNone;
    r.shadow_next = shadow->reg_head;
    if (shadow->reg_head != kNone) g_reg_nodes[shadow->reg_head].shadow_prev = node;
    shadow->reg_head = node;
    ++g_live_regs;
    return node;
}

void index_slots(ShadowEntry& entry) {
    entry.slots.resize(kSlots);
    for (auto node = entry.reg_head; node != kNone; node = g_reg_nodes[node].shadow_next) {
        const auto index = static_cast<std::size_t>(g_reg_nodes[node].slot - entry.pcs) / 2;
        entry.slots[index].node = node;
    }
}

struct Fill {
    ShadowEntry* entry;
    std::uint64_t* pcs;
    std::uint64_t index;
    std::uint64_t target;
};

void fill_slot(const void* host, void* arg) {
    const auto& f = *static_cast<const Fill*>(arg);
    if (!in_arena(address(host))) return;   // translated code only, like the lookup table
    std::lock_guard lock(g_mutex);
    ShadowEntry& entry = *f.entry;
    if (entry.pcs != f.pcs) return;
    auto& pc = f.pcs[2 * f.index];
    auto& slot = f.pcs[2 * f.index + 1];
    const auto old_pc = word(pc).load(std::memory_order_relaxed);
    if (old_pc == kDisabledPc) return;
    const auto old_host = word(slot).load(std::memory_order_relaxed);
    const bool replacing = old_host != address(g_stubs.table_shadow_miss) && old_host != address(host);
    if (entry.slots.empty() && (replacing || (old_pc && old_pc != f.target))) index_slots(entry);
    if (old_pc != 0 && old_pc != f.target) {
        auto& state = entry.slots[f.index];
        if (state.updates >= kMaxSlotUpdates) {
            if (state.node != kNone) unlink_reg_node(state.node, true, true);
            state.node = kNone;
            word(slot).store(address(g_stubs.table_shadow_miss), std::memory_order_release);
            g_slot_count.store(g_live_regs, std::memory_order_relaxed);
            word(pc).store(kDisabledPc, std::memory_order_release);
            return;
        }
        ++state.updates;
    }
    if (old_host != address(host)) {
        // Register first so allocation failure cannot leave a published
        // host address that a later invalidation would fail to scrub.
        const auto node = link_slot_reg(host, &slot, &entry);
        if (!entry.slots.empty()) {
            auto& previous = entry.slots[f.index].node;
            if (previous != kNone) unlink_reg_node(previous, true, true);
            previous = node;
        }
        word(slot).store(address(host), std::memory_order_release);
        g_slot_count.store(g_live_regs, std::memory_order_relaxed);
    }
    if (old_pc != f.target) {
        word(pc).store(f.target, std::memory_order_release);
    }
}

} // namespace

void table_shadow_initialize() {
    g_disabled = make_shadow(kDisabledPc);
}

void table_shadow_init_context(GuestContext& ctx) noexcept {
    // A base change consumes retry before testing the disabled-slot marker.
    // The first table thus takes the miss stub without a second 33-page array.
    ctx.table_shadow_base = 0;   // no BR has a null table (its load faulted)
    ctx.table_shadow = g_disabled;
    ctx.table_shadow_retry = 1;   // the first table becomes this thread's at once
}

void table_shadow_destroy_context(GuestContext& ctx) noexcept {
    std::vector<std::uint64_t*> to_free;
    {
        std::lock_guard lock(g_mutex);
        for (auto it = g_shadows.begin(); it != g_shadows.end();) {
            if (it->first.owner == &ctx) {
                ShadowEntry& entry = it->second;
                std::uint32_t node = entry.reg_head;
                entry.reg_head = kNone;
                while (node != kNone) {
                    const std::uint32_t next = g_reg_nodes[node].shadow_next;
                    unlink_reg_node(node, true, false);
                    node = next;
                }
                to_free.push_back(entry.pcs - 4);
                it = g_shadows.erase(it);
            } else {
                ++it;
            }
        }
        g_slot_count.store(g_live_regs, std::memory_order_relaxed);
    }
    table_shadow_init_context(ctx);
    for (std::uint64_t* w : to_free) host::vm::release(w);
}

void table_shadow_miss(GuestContext& ctx, std::uint64_t index, std::uint64_t target) {
    const std::uint64_t base = ctx.table_shadow_base;
    const auto* cur = ctx.table_shadow;
    auto* current = cur ? reinterpret_cast<ShadowEntry*>(static_cast<std::uintptr_t>(cur[-3])) : nullptr;
    auto* direct = current;
    if (direct && cur[-2] != base) {
        direct = current->previous;
        if (direct && direct->pcs[-2] != base) direct = nullptr;
    }
    if (!direct) {
        const ShadowKey key{&ctx, base};
        bool allocate = false;
        {
            std::lock_guard lock(g_mutex);
            if (const auto it = g_shadows.find(key); it != g_shadows.end()) {
                direct = &it->second;
            } else if (g_shadows.size() < kMaxTotalShadows) {
                std::size_t owned = 0;
                for (const auto& [k, _] : g_shadows)
                    if (k.owner == &ctx) ++owned;
                allocate = owned < kMaxShadowsPerThread;
            }
        }
        // Only this thread adds shadows to ctx. Don't serialize 33 first
        // page faults with every other thread's fills and invalidations.
        if (allocate) {
            std::uint64_t* fresh = nullptr;
            try {
                fresh = make_shadow(0u, base);
                std::lock_guard lock(g_mutex);
                if (g_shadows.size() < kMaxTotalShadows) {
                    const auto [it, inserted] = g_shadows.try_emplace(key);
                    direct = &it->second;
                    if (inserted) {
                        fresh[-3] = reinterpret_cast<std::uintptr_t>(direct);
                        direct->pcs = fresh;
                        fresh = nullptr;
                    }
                }
            } catch (const std::bad_alloc&) {
            }
            if (fresh) host::vm::release(fresh - 4);
        }
    }
    if (direct && current && current != direct) direct->previous = current;
    auto* pcs = direct ? direct->pcs : g_disabled;
    ctx.table_shadow = pcs;
    ctx.table_shadow_retry = kTableShadowRetry;
    if (!direct || index >= kSlots) return;
    // Switching back to a populated table needs no new registration.
    // A concurrent scrub still wins, leaving the next branch to refill.
    if (word(pcs[2 * index]).load(std::memory_order_acquire) == target &&
        word(pcs[2 * index + 1]).load(std::memory_order_acquire) != address(g_stubs.table_shadow_miss))
        return;
    Fill f{direct, pcs, index, target};
    with_map_entry(target, &fill_slot, &f);
}

void table_shadow_scrub(const void* host) noexcept {
    if (g_slot_count.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard lock(g_mutex);
    const auto it = g_host_heads.find(host);
    if (it == g_host_heads.end()) return;
    std::uint32_t node = it->second;
    g_host_heads.erase(it);
    const auto miss_addr = address(g_stubs.table_shadow_miss);
    while (node != kNone) {
        const auto& reg = g_reg_nodes[node];
        const std::uint32_t next = reg.host_next;
        auto slot = word(*reg.slot);
        if (!reg.shadow->slots.empty()) {
            const auto index = static_cast<std::size_t>(reg.slot - reg.shadow->pcs) / 2;
            reg.shadow->slots[index].node = kNone;
        }
        if (slot.load(std::memory_order_relaxed) == address(host))
            slot.store(miss_addr, std::memory_order_release);
        unlink_reg_node(node, false, true);
        node = next;
    }
    g_slot_count.store(g_live_regs, std::memory_order_relaxed);
}

} // namespace transmute::fx::rt
