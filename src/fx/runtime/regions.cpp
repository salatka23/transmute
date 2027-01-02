// Translated regions: installation, the authoritative guest pc -> entry map,
// direct-branch linking, invalidation and write protection of translated
// guest pages (self-modifying code), and the reclaim of dead code chunks.
//
// Locks (cold paths only; the lookup-table hit path takes none):
//   g.translate  guards the JIT's reusable regions. Demand translations and
//                tier-ups share a per-PC claim (g_in_flight).
//   g_reclaim_pass  serializes reclaim passes (taken before g_map)
//   g_map        SRW lock over every structure below and the lookup-table writes
//   registry     (threads.cpp) taken inside g_map to scrub RSBs / kick threads
//   arena        (arena.cpp) taken inside g_map (never held while threads are suspended)
//   g_preload, g_reclaim.lock, InFlight::lock  queues (innermost; never held while taking another lock)
//
// Linking is eager in both directions: installing a region links its exits
// to existing entries and links the pending (unlinked) exits of live regions
// that target its entry points, so code that is installed ahead of use (the
// preloader) runs without dispatcher round trips.

#include "fx/cache/cache.hpp"
#include "fx/cache/format.hpp"
#include "fx/common/x64_assembler.hpp"
#include "fx/runtime/fp_boundary.hpp"
#include "fx/runtime/runtime_internal.hpp"
#include "fx/runtime/shared_memory.hpp"
#include "fx/host/env.hpp"
#include "fx/host/vm.hpp"

#include <immintrin.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <optional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace transmute::fx::rt {
namespace {

constexpr std::uint64_t kPage = 0x1000;
constexpr std::uint64_t kHwRsbPoison = 1;   // rejected by both hardware return paths
std::atomic<std::uint64_t> g_install_seq{0};

struct MapEntry {
    const void* host{};
    // Bit 0 encodes RegionEntry::flags_dead (exits may link past their flag
    // store); upper bits hold Region* (nullptr for registered host entries).
    std::uintptr_t region_and_flags{};

    MapEntry() = default;
    MapEntry(const void* h, Region* r, bool fd = false) noexcept
        : host(h), region_and_flags(reinterpret_cast<std::uintptr_t>(r) | (fd ? std::uintptr_t{1} : 0)) {
        static_assert(alignof(Region) >= 2);
        assert((reinterpret_cast<std::uintptr_t>(r) & std::uintptr_t{1}) == 0);
    }
    [[nodiscard]] Region* region() const noexcept {
        return reinterpret_cast<Region*>(region_and_flags & ~std::uintptr_t{1});
    }
    [[nodiscard]] bool flags_dead() const noexcept { return (region_and_flags & std::uintptr_t{1}) != 0; }
};
static_assert(sizeof(MapEntry) == 16);
struct ExitRef {
    Region* region;
    std::uint32_t index;
};

// Open-addressing hash map keyed by guest pcs or guest pages (linear probing,
// power-of-two capacity, Fibonacci hashing). Backed by host::vm::allocate so
// growth bypasses the CRT heap and OS-zeroed pages represent empty slots
// directly (keys are stored bitwise-inverted so enc_key == 0 means empty and
// even key == 0 is valid; only ~0ULL is reserved). Deletion uses backward-shift
// (Knuth Algorithm R) so tombstones never accumulate and g.pending never
// suffers rehash storms under churn. Readers may call find() concurrently
// under the shared map lock; all mutators hold the exclusive map lock.
template <typename V, unsigned KeyShift = 2, std::size_t InitialCapacity = 4096>
class FlatMap {
public:
    static_assert(std::is_trivially_copyable_v<V>);
    static_assert((InitialCapacity & (InitialCapacity - 1)) == 0 && InitialCapacity >= 16);
    static constexpr std::uint64_t kEmpty = ~std::uint64_t{0};

    FlatMap() = default;
    ~FlatMap() {
        if (slots_) host::vm::release(slots_);
    }
    FlatMap(const FlatMap&) = delete;
    FlatMap& operator=(const FlatMap&) = delete;

    V* find(std::uint64_t key) noexcept {
        if (!slots_) return nullptr;
        const std::uint64_t enc = ~key;
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if (s.enc_key == enc) return &s.value;
            if (s.enc_key == 0) return nullptr;
        }
    }
    const V* find(std::uint64_t key) const noexcept { return const_cast<FlatMap*>(this)->find(key); }
    void ensure_capacity(std::size_t min_live) {
        if (min_live * 4 > capacity_ * 3) grow(min_live);
    }
    // Inserts `value` unless `key` is present. Returns the stored value and
    // whether it was inserted. Pointers stay valid until the next mutation.
    std::pair<V*, bool> insert(std::uint64_t key, V value) {
        if ((live_ + 1) * 4 > capacity_ * 3) grow(live_ + 1);
        const std::uint64_t enc = ~key;
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if (s.enc_key == enc) return {&s.value, false};
            if (s.enc_key == 0) {
                s.enc_key = enc;
                s.value = value;
                ++live_;
                return {&s.value, true};
            }
        }
    }
    bool erase(std::uint64_t key) noexcept {
        if (!slots_) return false;
        const std::uint64_t enc = ~key;
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            const std::uint64_t cur = slots_[i].enc_key;
            if (cur == enc) {
                erase_at(i);
                return true;
            }
            if (cur == 0) return false;
        }
    }
    // Single-probe find + erase (for ExitRefs::take).
    bool take(std::uint64_t key, V& out) noexcept {
        if (!slots_) return false;
        const std::uint64_t enc = ~key;
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            const std::uint64_t cur = slots_[i].enc_key;
            if (cur == enc) {
                out = slots_[i].value;
                erase_at(i);
                return true;
            }
            if (cur == 0) return false;
        }
    }
    [[nodiscard]] std::size_t size() const noexcept { return live_; }
    [[nodiscard]] bool empty() const noexcept { return live_ == 0; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    template <typename F>
    void for_each_key(F&& fn) const {
        for (std::size_t i = 0; i < capacity_; ++i)
            if (slots_[i].enc_key != 0) fn(~slots_[i].enc_key);
    }

private:
    struct Slot {
        std::uint64_t enc_key;   // 0 = empty; otherwise ~key
        V value;
    };
    std::size_t home(std::uint64_t key) const noexcept {
        return static_cast<std::size_t>(((key >> KeyShift) * 0x9E3779B97F4A7C15ull) >> shift_);
    }
    void erase_at(std::size_t hole) noexcept {
        --live_;
        for (std::size_t cur = (hole + 1) & mask_;; cur = (cur + 1) & mask_) {
            const std::uint64_t enc = slots_[cur].enc_key;
            if (enc == 0) {
                slots_[hole].enc_key = 0;
                slots_[hole].value = V{};
                return;
            }
            const std::size_t h = home(~enc);
            if (((hole - h) & mask_) < ((cur - h) & mask_)) {
                slots_[hole] = slots_[cur];
                hole = cur;
            }
        }
    }
    void grow(std::size_t min_live) {
        std::size_t new_cap = capacity_ ? capacity_ << 1 : InitialCapacity;
        while (new_cap * 3 < min_live * 8) new_cap <<= 1;
        const std::size_t bytes = (new_cap * sizeof(Slot) + kPage - 1) & ~(kPage - 1);
        auto* fresh = static_cast<Slot*>(host::vm::allocate(nullptr, bytes, host::vm::kReadWrite));
        if (!fresh) throw std::bad_alloc();
        const std::size_t new_mask = new_cap - 1;
        const unsigned new_shift = 64u - static_cast<unsigned>(std::countr_zero(new_cap));
        Slot* const old_slots = slots_;
        const std::size_t old_cap = capacity_;
        slots_ = fresh;
        capacity_ = new_cap;
        mask_ = new_mask;
        shift_ = new_shift;
        if (old_slots) {
            for (std::size_t j = 0; j < old_cap; ++j) {
                const std::uint64_t enc = old_slots[j].enc_key;
                if (enc == 0) continue;
                for (std::size_t i = home(~enc);; i = (i + 1) & mask_) {
                    if (slots_[i].enc_key == 0) {
                        slots_[i] = old_slots[j];
                        break;
                    }
                }
            }
            host::vm::release(old_slots);
        }
    }
    Slot* slots_ = nullptr;
    std::size_t capacity_ = 0;
    std::size_t mask_ = 0;
    unsigned shift_ = 64;
    std::size_t live_ = 0;
};

// Guest pc -> list of exit references (linked exits targeting it, or pending
// exits waiting for it). Lists are doubly linked through a shared node pool,
// so adding a reference allocates nothing in steady state, and each exit
// records its node (ExitInfo::ref_node): killing a region removes each of its
// exits in O(1). A popular target (a V8 builtin trampoline) has thousands of
// exits waiting for it; a list walk per removal made every SMC kill of V8 code
// quadratic (a third of a Speedometer renderer's main thread).
template <std::size_t InitialHeads = 16384, std::size_t InitialNodes = 16384>
class ExitRefs {
public:
    void reserve_additional(std::size_t extra) {
        if (extra == 0) return;
        heads_.ensure_capacity(heads_.size() + extra);
        if (free_count_ < extra) {
            const std::size_t need = nodes_.size() + (extra - free_count_);
            if (need > nodes_.capacity()) {
                std::size_t cap = std::max(nodes_.capacity() * 2, InitialNodes);
                while (cap < need) cap *= 2;
                nodes_.reserve(cap);
            }
        }
    }
    void add(std::uint64_t key, ExitRef ref) {
        const std::uint32_t node = allocate(ref);
        auto [head, inserted] = heads_.insert(key, node);
        if (!inserted) {
            nodes_[node].next = *head;
            nodes_[*head].prev = node;
            *head = node;
        }
        ref.region->exits_data[ref.index].ref_node = node;
    }
    [[nodiscard]] bool contains(std::uint64_t key) const noexcept { return heads_.find(key) != nullptr; }
    [[nodiscard]] bool empty() const noexcept { return heads_.empty(); }
    // Number of references (diagnostics and tests).
    [[nodiscard]] std::size_t size() const noexcept { return nodes_.size() - free_count_; }
    // Removes the list of `key` and calls fn(ref) for each reference; fn may
    // add references (to any key).
    template <typename F>
    void take(std::uint64_t key, F&& fn) {
        std::uint32_t node = kNone;
        if (!heads_.take(key, node)) return;
        while (node != kNone) {
            const Node n = nodes_[node];
            release(node);
            n.ref.region->exits_data[n.ref.index].ref_node = kNone;
            fn(n.ref);
            node = n.next;
        }
    }
    // Removes the reference to exit `index` of `region` from the list of `key`.
    void remove(std::uint64_t key, Region* region, std::uint32_t index) {
        ExitInfo& exit = region->exits_data[index];
        const std::uint32_t node = exit.ref_node;
        exit.ref_node = kNone;
        if (node >= nodes_.size() || nodes_[node].ref.region != region || nodes_[node].ref.index != index) return;
        const Node n = nodes_[node];
        if (n.prev != kNone) {
            nodes_[n.prev].next = n.next;
        } else {
            std::uint32_t* head = heads_.find(key);
            if (!head || *head != node) return;   // not in this list (never: an exit is in one list)
            if (n.next == kNone) heads_.erase(key);
            else *head = n.next;
        }
        if (n.next != kNone) nodes_[n.next].prev = n.prev;
        release(node);
    }

private:
    static constexpr std::uint32_t kNone = UINT32_MAX;
    struct Node {
        ExitRef ref;
        std::uint32_t next;
        std::uint32_t prev;
    };
    std::uint32_t allocate(ExitRef ref) {
        std::uint32_t node = free_;
        if (node != kNone) {
            free_ = nodes_[node].next;
            --free_count_;
            nodes_[node] = {ref, kNone, kNone};
            return node;
        }
        if (nodes_.empty()) nodes_.reserve(InitialNodes);
        node = static_cast<std::uint32_t>(nodes_.size());
        nodes_.push_back({ref, kNone, kNone});
        return node;
    }
    void release(std::uint32_t node) {
        nodes_[node] = {{}, free_, kNone};
        free_ = node;
        ++free_count_;
    }
    FlatMap<std::uint32_t, 2, InitialHeads> heads_;
    std::vector<Node> nodes_;
    std::uint32_t free_ = kNone;
    std::size_t free_count_ = 0;
};

// Guest page -> live regions, doubly linked through a shared node pool (like
// ExitRefs) and linked per region via Region::page_list_head, so killing a
// region unlinks it from every page in O(1) instead of scanning each page's
// region list (a V8 JIT code page holds hundreds of small regions, making page
// flushes quadratic otherwise).
class PageLists {
public:
    void reserve_additional(std::size_t extra) {
        if (extra == 0) return;
        heads_.ensure_capacity(heads_.size() + extra);
        if (free_ == kNone && nodes_.size() + extra > nodes_.capacity()) {
            const std::size_t need = nodes_.size() + extra;
            std::size_t cap = std::max<std::size_t>(nodes_.capacity() * 2, 4096);
            while (cap < need) cap *= 2;
            nodes_.reserve(cap);
        }
    }
    void add(std::uint64_t page, Region* region) {
        std::uint32_t node = free_;
        if (node != kNone) {
            free_ = nodes_[node].next;
            nodes_[node] = {region, page, kNone, kNone, region->page_list_head};
        } else {
            if (nodes_.empty()) nodes_.reserve(4096);
            node = static_cast<std::uint32_t>(nodes_.size());
            nodes_.push_back({region, page, kNone, kNone, region->page_list_head});
        }
        region->page_list_head = node;
        auto [head, inserted] = heads_.insert(page, node);
        if (!inserted) {
            nodes_[node].next = *head;
            nodes_[*head].prev = node;
            *head = node;
        }
    }
    template <typename F>
    void remove_region(Region& region, F&& on_page) {
        std::uint32_t node = region.page_list_head;
        region.page_list_head = kNone;
        while (node != kNone) {
            const Node n = nodes_[node];
            if (n.prev != kNone) {
                nodes_[n.prev].next = n.next;
            } else {
                std::uint32_t* head = heads_.find(n.page);
                if (head && *head == node) {
                    if (n.next == kNone) heads_.erase(n.page);
                    else *head = n.next;
                }
            }
            if (n.next != kNone) nodes_[n.next].prev = n.prev;
            nodes_[node] = {nullptr, 0, free_, kNone, kNone};
            free_ = node;
            on_page(n.page);
            node = n.next_in_region;
        }
    }
    template <typename F>
    void for_each(std::uint64_t page, F&& fn) const {
        const std::uint32_t* head = heads_.find(page);
        for (std::uint32_t node = head ? *head : kNone; node != kNone; node = nodes_[node].next) fn(nodes_[node].region);
    }
    [[nodiscard]] bool any(std::uint64_t page) const { return heads_.find(page) != nullptr; }
    [[nodiscard]] std::size_t pages() const { return heads_.size(); }
    template <typename F>
    void for_each_page(F&& fn) const { heads_.for_each_key(fn); }
    [[nodiscard]] std::size_t count(std::uint64_t page) const {
        std::size_t n = 0;
        for_each(page, [&](Region*) { ++n; });
        return n;
    }

private:
    static constexpr std::uint32_t kNone = UINT32_MAX;
    struct Node {
        Region* region;
        std::uint64_t page;
        std::uint32_t next;
        std::uint32_t prev;
        std::uint32_t next_in_region;
    };
    FlatMap<std::uint32_t, 12, 4096> heads_;
    std::vector<Node> nodes_;
    std::uint32_t free_ = kNone;
};

struct State {
    host::RwLock map;
    std::mutex translate;
    FlatMap<MapEntry, 2, 8192> entries;
    // Code address -> region (incl. dead) is each code chunk's `regions`
    // (ArenaChunk), sorted. Code is bump allocated within a chunk, so installs
    // append (concurrent installs may insert slightly out of order).
    ExitRefs<8192, 8192> links;                                // target pc -> linked exits
    ExitRefs<2048, 2048> pending;                              // target pc -> unlinked exits (live regions)
    PageLists pages;                                           // guest page -> live regions
    std::unordered_map<std::uint64_t, host::vm::Protection> protected_pages;  // page -> guest protection
    // Lock-free summary for saved_page_protection(): count of entries in
    // protected_pages plus the monotonic [min, max] page envelope of all pages
    // ever SMC-protected (updated before vm::protect under exclusive g.map).
    // Lets query_region / validate skip acquiring g.map on un-protected pages.
    std::atomic<std::size_t> protected_count{0};
    std::atomic<std::uint64_t> protected_min{UINT64_MAX};
    std::atomic<std::uint64_t> protected_max{0};
    std::atomic<std::uint64_t> protection_changes{0};   // pages write-protected or given back (smc_handle_write_fault)
    // Disjoint [begin, end) runs already seen non-writable (almost all guest
    // code). One VirtualQuery covers a whole run of equally protected pages,
    // so installing regions does not query per page. Invalidating a range
    // forgets the overlap; every guest protection change invalidates first.
    std::map<std::uint64_t, std::uint64_t> readonly_ranges;
    std::uint64_t last_ro_begin{0};
    std::uint64_t last_ro_end{0};
    // Guest pages that lost a live region (stats only: an install on one of
    // them is a re-translation). Never shrinks; bounded by the code pages.
    FlatMap<std::uint8_t, 12, 4096> killed_pages;
    // Pages an SMC fault inside a JIT write window gave back to the guest
    // without invalidating them; checked when a window closes.
    std::unordered_set<std::uint64_t> deferred_pages;
    // Regions are freed with their code chunk, by reclaim, once dead and unreachable.
    std::atomic<std::uint64_t> epoch{0};                       // bumped by every invalidation
};
// Immortal process-lifetime singleton (like cache.cpp's Global): stays alive
// through host ExitProcess / guest DLL_PROCESS_DETACH and skips freeing
// FlatMaps and node pools right before the OS reclaims the address space.
State& g = *new State();

// Tests: called under the exclusive map lock while a region is installed.
std::atomic<void (*)(std::uint64_t)> g_install_hook{nullptr};

thread_local bool t_preloader = false;   // this thread is a preloader (stats only)
// Map lock acquisitions on the guest-thread paths. At startup the preloaders
// take the map lock exclusively tens of thousands of times; each hold is
// short (~2 us), but a guest thread that blocks on the SRW lock takes much
// longer than that to be woken. So a guest thread spins (bounded) before it
// blocks, and preloaders step aside while one spins. Only contended guest
// acquisitions are timed (map_waits / map_wait_ticks).
std::atomic<int> g_guest_spinning{0};

std::uint64_t spin_ticks() noexcept {
    static const std::uint64_t ticks = host::tick_frequency() / 20000;   // 50 us
    return ticks;
}

template <bool Exclusive>
bool try_acquire_map(host::RwLock& lock) noexcept {
    return Exclusive ? lock.try_lock() : lock.try_lock_shared();
}

template <bool Exclusive>
void acquire_map(host::RwLock& lock) noexcept {
    if (t_preloader) {
        // Bounded: a guest thread that keeps spinning gets the lock anyway.
        for (unsigned i = 0; i < 4096 && g_guest_spinning.load(std::memory_order_relaxed) > 0; ++i) _mm_pause();
        // Preloaders contend with each other too: spin a little (holds are
        // short) rather than sleep and pay a wake-up per region.
        for (unsigned i = 0; i < 2048; ++i) {
            if (g_guest_spinning.load(std::memory_order_relaxed) == 0 && try_acquire_map<Exclusive>(lock)) return;
            _mm_pause();
        }
        if (Exclusive) lock.lock();
        else lock.lock_shared();
        return;
    }
    if (try_acquire_map<Exclusive>(lock)) return;
    const std::uint64_t start = ticks_now();
    g_guest_spinning.fetch_add(1, std::memory_order_relaxed);
    bool acquired = false;
    for (unsigned i = 1;; ++i) {
        _mm_pause();
        if (try_acquire_map<Exclusive>(lock)) {
            acquired = true;
            break;
        }
        if ((i & 31) == 0 && ticks_now() - start > spin_ticks()) break;
    }
    g_guest_spinning.fetch_sub(1, std::memory_order_relaxed);
    if (!acquired) {
        if (Exclusive) lock.lock();
        else lock.lock_shared();
    }
    count(g_counters.map_waits);
    count(g_counters.map_wait_ticks, ticks_now() - start);
}

struct TimedShared {
    host::RwLock& lock;
    explicit TimedShared(host::RwLock& l) : lock(l) { acquire_map<false>(lock); }
    ~TimedShared() { lock.unlock_shared(); }
    TimedShared(const TimedShared&) = delete;
    TimedShared& operator=(const TimedShared&) = delete;
};
struct TimedExclusive {
    host::RwLock& lock;
    explicit TimedExclusive(host::RwLock& l) : lock(l) { acquire_map<true>(lock); }
    ~TimedExclusive() { lock.unlock(); }
    TimedExclusive(const TimedExclusive&) = delete;
    TimedExclusive& operator=(const TimedExclusive&) = delete;
};

namespace vm = host::vm;

bool writable(vm::Protection protect) {
    switch (protect & 0xff) {
    case vm::kReadWrite: case vm::kWriteCopy: case vm::kExecuteReadWrite: case vm::kExecuteWriteCopy:
        return true;
    default:
        return false;
    }
}

vm::Protection read_only_for(vm::Protection protect) {
    const vm::Protection extra = protect & ~0xffu;
    switch (protect & 0xff) {
    case vm::kExecuteReadWrite: case vm::kExecuteWriteCopy: return vm::kExecuteRead | extra;
    default: return vm::kReadOnly | extra;
    }
}

bool known_readonly(std::uint64_t page) {
    if (page >= g.last_ro_begin && page < g.last_ro_end) return true;
    auto it = g.readonly_ranges.upper_bound(page);
    if (it == g.readonly_ranges.begin()) return false;
    --it;
    if (page < it->second) {
        g.last_ro_begin = it->first;
        g.last_ro_end = it->second;
        return true;
    }
    return false;
}

void forget_readonly(std::uint64_t begin, std::uint64_t end) {
    g.last_ro_begin = 0;
    g.last_ro_end = 0;
    auto it = g.readonly_ranges.upper_bound(begin);
    if (it != g.readonly_ranges.begin()) --it;
    while (it != g.readonly_ranges.end() && it->first < end) {
        const auto [rb, re] = *it;
        if (re <= begin) { ++it; continue; }
        it = g.readonly_ranges.erase(it);
        if (rb < begin) g.readonly_ranges.emplace(rb, begin);
        if (re > end) g.readonly_ranges.emplace(end, re);
    }
}

vm::Protection current_protection(std::uint64_t page) {
    vm::RegionInfo info;
    if (!vm::query(reinterpret_cast<const void*>(page), info) || !info.committed()) return 0;
    return info.protect;
}

// Map lock held.
Region* region_at(std::uint64_t host) {
    const std::uint32_t chunk = arena_chunk_of(host);
    if (chunk == ~0u) return nullptr;
    const auto& regions = arena_chunk(chunk).regions;
    auto it = std::upper_bound(regions.begin(), regions.end(), host,
                               [](std::uint64_t h, const Region* r) { return h < reinterpret_cast<std::uint64_t>(r->code); });
    if (it == regions.begin()) return nullptr;
    Region* r = *--it;
    return host - reinterpret_cast<std::uint64_t>(r->code) < r->size ? r : nullptr;
}

// Map lock held exclusively: `r` is installed in its chunk.
void add_to_chunk(Region* r) {
    ArenaChunk& chunk = arena_chunk(r->chunk);
    auto& regions = chunk.regions;
    if (regions.empty() && regions.capacity() < 512) regions.reserve(512);
    const auto before = [](const Region* a, const Region* b) { return a->code < b->code; };
    if (regions.empty() || before(regions.back(), r)) regions.push_back(r);
    else regions.insert(std::upper_bound(regions.begin(), regions.end(), r, before), r);
    ++chunk.live;
    chunk.live_bytes += r->size;
}

ExitInfo* find_exit(Region& r, std::uint32_t rel32_offset, std::uint32_t& index) {
    const auto exits = r.exits();
    auto it = std::lower_bound(exits.begin(), exits.end(), rel32_offset,
                               [](const ExitInfo& e, std::uint32_t off) { return e.rel32_offset < off; });
    if (it == exits.end() || it->rel32_offset != rel32_offset) return nullptr;
    index = static_cast<std::uint32_t>(it - exits.begin());
    return &*it;
}

void restore_exit(Region& r, ExitInfo& e) {
    auto* field = r.code + e.rel32_offset;
    *reinterpret_cast<volatile std::int32_t*>(field) = e.original;
    if (const auto skip = e.skip_offset())
        *reinterpret_cast<volatile std::int32_t*>(r.code + skip) = e.skip_original;
    e.set_linked(false);
}

// Map lock held exclusively. Invariant: an exit has a `pending` reference
// exactly while its region is live and the exit is unlinked; a `links`
// reference exactly while it is linked (always to the map entry of its target).
// An exit with a flag store (skip_offset) links its jmp A past the store when
// the target's entry writes NZCV first, else its jmp B after the store.
void patch_link_uncounted(Region& r, std::uint32_t index, const MapEntry& target) {
    auto& e = r.exits_data[index];
    const void* host = target.host;
    const auto skip = e.skip_offset();
    x64::Assembler::patch_rel32(r.code + (skip && target.flags_dead() ? skip : e.rel32_offset), host);
    e.set_linked(true);
    g.links.add(e.target_pc, {&r, index});
}

void patch_link(Region& r, std::uint32_t index, const MapEntry& target) {
    patch_link_uncounted(r, index, target);
    count(g_counters.links);
}

// Map lock held exclusively: every exit linked to `pc` returns to its
// unlinked tail and waits (pending) for pc's next entry, as an exit the
// dispatcher would relink on first use.
void unlink_target(std::uint64_t pc) {
    if (g.links.empty()) return;
    std::uint64_t unlinked = 0;
    g.links.take(pc, [&](const ExitRef& ref) {
        auto& e = ref.region->exits_data[ref.index];
        if (!e.linked() || e.target_pc != pc) return;
        restore_exit(*ref.region, e);
        ++unlinked;
        if (!ref.region->dead) g.pending.add(pc, ref);
    });
    if (unlinked) count(g_counters.unlinks, unlinked);
}

// Map lock held exclusively: links every pending exit of a live region that
// targets `pc` to `entry` (the entry just installed for pc).
std::uint64_t link_pending_uncounted(std::uint64_t pc, const MapEntry& entry) {
    if (g.pending.empty()) return 0;
    std::uint64_t linked = 0;
    g.pending.take(pc, [&](const ExitRef& ref) {
        const auto& e = ref.region->exits_data[ref.index];
        if (!ref.region->dead && !e.linked() && e.target_pc == pc) {
            patch_link_uncounted(*ref.region, ref.index, entry);
            ++linked;
        }
    });
    return linked;
}

void link_pending(std::uint64_t pc, const MapEntry& entry) {
    if (const std::uint64_t linked = link_pending_uncounted(pc, entry)) count(g_counters.links, linked);
}

void forget_pending(std::uint64_t target, Region* region, std::uint32_t index) {
    g.pending.remove(target, region, index);
}

void forget_link(std::uint64_t target, Region* region, std::uint32_t index) {
    g.links.remove(target, region, index);
}

// Reconstructs the validated array pointers of an on-disk cache record
// directly from its header (layout validated by cachefmt::decode_record).
// Kept local to runtime so cache format sources (and thus cache keys) do not change.
cachefmt::RecordView validated_record_view(const cachefmt::RecordHeader* h) noexcept {
    const auto* const data = reinterpret_cast<const std::uint8_t*>(h);
    std::size_t pos = sizeof(cachefmt::RecordHeader);
    cachefmt::RecordView v{};
    v.header = h;
    v.entries = reinterpret_cast<const cachefmt::DiskEntry*>(data + pos);
    pos += std::size_t{h->n_entries} * sizeof(cachefmt::DiskEntry);
    v.exits = reinterpret_cast<const cachefmt::DiskExit*>(data + pos);
    pos += std::size_t{h->n_exits} * sizeof(cachefmt::DiskExit);
    v.fixups = reinterpret_cast<const cachefmt::DiskFixup*>(data + pos);
    pos += std::size_t{h->n_fixups} * sizeof(cachefmt::DiskFixup);
    v.faults = reinterpret_cast<const cachefmt::DiskFault*>(data + pos);
    pos += std::size_t{h->n_faults} * sizeof(cachefmt::DiskFault);
    v.pins = reinterpret_cast<const cachefmt::DiskPin*>(data + pos);
    pos += std::size_t{h->n_pins} * sizeof(cachefmt::DiskPin);
    v.ranges = reinterpret_cast<const cachefmt::DiskRange*>(data + pos);
    pos += std::size_t{h->n_ranges} * sizeof(cachefmt::DiskRange);
    v.maps = reinterpret_cast<const cachefmt::DiskFaultMap*>(data + pos);
    pos += std::size_t{h->n_maps} * sizeof(cachefmt::DiskFaultMap);
    v.map_regs = reinterpret_cast<const cachefmt::DiskPin*>(data + pos);
    pos += std::size_t{h->n_map_regs} * sizeof(cachefmt::DiskPin);
    v.code = data + pos;
    return v;
}

bool mapped_faults_sorted(const cachefmt::DiskFault* faults, std::uint32_t count) noexcept {
    for (std::uint32_t i = 1; i < count; ++i)
        if (faults[i].host_begin < faults[i - 1].host_begin) return false;
    return true;
}

std::size_t region_entry_count(const Region& r) noexcept {
    return r.mapped ? r.record->n_entries : r.owned->entries.size();
}

template <typename F>
void for_each_entry(const Region& r, F&& f) {
    if (r.mapped) {
        const auto v = validated_record_view(r.record);
        const std::uint64_t base = r.record_base;
        for (std::uint32_t i = 0; i < v.header->n_entries; ++i) f(cachefmt::rebase(v.entries[i], base));
        return;
    }
    for (const auto& e : r.owned->entries) f(e);
}

template <typename F>
void for_each_guest_range(const Region& r, F&& f) {
    if (r.mapped) {
        const auto v = validated_record_view(r.record);
        const std::uint64_t base = r.record_base;
        for (std::uint32_t i = 0; i < v.header->n_ranges; ++i)
            f(base + v.ranges[i].begin_rva, base + v.ranges[i].end_rva);
        return;
    }
    for (const auto& [begin, end] : r.owned->guest_ranges) f(begin, end);
}

template <typename F>
bool any_guest_range(const Region& r, F&& f) {
    if (r.mapped) {
        const auto v = validated_record_view(r.record);
        const std::uint64_t base = r.record_base;
        for (std::uint32_t i = 0; i < v.header->n_ranges; ++i)
            if (f(base + v.ranges[i].begin_rva, base + v.ranges[i].end_rva)) return true;
        return false;
    }
    for (const auto& [begin, end] : r.owned->guest_ranges)
        if (f(begin, end)) return true;
    return false;
}

template <typename F>
void for_each_page(const Region& r, F&& f) {
    for_each_guest_range(r, [&](std::uint64_t begin, std::uint64_t end) {
        if (end <= begin) return;
        const auto last = (end - 1) & ~(kPage - 1);
        for (auto page = begin & ~(kPage - 1);; page += kPage) {
            f(page);
            if (page == last) break;
        }
    });
}

// Stack-backed page list for collect_pages(): avoids TLS, heap allocations,
// std::sort and std::unique on the 99%+ of regions spanning <= 16 guest pages.
struct LocalPages {
    static constexpr std::size_t kInline = 16;
    std::uint64_t buf[kInline];
    std::size_t n = 0;
    std::vector<std::uint64_t> overflow;

    const std::uint64_t* data() const noexcept { return overflow.empty() ? buf : overflow.data(); }
    std::size_t size() const noexcept { return overflow.empty() ? n : overflow.size(); }
    const std::uint64_t* begin() const noexcept { return data(); }
    const std::uint64_t* end() const noexcept { return data() + size(); }
};

// Most regions have sorted ranges, but dependencies can revisit an
// earlier page. Keep exact byte ranges for hashing, aliases and overlap.
void collect_pages(const Region& r, LocalPages& pages) {
    pages.n = 0;
    pages.overflow.clear();
    bool ordered = true;
    for_each_page(r, [&](std::uint64_t page) {
        if (pages.overflow.empty()) {
            if (pages.n != 0) {
                const std::uint64_t back = pages.buf[pages.n - 1];
                if (back == page) return;
                if (back > page || !ordered) {
                    for (std::size_t i = 0; i + 1 < pages.n; ++i)
                        if (pages.buf[i] == page) return;
                    if (back > page) ordered = false;
                }
            }
            if (pages.n < LocalPages::kInline) {
                pages.buf[pages.n++] = page;
                return;
            }
            pages.overflow.assign(pages.buf, pages.buf + pages.n);
        } else {
            const std::uint64_t back = pages.overflow.back();
            if (back == page) return;
            if (back > page) ordered = false;
        }
        pages.overflow.push_back(page);
    });
    if (!ordered && !pages.overflow.empty()) {
        std::sort(pages.overflow.begin(), pages.overflow.end());
        pages.overflow.erase(std::unique(pages.overflow.begin(), pages.overflow.end()), pages.overflow.end());
    }
}

bool overlaps(const Region& r, std::uint64_t begin, std::uint64_t end) {
    return any_guest_range(r, [&](std::uint64_t rb, std::uint64_t re) { return rb < end && begin < re; });
}

// Why a region dies: its guest code changed (or was dropped); reclaim takes
// its chunk back.
enum class Kill { invalidated, evicted };

// Map lock held exclusively. The region's code stays mapped (stale threads,
// fault sites); it just becomes unreachable from the map, the lookup table,
// links and RSBs. Its chunk can be reclaimed once all its regions are dead.
// When `batch_pcs` and `batch_code` are supplied (invalidate_locked), per-thread
// fast_lookup and RSB scrubs are collected and executed in one registry sweep.
void kill_core(Region& r, Kill why, std::vector<std::uint64_t>* batch_pcs,
               std::vector<std::pair<std::uint64_t, std::uint64_t>>* batch_code) {
    if (r.dead) return;
    r.dead = true;
    if (!r.retired) {
        ArenaChunk& chunk = arena_chunk(r.chunk);
        --chunk.live;
        chunk.live_bytes -= r.size;
    }
    for_each_entry(r, [&](const RegionEntry& e) {
        const MapEntry* entry = g.entries.find(e.guest_pc);
        if (entry && entry->region() == &r) {
            if (batch_pcs) {
                lookup_remove_noscrub(e.guest_pc, entry->host);
                batch_pcs->push_back(e.guest_pc);
            } else {
                lookup_remove(e.guest_pc, entry->host);
            }
            g.entries.erase(e.guest_pc);
            unlink_target(e.guest_pc);
        }
    });
    for (std::uint32_t i = 0; i < r.exit_count; ++i) {
        auto& e = r.exits_data[i];
        if (!e.linked()) {
            forget_pending(e.target_pc, &r, i);
            continue;
        }
        forget_link(e.target_pc, &r, i);
        restore_exit(r, e);
    }
    g.pages.remove_region(r, [&](std::uint64_t page) {
        if (why == Kill::invalidated) g.killed_pages.insert(page, 1);
    });
    const auto begin = reinterpret_cast<std::uint64_t>(r.code);
    const auto end = begin + r.size;
    if (batch_code) {
        batch_code->emplace_back(begin, end);
    } else {
        const void* redispatch = g_stubs.rsb_redispatch;
        const std::uint64_t region_seq = r.install_seq;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for_each_thread_state([&](ThreadState& ts) {
            if (region_seq != 0 && ts.guest_inactive_seq.load(std::memory_order_acquire) < region_seq) return;
            GuestContext& ctx = *ts.ctx;
            for (auto& entry : ctx.rsb) {
                const auto host = reinterpret_cast<std::uint64_t>(entry.host_entry);
                if (host >= begin && host < end) entry.host_entry = redispatch;
            }
            if (ctx.hw_rsb_free < kHwRsbEntries)
                for (auto& gpc : ctx.hw_rsb_guest)
                    if (gpc != kHwRsbPoison) gpc = kHwRsbPoison;
        });
    }
    if (why == Kill::evicted) {
        count(g_counters.evicted_regions);
        return;
    }
    count(g_counters.invalidated_regions);
    count(g_counters.arena_dead, r.size);
}

void kill(Region& r, Kill why = Kill::invalidated) { kill_core(r, why, nullptr, nullptr); }

// Map lock held exclusively, after the page's regions that had to die were
// killed. Gives a page fx write-protected its guest protection back, unless
// live regions remain on it: a range that ends inside a page (flush_guest_code)
// keeps the translations outside it, and they stay protected. Restores only if
// the page still has the protection fx gave it, so a protection change made
// by the guest before this call survives.
void restore_page(std::uint64_t page) {
    auto it = g.protected_pages.find(page);
    if (it == g.protected_pages.end()) return;
    if (g.pages.any(page)) {
        count(g_counters.invalidation_pages_kept);
        return;
    }
    const vm::Protection now = current_protection(page);
    if (now != 0 && (now & 0xff) == (read_only_for(it->second) & 0xff))
        vm::protect(reinterpret_cast<void*>(page), kPage, it->second);
    g.protected_pages.erase(it);
    g.protected_count.store(g.protected_pages.size(), std::memory_order_release);
    ++g.protection_changes;
}

// Map lock held exclusively. Returns true if any region died. Regions die if
// their guest bytes overlap [begin, end) (not merely share a page with it).
bool invalidate_locked(std::uint64_t begin, std::uint64_t end, bool restore_protection) {
    thread_local std::vector<Region*> victims;
    thread_local std::vector<std::uint64_t> alias_pages;
    thread_local std::unordered_set<Region*> seen;
    victims.clear();
    alias_pages.clear();
    seen.clear();
    const auto first = begin & ~(kPage - 1);
    // A huge range (a code range unregistered or made writable, a terabyte
    // reservation) visits only the pages that hold regions or protection.
    const bool sparse = end - first > (64u << 20) &&
                        (end - first) / kPage > 4 * (g.pages.pages() + g.protected_pages.size());
    std::vector<std::uint64_t> listed;
    if (sparse) {
        g.pages.for_each_page([&](std::uint64_t page) {
            if (page >= first && page < end) listed.push_back(page);
        });
        if (restore_protection)
            for (const auto& [page, saved] : g.protected_pages)
                if (page >= first && page < end) listed.push_back(page);
        std::sort(listed.begin(), listed.end());
        listed.erase(std::unique(listed.begin(), listed.end()), listed.end());
    }
    const auto for_each_listed = [&](auto&& fn) {
        if (sparse) {
            for (const std::uint64_t page : listed) fn(page);
        } else {
            for (auto page = first; page < end; page += kPage) fn(page);
        }
    };
    for_each_listed([&](std::uint64_t page) {
        g.pages.for_each(page, [&](Region* r) {
            if (overlaps(*r, begin, end) && seen.insert(r).second) victims.push_back(r);
        });
    });
    // Shared guest memory mapped at other addresses too (shared_memory.cpp):
    // a change through one address changes the code at all of them.
    if (end - begin <= (64u << 20) && (g.pages.pages() > 0 || (restore_protection && !g.protected_pages.empty())) &&
        shared_memory_has_alias(begin, end)) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> alias_ranges;
        shared_memory_alias_ranges(begin, end, alias_ranges);
        const std::size_t live_budget = 4 * (g.pages.pages() + g.protected_pages.size());
        for (const auto& [ab, ae] : alias_ranges) {
            if ((ae - ab) / kPage > live_budget) {
                g.pages.for_each_page([&](std::uint64_t page) {
                    if (page < ab || page >= ae) return;
                    g.pages.for_each(page, [&](Region* r) {
                        if (overlaps(*r, ab, ae) && seen.insert(r).second) victims.push_back(r);
                    });
                });
                if (restore_protection) {
                    for (const auto& [page, saved] : g.protected_pages) {
                        (void)saved;
                        if (page >= ab && page < ae) alias_pages.push_back(page);
                    }
                }
            } else {
                for (std::uint64_t alias = ab; alias < ae; alias += kPage) {
                    g.pages.for_each(alias, [&](Region* r) {
                        if (overlaps(*r, alias, alias + kPage) && seen.insert(r).second) victims.push_back(r);
                    });
                    if (restore_protection && !g.protected_pages.empty() && g.protected_pages.count(alias))
                        alias_pages.push_back(alias);
                }
            }
        }
    }
    std::vector<std::uint64_t> batch_pcs;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> batch_code;
    std::uint64_t min_victim_seq = UINT64_MAX;
    if (!victims.empty()) {
        batch_pcs.reserve(victims.size() * 2);
        batch_code.reserve(victims.size());
        for (Region* r : victims) {
            if (r->install_seq < min_victim_seq) min_victim_seq = r->install_seq;
            kill_core(*r, Kill::invalidated, &batch_pcs, &batch_code);
        }
        fast_lookup_scrub_batch(batch_pcs.data(), batch_pcs.size(), min_victim_seq == UINT64_MAX ? 0 : min_victim_seq);
        std::sort(batch_code.begin(), batch_code.end());
    }
    if (!g.readonly_ranges.empty()) forget_readonly(begin & ~(kPage - 1), end);
    if (restore_protection) {
        for_each_listed([](std::uint64_t page) { restore_page(page); });
        for (const std::uint64_t alias : alias_pages) restore_page(alias);
    }
    g.epoch.fetch_add(1, std::memory_order_acq_rel);
    {
        const auto* m = find_guest_module(begin);
        std::int64_t copy_d = 0;
        bool touches_image = (m && begin < m->text_end && end > m->text_begin) || guest_code_copy_delta(begin, copy_d);
        if (!touches_image && end > begin + kPage) {
            const auto* m2 = find_guest_module(end - 1);
            touches_image = (m2 && begin < m2->text_end && end > m2->text_begin) ||
                            guest_code_copy_delta(end - 1, copy_d);
        }
        if (touches_image) bump_image_code_epoch();
    }
    if (!victims.empty()) {
        // Scrub RSBs for all killed regions and interrupt threads in one pass.
        const void* redispatch = g_stubs.rsb_redispatch;
        const std::uint64_t batch_min = batch_code.front().first;
        std::uint64_t batch_max = 0;
        for (const auto& range : batch_code)
            if (range.second > batch_max) batch_max = range.second;
        const std::uint64_t batch_span = batch_max - batch_min;
        const bool single = batch_code.size() == 1;
        const std::uint64_t min_seq = min_victim_seq == UINT64_MAX ? 0 : min_victim_seq;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for_each_thread_state([&](ThreadState& ts) {
            if (min_seq != 0 && ts.guest_inactive_seq.load(std::memory_order_acquire) < min_seq) return;
            GuestContext& ctx = *ts.ctx;
            for (auto& entry : ctx.rsb) {
                const auto host = reinterpret_cast<std::uint64_t>(entry.host_entry);
                if (host - batch_min >= batch_span) continue;
                if (single) {
                    entry.host_entry = redispatch;
                    continue;
                }
                auto it = std::upper_bound(batch_code.begin(), batch_code.end(), host,
                                           [](std::uint64_t a, const auto& range) { return a < range.first; });
                if (it != batch_code.begin() && host < std::prev(it)->second) entry.host_entry = redispatch;
            }
            if (ctx.hw_rsb_free < kHwRsbEntries)
                for (auto& gpc : ctx.hw_rsb_guest)
                    if (gpc != kHwRsbPoison) gpc = kHwRsbPoison;
            if (!ctx.interrupt_pending) ctx.interrupt_pending = 1;
        });
        count(g_counters.invalidation_interrupts);
    }
    return !victims.empty();
}

// TRANSMUTE_FX_MAP_JIT_SMC=1: write-protect explicit-flush (MAP_JIT) pages
// for SMC faults as ordinary code memory (A/B toggle; default: trust explicit
// flush_guest_code / IC IVAU per the Darwin MAP_JIT contract).
bool explicit_flush_skip_protect() noexcept {
    static const bool skip = [] {
        char value[8] = {};
        return !(host::get_env("TRANSMUTE_FX_MAP_JIT_SMC", value, sizeof(value)) > 0 && value[0] == '1');
    }();
    return skip;
}

bool page_explicit_flush(std::uint64_t page) {
    if (!explicit_flush_skip_protect() || !in_explicit_flush_code_memory(page)) return false;
    return !shared_memory_has_alias(page, page + kPage);
}

// Map lock held exclusively. Write-protects one guest page unless fx already
// protects it or it is not writable. True if it was writable by the guest.
bool protect_page(std::uint64_t page) {
    if (known_readonly(page)) return false;
    if (!g.protected_pages.empty() && g.protected_pages.count(page)) return false;
    if (page_explicit_flush(page)) return false;
    vm::RegionInfo info;
    if (!vm::query(reinterpret_cast<const void*>(page), info) || !info.committed()) return false;
    const vm::Protection protect = info.protect;
    if (!writable(protect)) {
        const auto run_begin = info.base;
        const auto run_end = run_begin + info.size;
        forget_readonly(run_begin, run_end);   // keep ranges disjoint
        g.readonly_ranges.emplace(run_begin, run_end);
        g.last_ro_begin = run_begin;
        g.last_ro_end = run_end;
        return false;
    }
    // Update the monotonic envelope and count before vm::protect so any thread
    // observing the lowered host protection sees the page as potentially
    // protected without taking g.map on unrelated pages.
    if (page < g.protected_min.load(std::memory_order_relaxed)) g.protected_min.store(page, std::memory_order_relaxed);
    if (page > g.protected_max.load(std::memory_order_relaxed)) g.protected_max.store(page, std::memory_order_relaxed);
    g.protected_count.store(g.protected_pages.size() + 1, std::memory_order_release);
    vm::Protection old;
    if (vm::protect(reinterpret_cast<void*>(page), kPage, read_only_for(protect), &old)) {
        g.protected_pages.emplace(page, old);
        ++g.protection_changes;
    } else {
        g.protected_count.store(g.protected_pages.size(), std::memory_order_release);
    }
    return true;
}

// Map lock held exclusively. Write-protects writable guest pages the region
// depends on (a page that cannot be protected just loses SMC detection).
// Returns true if a page was writable by the guest until now: a check of its
// contents made before this call (a cached region's guest hash) may be stale.
bool protect_pages(const Region& r, const std::uint64_t* pages, std::size_t page_count) {
    bool newly_protected = false;
    const bool shared = g_shared_aliases.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < page_count; ++i) newly_protected |= protect_page(pages[i]);
    // The same pages mapped elsewhere (shared guest memory): protect them there too.
    if (shared) {
        std::vector<std::uint64_t> aliases;
        for_each_guest_range(r, [&](std::uint64_t begin, std::uint64_t end) {
            if (shared_memory_has_alias(begin, end)) shared_memory_aliases(begin, end, aliases);
        });
        for (const std::uint64_t alias : aliases) newly_protected |= protect_page(alias);
    }
    return newly_protected;
}

// Hash of a region's guest bytes (its guest ranges, which the translator
// names as everything the code depends on); never 0, and 0 if a word cannot
// be read.
std::uint64_t guest_bytes_hash(const Region& r) {
    std::uint64_t h = 0x9E3779B97F4A7C15ull;
    const auto hash_range = [&h](std::uint64_t begin, std::uint64_t end) {
        h = (h ^ begin) * 0xff51afd7ed558ccdull;
        for (std::uint64_t address = begin & ~std::uint64_t{3}; address < end; address += 4) {
            const std::uint32_t word = *reinterpret_cast<const volatile std::uint32_t*>(address);
            h = (h ^ word) * 0xc4ceb9fe1a85ec53ull;
            h ^= h >> 29;
        }
    };
    host::FaultRecord fault{};
    if (r.mapped) {
        const auto v = validated_record_view(r.record);
        const std::uint64_t base = r.record_base;
        const std::uint32_t n = v.header->n_ranges;
        if (!host::call_guarded([&] {
                for (std::uint32_t i = 0; i < n; ++i)
                    hash_range(base + v.ranges[i].begin_rva, base + v.ranges[i].end_rva);
            }, fault)) {
            return 0;
        }
    } else {
        const auto* ranges = r.owned->guest_ranges.begin();
        const std::size_t n = r.owned->guest_ranges.size();
        if (!host::call_guarded([&] {
                for (std::size_t i = 0; i < n; ++i) hash_range(ranges[i].first, ranges[i].second);
            }, fault)) {
            return 0;
        }
    }
    return h | 1;
}

bool verify_reads(const LiveCodeSource& source) {
    const auto& reads = source.reads();
    if (reads.empty()) return true;
    const auto* data = reads.data();
    const std::size_t n = reads.size();
    bool ok = true;
    host::FaultRecord fault{};
    if (!host::call_guarded([data, n, &ok] {
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint32_t now = *reinterpret_cast<const volatile std::uint32_t*>(data[i].first);
                if (now != data[i].second) {
                    ok = false;
                    return;
                }
            }
        }, fault)) {
        return false;
    }
    return ok;
}

// Load/store exclusive class (LDXR/STXR/LDAXR/CAS/CASP, also LDAR/STLR) or
// an LSE atomic memory operation (LDADD/SWP/... ).
bool is_exclusive_or_atomic(std::uint32_t word) {
    return (word & 0x3f000000u) == 0x08000000u || (word & 0x3b200c00u) == 0x38200000u;
}

bool region_is_valid(const TranslatedRegion& r, std::uint64_t pc) {
    if (r.code.empty() || r.code.size() > 0x7fffffffu || r.entries.empty()) return false;
    bool has_pc = false;
    for (const auto& e : r.entries) {
        if (e.offset >= r.code.size()) return false;
        has_pc |= e.guest_pc == pc;
    }
    for (const auto& e : r.exits) {
        if ((e.rel32_offset & 3) != 0 || std::uint64_t{e.rel32_offset} + 4 > r.code.size()) return false;
        if ((e.skip_rel32_offset & 3) != 0 || std::uint64_t{e.skip_rel32_offset} + 4 > r.code.size() ||
            (e.skip_rel32_offset != 0 && e.skip_rel32_offset == e.rel32_offset))
            return false;
        if (e.ic_offset != 0 && ((e.ic_offset & 7) != 0 || std::uint64_t{e.ic_offset} + 8 > r.code.size() ||
                                 e.target_pc != 0 || e.skip_rel32_offset != 0))
            return false;
    }
    for (const auto& f : r.fixups)
        if (std::uint64_t{f.offset} + 8 > r.code.size()) return false;
    if (r.tier == 0 && r.tier_counter != 0 && std::uint64_t{r.tier_counter} + 4 > r.code.size()) return false;
    if (r.tier == 0 && r.tier_counter_slot != 0 &&
        (std::uint64_t{r.tier_counter_slot} + 4 > r.code.size() || (r.tier_counter_slot & 3) != 0)) return false;
    return has_pc;
}

// ---- tiering ------------------------------------------------------------------
// First translations are formed lazily (TranslateOptions::lazy): a region cut
// short (first-tier budget, or call continuations not followed) is tier 0 and
// counts its region-start entries. When the count runs out it exits with
// ExitReason::tier_up and is retranslated as a tier-1 (eager) region, which
// replaces the entries of lower-tier regions it covers (install below).
//
// Knobs (runtime; formation only, so not part of the cache key):
//   TRANSMUTE_FX_TIER_THRESHOLD=<entries>      tier-0 entries before tier-up (4096)
//   TRANSMUTE_FX_TIER_BUDGET=<instructions>    first-tier budget (4096)
//   TRANSMUTE_FX_TIER_SPLIT=1                  first tier stops at call continuations
//   TRANSMUTE_FX_TIER_WINDOW=<fwd>[,<back>]    bytes; synthetic bounds for code
//                                              without .pdata (8192,2048; 0 = none)
//   TRANSMUTE_FX_JIT_CODE_BUDGET=<instructions>  first-tier budget and window for
//   TRANSMUTE_FX_JIT_CODE_WINDOW=<fwd>[,<back>]  registered (JIT) code (as above)
// TRANSMUTE_FX_CORE=notier disables tier-0 formation (translator knob, folded
// into the cache key).
struct TierConfig {
    unsigned threshold = 4096;
    unsigned budget = 4096;
    bool split = false;
    std::uint32_t window_forward = 8192;
    std::uint32_t window_backward = 2048;
    // First tier of registered (non-image) code, e.g. V8's JIT code: much of
    // it runs a few times and is freed (TRANSMUTE_FX_JIT_CODE_BUDGET,
    // TRANSMUTE_FX_JIT_CODE_WINDOW=<fwd>[,<back>], TRANSMUTE_FX_JIT_CODE_SPLIT,
    // TRANSMUTE_FX_JIT_FAST_TIER0).
    unsigned jit_budget = 128;
    unsigned jit_tier_threshold = 256;
    bool jit_split = true;
    bool jit_fast_tier0 = true;
    std::uint32_t jit_window_forward = 1024;
    std::uint32_t jit_window_backward = 256;
};
const TierConfig& tier_config() {
    static const TierConfig c = [] {
        TierConfig t;
        char value[48] = {};
        if (host::get_env("TRANSMUTE_FX_TIER_THRESHOLD", value, sizeof(value)) > 0)
            t.threshold = static_cast<unsigned>(std::clamp<unsigned long>(std::strtoul(value, nullptr, 10), 1, 1u << 30));
        if (host::get_env("TRANSMUTE_FX_TIER_BUDGET", value, sizeof(value)) > 0)
            t.budget = static_cast<unsigned>(std::clamp<unsigned long>(std::strtoul(value, nullptr, 10), 16, 4096));
        if (host::get_env("TRANSMUTE_FX_TIER_SPLIT", value, sizeof(value)) > 0) t.split = value[0] == '1';
        if (host::get_env("TRANSMUTE_FX_TIER_WINDOW", value, sizeof(value)) > 0) {
            char* end = nullptr;
            t.window_forward = static_cast<std::uint32_t>(std::min<unsigned long>(std::strtoul(value, &end, 0), 1u << 24));
            t.window_backward = end && *end == ',' ? static_cast<std::uint32_t>(std::min<unsigned long>(
                                                         std::strtoul(end + 1, nullptr, 0), 1u << 24))
                                                   : t.window_forward / 4;
        }
        if (host::get_env("TRANSMUTE_FX_JIT_CODE_BUDGET", value, sizeof(value)) > 0)
            t.jit_budget = static_cast<unsigned>(std::clamp<unsigned long>(std::strtoul(value, nullptr, 10), 16, 4096));
        if (host::get_env("TRANSMUTE_FX_JIT_TIER_THRESHOLD", value, sizeof(value)) > 0)
            t.jit_tier_threshold = static_cast<unsigned>(std::clamp<unsigned long>(std::strtoul(value, nullptr, 10), 1, 1u << 30));
        if (host::get_env("TRANSMUTE_FX_JIT_CODE_SPLIT", value, sizeof(value)) > 0)
            t.jit_split = value[0] == '1';
        if (host::get_env("TRANSMUTE_FX_JIT_FAST_TIER0", value, sizeof(value)) > 0)
            t.jit_fast_tier0 = value[0] == '1';
        if (host::get_env("TRANSMUTE_FX_JIT_CODE_WINDOW", value, sizeof(value)) > 0) {
            char* end = nullptr;
            t.jit_window_forward = static_cast<std::uint32_t>(std::min<unsigned long>(std::strtoul(value, &end, 0), 1u << 24));
            t.jit_window_backward = end && *end == ',' ? static_cast<std::uint32_t>(std::min<unsigned long>(
                                                             std::strtoul(end + 1, nullptr, 0), 1u << 24))
                                                       : t.jit_window_forward / 4;
        }
        return t;
    }();
    return c;
}

template <typename T>
void advance_meta(std::size_t& offset, std::size_t count) noexcept {
    if (count == 0) return;
    static_assert(alignof(T) <= 16);
    offset = (offset + alignof(T) - 1) & ~(alignof(T) - 1);
    offset += count * sizeof(T);
}

// Disk arrays are relative to the module. Convert each element directly
// into the arena, where it has its final address and representation.
template <class Disk>
struct MappedArray {
    const Disk* data;
    std::uint32_t count;
    std::uint64_t base;

    std::size_t size() const { return count; }
    bool empty() const { return count == 0; }
    auto operator[](std::size_t i) const { return cachefmt::rebase(data[i], base); }
};

struct MappedRegion {
    std::uint64_t guest_start;
    std::span<const std::uint8_t> code;
    MappedArray<cachefmt::DiskEntry> entries;
    MappedArray<cachefmt::DiskExit> exits;
    MappedArray<cachefmt::DiskFixup> fixups;
    MappedArray<cachefmt::DiskFault> faults;
    MappedArray<cachefmt::DiskRange> guest_ranges;
    MappedArray<cachefmt::DiskFaultMap> fault_maps;
    MappedArray<cachefmt::DiskPin> pins, fault_map_regs;
    TranslationStats stats;
    std::uint8_t tier;
    std::uint32_t tier_counter, tier_counter_slot;
    const cachefmt::RecordHeader* record_header;
    std::uint64_t record_base;
    const std::shared_ptr<const void>& owner;
    bool borrow_immutable;

    explicit MappedRegion(const cachefmt::InstallRecord& record)
        : MappedRegion(record.view, *record.view.header, record.base, record.owner) {}

private:
    MappedRegion(const cachefmt::RecordView& v, const cachefmt::RecordHeader& h, std::uint64_t base,
                 const std::shared_ptr<const void>& pin_owner)
        : guest_start(base + h.start_rva), code(v.code, h.code_size),
          entries{v.entries, h.n_entries, base}, exits{v.exits, h.n_exits, base},
          fixups{v.fixups, h.n_fixups, base}, faults{v.faults, h.n_faults, base},
          guest_ranges{v.ranges, h.n_ranges, base}, fault_maps{v.maps, h.n_maps, base},
          pins{v.pins, h.n_pins, base}, fault_map_regs{v.map_regs, h.n_map_regs, base},
          stats{h.guest_instructions, h.interpreted_instructions, h.blocks, h.hot_bytes},
          tier(cachefmt::record_tier0(h) ? 0 : 1), tier_counter(h.tier_counter), tier_counter_slot(h.tier_counter_slot),
          record_header(&h), record_base(base), owner(pin_owner),
          borrow_immutable(pin_owner != nullptr && mapped_faults_sorted(v.faults, h.n_faults)) {}
};

template <typename T, typename Source>
RegionArray<T> place_array(std::uint8_t*& at, const Source& source) noexcept {
    // Arena reclamation skips destructors. Guest ranges (std::pair) can
    // require construction even from a contiguous source on libstdc++.
    static_assert(std::is_trivially_destructible_v<T>);
    static_assert(alignof(T) <= 16);
    const std::size_t n = source.size();
    if (n == 0) return {nullptr, 0};
    auto p = reinterpret_cast<std::uintptr_t>(at);
    p = (p + alignof(T) - 1) & ~(alignof(T) - 1);
    auto* dst = reinterpret_cast<T*>(p);
    const std::size_t bytes = n * sizeof(T);
    if constexpr (std::is_trivially_copyable_v<T> && requires { source.data(); }) {
        std::memcpy(dst, source.data(), bytes);
    } else {
        for (std::size_t i = 0; i < n; ++i) std::construct_at(dst + i, source[i]);
    }
    at = reinterpret_cast<std::uint8_t*>(p + bytes);
    return {dst, static_cast<std::uint32_t>(n)};
}

// An entry owned by a live region of lower tier than `tier` is replaced when
// a region covering it is installed.
bool replaceable(const MapEntry& entry, std::uint8_t tier) noexcept {
    Region* const r = entry.region();
    return r && !r->dead && r->tier < tier;
}

// Keep the arena chunk pinned across preparation and publication, including
// discarded copies, exceptions and a stop in the middle of a preload batch.
struct PreparedRegion {
    CodeBlock block;
    Region* region = nullptr;
    LocalPages pages;
    std::shared_ptr<const void> owner;

    PreparedRegion() = default;
    PreparedRegion(const PreparedRegion&) = delete;
    ~PreparedRegion() { if (block.code) code_release(block); }
};

template <class Input>
void prepare_region(PreparedRegion& prepared, const Input& t, const LiveCodeSource* source) {
    // Copy and relocate outside the map lock. JIT code of registered guest
    // code memory goes into the volatile stream: a guest JIT discards it
    // together, so its chunks empty out without evicting anything.
    // For validated cached records backed by a shared read-only mapping, borrow
    // the six immutable arrays directly from the mapped record instead of
    // copying them into private chunk metadata blocks; only Region + mutable
    // ExitInfo entries are allocated in the chunk metadata block.
    using Range = std::pair<std::uint64_t, std::uint64_t>;
    static_assert(std::is_trivially_destructible_v<Region>);
    static_assert(std::is_trivially_destructible_v<OwnedRegionMeta>);
    static_assert(std::is_trivially_destructible_v<ExitInfo>);
    constexpr bool is_mapped = std::is_same_v<Input, MappedRegion>;
    bool borrow = false;
    if constexpr (is_mapped) borrow = t.borrow_immutable;

    std::size_t meta = sizeof(Region);
    if (!borrow) advance_meta<OwnedRegionMeta>(meta, 1);
    advance_meta<ExitInfo>(meta, t.exits.size());
    if (!borrow) {
        advance_meta<RegionEntry>(meta, t.entries.size());
        advance_meta<FaultSite>(meta, t.faults.size());
        advance_meta<Range>(meta, t.guest_ranges.size());
        advance_meta<FaultMap>(meta, t.fault_maps.size());
        advance_meta<PinnedRegister>(meta, t.pins.size());
        advance_meta<PinnedRegister>(meta, t.fault_map_regs.size());
    }
    const bool counted = t.tier == 0 && t.tier_counter != 0;
    const bool jit = (source || t.tier == 0) && in_non_image_code_memory(t.guest_start);
    const CodeStream stream = source && jit ? CodeStream::volatile_code : CodeStream::stable;
    prepared.block = code_allocate(t.code.size(), meta, counted, stream);
    const CodeBlock& block = prepared.block;
    std::uint8_t* const code = block.code;
    std::memcpy(code, t.code.data(), t.code.size());
    for (std::size_t i = 0; i < t.fixups.size(); ++i) {
        const auto& f = t.fixups[i];
        if (f.kind == FixupKind::guest_address_imm64) std::memcpy(code + f.offset, &f.value, 8);
    }
    std::uint32_t* counter = nullptr;
    if (t.tier == 0 && (counted || t.tier_counter_slot != 0)) {
        // Entry counters move to the chunk's counter page. Loop headers
        // share their aligned embedded slot. RegionEmitter stores the scale
        // in the following padding word, independent of the cached count.
        counter = counted ? block.counter : reinterpret_cast<std::uint32_t*>(code + t.tier_counter_slot);
        std::uint32_t scale = 1;
        if (t.tier_counter_slot && std::uint64_t{t.tier_counter_slot} + 8 <= t.code.size())
            std::memcpy(&scale, code + t.tier_counter_slot + 4, 4);
        const auto threshold = jit ? tier_config().jit_tier_threshold : tier_config().threshold;
        *counter = scale == 16 ? static_cast<std::uint32_t>(std::min<std::uint64_t>(16ull * threshold, 0x7fffffffu))
                               : threshold;
    }
    if (counted) {
        const auto next = reinterpret_cast<std::int64_t>(code + t.tier_counter + 4);
        const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::int64_t>(counter) - next);
        std::memcpy(code + t.tier_counter, &rel, 4);
    }
    // x64 keeps instruction fetch coherent with stores, and bytes of a fresh
    // chunk never executed, so they need no FlushInstructionCache (a no-op
    // system call on x64, ~0.5 us each). A reused chunk did hold code: every
    // thread was suspended and resumed after that code died (reclaim), and
    // the flush is the documented contract for code written over code. The
    // code is published by the map lock release below.
    if (block.reused) vm::flush_instruction_cache(code, t.code.size());

    auto* const meta_base = static_cast<std::uint8_t*>(block.meta);
    auto* at = meta_base + sizeof(Region);
    OwnedRegionMeta* owned_meta = nullptr;
    if (!borrow) {
        auto p = reinterpret_cast<std::uintptr_t>(at);
        p = (p + alignof(OwnedRegionMeta) - 1) & ~(alignof(OwnedRegionMeta) - 1);
        owned_meta = new (reinterpret_cast<void*>(p)) OwnedRegionMeta{};
        at = reinterpret_cast<std::uint8_t*>(p + sizeof(OwnedRegionMeta));
    }
    ExitInfo* exits_data = nullptr;
    const auto exits_n = static_cast<std::uint32_t>(t.exits.size());
    if (exits_n != 0) {
        auto p = reinterpret_cast<std::uintptr_t>(at);
        p = (p + alignof(ExitInfo) - 1) & ~(alignof(ExitInfo) - 1);
        exits_data = reinterpret_cast<ExitInfo*>(p);
        at = reinterpret_cast<std::uint8_t*>(p + std::size_t{exits_n} * sizeof(ExitInfo));
        bool exits_sorted = true;
        std::uint32_t prev_off = 0;
        for (std::uint32_t i = 0; i < exits_n; ++i) {
            const auto& e = t.exits[i];
            assert((e.skip_rel32_offset & 3) == 0 && (e.ic_offset & 7) == 0 && !(e.skip_rel32_offset && e.ic_offset));
            if (i != 0 && e.rel32_offset < prev_off) exits_sorted = false;
            prev_off = e.rel32_offset;
            std::int32_t original;
            std::memcpy(&original, code + e.rel32_offset, 4);
            std::int32_t skip_original = 0;
            if (e.skip_rel32_offset) std::memcpy(&skip_original, code + e.skip_rel32_offset, 4);
            new (&exits_data[i]) ExitInfo{e.target_pc, e.rel32_offset, original, skip_original, UINT32_MAX,
                                          ExitInfo::pack_aux(false, e.skip_rel32_offset, e.ic_offset)};
        }
        if (!exits_sorted) {
            std::sort(exits_data, exits_data + exits_n,
                      [](const ExitInfo& a, const ExitInfo& b) { return a.rel32_offset < b.rel32_offset; });
        }
    }
    if (!borrow) {
        owned_meta->entries = place_array<RegionEntry>(at, t.entries);
        owned_meta->faults = place_array<FaultSite>(at, t.faults);
        if (owned_meta->faults.size() > 1) {
            const auto fault_less = [](const FaultSite& a, const FaultSite& b) { return a.host_begin < b.host_begin; };
            if (!std::is_sorted(owned_meta->faults.begin(), owned_meta->faults.end(), fault_less))
                std::sort(owned_meta->faults.begin(), owned_meta->faults.end(), fault_less);
        }
        owned_meta->guest_ranges = place_array<Range>(at, t.guest_ranges);
        owned_meta->fault_maps = place_array<FaultMap>(at, t.fault_maps);
        owned_meta->pins = place_array<PinnedRegister>(at, t.pins);
        owned_meta->fault_map_regs = place_array<PinnedRegister>(at, t.fault_map_regs);
        owned_meta->guest_hash = 0;
    }
    assert(static_cast<std::size_t>(at - meta_base) == meta);

    const auto code_size = static_cast<std::uint32_t>(t.code.size());
    const auto hot_size = t.stats.hot_bytes != 0 && t.stats.hot_bytes <= code_size ? t.stats.hot_bytes : code_size;
    Region* const region = new (meta_base) Region{};
    region->guest_start = t.guest_start;
    region->code = code;
    region->exits_data = exits_data;
    region->counter = counter;
    region->install_seq = 0;
    if constexpr (is_mapped) {
        if (borrow) {
            assert(validated_record_view(t.record_header).code == t.code.data());
            region->record = t.record_header;
            region->record_base = t.record_base;
            region->mapped = true;
            prepared.owner = t.owner;
        } else {
            region->owned = owned_meta;
            region->mapped = false;
        }
    } else {
        region->owned = owned_meta;
        region->mapped = false;
    }
    region->size = code_size;
    region->hot_size = hot_size;
    region->exit_count = exits_n;
    region->chunk = block.chunk;
    region->page_list_head = UINT32_MAX;
    region->dead = false;
    region->tier = t.tier;
    region->retired = false;

    prepared.region = region;
    collect_pages(*region, prepared.pages);
}

// Exclusive map lock held. Both input representations share the same epoch
// checks, linking and retirement. A cached hash taken before write protection
// must be checked again after protection, even if the epoch did not change.
const void* publish_region_locked(PreparedRegion& prepared, std::uint64_t pc, std::uint64_t epoch,
                                  const LiveCodeSource* source, bool* recheck, bool interrupt_on_replace,
                                  std::uint64_t protections) {
    Region* const region = prepared.region;
    auto* const code = region->code;
    const auto& pages = prepared.pages;
    if (const MapEntry* entry = g.entries.find(pc); entry && !replaceable(*entry, region->tier)) return entry->host;
    if (!is_guest_code(pc)) return nullptr;                                 // unregistered meanwhile
    if (!source && g.epoch.load(std::memory_order_acquire) != epoch) return nullptr;
    // Another installer (including an earlier member of this batch) may
    // have protected a page after our hash. Its prior writes were invisible
    // to the invalidation epoch and protect_pages would now skip the page.
    if (!source && g.protection_changes.load(std::memory_order_relaxed) != protections) {
        if (recheck) *recheck = true;
        return nullptr;
    }
    const bool newly_protected = protect_pages(*region, pages.data(), pages.size());
    const bool registered = source && in_non_image_code_memory(pc);
    bool immutable_clean = source && !registered && !newly_protected && epoch != 0 &&
                           g.epoch.load(std::memory_order_acquire) == epoch;
    if (immutable_clean && any_guest_range(*region, [](std::uint64_t rb, std::uint64_t re) {
            return in_non_image_code_memory(rb) || (re > rb && in_non_image_code_memory(re - 1));
        })) {
        immutable_clean = false;
    }
    if (source && !immutable_clean && !verify_reads(*source)) return nullptr;   // modified meanwhile: retry
    if (registered && !page_explicit_flush(pc & ~(kPage - 1))) {
        assert(!region->mapped);
        region->owned->guest_hash = guest_bytes_hash(*region);
    }
    if (!source && newly_protected) {
        if (recheck) *recheck = true;
        return nullptr;
    }
    if (const auto hook = g_install_hook.load(std::memory_order_relaxed)) hook(pc);
    if (g.killed_pages.size() != 0) {
        for (const auto page : pages) {
            if (!g.killed_pages.find(page)) continue;
            count(g_counters.retranslations);
            break;
        }
    }

    Region* r = region;
    if (r->mapped) {
        assert(prepared.owner != nullptr);
        ArenaChunk& chunk = arena_chunk(r->chunk);
        const void* const raw = prepared.owner.get();
        bool pinned = false;
        for (const auto& existing : chunk.cache_owners) {
            if (existing.get() == raw) {
                pinned = true;
                break;
            }
        }
        if (!pinned) chunk.cache_owners.push_back(std::move(prepared.owner));
    }
    g.entries.ensure_capacity(g.entries.size() + region_entry_count(*r));
    g.pages.reserve_additional(pages.size());
    // All publishers hold g.map exclusively. Readers need the release
    // watermark before any entry is exposed, not a locked increment.
    r->install_seq = g_install_seq.load(std::memory_order_relaxed) + 1;
    g_install_seq.store(r->install_seq, std::memory_order_release);
    add_to_chunk(r);
    const void* result = nullptr;
    struct Replaced {
        std::uint64_t pc;
        const void* old_host;
        const void* host;
        Region* old;
    };
    const bool can_replace = r->tier > 0 && g_counters.tier0_regions.load(std::memory_order_relaxed) != 0;
    std::vector<Replaced> replaced;
    std::uint64_t new_links = 0;
    for_each_entry(*r, [&](const RegionEntry& e) {
        const void* host = code + e.offset;
        auto [entry, inserted] = g.entries.insert(e.guest_pc, MapEntry{host, r, e.flags_dead});
        if (!inserted && can_replace && replaceable(*entry, r->tier)) {
            // A lower tier's entry: future entries come here. Exits linked to
            // the old entry are relinked (unlink, then link_pending below).
            replaced.push_back({e.guest_pc, entry->host, host, entry->region()});
            lookup_remove(e.guest_pc, entry->host);
            *entry = MapEntry{host, r, e.flags_dead};
            unlink_target(e.guest_pc);
            inserted = true;
        }
        if (e.guest_pc == pc) result = entry->host;
        if (!inserted) return;   // first translation of a pc keeps it (same or higher tier)
        lookup_install(e.guest_pc, host);
        new_links += link_pending_uncounted(e.guest_pc, *entry);
    });
    if (!replaced.empty()) {
        // RSB entries that would return into a replaced entry return into its
        // replacement (both are valid; this keeps the old code cold).
        std::uint64_t min_host = UINT64_MAX, max_host = 0;
        std::uint64_t min_pc = UINT64_MAX, max_pc = 0;
        std::uint64_t min_old_seq = UINT64_MAX;
        for (const auto& rp : replaced) {
            const auto h = reinterpret_cast<std::uint64_t>(rp.old_host);
            if (h < min_host) min_host = h;
            if (h > max_host) max_host = h;
            if (rp.pc < min_pc) min_pc = rp.pc;
            if (rp.pc > max_pc) max_pc = rp.pc;
            if (rp.old && rp.old->install_seq < min_old_seq) min_old_seq = rp.old->install_seq;
        }
        const std::uint64_t host_span = max_host - min_host;
        const std::uint64_t pc_span = max_pc - min_pc;
        const std::uint64_t min_seq = min_old_seq == UINT64_MAX ? 0 : min_old_seq;
        ThreadState* const self = current_thread_state();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for_each_thread_state([&](ThreadState& ts) {
            if (min_seq != 0 && ts.guest_inactive_seq.load(std::memory_order_acquire) < min_seq) return;
            GuestContext& ctx = *ts.ctx;
            // Only rewrite software RSB host_entry in-place on the calling thread:
            // mutating another running thread's live RSB slot races with its BL
            // push ({guest_return, host_entry}) and could pair a new return PC with
            // rp.host. Other threads' old tier-0 code remains valid until reclaim
            // suspends all threads and scrubs RSBs safely.
            if (&ts == self) {
                for (auto& slot : ctx.rsb) {
                    const auto h = reinterpret_cast<std::uint64_t>(slot.host_entry);
                    if (h - min_host > host_span) continue;
                    for (const auto& rp : replaced)
                        if (slot.guest_return == rp.pc && slot.host_entry == rp.old_host) {
                            slot.host_entry = rp.host;
                            break;
                        }
                }
            }
            if (ctx.hw_rsb_free < kHwRsbEntries)
                for (auto& gpc : ctx.hw_rsb_guest) {
                    if (gpc - min_pc > pc_span) continue;
                    for (const auto& rp : replaced)
                        if (gpc == rp.pc) { gpc = kHwRsbPoison; break; }
                }
            if (interrupt_on_replace && !ctx.interrupt_pending) ctx.interrupt_pending = 1;
        });
        count(g_counters.tier_replaced_entries, replaced.size());
    }
    if (r->tier == 0) count(g_counters.tier0_regions);
    // A lower-tier region none of whose entries is reachable any more (links
    // into it were moved to the new entries above) is retired: its chunk
    // counts it as dead, so reclaim may take the chunk, evicting it then. It
    // stays live otherwise: on its pages, so a write there still kills it
    // and interrupts threads still inside it.
    for (const auto& rp : replaced) {
        Region* old = rp.old;
        if (old->dead || old->retired) continue;
        bool reachable = false;
        for_each_entry(*old, [&](const RegionEntry& e) {
            if (reachable) return;
            const MapEntry* entry = g.entries.find(e.guest_pc);
            reachable = entry && entry->region() == old;
        });
        if (reachable) continue;
        old->retired = true;
        ArenaChunk& chunk = arena_chunk(old->chunk);
        --chunk.live;
        chunk.live_bytes -= old->size;
        count(g_counters.retired_regions);
    }
    for (const auto page : pages) g.pages.add(page, r);
    // Link exits whose targets already exist; the others link when their
    // target is installed. Inline caches wait for their first target.
    for (std::uint32_t i = 0; i < r->exit_count; ++i) {
        if (r->exits_data[i].ic_offset()) continue;
        const std::uint64_t target = r->exits_data[i].target_pc;
        if (const MapEntry* entry = g.entries.find(target)) {
            patch_link_uncounted(*r, i, *entry);
            ++new_links;
        } else {
            g.pending.add(target, {r, i});
        }
    }
    if (new_links) count(g_counters.links, new_links);
    count(g_counters.regions);
    return result;
}

template <class Input>
const void* install(const Input& t, std::uint64_t pc, std::uint64_t epoch,
                    const LiveCodeSource* source, bool* recheck = nullptr, bool interrupt_on_replace = false,
                    std::uint64_t protections = 0) {
    // Avoid copying a region another installer already published. A normal
    // demand lookup cannot promote a tier-0 entry with another tier-0 copy.
    if (const void* host = lookup_probe(pc)) {
        if (!t.tier || !g_counters.tier0_regions.load(std::memory_order_acquire)) return host;
        // Only a hit needs its tier checked here. A displaced entry is
        // still arbitrated under the publication lock after preparation.
        TimedShared lock(g.map);
        if (const MapEntry* entry = g.entries.find(pc); entry && !replaceable(*entry, t.tier)) return entry->host;
    }
    PreparedRegion prepared;
    prepare_region(prepared, t, source);
    TimedExclusive lock(g.map);
    return publish_region_locked(prepared, pc, epoch, source, recheck, interrupt_on_replace, protections);
}

struct CachedInstall {
    TranslatedRegion& fallback;
    cachefmt::InstallRecord record{};
    std::uint64_t protections = g.protection_changes.load(std::memory_order_acquire);

    bool lookup(std::uint64_t pc, bool tier_up = false) {
        if (!cache_lookup_for_install(pc, record, fallback)) return false;
        // decode_record checks every install bound and try_record checks
        // membership of pc. Only an owning fallback needs validation here.
        if (record.view.header) return !tier_up || !cachefmt::record_tier0(*record.view.header);
        return (!tier_up || fallback.tier >= 1) && region_is_valid(fallback, pc);
    }

    std::size_t size() const { return record.view.header ? record.view.header->code_size : fallback.code.size(); }

    const void* run(std::uint64_t pc, std::uint64_t epoch, bool* recheck, bool interrupt = false) const {
        if (record.view.header) return install(MappedRegion(record), pc, epoch, nullptr, recheck, interrupt, protections);
        return install(fallback, pc, epoch, nullptr, recheck, interrupt, protections);
    }
};

} // namespace

std::uint64_t current_install_seq() noexcept { return g_install_seq.load(std::memory_order_acquire); }

TranslateOptions jit_translate_options() noexcept {
    TranslateOptions topts;
    topts.profile = options().profile;
    // First translations are tier 0 (the cache key ignores these: see TranslateOptions::lazy).
    topts.lazy = true;
    topts.lazy_max_instructions = tier_config().budget;
    topts.lazy_split_calls = tier_config().split;
    topts.tier_threshold = tier_config().threshold;
    topts.window_forward = tier_config().window_forward;
    topts.window_backward = tier_config().window_backward;
    return topts;
}

namespace {
// The first-tier options: registered (non-image) code gets its own
// budget and window (TierConfig::jit_*). Formation only: not in the cache key.
TranslateOptions first_tier_options(bool registered) {
    TranslateOptions topts = jit_translate_options();
    if (registered) {
        topts.lazy_max_instructions = tier_config().jit_budget;
        topts.lazy_split_calls = tier_config().jit_split;
        topts.fast_tier0 = tier_config().jit_fast_tier0;
        topts.tier_threshold = tier_config().jit_tier_threshold;
        topts.window_forward = tier_config().jit_window_forward;
        topts.window_backward = tier_config().jit_window_backward;
    }
    return topts;
}
} // namespace

std::uint64_t invalidation_epoch() noexcept { return g.epoch.load(std::memory_order_acquire); }

namespace {
// Bumped by explicit invalidations (protection changes, unmaps, decommits),
// not by SMC faults or code flushes, which change no page's accessibility.
std::atomic<std::uint64_t> g_access_epoch{0};
// Lock-free monotonic envelope of installed host entries (thunks / kReturnToHostPc).
std::atomic<std::uint64_t> g_host_entry_min{UINT64_MAX};
std::atomic<std::uint64_t> g_host_entry_max{0};
} // namespace

std::uint64_t memory_access_epoch() noexcept { return g_access_epoch.load(std::memory_order_acquire); }

bool has_host_entry(std::uint64_t pc) {
    if (pc < g_host_entry_min.load(std::memory_order_relaxed) ||
        pc > g_host_entry_max.load(std::memory_order_relaxed))
        return false;
    SharedLock lock(g.map);
    const MapEntry* entry = g.entries.find(pc);
    return entry && !entry->region();
}

bool has_entry_or_empty_page(std::uint64_t pc, std::uint64_t& empty_page) {
    if (lookup_probe(pc) != nullptr) return true;
    const std::uint64_t page = pc & ~(kPage - 1);
    if (page == empty_page) return false;
    TimedShared lock(g.map);
    const MapEntry* entry = g.entries.find(pc);
    if (entry) {
        lookup_install(pc, entry->host);
        return true;
    }
    if (!g.pages.any(page)) {
        const auto hmin = g_host_entry_min.load(std::memory_order_relaxed);
        const auto hmax = g_host_entry_max.load(std::memory_order_relaxed);
        if (page + kPage <= hmin || page > hmax) empty_page = page;
    }
    return false;
}

bool with_map_entry(std::uint64_t pc, void (*fn)(const void* host, void* arg), void* arg) {
    TimedShared lock(g.map);
    const MapEntry* entry = g.entries.find(pc);
    if (!entry) return false;
    fn(entry->host, arg);
    return true;
}

const void* find_entry(std::uint64_t pc) {
    if (const void* host = lookup_probe(pc)) return host;
    TimedShared lock(g.map);
    const MapEntry* entry = g.entries.find(pc);
    if (!entry) return nullptr;
    lookup_install(pc, entry->host);
    return entry->host;
}

namespace {
struct TickScope {
    std::atomic<std::uint64_t>& counter;
    std::uint64_t start = ticks_now();
    ~TickScope() { count(counter, ticks_now() - start); }
};
} // namespace

namespace {
// JIT translations of registered (non-image) guest code, kept for reuse (g.translate held).
// V8 writes new code next to code fx translated: the SMC fault kills every
// region on the page, and most of them are needed again with the same bytes.
// A kept region is installed only if the words it was translated from are
// unchanged, verified under write protection like a fresh translation.
using ReadLog = std::vector<std::pair<std::uint64_t, std::uint32_t>>;
struct Reusable {
    TranslatedRegion region;
    ReadLog reads;
};
auto& g_reusable = *new std::unordered_map<std::uint64_t, Reusable>();
// Secondary page index (4 KiB page -> kept region start pcs) so
// apply_reusable_drops visits only regions whose pages intersect the dropped
// ranges instead of scanning all of g_reusable.
auto& g_reusable_by_page = *new std::map<std::uint64_t, std::vector<std::uint64_t>>();
std::size_t g_reusable_bytes = 0;
constexpr std::size_t kReusableLimit = std::size_t{64} << 20;

void reusable_index_add(std::uint64_t pc, const TranslatedRegion& region) {
    std::uint64_t last_page = ~std::uint64_t{0};
    for (const auto& [begin, end] : region.guest_ranges) {
        if (begin >= end) continue;
        for (std::uint64_t page = begin & ~(kPage - 1); page < end; page += kPage) {
            if (page == last_page) continue;
            last_page = page;
            auto& list = g_reusable_by_page[page];
            // keep_reusable removed any old entry, and holds g.translate
            // throughout. Only a repeated range of this PC can duplicate it.
            if (list.empty() || list.back() != pc) list.push_back(pc);
        }
    }
}

void reusable_index_remove(std::uint64_t pc, const TranslatedRegion& region) {
    std::uint64_t last_page = ~std::uint64_t{0};
    for (const auto& [begin, end] : region.guest_ranges) {
        if (begin >= end) continue;
        for (std::uint64_t page = begin & ~(kPage - 1); page < end; page += kPage) {
            if (page == last_page) continue;
            last_page = page;
            auto it = g_reusable_by_page.find(page);
            if (it == g_reusable_by_page.end()) continue;
            auto& list = it->second;
            auto pos = std::find(list.begin(), list.end(), pc);
            if (pos != list.end()) {
                *pos = list.back();
                list.pop_back();
                if (list.empty()) g_reusable_by_page.erase(it);
            }
        }
    }
}

bool same_words(const std::vector<std::pair<std::uint64_t, std::uint32_t>>& reads) {
    if (reads.empty()) return true;
    const auto* data = reads.data();
    const std::size_t n = reads.size();
    bool ok = true;
    host::FaultRecord fault{};
    if (!host::call_guarded([data, n, &ok] {
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint32_t now = *reinterpret_cast<const volatile std::uint32_t*>(data[i].first);
                if (now != data[i].second) {
                    ok = false;
                    return;
                }
            }
        }, fault)) {
        return false;
    }
    return ok;
}

// Reuse is for regions an SMC fault killed. Explicit invalidations
// (protection changes, unmaps, unregistering) drop the kept regions of their
// range, and a host entry installed or removed drops all of them (a region
// translated before it would not stop there). Recorded under a leaf lock and
// applied by translate_and_install under g.translate.
std::mutex g_reusable_drops_mutex;
auto& g_reusable_drops = *new std::vector<std::pair<std::uint64_t, std::uint64_t>>();
bool g_reusable_drop_all = false;
std::atomic<bool> g_reusable_drops_pending{false};
// Lock-free summary of g_reusable so unrelated data-buffer unmaps/aliases do
// not enqueue drops and trigger linear scans of g_reusable on translate.
std::atomic<std::size_t> g_reusable_count{0};
std::atomic<std::uint64_t> g_reusable_min{UINT64_MAX};
std::atomic<std::uint64_t> g_reusable_max{0};

void drop_reusable(std::uint64_t begin, std::uint64_t end, bool all = false) {
    if (!all) {
        if (g_reusable_count.load(std::memory_order_acquire) == 0) return;
        if (end <= g_reusable_min.load(std::memory_order_relaxed) ||
            begin >= g_reusable_max.load(std::memory_order_relaxed))
            return;
    }
    std::lock_guard lock(g_reusable_drops_mutex);
    if (all || g_reusable_drops.size() >= 64) g_reusable_drop_all = true;
    else g_reusable_drops.emplace_back(begin, end);
    g_reusable_drops_pending.store(true, std::memory_order_release);
}

void apply_reusable_drops() {
    if (!g_reusable_drops_pending.load(std::memory_order_acquire)) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> drops;
    bool all;
    {
        std::lock_guard lock(g_reusable_drops_mutex);
        drops.swap(g_reusable_drops);
        all = g_reusable_drop_all;
        g_reusable_drop_all = false;
        g_reusable_drops_pending.store(false, std::memory_order_relaxed);
    }
    if (all) {
        g_reusable.clear();
        g_reusable_by_page.clear();
        g_reusable_bytes = 0;
        g_reusable_count.store(0, std::memory_order_release);
        return;
    }
    thread_local std::vector<std::uint64_t> candidates;
    candidates.clear();
    for (const auto& [begin, end] : drops) {
        if (begin >= end) continue;
        const std::uint64_t first = begin & ~(kPage - 1);
        for (auto it = g_reusable_by_page.lower_bound(first); it != g_reusable_by_page.end() && it->first < end; ++it)
            candidates.insert(candidates.end(), it->second.begin(), it->second.end());
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    for (const std::uint64_t pc : candidates) {
        auto it = g_reusable.find(pc);
        if (it == g_reusable.end()) continue;
        bool hit = false;
        for (const auto& range : it->second.region.guest_ranges)
            for (const auto& drop : drops) hit = hit || (range.first < drop.second && drop.first < range.second);
        if (!hit) continue;
        reusable_index_remove(pc, it->second.region);
        g_reusable_bytes -= std::min(g_reusable_bytes, it->second.region.code.size() + it->second.reads.size() * 16 + 256);
        g_reusable.erase(it);
    }
    g_reusable_count.store(g_reusable.size(), std::memory_order_release);
}

void keep_reusable(std::uint64_t pc, TranslatedRegion& region, ReadLog& reads,
                   std::optional<std::unordered_map<std::uint64_t, Reusable>>& drop_reusable,
                   std::optional<std::map<std::uint64_t, std::vector<std::uint64_t>>>& drop_index) {
    const std::size_t bytes = region.code.size() + reads.size() * 16 + 256;
    if (g_reusable_bytes + bytes > kReusableLimit) {
        drop_reusable.emplace();
        drop_index.emplace();
        drop_reusable->swap(g_reusable);
        drop_index->swap(g_reusable_by_page);
        g_reusable_bytes = 0;
    }
    auto& kept = g_reusable[pc];
    if (!kept.reads.empty()) {
        reusable_index_remove(pc, kept.region);
        g_reusable_bytes -= std::min(g_reusable_bytes, kept.region.code.size() + kept.reads.size() * 16 + 256);
    }
    std::swap(kept.region, region);
    reads.swap(kept.reads);
    reusable_index_add(pc, kept.region);
    g_reusable_bytes += bytes;
    for (const auto& [rb, re] : kept.region.guest_ranges) {
        if (rb < g_reusable_min.load(std::memory_order_relaxed)) g_reusable_min.store(rb, std::memory_order_relaxed);
        if (re > g_reusable_max.load(std::memory_order_relaxed)) g_reusable_max.store(re, std::memory_order_relaxed);
    }
    g_reusable_count.store(g_reusable.size(), std::memory_order_release);
}
} // namespace

namespace {
// A region for the copy at `delta` from its source (register_guest_code_copy)
// is usable only where the copy's guest bytes equal the source's: fills
// `source` with the copy's words over the region's guest ranges (install
// verifies them again under write protection). False if any differs.
bool copy_matches_source(const TranslatedRegion& region, std::int64_t delta, LiveCodeSource& source) {
    thread_local std::vector<std::pair<std::uint64_t, std::uint32_t>> words;
    words.clear();
    const auto d = static_cast<std::uint64_t>(delta);
    for (const auto& [begin, end] : region.guest_ranges) {
        for (std::uint64_t address = begin & ~std::uint64_t{3}; address < end; address += 4) {
            std::uint32_t here, there;
            if (!safe_read32(address, here) || !safe_read32(address - d, there) || here != there) return false;
            words.emplace_back(address, here);
        }
    }
    source.reset();
    source.assign_reads(words);
    return true;
}

// A translation of a copy of image code from the source module's cache.
const void* install_from_copy_source(std::uint64_t pc, std::int64_t delta, LiveCodeSource& source, bool tier1) {
    thread_local TranslatedRegion copied;
    bool hit;
    {
        TickScope t{g_counters.cache_ticks};
        hit = cache_lookup_copy(pc - static_cast<std::uint64_t>(delta), delta, copied) &&
              (!tier1 || copied.tier >= 1) && region_is_valid(copied, pc) && copy_matches_source(copied, delta, source);
    }
    if (!hit) return nullptr;
    TickScope t{g_counters.install_ticks};
    const void* host = install(copied, pc, 0, &source);
    if (host) count(g_counters.copy_cache_hits);
    return host;
}

// The pcs guest threads are translating now (translate_and_install). Another
// thread that needs one of them waits for its installation instead of
// translating the same code again; different pcs translate in parallel.
struct alignas(64) InFlight {
    host::RwLock lock;
    host::CondVar done;
    std::vector<std::uint64_t> pcs;
    std::uint32_t waiters{0};
};
// Keep unrelated translations and their wait queues independent. Hash the
// whole PC so functions with the same alignment don't all use the same lock.
constexpr unsigned kClaimBits = 5;
InFlight* const g_in_flight = new InFlight[1u << kClaimBits];

struct InFlightClaim {
    explicit InFlightClaim(std::uint64_t pc)
        : pc_(pc), shard_(g_in_flight[((pc >> 2) * 0x9E3779B97F4A7C15ull) >> (64 - kClaimBits)]) {
        ExclusiveLock lock(shard_.lock);
        auto& pcs = shard_.pcs;
        while (std::find(pcs.begin(), pcs.end(), pc) != pcs.end()) {
            count(g_counters.translation_waits);
            ++shard_.waiters;
            shard_.done.wait_for(shard_.lock, host::kWaitForever);
            --shard_.waiters;
        }
        pcs.push_back(pc);
    }
    ~InFlightClaim() {
        bool wake = false;
        {
            ExclusiveLock lock(shard_.lock);
            auto& pcs = shard_.pcs;
            const auto it = std::find(pcs.begin(), pcs.end(), pc_);
            if (it != pcs.end()) {
                *it = pcs.back();
                pcs.pop_back();
            }
            wake = shard_.waiters != 0;
        }
        if (wake) shard_.done.notify_all();
    }
    InFlightClaim(const InFlightClaim&) = delete;
    InFlightClaim& operator=(const InFlightClaim&) = delete;

private:
    std::uint64_t pc_;
    InFlight& shard_;
};

// Persists a JIT translation: in its module's cache, or in the source
// module's cache for a copy whose guest bytes equal the source's.
void store_translation(const TranslatedRegion& region, bool copy, std::int64_t delta) {
    if (!copy) {
        cache_store(region);
        return;
    }
    thread_local LiveCodeSource check;
    if (copy_matches_source(region, delta, check)) cache_store_copy(region, delta);
}
bool preload_following(std::uint64_t base, std::uint64_t pc);
} // namespace

const void* translate_and_install(std::uint64_t pc) {
    // A collision in the direct-mapped lookup is not a translation. Resolve
    // it under just the shared map lock. If a translation completed between
    // the miss and our claim, check again (even if its slot was displaced).
    const auto seq = current_install_seq();
    if (const void* host = find_entry(pc)) return host;
    TickScope total{g_counters.translate_ticks};
    // Cache lookups, translations and installs of different pcs run in
    // parallel (install arbitrates under the map lock, as for the preloader);
    // g.translate guards only g_reusable here.
    InFlightClaim claim(pc);
    if (seq != current_install_seq())
        if (const void* host = find_entry(pc)) return host;
    const bool cache = options().enable_translation_cache;
    bool try_cache = cache;
    unsigned cache_attempts = 0;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        if (attempt) {
            if (const void* host = find_entry(pc)) return host;
            count(g_counters.translation_retries);
        }
        thread_local TranslatedRegion region;
        if (try_cache) {
            // One attempt (two if the first one had to write-protect a page):
            // a failed cached install falls back to the JIT.
            try_cache = false;
            ++cache_attempts;
            const auto epoch = g.epoch.load(std::memory_order_acquire);
            CachedInstall cached{region};
            bool hit;
            {
                TickScope t{g_counters.cache_ticks};
                hit = cached.lookup(pc);
            }
            if (hit) {
                count(g_counters.cache_hits);
                TickScope t{g_counters.install_ticks};
                bool recheck = false;
                if (const void* host = cached.run(pc, epoch, &recheck)) {
                    if (!cached.record.view.header || t_preloader || !preload_following(cached.record.base, pc))
                        return host;
                    // Speculation may have waited for reclaim or installed
                    // an overlapping higher tier. Resolve the demand PC again.
                    if (const void* current = find_entry(pc)) return current;
                    continue;
                }
                if (recheck && cache_attempts == 1) try_cache = true;
                continue;
            }
        }
        // Reused per thread: no allocations for the source's read log or the
        // region's vectors once warm.
        thread_local LiveCodeSource source;
        const bool registered = in_non_image_code_memory(pc);
        // A JIT appending code past the last kept range can't reuse it.
        // Avoid serializing these first translations on g.translate twice.
        if (registered && attempt == 0 && g_reusable_count.load(std::memory_order_acquire) != 0 &&
            (g_reusable_drops_pending.load(std::memory_order_acquire) ||
             (pc >= g_reusable_min.load(std::memory_order_relaxed) && pc < g_reusable_max.load(std::memory_order_relaxed)))) {
            std::lock_guard reusable(g.translate);
            apply_reusable_drops();
            if (auto it = g_reusable.find(pc); it != g_reusable.end() && same_words(it->second.reads)) {
                source.reset();
                source.assign_reads(it->second.reads);
                TickScope t{g_counters.install_ticks};
                if (const void* host = install(it->second.region, pc, 0, &source)) {
                    count(g_counters.jit_reuses);
                    return host;
                }
            }
        }
        std::int64_t copy_delta = 0;
        const bool copy = registered && cache && guest_code_copy_delta(pc, copy_delta);
        if (copy && attempt == 0)
            if (const void* host = install_from_copy_source(pc, copy_delta, source, false)) return host;
        source.reset();
        const auto start_epoch = g.epoch.load(std::memory_order_acquire);
        std::uint32_t word;
        if (!source.read(pc, word)) return nullptr;
        try {
            TickScope t{g_counters.jit_ticks};
            translate_region(pc, source, first_tier_options(registered), region);
        } catch (const std::runtime_error&) {
            return nullptr;
        }
        if (!region_is_valid(region, pc)) {
            std::fprintf(stderr, "fx runtime: translate_region(0x%llx) returned an invalid region\n",
                         static_cast<unsigned long long>(pc));
            fatal("fx runtime: invalid translated region");
        }
        count(g_counters.translations);
        count(g_counters.jit_guest_instructions, region.stats.guest_instructions);
        if (registered) count(g_counters.registered_code_translations);
        if (copy) count(g_counters.copy_translations);
        const void* installed;
        {
            TickScope t{g_counters.install_ticks};
            installed = install(region, pc, start_epoch, &source);
        }
        if (installed) {
            if (cache) store_translation(region, copy, copy_delta);
            // Only SMC write-protected pages need g_reusable (a store to an
            // unrelated byte on the same page kills unchanged neighbors).
            // Explicit-flush (MAP_JIT) pages only invalidate the exact flushed
            // byte range, so deep-copying every JIT region hurts compile time.
            if (registered && !page_explicit_flush(pc & ~(kPage - 1))) {
                // LiveCodeSource reserves at least 256 reads (4 KiB). A
                // tiny region shouldn't retain a whole scratch allocation
                // and force a new one on the next translation. Compact it
                // before taking g.translate, and still move long logs.
                ReadLog reads;
                if (source.reads().size() < source.reads().capacity() / 4) reads = source.reads();
                else source.swap_reads(reads);
                std::optional<std::unordered_map<std::uint64_t, Reusable>> drop_reusable;
                std::optional<std::map<std::uint64_t, std::vector<std::uint64_t>>> drop_index;
                {
                    std::lock_guard reusable(g.translate);
                    keep_reusable(pc, region, reads, drop_reusable, drop_index);
                }
            }
            return installed;
        }
    }
    // The guest keeps rewriting this code while we translate it: execute the
    // instruction in the interpreter instead (ctx->pc == pc on this path) --
    // except exclusives and LSE atomics, whose monitor/atomicity the
    // interpreter cannot provide against translated code: keep translating.
    std::uint32_t word = 0;
    if (safe_read32(pc, word) && is_exclusive_or_atomic(word)) {
        for (;;) {
            host::yield_thread();
            if (const void* host = find_entry(pc)) return host;
            LiveCodeSource source;
            if (!source.read(pc, word)) return nullptr;
            TranslatedRegion region;
            try {
                region = translate_region(pc, source, first_tier_options(in_non_image_code_memory(pc)));
            } catch (const std::runtime_error&) {
                return nullptr;
            }
            count(g_counters.translations);
            if (region_is_valid(region, pc))
                if (const void* host = install(region, pc, 0, &source)) return host;
        }
    }
    return g_stubs.interpret_pc;
}

namespace {
std::atomic<bool> g_tier_up_stop{false};

void tier_up_sync(std::uint64_t pc, bool from_loop, std::uint64_t install_seq = 0) {
    if (install_seq && g_tier_up_stop.load(std::memory_order_acquire)) return;
    TickScope total{g_counters.translate_ticks};
    InFlightClaim claim(pc);
    const auto pending = [&] {
        SharedLock lock(g.map);
        const MapEntry* entry = g.entries.find(pc);
        return entry && replaceable(*entry, 1) && (!install_seq || entry->region()->install_seq == install_seq);
    };
    if (!pending()) return;   // another thread tiered it up (or it was invalidated)
    TranslateOptions topts = jit_translate_options();
    topts.lazy = false;
    topts.fast_tier0 = false;
    const bool cache = options().enable_translation_cache;
    if (cache) {
        // A tier-1 record from an earlier run (or a tier-1 region covering pc).
        thread_local TranslatedRegion fallback;
        CachedInstall cached{fallback};
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            const auto epoch = g.epoch.load(std::memory_order_acquire);
            bool hit;
            {
                TickScope t{g_counters.cache_ticks};
                hit = cached.lookup(pc, true);
            }
            if (!hit) break;
            count(g_counters.cache_hits);
            bool recheck = false;
            {
                TickScope t{g_counters.install_ticks};
                cached.run(pc, epoch, &recheck, from_loop);
            }
            if (!pending()) {
                count(g_counters.tier_ups);
                count(g_counters.tier_up_cached);
                return;
            }
            if (!recheck) break;
        }
    }
    std::int64_t copy_delta = 0;
    const bool copy = cache && in_registered_code_memory(pc) && guest_code_copy_delta(pc, copy_delta);
    if (copy) {
        thread_local LiveCodeSource copy_source;
        install_from_copy_source(pc, copy_delta, copy_source, true);
        if (!pending()) {
            count(g_counters.tier_ups);
            count(g_counters.tier_up_cached);
            return;
        }
    }
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        if (install_seq && g_tier_up_stop.load(std::memory_order_acquire)) return;
        if (attempt && !pending()) return;
        thread_local LiveCodeSource source;
        source.reset();
        source.host_entries_only = true;
        const auto start_epoch = g.epoch.load(std::memory_order_acquire);
        thread_local TranslatedRegion region;
        try {
            TickScope t{g_counters.jit_ticks};
            TickScope u{g_counters.tier_up_ticks};
            translate_region(pc, source, topts, region);
        } catch (const std::runtime_error&) {
            return;
        }
        if (install_seq && g_tier_up_stop.load(std::memory_order_acquire)) return;
        if (!region_is_valid(region, pc)) {
            std::fprintf(stderr, "fx runtime: translate_region(0x%llx) returned an invalid region\n",
                         static_cast<unsigned long long>(pc));
            fatal("fx runtime: invalid translated region");
        }
        count(g_counters.translations);
        count(g_counters.jit_guest_instructions, region.stats.guest_instructions);
        count(g_counters.tier_up_instructions, region.stats.guest_instructions);
        {
            TickScope t{g_counters.install_ticks};
            install(region, pc, start_epoch, &source, nullptr, from_loop);
        }
        if (!pending()) {
            count(g_counters.tier_ups);
            if (cache && !(install_seq && g_tier_up_stop.load(std::memory_order_acquire)))
                store_translation(region, copy, copy_delta);
            return;
        }
    }
}

struct TierUpRequest {
    std::uint64_t pc, install_seq;
    bool from_loop;
};

struct AsyncTierUp {
    host::RwLock lock;
    host::CondVar wake;
    std::deque<TierUpRequest> queue;
    std::unordered_set<std::uint64_t> queued;   // install sequences, including work in progress
    unsigned started_threads = 0;
    unsigned busy = 0;
    bool stopping = false;
};
AsyncTierUp& g_tier_up = *new AsyncTierUp();
constexpr std::size_t kAsyncTierUpMaxQueue = 2048;
constexpr std::uint32_t kTierUpRetry = 256;

// g.map protects both the identity and the lifetime of the counter slot.
void set_tier_counter(Region& region, std::uint32_t value) {
    if (region.counter) std::atomic_ref<std::uint32_t>(*region.counter).store(value, std::memory_order_relaxed);
}

void rearm_tier_up(const TierUpRequest& request) {
    const MapEntry* entry = g.entries.find(request.pc);
    if (entry && replaceable(*entry, 1) && entry->region()->install_seq == request.install_seq)
        set_tier_counter(*entry->region(), kTierUpRetry);
}

// Return true if the caller reserved a worker and must start it outside both locks.
bool queue_tier_up(AsyncTierUp& state, std::uint64_t pc, bool from_loop, unsigned workers, std::size_t capacity) {
    SharedLock map_lock(g.map);
    const MapEntry* entry = g.entries.find(pc);
    if (!entry || !replaceable(*entry, 1)) return false;
    auto& region = *entry->region();
    ExclusiveLock lock(state.lock);
    if (state.queued.contains(region.install_seq)) return false;
    if (state.stopping || state.queue.size() >= capacity) {
        set_tier_counter(region, kTierUpRetry);
        return false;
    }
    state.queue.push_back({pc, region.install_seq, from_loop});
    state.queued.insert(region.install_seq);
    set_tier_counter(region, 0x7fff'ffffu);
    state.wake.notify_one();
    if (state.started_threads >= workers || state.started_threads >= state.queue.size()) return false;
    ++state.started_threads;
    return true;
}

void tier_up_worker_failed(AsyncTierUp& state) {
    SharedLock map_lock(g.map);
    ExclusiveLock lock(state.lock);
    if (--state.started_threads != 0) return;   // another worker can drain the queue
    for (const auto& request : state.queue) rearm_tier_up(request);
    state.queue.clear();
    state.queued.clear();
}

unsigned async_tier_up_threads() noexcept {
    static const unsigned threads = [] {
        char value[16] = {};
        if (host::get_env("TRANSMUTE_FX_ASYNC_TIER_UP", value, sizeof(value)) > 0) {
            const auto n = std::strtoul(value, nullptr, 10);
            return static_cast<unsigned>(std::min<unsigned long>(n, 4));
        }
        if (!options().async_tier_up) return 0u;
        const unsigned hw = std::thread::hardware_concurrency();
        return hw >= 8 ? 2u : 1u;
    }();
    return threads;
}

std::uint32_t tier_up_worker_main(void*) {
    t_preloader = true;   // yield g.map when a guest thread spins
    profiler_note_background_thread();
    for (;;) {
        TierUpRequest request{};
        {
            ExclusiveLock lock(g_tier_up.lock);
            while (!g_tier_up.stopping && g_tier_up.queue.empty()) g_tier_up.wake.wait_for(g_tier_up.lock, 0xffffffffu);
            if (g_tier_up.stopping) break;
            request = g_tier_up.queue.front();
            g_tier_up.queue.pop_front();
            ++g_tier_up.busy;
        }
        if (!g_tier_up_stop.load(std::memory_order_acquire))
            tier_up_sync(request.pc, request.from_loop, request.install_seq);
        {
            SharedLock map_lock(g.map);
            ExclusiveLock lock(g_tier_up.lock);
            g_tier_up.queued.erase(request.install_seq);
            rearm_tier_up(request);   // only if translation failed and the original tier 0 is still live
            --g_tier_up.busy;
            if (g_tier_up.stopping && g_tier_up.busy == 0) g_tier_up.wake.notify_all();
        }
    }
    return 0;
}
} // namespace

bool tier_up_stop(unsigned wait_ms) {
    g_tier_up_stop.store(true, std::memory_order_seq_cst);
    if (wait_ms == 0) {
        if (!g_tier_up.lock.try_lock()) return false;
    } else {
        g_tier_up.lock.lock();
    }
    const bool active = g_tier_up.started_threads != 0 || !g_tier_up.queue.empty() || g_tier_up.busy != 0;
    g_tier_up.stopping = true;
    if (active) {
        g_tier_up.queue.clear();
        g_tier_up.queued.clear();
        g_tier_up.wake.notify_all();
    }
    if (wait_ms != 0 && g_tier_up.busy != 0) {
        const std::uint64_t deadline = host::monotonic_ms() + wait_ms;
        while (g_tier_up.busy != 0 && host::monotonic_ms() < deadline) g_tier_up.wake.wait_for(g_tier_up.lock, 10);
    }
    const bool idle = g_tier_up.busy == 0;
    g_tier_up.lock.unlock();
    return idle;
}

void tier_up(std::uint64_t pc, bool from_loop) {
    const unsigned workers = async_tier_up_threads();
    if (workers == 0 || g_tier_up_stop.load(std::memory_order_acquire)) {
        tier_up_sync(pc, from_loop);
        return;
    }
    if (!queue_tier_up(g_tier_up, pc, from_loop, workers, kAsyncTierUpMaxQueue)) return;
    if (host::ThreadHandle h = host::create_thread(tier_up_worker_main, nullptr, 512 * 1024,
                                                   host::kThreadStackReservation, nullptr)) {
        host::close_thread(h);
    } else {
        tier_up_worker_failed(g_tier_up);
    }
}

// Exercise admission and failed startup without racing the process-wide workers.
void tier_up_rejection_for_tests(std::uint64_t pc, std::size_t capacity, void (*after_admission)(std::uint64_t)) {
    AsyncTierUp state;
    if (queue_tier_up(state, pc, false, 1, capacity)) {
        if (after_admission) after_admission(pc);
        tier_up_worker_failed(state);
    }
}

// ---- preloading ---------------------------------------------------------------
// Once a module's main cache file is open (cache_set_module_ready_handler),
// background threads install its cached regions ahead of the guest, so guest
// threads find them in the lookup table, already linked, instead of decoding
// and installing them on their own critical path. Preloaded regions are
// installed exactly like cached regions found on a miss (validated by the
// cache, epoch-checked against invalidation); a region the guest never runs
// costs only arena space.
//
// Order: records are stored in first-execution order. Work is handed out in
// chunks, round robin over the loaded modules (earlier-loaded first), so the
// start of every module comes early. When a guest thread still has to
// install a cached region itself, it can install the next few records too.
// It leaves a hint for the worker to resume further ahead. Any skipped
// records remain queued.
namespace {

struct PreloadRange {
    std::uint64_t begin, end;   // cache cursors [begin, end)
};
struct PreloadModule {
    std::uint64_t base = 0;
    std::uint64_t sequence = 0;
    std::vector<PreloadRange> ranges;   // not yet handed out; back() goes next
    unsigned chunks = 0;                // chunks handed out (round robin)
};
struct Preload {
    host::RwLock lock;
    host::CondVar wake;
    std::vector<PreloadModule> modules;
    unsigned threads = 0;            // started
    unsigned busy = 0;               // threads working on a chunk
    unsigned max_threads = 0;        // 0 = disabled
    bool stopping = false;
};
Preload& g_preload = *new Preload();
std::atomic<bool> g_preload_stop{false};
std::atomic<std::uint64_t> g_preload_hint{0};   // suggested next start for the worker
std::atomic<std::uint64_t> g_preload_bytes{0};
constexpr std::size_t kPreloadChunk = 32;
std::atomic<bool> g_preload_active{false};

// TRANSMUTE_FX_PRELOAD_MB=<n>: caps total arena code bytes installed by the
// background preloader (0 = unbounded, the default).
std::uint64_t preload_budget_bytes() noexcept {
    static const std::uint64_t limit = []() -> std::uint64_t {
        char value[32] = {};
        if (host::get_env("TRANSMUTE_FX_PRELOAD_MB", value, sizeof(value)) <= 0) return 0;
        const auto mb = std::strtoull(value, nullptr, 10);
        return mb << 20;
    }();
    return limit;
}

bool preload_budget_reached() noexcept {
    const auto limit = preload_budget_bytes();
    return limit != 0 && g_preload_bytes.load(std::memory_order_relaxed) >= limit;
}

// g_preload.lock held. Splits the range of `m` holding `cursor` so that the
// part from `cursor` is handed out next. False if no range holds it.
bool prefer_cursor_locked(PreloadModule& m, std::uint64_t cursor) {
    for (std::size_t i = m.ranges.size(); i-- > 0;) {
        PreloadRange r = m.ranges[i];
        if (cursor < r.begin || cursor >= r.end) continue;
        m.ranges.erase(m.ranges.begin() + static_cast<std::ptrdiff_t>(i));
        if (r.begin < cursor) m.ranges.push_back({r.begin, cursor});
        m.ranges.push_back({cursor, r.end});
        return true;
    }
    return false;
}

// A batch only shares the publication lock. Cache reads, allocation (which
// may wait for reclaim), relocation and page collection stay outside it.
// Bound both the time before the first result and the number of pinned
// chunks. A waiting guest gets a chance between any two publications.
constexpr std::size_t kPublishBatch = 16;
void preload_entries(const std::uint64_t* pcs, TranslatedRegion& region, std::size_t& found) {
    const auto budget = preload_budget_bytes();
    std::size_t width = budget ? 1 : kPublishBatch;
    std::size_t retry = found;
    for (std::size_t i = 0; i < found;) {
        PreparedRegion batch[kPublishBatch];
        std::size_t indices[kPublishBatch];
        std::size_t n = 0, bytes = 0;
        const auto epoch = g.epoch.load(std::memory_order_acquire);
        const auto protections = g.protection_changes.load(std::memory_order_acquire);
        for (; i < found && n < width && bytes < 64 * 1024; ++i) {
            if (g_preload_stop.load(std::memory_order_relaxed) || preload_budget_reached()) {
                found = 0;
                return;
            }
            if (lookup_probe(pcs[i])) continue;
            CachedInstall cached{region};
            if (!cached.lookup(pcs[i]) || lookup_probe(pcs[i])) continue;
            if (cached.record.view.header) prepare_region(batch[n], MappedRegion(cached.record), nullptr);
            else prepare_region(batch[n], region, nullptr);
            indices[n++] = i;
            bytes += cached.size();
        }
        std::size_t installed = 0;
        for (std::size_t j = 0; j < n;) {
            TimedExclusive lock(g.map);
            do {
                if (g_preload_stop.load(std::memory_order_relaxed) || preload_budget_reached()) {
                    found = 0;
                    break;
                }
                bool recheck = false;
                const auto pc = pcs[indices[j]];
                if (publish_region_locked(batch[j], pc, epoch, nullptr, &recheck, false, protections) &&
                    batch[j].region->install_seq) {
                    if (budget) g_preload_bytes.fetch_add(batch[j].region->size, std::memory_order_relaxed);
                    ++installed;
                }
                if (recheck) {
                    // Re-read the tail individually. Bound retries even
                    // when the OS keeps rejecting a protection change.
                    width = 1;
                    if (indices[j] != retry) i = retry = indices[j];
                    j = n;
                    break;
                }
                ++j;
            } while (j < n && !g_guest_spinning.load(std::memory_order_relaxed));
            if (!found) break;
        }
        if (installed) count(g_counters.preloaded, installed);
    }
}

// While the worker is catching up, bring in a small run of consecutive
// first-use records on the guest. The demand install is already complete.
bool preload_following(std::uint64_t base, std::uint64_t pc) {
    if (!g_preload_active.load(std::memory_order_relaxed) || g_preload_stop.load(std::memory_order_relaxed))
        return false;
    if (preload_budget_bytes()) {
        preload_hint(pc);
        return false;
    }
    try {
        auto cursor = cache_region_cursor(pc);
        if (cursor == kCacheCursorEnd) return false;
        std::uint64_t pcs[kPreloadChunk + 1];
        const auto n = cache_region_starts(base, cursor, kCacheCursorEnd, pcs, std::size(pcs));
        if (n <= 1 || pcs[0] != pc || lookup_probe(pcs[1])) return false;
        // Leave the worker a full chunk of lead time. A hint immediately
        // after our batch tends to race the guest's very next miss.
        if (n == std::size(pcs)) preload_hint(pcs[kPreloadChunk]);
        std::size_t following = std::min(n - 1, kPublishBatch);
        thread_local TranslatedRegion scratch;
        preload_entries(pcs + 1, scratch, following);
    } catch (const std::exception&) {
        // Speculative. The demand lookup will report any necessary failure.
    }
    return true;
}

std::uint32_t preload_main(void*);

// The caller reserved a slot under g_preload.lock. Never wait for a new
// thread: module_ready can run under the host loader lock.
void launch_preloader() {
    if (host::ThreadHandle thread = host::create_thread(preload_main, nullptr, 256 * 1024,
                                                       host::kThreadStackReservation, nullptr)) {
        host::close_thread(thread);
    } else {
        ExclusiveLock lock(g_preload.lock);
        --g_preload.threads;
    }
}

std::uint32_t preload_main(void*) {
    t_preloader = true;
    profiler_note_background_thread();
    // Normal QoS until the queue first drains: during startup the guest
    // consumes cached regions faster than EcoQoS preloaders (efficiency
    // cores, low clocks) install them, and a preloader preempted inside the
    // map lock stalls the guest threads that wait for it.
    bool background = false;
    TranslatedRegion region;   // scratch for worker-owned AOT records
    for (;;) {
        // Resolve a hint outside the queue lock (it reads cache state).
        std::uint64_t hint_base = 0, hint_cursor = kCacheCursorEnd;
        if (const std::uint64_t hint = g_preload_hint.exchange(0, std::memory_order_relaxed)) {
            if (const GuestModule* module = find_guest_module(hint)) {
                hint_base = module->base;
                hint_cursor = cache_region_cursor(hint);
            }
        }
        std::uint64_t base = 0, sequence = 0;
        bool share_tail = false;
        PreloadRange job{};
        {
            ExclusiveLock lock(g_preload.lock);
            for (;;) {
                if (g_preload.stopping) return 0;
                PreloadModule* pick = nullptr;
                if (hint_cursor != kCacheCursorEnd) {
                    for (auto& m : g_preload.modules)
                        if (m.base == hint_base && prefer_cursor_locked(m, hint_cursor)) pick = &m;
                    hint_cursor = kCacheCursorEnd;
                }
                if (!pick) {
                    for (auto& m : g_preload.modules) {
                        if (m.ranges.empty()) continue;
                        if (!pick || m.chunks < pick->chunks || (m.chunks == pick->chunks && m.sequence < pick->sequence))
                            pick = &m;
                    }
                }
                if (pick) {
                    base = pick->base;
                    sequence = pick->sequence;
                    job = pick->ranges.back();
                    pick->ranges.pop_back();
                    ++pick->chunks;
                    // Give small images and the initial burst of DLLs a
                    // chance to finish without starting an extra thread.
                    share_tail = pick->chunks > 8 && g_preload.max_threads > 1 &&
                                 g_preload.modules.size() == 1;
                    ++g_preload.busy;
                    break;
                }
                // Nothing queued: the startup burst is over. From now on this
                // thread leaves performance cores to the guest (background QoS).
                if (!background && !g_preload.busy) {
                    background = true;
                    set_background_thread_qos(host::current_thread());
                }
                g_preload.wake.wait_for(g_preload.lock, host::kWaitForever);
            }
        }
        std::uint64_t cursor = job.begin;
        std::size_t found = 0;
        const std::uint64_t chunk_start = ticks_now();
        try {
            std::uint64_t pcs[kPreloadChunk];
            found = cache_region_starts(base, cursor, job.end, pcs, kPreloadChunk);
            // A single large image used to have just one worker: its tail
            // wasn't queued until all 32 installs finished. Hand the next
            // range to a peer while this chunk is being prepared. Keep
            // budgeted preloads serial within the module.
            if (share_tail && found == kPreloadChunk && cursor < job.end && !preload_budget_bytes()) {
                bool start = false, notify = false;
                {
                    ExclusiveLock lock(g_preload.lock);
                    if (g_preload.modules.size() == 1) {
                        auto& m = g_preload.modules.front();
                        if (m.base == base && m.sequence == sequence) {
                            m.ranges.push_back({cursor, job.end});
                            job.end = cursor;   // already queued
                            if (g_preload.threads < 2) {
                                ++g_preload.threads;
                                start = true;
                            }
                            notify = g_preload.busy < g_preload.threads;
                        }
                    }
                }
                if (start) launch_preloader();
                if (notify) g_preload.wake.notify_one();
            }
            preload_entries(pcs, region, found);
        } catch (const std::exception&) {
            found = 0;   // arena exhausted or similar: guest threads report it if it matters
        }
        const std::uint64_t chunk_end = ticks_now();
        count(g_counters.preload_ticks, chunk_end - chunk_start);
        {
            ExclusiveLock lock(g_preload.lock);
            --g_preload.busy;
            if (found != 0 && cursor < job.end) {
                // The rest of the range continues next (unless another module's turn).
                for (auto& m : g_preload.modules)
                    if (m.base == base && m.sequence == sequence) m.ranges.push_back({cursor, job.end});
            }
            bool drained = g_preload.busy == 0;
            for (const auto& m : g_preload.modules) drained = drained && m.ranges.empty();
            if (drained) {
                g_preload_active.store(false, std::memory_order_relaxed);
                g_counters.preload_drained_ticks.store(chunk_end, std::memory_order_relaxed);
            }
            if (g_preload.stopping && g_preload.busy == 0) g_preload.wake.notify_all();
        }
        // This worker immediately polls the queue again.
    }
}

void module_ready(std::uint64_t base, std::uint64_t sequence) {
    // Never touches the queue lock once stopping: a preloader that ExitProcess
    // terminated may have died holding it (modules can still load during
    // guest DLL_PROCESS_DETACH).
    if (g_preload_stop.load(std::memory_order_acquire)) return;
    bool start = false;
    {
        ExclusiveLock lock(g_preload.lock);
        if (g_preload.stopping || g_preload.max_threads == 0) return;
        // A module loaded again at the same base replaces the old entry.
        auto& modules = g_preload.modules;
        modules.erase(std::remove_if(modules.begin(), modules.end(),
                                     [&](const PreloadModule& m) { return m.base == base; }),
                      modules.end());
        PreloadModule m;
        m.base = base;
        m.sequence = sequence;
        m.ranges.push_back({0, kCacheCursorEnd});
        modules.push_back(std::move(m));
        g_preload_active.store(true, std::memory_order_relaxed);
        if (g_preload.threads < g_preload.max_threads) {
            ++g_preload.threads;
            start = true;
        }
    }
    if (start) launch_preloader();
    g_preload.wake.notify_one();
}

} // namespace

void preload_hint(std::uint64_t pc) noexcept { g_preload_hint.store(pc, std::memory_order_relaxed); }

unsigned preload_threads(const RuntimeOptions& runtime, const char* setting, unsigned hardware) {
    if (!runtime.enable_translation_cache) return 0;   // nothing to preload from
    // TRANSMUTE_FX_PRELOAD=<threads> decides either way, so a host that leaves
    // preloading off (Alchemy) can still turn it on for one run.
    if (setting && *setting) return static_cast<unsigned>(std::min<unsigned long>(std::strtoul(setting, nullptr, 10), 8));
    // A few threads keep well ahead of the guest; leave most cores to it.
    return runtime.preload_cached_regions ? std::clamp(std::max(1u, hardware) / 4, 1u, 3u) : 0;
}

void preload_initialize() {
    char value[16] = {};
    const bool set = host::get_env("TRANSMUTE_FX_PRELOAD", value, sizeof(value)) > 0;
    const unsigned threads = preload_threads(options(), set ? value : nullptr, std::thread::hardware_concurrency());
    {
        ExclusiveLock lock(g_preload.lock);
        g_preload.max_threads = threads;
    }
    if (threads) cache_set_module_ready_handler(&module_ready);
}

bool preload_stop(unsigned wait_ms) {
    g_preload_stop.store(true, std::memory_order_seq_cst);
    // Without waiting (other threads are already gone), only look: the queue
    // lock may be orphaned.
    if (wait_ms == 0) {
        if (!g_preload.lock.try_lock()) return false;
    } else {
        g_preload.lock.lock();
    }
    const bool active = g_preload.threads != 0 || !g_preload.modules.empty() || g_preload.busy != 0;
    g_preload.stopping = true;
    if (active) {
        g_preload.modules.clear();
        g_preload.wake.notify_all();
    }
    // A preloader stops between two regions; wait (bounded) until none is
    // inside the region map, the arena or a cache lookup, so terminating it
    // (ExitProcess) cannot leave one of their locks held.
    if (wait_ms != 0 && g_preload.busy != 0) {
        const std::uint64_t deadline = host::monotonic_ms() + wait_ms;
        while (g_preload.busy != 0 && host::monotonic_ms() < deadline) g_preload.wake.wait_for(g_preload.lock, 10);
    }
    const bool idle = g_preload.busy == 0;
    g_preload.lock.unlock();
    return idle;
}

// ---- arena reclaim ---------------------------------------------------------------
// Code chunks (arena.cpp) whose regions are dead are freed and reused.
// A pass, on the reclaimer thread (a runtime background thread, never a
// guest thread):
//  1. Under the exclusive map lock, picks the victims: code chunks that are
//     not in use for allocation and mostly dead (below). When free chunks
//     run low (urgent_free), also chunks with the fewest live bytes until
//     target_free chunks would be free; their live regions are killed like
//     an invalidation kills them (evicted: the guest code is unchanged, and
//     a cached region is installed again from the cache on its next miss).
//  2. After that nothing in the runtime reaches a victim: the map, the lookup
//     table, links, pending exits and page lists dropped its regions. Only
//     what a thread already holds can: its registers, its host stack (return
//     addresses of helpers called from translated code, the dispatcher's
//     next entry, exception records of a fault in translated code) or its
//     context (RSB entries that dead code pushed after the kill scrub, a link
//     exit's field). So every guest thread is suspended and those words are
//     scanned (scan_guest_threads); RSB entries into victims are repointed to
//     rsb_redispatch meanwhile. A word inside a victim pins it.
//  3. Unpinned victims are freed (decommitted; their regions' metadata goes
//     with them). Pinned ones stay dead and are tried again by a later pass:
//     the scan is conservative, so a stale stack word only delays reuse.
// Victims are also chunks that are mostly dead (at most a quarter of their
// code still live): a guest JIT leaves long-lived code (copied builtins, hot
// functions) among the code it discarded, so few chunks die entirely; their
// live regions are evicted, to be found again in the JIT's kept translations
// or the cache.
// A pass is asked for whenever a code chunk is taken (reclaim_notify; it runs
// only if such chunks add up to kSoftBytes or an eighth of the code in use),
// and waited for when none is free (reclaim_wait, with eviction). Free means
// within the arena budget (arena_free_chunks).
namespace {

// Free chunks (of the arena budget) below which a pass evicts, and the free
// chunks it evicts for; dead chunks that make a pass worth it without need.
std::size_t urgent_free() noexcept { return std::max<std::size_t>(arena_budget() / 8, 1); }
std::size_t target_free() noexcept { return std::max<std::size_t>(arena_budget() / 4, 2); }
constexpr std::size_t kSoftBytes = std::size_t{16} << 20;

// Map lock held: a chunk reclaim takes without need (all, or all but a
// quarter of its code dead).
bool mostly_dead(const ChunkSummary& c) {
    const ArenaChunk& chunk = arena_chunk(c.index);
    return !c.busy && chunk.live_bytes * 4 <= c.used;
}

struct ReclaimState {
    host::RwLock lock;
    host::CondVar wake;        // the reclaimer waits for requests
    host::CondVar done;        // reclaim_run waits for passes
    bool started = false;
    bool stopping = false;
    bool busy = false;         // between taking a request and finishing its pass
    bool requested = false;
    bool forced = false;       // run even if few chunks are dead
    bool evict = false;
    std::uint64_t passes = 0;  // requests handled
    ReclaimResult last{};
};
ReclaimState& g_reclaim = *new ReclaimState();
std::atomic<bool> g_reclaim_stop{false};
std::atomic<bool> g_reclaim_requested_ever{false};
std::mutex g_reclaim_pass;

// Scan state of the pass in progress (g_reclaim_pass held); static, so the
// scan callbacks reach it without allocating.
struct PassScan {
    std::uint64_t base = 0;
    std::uint32_t victim_head[kArenaChunks];   // the victim run holding the chunk, or ~0u
    std::uint8_t pinned[kArenaChunks];         // by head
    const void* redispatch = nullptr;
    // TRANSMUTE_FX_RECLAIM_TRACE: where the first pins were found.
    std::uint32_t thread_id = 0;
    std::uint64_t sp = 0;
    std::uint64_t ordinal = 0;    // word of the thread: registers first (kRegisterWords), then the stack
    std::uint32_t context = 0;    // 1 while scanning a context
    struct Pin {
        std::uint32_t thread_id, context;
        std::uint64_t ordinal, sp, value;
    } pins[16];
    unsigned pin_count = 0;
};
PassScan g_pass;
constexpr std::uint64_t kRegisterWords = 49;   // host::sample::capture_words on win32

bool reclaim_trace() {
    static const bool enabled = [] {
        char value[8] = {};
        return host::get_env("TRANSMUTE_FX_RECLAIM_TRACE", value, sizeof(value)) > 0 && value[0] != '0';
    }();
    return enabled;
}

void pass_thread(void* user, std::uint32_t thread_id, std::uint64_t sp) {
    auto& s = *static_cast<PassScan*>(user);
    s.thread_id = thread_id;
    s.sp = sp;
    s.ordinal = 0;
}

void pass_word(void* user, std::uint64_t value) {
    auto& s = *static_cast<PassScan*>(user);
    const std::uint64_t ordinal = s.ordinal++;
    const std::uint64_t offset = value - s.base;
    if (offset >= kArenaReserve) return;
    const std::uint32_t head = s.victim_head[offset / kArenaChunk];
    if (head == ~0u) return;
    s.pinned[head] = 1;
    if (s.pin_count < std::size(s.pins)) s.pins[s.pin_count++] = {s.thread_id, s.context, ordinal, s.sp, value};
}

void pass_context(void* user, GuestContext& ctx) {
    auto& s = *static_cast<PassScan*>(user);
    s.context = 1;
    s.ordinal = 0;
    for (auto& entry : ctx.rsb) {
        const std::uint64_t offset = reinterpret_cast<std::uint64_t>(entry.host_entry) - s.base;
        if (offset < kArenaReserve && s.victim_head[offset / kArenaChunk] != ~0u) entry.host_entry = s.redispatch;
    }
    const auto* words = reinterpret_cast<const std::uint64_t*>(&ctx);
    constexpr std::size_t rsb_begin = offsetof(GuestContext, rsb) / 8;
    constexpr std::size_t rsb_end = rsb_begin + sizeof(GuestContext::rsb) / 8;
    for (std::size_t i = 0; i < sizeof(GuestContext) / 8; ++i) {
        s.ordinal = i;
        if (i < rsb_begin || i >= rsb_end) pass_word(user, words[i]);
    }
    s.context = 0;
}

// Map lock held (shared is enough): code bytes in mostly dead chunks, and in
// all code chunks.
void reclaimable_bytes(std::size_t& reclaimable, std::size_t& used) {
    thread_local std::vector<ChunkSummary> chunks;
    arena_code_chunks(chunks);
    reclaimable = used = 0;
    for (const ChunkSummary& c : chunks) {
        used += c.used;
        if (mostly_dead(c)) reclaimable += c.used;
    }
}

ReclaimResult reclaim_pass(bool evict) {
    std::lock_guard serialize(g_reclaim_pass);
    const std::uint64_t start = ticks_now();
    ReclaimResult result;
    // Destroy released cache mapping owners after unlocking g.map so any final
    // UnmapViewOfFile runs outside the region map lock.
    std::vector<std::vector<std::shared_ptr<const void>>> released_owners;
    TimedExclusive lock(g.map);
    static std::vector<ChunkSummary> chunks, order;
    static std::vector<std::uint32_t> victims;
    arena_code_chunks(chunks);
    const std::size_t free = arena_free_chunks();
    victims.clear();
    std::size_t victim_chunks = 0;
    for (const ChunkSummary& c : chunks) {
        if (!mostly_dead(c)) continue;
        for (Region* r : arena_chunk(c.index).regions) {
            if (r->dead) continue;
            kill(*r, Kill::evicted);
            ++result.evicted;
        }
        victims.push_back(c.index);
        victim_chunks += c.span;
    }
    if (evict && free + victim_chunks < target_free()) {
        order.clear();
        for (const ChunkSummary& c : chunks)
            if (!c.busy && arena_chunk(c.index).live != 0) order.push_back(c);
        std::sort(order.begin(), order.end(), [](const ChunkSummary& a, const ChunkSummary& b) {
            const auto la = arena_chunk(a.index).live_bytes, lb = arena_chunk(b.index).live_bytes;
            return la != lb ? la < lb : a.sequence < b.sequence;
        });
        for (const ChunkSummary& c : order) {
            if (free + victim_chunks >= target_free()) break;
            for (Region* r : arena_chunk(c.index).regions) {
                if (r->dead) continue;
                kill(*r, Kill::evicted);
                ++result.evicted;
            }
            victims.push_back(c.index);
            victim_chunks += c.span;
        }
    }
    if (result.evicted) {
        // Threads still inside evicted code leave it at their next safe point.
        for_each_context([](GuestContext& ctx) { ctx.interrupt_pending = 1; });
    }
    result.victims = victims.size();
    if (!victims.empty()) {
        g_pass.base = reinterpret_cast<std::uint64_t>(arena_base());
        g_pass.redispatch = g_stubs.rsb_redispatch;
        std::fill(std::begin(g_pass.victim_head), std::end(g_pass.victim_head), ~0u);
        for (const std::uint32_t v : victims) {
            g_pass.pinned[v] = 0;
            for (std::uint32_t i = 0; i < arena_chunk(v).span; ++i) g_pass.victim_head[v + i] = v;
        }
        g_pass.pin_count = 0;
        const std::uint64_t scan_start = ticks_now();
        result.scanned = scan_guest_threads({&pass_thread, &pass_word, &pass_context, &g_pass});
        count(g_counters.reclaim_scan_ticks, ticks_now() - scan_start);
        released_owners.reserve(victims.size());
        for (const std::uint32_t v : victims) {
            ArenaChunk& chunk = arena_chunk(v);
            if (!result.scanned || g_pass.pinned[v]) {
                ++result.pinned;
                continue;
            }
            chunk.regions.clear();
            chunk.regions.shrink_to_fit();
            if (!chunk.cache_owners.empty()) {
                released_owners.push_back(std::move(chunk.cache_owners));
                chunk.cache_owners = {};
            }
            chunk.live_bytes = 0;
            const std::uint32_t span = chunk.span;
            arena_free_chunk(v);
            result.freed += span;
        }
        if (!result.scanned) count(g_counters.reclaim_scan_failures);
    }
    count(g_counters.reclaim_passes);
    count(g_counters.reclaimed_chunks, result.freed);
    count(g_counters.reclaim_pinned, result.pinned);
    count(g_counters.reclaim_ticks, ticks_now() - start);
    if (reclaim_trace()) {
        std::fprintf(stderr, "fx reclaim: %zu victims, %zu chunks freed, %zu pinned, %zu evicted, %zu free of %zu, %.2f ms%s\n",
                     result.victims, result.freed, result.pinned, result.evicted, arena_free_chunks(), arena_budget(),
                     static_cast<double>(ticks_now() - start) * 1000.0 / static_cast<double>(host::tick_frequency()),
                     result.scanned || victims.empty() ? "" : " (thread scan failed)");
        for (unsigned i = 0; i < g_pass.pin_count; ++i) {
            const auto& p = g_pass.pins[i];
            if (p.context)
                std::fprintf(stderr, "  pin 0x%llx: thread %u context word %llu\n", static_cast<unsigned long long>(p.value),
                             p.thread_id, static_cast<unsigned long long>(p.ordinal));
            else if (p.ordinal < kRegisterWords)
                std::fprintf(stderr, "  pin 0x%llx: thread %u register %llu\n", static_cast<unsigned long long>(p.value),
                             p.thread_id, static_cast<unsigned long long>(p.ordinal));
            else
                std::fprintf(stderr, "  pin 0x%llx: thread %u stack sp+0x%llx\n", static_cast<unsigned long long>(p.value),
                             p.thread_id, static_cast<unsigned long long>((p.ordinal - kRegisterWords) * 8));
        }
    }
    return result;
}

std::uint32_t reclaim_main(void*) {
    profiler_note_background_thread();
    for (;;) {
        bool forced, evict;
        {
            ExclusiveLock lock(g_reclaim.lock);
            while (!g_reclaim.requested && !g_reclaim.stopping) g_reclaim.wake.wait_for(g_reclaim.lock, host::kWaitForever);
            if (g_reclaim.stopping) {
                g_reclaim.started = false;
                return 0;
            }
            forced = g_reclaim.forced;
            evict = g_reclaim.evict;
            g_reclaim.requested = g_reclaim.forced = g_reclaim.evict = false;
            g_reclaim.busy = true;
        }
        ReclaimResult result{};
        try {
            bool run = forced;
            if (!run) {
                std::size_t reclaimable = 0, used = 0;
                {
                    SharedLock lock(g.map);
                    reclaimable_bytes(reclaimable, used);
                }
                run = reclaimable >= std::max(kSoftBytes, used / 8);
            }
            if (run) result = reclaim_pass(evict || arena_free_chunks() < urgent_free());
        } catch (const std::exception&) {
            // bad_alloc growing a list: the next pass tries again
        }
        {
            ExclusiveLock lock(g_reclaim.lock);
            g_reclaim.busy = false;
            g_reclaim.last = result;
            ++g_reclaim.passes;
            if (g_reclaim.stopping) g_reclaim.done.notify_all();
        }
        g_reclaim.done.notify_all();
    }
}

// g_reclaim.lock held. Never waited for: safe even under the host loader lock.
bool start_reclaimer_locked() {
    if (g_reclaim.started) return true;
    host::ThreadHandle thread = host::create_thread(reclaim_main, nullptr, 256 * 1024, host::kThreadStackReservation, nullptr);
    if (!thread) return false;
    host::close_thread(thread);
    g_reclaim.started = true;
    return true;
}

} // namespace

void reclaim_notify(std::size_t free_chunks) noexcept {
    if (g_reclaim_stop.load(std::memory_order_acquire)) return;
    g_reclaim_requested_ever.store(true, std::memory_order_release);
    {
        ExclusiveLock lock(g_reclaim.lock);
        if (g_reclaim.stopping || !start_reclaimer_locked()) return;
        g_reclaim.requested = true;
        if (free_chunks < urgent_free()) g_reclaim.forced = g_reclaim.evict = true;
    }
    g_reclaim.wake.notify_all();
}

bool reclaim_ever_requested() noexcept {
    if (g_reclaim_requested_ever.load(std::memory_order_acquire)) return true;
    return arena_free_chunks() * 2 < arena_budget();
}

bool reclaim_run(bool evict, ReclaimResult* result) {
    if (g_reclaim_stop.load(std::memory_order_acquire)) return false;
    g_reclaim_requested_ever.store(true, std::memory_order_release);
    clear_stack_residue();   // the wait's frames go there, and this thread is scanned while it waits
    ExclusiveLock lock(g_reclaim.lock);
    if (g_reclaim.stopping || !start_reclaimer_locked()) return false;
    // A pass already running may have picked its victims before this request.
    const std::uint64_t target = g_reclaim.passes + (g_reclaim.busy ? 2 : 1);
    g_reclaim.requested = g_reclaim.forced = true;
    g_reclaim.evict = g_reclaim.evict || evict;
    g_reclaim.wake.notify_all();
    // Bounded: a reclaimer that cannot start (a new thread waits for the host
    // loader lock, which this thread may hold) must not hang the caller.
    const std::uint64_t deadline = host::monotonic_ms() + 30000;
    while (g_reclaim.passes < target) {
        if (g_reclaim.stopping || host::monotonic_ms() >= deadline) return false;
        g_reclaim.done.wait_for(g_reclaim.lock, 100);
    }
    if (result) *result = g_reclaim.last;
    return true;
}

bool reclaim_wait() { return reclaim_run(true, nullptr); }

bool reclaim_stop(unsigned wait_ms) {
    g_reclaim_stop.store(true, std::memory_order_seq_cst);
    if (wait_ms == 0) {
        if (!g_reclaim.lock.try_lock()) return false;
    } else {
        g_reclaim.lock.lock();
    }
    const bool active = g_reclaim.started || g_reclaim.busy;
    g_reclaim.stopping = true;
    if (active) {
        g_reclaim.wake.notify_all();
        g_reclaim.done.notify_all();
    }
    // A pass holds the map lock and suspends guest threads: let it finish, so
    // terminating the reclaimer (ExitProcess) cannot leave them so.
    if (wait_ms != 0 && g_reclaim.busy) {
        const std::uint64_t deadline = host::monotonic_ms() + wait_ms;
        while (g_reclaim.busy && host::monotonic_ms() < deadline) g_reclaim.done.wait_for(g_reclaim.lock, 10);
    }
    const bool idle = !g_reclaim.busy;
    g_reclaim.lock.unlock();
    return idle;
}

void reclaim_resume_for_tests() {
    ExclusiveLock lock(g_reclaim.lock);
    while (g_reclaim.started && g_reclaim.stopping) {   // a stopped reclaimer is leaving
        g_reclaim.wake.notify_all();
        g_reclaim.done.wait_for(g_reclaim.lock, 1);
    }
    g_reclaim.stopping = false;
    g_reclaim_stop.store(false, std::memory_order_release);
    g_reclaim_requested_ever.store(false, std::memory_order_release);
}

bool region_locks_free() noexcept {
    if (!g.map.try_lock()) return false;
    g.map.unlock();
    if (!g.translate.try_lock()) return false;
    g.translate.unlock();
    return true;
}

std::size_t live_regions_on_page(std::uint64_t address) {
    SharedLock lock(g.map);
    return g.pages.count(address & ~(kPage - 1));
}

// An inline cache entry's first fill (RegionExit::ic_offset) sets its
// target: the imm64 the site compares with is written once, before the jmp is
// linked, so a thread between the compare and the jmp only ever reaches this
// target's entry or the lookup. From then on it is an ordinary exit to that
// target. An entry is not filled with the target its sibling (the other
// entry of a two-entry site, kInlineCacheStride away) holds: a thread that
// read the first entry before another filled it misses with the same target.
static bool inline_cache_sibling_holds(const Region& r, std::uint32_t index, std::uint64_t target_pc) {
    const auto& e = r.exits_data[index];
    for (const std::uint32_t other : {index - 1, index + 1}) {
        if (other >= r.exit_count) continue;
        const auto& o = r.exits_data[other];
        if (inline_cache_siblings(o.ic_offset(), e.ic_offset()) && o.target_pc == target_pc)
            return true;
    }
    return false;
}

// emit_inline_cache ends a site with a three-byte NOP and a jmp rel32 to its
// miss stub, only in the cold layout. Both rel32 fields are naturally aligned.
static bool ends_inline_cache(const Region& r, const ExitInfo& e) {
    constexpr std::uint8_t jump[] = {0x0f, 0x1f, 0x00, 0xe9};
    const auto after_je = e.rel32_offset + 4;
    return after_je + 8 <= r.size && !std::memcmp(r.code + after_je, jump, sizeof jump);
}

// The inline cache sites whose entries are all filled, by the field of their
// last entry (map lock). A site keeps the first targets it sees. Those of a
// program that is still starting up are often not the ones its later loops
// call, which then take the hashed lookup on every call. So full sites are
// emptied from time to time and refill with what they call then: 50 ms after
// the first one filled up, and after twice as long each time.
static auto& g_full_inline_caches = *new std::vector<std::uint64_t>();
static std::atomic<std::uint64_t> g_inline_cache_reset_at{UINT64_MAX};
static std::uint64_t g_inline_cache_reset_delay = 0;

// True if no thread but the caller can be in translated code, nor the caller
// itself in an outer guest call. After the caller's own writes, a thread that
// enters later sees them (the fence pairs with GuestActiveScope's exchange
// or the callback stub's locked unpark). Plain unbracketed host entries
// remain active. The FP live bit alone provides no such ordering.
static bool no_other_active_guest() {
    const ThreadState* self = current_thread_state();
    bool alone = !self || self->guest_active_depth <= 1;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for_each_thread_state([&](ThreadState& ts) {
        if (&ts != self && ts.guest_inactive_seq.load(std::memory_order_acquire) == ThreadState::kActive) alone = false;
    });
    return alone;
}

// Map lock held exclusively. A thread stopped between an entry's compare and
// its je must never reach the entry's next target. So the entries are
// unlinked and emptied first, which is right for such a thread (the lookup),
// and can be refilled only if there is none. Else each one gets its own target
// back: the only one such a thread can have matched.
static bool reset_full_inline_caches() {
    if (!no_other_active_guest()) return false;
    struct Emptied { Region* region; std::uint32_t index; std::int32_t linked, tail; };
    std::vector<Emptied> emptied;
    emptied.reserve(g_full_inline_caches.size() * 2);
    for (const auto field : g_full_inline_caches) {
        Region* r = region_at(field);
        std::uint32_t index;
        if (!r || r->dead) continue;
        const ExitInfo* last = find_exit(*r, static_cast<std::uint32_t>(field - reinterpret_cast<std::uint64_t>(r->code)), index);
        if (!last || !last->ic_offset() || !last->skip_original) continue;
        for (;; --index) {
            auto& e = r->exits_data[index];
            auto* je = reinterpret_cast<volatile std::int32_t*>(r->code + e.rel32_offset);
            emptied.push_back({r, index, *je, std::exchange(e.skip_original, 0)});
            *je = e.original;
            *reinterpret_cast<volatile std::uint64_t*>(r->code + e.ic_offset()) = kInlineCacheEmpty;
            if (!index) break;
            const auto& previous = r->exits_data[index - 1];
            if (previous.ic_offset() + kInlineCacheStride != e.ic_offset() || ends_inline_cache(*r, previous)) break;
        }
    }
    const bool alone = no_other_active_guest();
    for (const auto& x : emptied) {
        auto& e = x.region->exits_data[x.index];
        if (alone) {
            if (e.linked()) forget_link(e.target_pc, x.region, x.index);
            else forget_pending(e.target_pc, x.region, x.index);
            e.set_linked(false);
            e.target_pc = 0;
            if (x.tail) *reinterpret_cast<volatile std::int32_t*>(x.region->code + e.rel32_offset + 8) = x.tail;
        } else {
            *reinterpret_cast<volatile std::uint64_t*>(x.region->code + e.ic_offset()) = e.target_pc;
            *reinterpret_cast<volatile std::int32_t*>(x.region->code + e.rel32_offset) = x.linked;
            e.skip_original = x.tail;
        }
    }
    if (alone) g_full_inline_caches.clear();
    return alone;
}

bool reset_full_inline_caches_for_tests() {
    ExclusiveLock lock(g.map);
    return reset_full_inline_caches();
}

void link_exit(std::uint64_t field, std::uint64_t target_pc, const void* host) {
    // Resolving a demand miss normally linked the pending branch already.
    // A matching rel32 needs no map mutation. Read only the aligned branch
    // word, never region metadata, and keep the guarded read for stale exits.
    // A concurrent unlink is responsible for queuing its own pending link.
    std::uint32_t displacement;
    if ((field & 3) == 0 && in_arena(field) && safe_read32(field, displacement) &&
        displacement == static_cast<std::uint32_t>(reinterpret_cast<std::uint64_t>(host) - (field + 4))) {
        const auto deadline = g_inline_cache_reset_at.load(std::memory_order_relaxed);
        if (deadline == UINT64_MAX || ticks_now() < deadline) return;
    }
    // Signal waiting demand traffic just like install(): a preloader holding
    // the map then yields between regions instead of finishing its batch.
    TimedExclusive lock(g.map);
    if (!g_full_inline_caches.empty() && ticks_now() >= g_inline_cache_reset_at.load(std::memory_order_relaxed)) {
        // A busy peer is a missed opportunity, not a completed reset.
        // Retry at the initial cadence instead of doubling the delay.
        const bool reset = reset_full_inline_caches();
        if (reset) g_inline_cache_reset_delay *= 2;
        const auto delay = reset ? g_inline_cache_reset_delay : host::tick_frequency() / 20;
        g_inline_cache_reset_at.store(ticks_now() + delay, std::memory_order_relaxed);
    }
    Region* r = region_at(field);
    if (!r || r->dead) return;
    std::uint32_t index;
    ExitInfo* e = find_exit(*r, static_cast<std::uint32_t>(field - reinterpret_cast<std::uint64_t>(r->code)), index);
    if (!e || e->linked()) return;
    const auto ic = e->ic_offset();
    const bool fill = ic && e->target_pc == 0 && target_pc != 0 && (target_pc & 3) == 0;
    if (!fill && e->target_pc != target_pc) return;
    if (fill && inline_cache_sibling_holds(*r, index, target_pc)) return;
    const MapEntry* entry = g.entries.find(target_pc);
    if (!entry || entry->host != host) return;
    if (fill) {
        e->target_pc = target_pc;
        *reinterpret_cast<volatile std::uint64_t*>(r->code + ic) = target_pc;
        count(g_counters.inline_cache_fills);
    } else {
        forget_pending(target_pc, r, index);   // an unlinked exit of a live region is pending
    }
    patch_link(*r, index, *entry);
    // Once the final entry of a cold inline cache site is filled, no entry at
    // this site is empty: patch the trailing `jmp ic_miss` directly to
    // `s.lookup` (which e->original targets) so polymorphic misses skip the
    // redundant empty-slot check until reset_full_inline_caches restores it.
    if (fill) {
        const bool has_next_slot =
            index + 1 < r->exit_count && inline_cache_siblings(r->exits_data[index + 1].ic_offset(), ic);
        const auto after_je = e->rel32_offset + 4;
        if (!has_next_slot && ends_inline_cache(*r, *e)) {
            const auto lookup = static_cast<std::int64_t>(after_je) + e->original;
            if (lookup >= 0 && lookup < r->size) {
                // The entry has no flag store, so skip_original is free for
                // the jmp's initial rel32 (0, a stub right after it: no reset).
                std::memcpy(&e->skip_original, r->code + after_je + 4, 4);
                x64::Assembler::patch_rel32(r->code + after_je + 4, r->code + lookup);
                if (g_full_inline_caches.empty() && !g_inline_cache_reset_delay) {
                    g_inline_cache_reset_delay = host::tick_frequency() / 20;
                    g_inline_cache_reset_at.store(ticks_now() + g_inline_cache_reset_delay, std::memory_order_relaxed);
                }
                g_full_inline_caches.push_back(field);
            }
        }
    }
}

std::size_t exit_refs_for_tests(std::size_t* linked) {
    SharedLock lock(g.map);
    if (linked) *linked = g.links.size();
    return g.pending.size();
}

bool flat_map_self_test_for_tests() {
    // Small initial capacity forces wrap-around chains, backward-shift
    // deletions, repeated churn without capacity bloat, and growth.
    FlatMap<std::uint32_t, 2, 16> fm;
    std::unordered_map<std::uint64_t, std::uint32_t> ref;
    // Key 0 must work (encodes to ~0ULL != 0).
    if (!fm.insert(0, 42u).second) return false;
    ref[0] = 42u;
    if (const auto* p = fm.find(0); !p || *p != 42u) return false;
    // High churn at steady size (must not leak tombstones or grow unboundedly).
    const std::size_t cap_after_zero = fm.capacity();
    for (std::uint64_t round = 0; round < 64; ++round) {
        for (std::uint64_t i = 0; i < 8; ++i) {
            const std::uint64_t k = 0x10000ull + (round * 8 + i) * 4;
            const auto val = static_cast<std::uint32_t>(round * 100 + i);
            if (!fm.insert(k, val).second) return false;
            ref[k] = val;
        }
        for (std::uint64_t i = 0; i < 8; ++i) {
            const std::uint64_t k = 0x10000ull + (round * 8 + i) * 4;
            std::uint32_t taken = 0;
            if ((i & 1) == 0) {
                if (!fm.take(k, taken) || taken != ref[k]) return false;
            } else {
                if (!fm.erase(k)) return false;
            }
            ref.erase(k);
        }
    }
    if (fm.capacity() != cap_after_zero || fm.size() != 1) return false;
    // Bulk insert + partial delete + growth + re-probe verification.
    for (std::uint64_t i = 1; i <= 2500; ++i) {
        const std::uint64_t k = 0x140000000ull + i * 4;
        const auto v = static_cast<std::uint32_t>(i * 7 + 3);
        if (!fm.insert(k, v).second) return false;
        ref[k] = v;
    }
    for (std::uint64_t i = 1; i <= 2500; i += 3) {
        const std::uint64_t k = 0x140000000ull + i * 4;
        if (!fm.erase(k)) return false;
        ref.erase(k);
    }
    if (fm.size() != ref.size()) return false;
    for (const auto& [k, v] : ref) {
        const auto* p = fm.find(k);
        if (!p || *p != v) return false;
    }
    for (std::uint64_t i = 1; i <= 2500; i += 3) {
        const std::uint64_t k = 0x140000000ull + i * 4;
        if (fm.find(k) != nullptr) return false;
    }
    std::size_t visited = 0;
    fm.for_each_key([&](std::uint64_t k) {
        if (ref.count(k)) ++visited;
    });
    return visited == ref.size();
}

void set_install_hook_for_tests(void (*hook)(std::uint64_t pc)) { g_install_hook.store(hook); }

namespace {
// Host entries (thunks, callbacks, trampolines) expect the flushed state, but
// translated code reaches them with the convention registers live: they are
// entered through an adapter that stores them (one per host address; map
// lock held). Stubs in the stub area handle the convention themselves.
// An already adapted entry maps to itself, including live-state leaves.
auto& g_adapters = *new std::unordered_map<const void*, const void*>();

std::vector<std::uint8_t> adapter_prefix() {
    x64::Assembler a(96);
    // Reset host rsp and hardware RSB before entering host callbacks / ABI
    // thunks so Win64 SEH unwind info (rsp == ctx->host_rsp) stays exact.
    a.mov(64, x64::Gp::rsp, x64::ptr(x64::Gp::r15, ctx_disp(offsetof(GuestContext, host_rsp))));
    a.mov(32, x64::ptr(x64::Gp::r15, ctx_disp(offsetof(GuestContext, hw_rsb_free))),
          static_cast<std::int32_t>(kHwRsbEntries));
    store_globals(a);
    a.db(0xe9);
    a.finalize();
    return std::move(a.bytes());
}

const void* host_entry_adapter(const void* host) {
    const auto address = reinterpret_cast<std::uint64_t>(host);
    const auto stubs = reinterpret_cast<std::uint64_t>(arena_base());
    if (address - stubs < kStubAreaSize) return host;
    if (const auto it = g_adapters.find(host); it != g_adapters.end()) return it->second;
    // The register convention is fixed for the process. Every adapter
    // differs only in the final rel32, even when binding hundreds of imports.
    static const auto& prefix = *new std::vector<std::uint8_t>(adapter_prefix());
    static_assert(kArenaReserve <= INT32_MAX);
    assert(in_arena(address));
    const auto size = prefix.size() + sizeof(std::int32_t);
    auto* code = static_cast<std::uint8_t*>(arena_allocate(size, 16));
    std::memcpy(code, prefix.data(), prefix.size());
    const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::intptr_t>(host) -
                                                reinterpret_cast<std::intptr_t>(code + size));
    std::memcpy(code + prefix.size(), &rel, sizeof(rel));
    g_adapters.emplace(host, code);
    g_adapters.emplace(code, code);
    return code;
}
} // namespace

void install_host_entry(std::uint64_t pc, const void* host) {
    drop_reusable(0, 0, true);
    ExclusiveLock lock(g.map);
    host = host_entry_adapter(host);
    if (const MapEntry* entry = g.entries.find(pc)) {
        lookup_remove(pc, entry->host);
        g.entries.erase(pc);
        unlink_target(pc);
    }
    g.entries.insert(pc, MapEntry{host, nullptr});
    if (pc < g_host_entry_min.load(std::memory_order_relaxed)) g_host_entry_min.store(pc, std::memory_order_relaxed);
    if (pc > g_host_entry_max.load(std::memory_order_relaxed)) g_host_entry_max.store(pc, std::memory_order_relaxed);
    lookup_install(pc, host);
    link_pending(pc, MapEntry{host, nullptr});
}

bool remove_host_entry(std::uint64_t pc) {
    drop_reusable(0, 0, true);
    ExclusiveLock lock(g.map);
    const MapEntry* entry = g.entries.find(pc);
    if (!entry || entry->region()) return false;   // none, or a translation (invalidate those)
    lookup_remove(pc, entry->host);
    g.entries.erase(pc);
    unlink_target(pc);
    return true;
}

bool find_fault_site(std::uint64_t rip, FaultInfo& info) {
    SharedLock lock(g.map);
    Region* r = region_at(rip);
    if (!r) return false;
    const auto offset = static_cast<std::uint32_t>(rip - reinterpret_cast<std::uint64_t>(r->code));
    if (r->mapped) {
        const auto v = validated_record_view(r->record);
        const auto* const f_begin = v.faults;
        const auto* const f_end = f_begin + v.header->n_faults;
        auto it = std::upper_bound(f_begin, f_end, offset,
                                   [](std::uint32_t off, const cachefmt::DiskFault& f) { return off < f.host_begin; });
        if (it == f_begin) return false;
        --it;
        if (offset < it->host_begin || offset >= it->host_end) return false;
        info.site = cachefmt::rebase(*it, r->record_base);
        info.pins.resize(v.header->n_pins);
        for (std::uint32_t i = 0; i < v.header->n_pins; ++i)
            info.pins[i] = cachefmt::rebase(v.pins[i], r->record_base);
        info.map.clear();
        if (it->map != 0 && it->map <= v.header->n_maps) {
            const cachefmt::DiskFaultMap& m = v.maps[it->map - 1u];
            if (m.count != 0 && m.begin <= v.header->n_map_regs && m.count <= v.header->n_map_regs - m.begin) {
                info.map.resize(m.count);
                for (std::uint32_t i = 0; i < m.count; ++i)
                    info.map[i] = cachefmt::rebase(v.map_regs[m.begin + i], r->record_base);
            }
        }
        info.site.map = info.map.empty() ? 0 : 1;
        return true;
    }
    const auto& owned = *r->owned;
    auto it = std::upper_bound(owned.faults.begin(), owned.faults.end(), offset,
                               [](std::uint32_t off, const FaultSite& f) { return off < f.host_begin; });
    if (it == owned.faults.begin()) return false;
    --it;
    if (offset < it->host_begin || offset >= it->host_end) return false;
    info.site = *it;
    info.pins.assign(owned.pins.begin(), owned.pins.end());
    info.map.clear();
    if (it->map != 0 && it->map <= owned.fault_maps.size()) {
        const FaultMap& m = owned.fault_maps[it->map - 1u];
        if (m.count != 0 && m.begin <= owned.fault_map_regs.size() && m.count <= owned.fault_map_regs.size() - m.begin)
            info.map.assign(owned.fault_map_regs.begin() + m.begin, owned.fault_map_regs.begin() + m.begin + m.count);
    }
    info.site.map = info.map.empty() ? 0 : 1;
    return true;
}

bool sample_region(std::uint64_t rip, RegionSample& sample) {
    SharedLock lock(g.map);
    Region* r = region_at(rip);
    if (!r) return false;
    const auto offset = static_cast<std::uint32_t>(rip - reinterpret_cast<std::uint64_t>(r->code));
    sample.guest_start = r->guest_start;
    sample.code = reinterpret_cast<std::uint64_t>(r->code);
    sample.size = r->size;
    sample.hot_size = r->hot_size ? r->hot_size : r->size;
    sample.offset = offset;
    sample.guest_pc = r->guest_start;
    if (r->mapped) {
        const auto v = validated_record_view(r->record);
        const auto* const f_begin = v.faults;
        const auto* const f_end = f_begin + v.header->n_faults;
        auto it = std::upper_bound(f_begin, f_end, offset,
                                   [](std::uint32_t off, const cachefmt::DiskFault& f) { return off < f.host_begin; });
        if (it != f_begin) sample.guest_pc = r->record_base + std::prev(it)->guest_rva;
    } else {
        const auto& faults = r->owned->faults;
        auto it = std::upper_bound(faults.begin(), faults.end(), offset,
                                   [](std::uint32_t off, const FaultSite& f) { return off < f.host_begin; });
        if (it != faults.begin()) sample.guest_pc = std::prev(it)->guest_pc;
    }
    return true;
}

bool region_fault_sites(std::uint64_t code, std::vector<FaultSite>& faults) {
    SharedLock lock(g.map);
    Region* r = region_at(code);
    if (!r) return false;
    if (r->mapped) {
        const auto v = validated_record_view(r->record);
        faults.resize(v.header->n_faults);
        for (std::uint32_t i = 0; i < v.header->n_faults; ++i)
            faults[i] = cachefmt::rebase(v.faults[i], r->record_base);
    } else {
        faults.assign(r->owned->faults.begin(), r->owned->faults.end());
    }
    return true;
}

bool region_guest_ranges(std::uint64_t code, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
    SharedLock lock(g.map);
    Region* r = region_at(code);
    if (!r) return false;
    if (r->mapped) {
        const auto v = validated_record_view(r->record);
        ranges.resize(v.header->n_ranges);
        for (std::uint32_t i = 0; i < v.header->n_ranges; ++i)
            ranges[i] = cachefmt::rebase(v.ranges[i], r->record_base);
    } else {
        ranges.assign(r->owned->guest_ranges.begin(), r->owned->guest_ranges.end());
    }
    return true;
}

std::uint32_t saved_page_protection(std::uint64_t page) noexcept {
    const auto aligned = page & ~(kPage - 1);
    if (g.protected_count.load(std::memory_order_acquire) == 0 ||
        aligned < g.protected_min.load(std::memory_order_relaxed) ||
        aligned > g.protected_max.load(std::memory_order_relaxed))
        return 0;
    SharedLock lock(g.map);
    if (g.protected_pages.empty()) return 0;
    const auto it = g.protected_pages.find(aligned);
    return it == g.protected_pages.end() ? 0 : it->second;
}

// ---- JIT write windows ----------------------------------------------------------
// Darwin's MAP_JIT contract: a thread writes JIT memory only between
// pthread_jit_write_protect_np(0) and (1) (on Apple silicon it cannot even
// store to it otherwise), and code it wrote need not be visible to any thread
// before sys_icache_invalidate. V8 writes each new code object next to live
// code; on the page-granular SMC fault that killed every translation on the
// page, interrupted every thread and had most of them installed again with
// the same bytes. Inside a window the fault now only gives the page back to
// the guest (deferred). Flushes still kill what they cover at once. When any
// window closes, the deferred pages are write-protected again and every
// translation on them is checked against the hash of the guest bytes it was
// translated from: unchanged ones stay, changed ones die. Faults outside a
// window, on image code or on shared memory keep the exact path.
namespace {
thread_local bool t_jit_window = false;
std::atomic<bool> g_deferred_any{false};   // !g.deferred_pages.empty(), read without the lock

// Map lock held exclusively; `page` is in g.protected_pages. False if the
// fault must take the exact path.
bool defer_page(std::uint64_t page) {
    if (!in_non_image_code_memory(page) || !in_non_image_code_memory(page + kPage - 1)) return false;
    if (shared_memory_has_alias(page, page + kPage)) return false;
    const auto it = g.protected_pages.find(page);
    const vm::Protection now = current_protection(page);
    if (now != 0 && (now & 0xff) == (read_only_for(it->second) & 0xff))
        vm::protect(reinterpret_cast<void*>(page), kPage, it->second);
    g.protected_pages.erase(it);
    g.protected_count.store(g.protected_pages.size(), std::memory_order_release);
    ++g.protection_changes;
    g.deferred_pages.insert(page);
    g_deferred_any.store(true, std::memory_order_release);
    // Cached installs validate a guest hash taken before now with the epoch.
    g.epoch.fetch_add(1, std::memory_order_acq_rel);
    count(g_counters.jit_window_deferred);
    return true;
}

// Map lock held exclusively: the check of every deferred page (see above).
void check_deferred_pages() {
    if (g.deferred_pages.empty()) return;
    std::vector<std::uint64_t> pages(g.deferred_pages.begin(), g.deferred_pages.end());
    g.deferred_pages.clear();
    g_deferred_any.store(false, std::memory_order_release);
    std::vector<Region*> victims;
    std::unordered_set<Region*> seen;
    for (const std::uint64_t page : pages) {
        if (!g.pages.any(page)) continue;
        count(g_counters.jit_window_pages_checked);
        // Protect first: a store after this faults and waits for the lock.
        protect_page(page);
        g.pages.for_each(page, [&](Region* r) {
            if (!seen.insert(r).second) return;
            const std::uint64_t hash = r->guest_hash();
            if (hash != 0 && guest_bytes_hash(*r) == hash) {
                count(g_counters.jit_window_regions_kept);
            } else {
                victims.push_back(r);
            }
        });
    }
    if (victims.empty()) return;
    for (Region* r : victims) kill(*r);
    count(g_counters.jit_window_regions_killed, victims.size());
    for (Region* r : victims) for_each_page(*r, [](std::uint64_t page) { restore_page(page); });
    g.epoch.fetch_add(1, std::memory_order_acq_rel);
    for_each_context([](GuestContext& ctx) { ctx.interrupt_pending = 1; });
    count(g_counters.invalidation_interrupts);
}
} // namespace

WriteFault smc_handle_write_fault(std::uint64_t address, std::uint64_t& changes) {
    const auto page = address & ~(kPage - 1);
    const auto writable_now = [page, &changes] {
        changes = g.protection_changes;
        const vm::Protection now = current_protection(page);
        return writable(now) && (now & vm::kGuard) == 0 ? WriteFault::writable : WriteFault::other;
    };
    {
        SharedLock lock(g.map);
        if (g.protected_pages.empty() || !g.protected_pages.count(page)) return writable_now();
    }
    const std::uint64_t start = ticks_now();
    {
        ExclusiveLock lock(g.map);
        if (!g.protected_pages.count(page)) return writable_now();   // another thread restored it
        count(g_counters.smc_write_faults);
        if (!t_jit_window || !defer_page(page)) invalidate_locked(page, page + kPage, true);
    }
    count(g_counters.smc_fault_ticks, ticks_now() - start);
    return WriteFault::smc;
}

void unprotect_explicit_flush_pages(std::uint64_t begin, std::uint64_t end) {
    if (!explicit_flush_skip_protect() || end <= begin) return;
    const auto first = begin & ~(kPage - 1);
    {
        SharedLock shared(g.map);
        if (g.protected_pages.empty()) return;
    }
    ExclusiveLock lock(g.map);
    if (g.protected_pages.empty()) return;
    std::vector<std::uint64_t> to_restore;
    if ((end - first) / kPage > g.protected_pages.size()) {
        for (const auto& [page, saved] : g.protected_pages) {
            (void)saved;
            if (page >= first && page < end && !shared_memory_has_alias(page, page + kPage))
                to_restore.push_back(page);
        }
    } else {
        for (auto page = first; page < end; page += kPage) {
            if (g.protected_pages.count(page) && !shared_memory_has_alias(page, page + kPage))
                to_restore.push_back(page);
        }
    }
    for (const std::uint64_t page : to_restore) {
        auto it = g.protected_pages.find(page);
        if (it == g.protected_pages.end()) continue;
        const vm::Protection now = current_protection(page);
        if (now != 0 && (now & 0xff) == (read_only_for(it->second) & 0xff))
            vm::protect(reinterpret_cast<void*>(page), kPage, it->second);
        g.protected_pages.erase(it);
        g.protected_count.store(g.protected_pages.size(), std::memory_order_release);
        ++g.protection_changes;
    }
}

} // namespace transmute::fx::rt

namespace transmute::fx {

void register_host_entry(std::uint64_t guest_pc, const void* host_code) {
    rt::ensure_initialized();
    const void* host = rt::in_arena(reinterpret_cast<std::uint64_t>(host_code)) ? host_code
                                                                                 : rt::make_trampoline(host_code);
    rt::install_host_entry(guest_pc, host);
}

// The call sequence of the abi override thunks (src/fx/abi/thunk_gen.cpp,
// generate_override_thunk): entered by jmp in the flushed state with
// rsp == ctx->host_rsp (16-aligned, shadow space owned by callees), so the
// callback is an ordinary Win64 call and the arena's generic unwind entry
// covers it. rbx (host callee-saved) carries x30 across the call. The FP
// handoff (fp_boundary.hpp) makes ctx.fpsr/ctx.fpcr architectural for the
// callback and loads them into MXCSR after it ([rsp+8], shadow space outside
// the call, is its scratch slot; fp_mxcsr_live marks the boundary).
//   mov rbx, [x30]; mov [pc], rbx
//   ctx.fpsr |= flags(MXCSR); ctx.fp_mxcsr_live = 0
//   lea rcx, [ctx]; mov rdx, user; mov rax, callback; call rax
//   MXCSR = state(ctx.fpcr, ctx.fpsr); ctx.fpsr &= ~mirrored; ctx.fp_mxcsr_live = 1
//   cmp [pc], rbx; jne -> jmp [stub_indirect]          (callback moved pc)
//   interrupt_pending ? pc = x30, exit(interrupt)       (a stop requested meanwhile)
//   mov rbx, [x30]; RSB top == rbx ? pop, jmp entry : pc = rbx, jmp [stub_indirect]
// The interrupt poll: the caller's continuation is no safe point (only region
// starts and loop headers check), so without it a thread that returns from a
// host call after a stop request runs guest code on.
namespace {

const void* host_callback_code(HostCallback callback, void* user) {
    using x64::Gp;
    using x64::ptr;
    const auto field = [](std::size_t offset) { return ptr(Gp::r15, ctx_disp(offset)); };
    x64::Assembler a(160);
    a.mov(64, Gp::rbx, ptr(Gp::r15, x_disp(30)));
    a.mov(64, field(offsetof(GuestContext, pc)), Gp::rbx);
    // R12 is callee-saved. This is a flushed-state trampoline, so the
    // convention registers are reloaded before the guest continuation.
    constexpr auto activity = static_cast<std::int32_t>(offsetof(rt::ThreadState, guest_inactive_seq));
    rt::emit_fp_state_to_context(a, ptr(Gp::rsp, 8));
    // Parking only helps a peer reset full inline caches. Before the
    // first such site, leave this thread active across the call and skip
    // the locked unpark. A concurrent first fill may defer a reset, never
    // permit an unsafe one. Nested calls must stay active in either case.
    const auto active = a.new_label(), invoke = a.new_label(), resumed = a.new_label();
    a.mov_imm64(Gp::rax, reinterpret_cast<std::uint64_t>(&rt::g_inline_cache_reset_at));
    a.cmp(64, ptr(Gp::rax), -1);
    a.jcc_short(x64::Cond::e, active);
    a.mov(64, Gp::r12, field(offsetof(GuestContext, thread)));
    a.cmp(32, ptr(Gp::r12, offsetof(rt::ThreadState, guest_active_depth)), 1);
    a.jcc_short(x64::Cond::ne, active);
    a.mov(64, ptr(Gp::r12, activity), static_cast<std::int32_t>(rt::ThreadState::kHostCallback));
    a.jmp(invoke);
    a.bind(active);
    a.xor_(32, Gp::r12, Gp::r12);
    a.bind(invoke);
    a.lea(64, Gp::rcx, ptr(Gp::r15, -kContextBias));
    if (user) a.mov_imm64(Gp::rdx, reinterpret_cast<std::uint64_t>(user));
    else a.xor_(32, Gp::rdx, Gp::rdx);
    a.mov_imm64(Gp::rax, reinterpret_cast<std::uint64_t>(callback));
    a.call(Gp::rax);
    a.test(64, Gp::r12, Gp::r12);
    a.jcc_short(x64::Cond::z, resumed);
    // Store -> load barrier before any translated comparison can run.
    a.mov_imm(Gp::rax, rt::ThreadState::kActive);
    a.xchg(64, ptr(Gp::r12, activity), Gp::rax);
    a.bind(resumed);
    rt::emit_fp_state_from_context(a, ptr(Gp::rsp, 8));
    const x64::Label redirect = a.new_label(), interrupt = a.new_label();
    a.cmp(64, Gp::rbx, field(offsetof(GuestContext, pc)));
    a.jcc(x64::Cond::ne, redirect);
    a.mov(64, Gp::rbx, ptr(Gp::r15, x_disp(30)));
    a.cmp(32, field(offsetof(GuestContext, interrupt_pending)), 0);
    a.jcc(x64::Cond::ne, interrupt);
    a.jmp(field(offsetof(GuestContext, stub_host_return)));
    a.bind(redirect);
    a.jmp(field(offsetof(GuestContext, stub_indirect)));   // flushed state: loads them on a hit
    a.bind(interrupt);   // flushed state (rbx was reused): the dispatcher exit that stores nothing
    a.mov(64, field(offsetof(GuestContext, pc)), Gp::rbx);
    a.mov(32, field(offsetof(GuestContext, exit_reason)), static_cast<std::int32_t>(ExitReason::interrupt));
    a.mov_imm64(Gp::rax, reinterpret_cast<std::uint64_t>(rt::g_stubs.dispatch_exit));
    a.jmp(Gp::rax);
    a.finalize();
    void* code = rt::arena_allocate(a.size(), 16);
    std::memcpy(code, a.data(), a.size());
    host::vm::flush_instruction_cache(code, a.size());
    return code;
}

} // namespace

void register_host_callback(std::uint64_t guest_pc, HostCallback callback, void* user) {
    rt::ensure_initialized();
    rt::install_host_entry(guest_pc, host_callback_code(callback, user));
}

namespace {
void emit_leaf_return(x64::Assembler& a, int lr_host, x64::Label miss, x64::Label interrupt) {
    using x64::Gp;
    using x64::ptr;
    const auto field = [](std::size_t offset) { return ptr(Gp::r15, ctx_disp(offset)); };
    Gp x30 = Gp::r8;   // x30: in its convention host (kept by the call), else its context slot
    if (lr_host >= 0) x30 = x64::gp(static_cast<unsigned>(lr_host));
    else a.mov(64, x30, ptr(Gp::r15, x_disp(30)));
    a.cmp(32, field(offsetof(GuestContext, interrupt_pending)), 0);   // as host_callback_code
    a.jcc(x64::Cond::ne, interrupt);
    // Hardware RSB hit only when active (hw_rsb_free < kHwRsbEntries). When
    // off (the default), fall through to the software return probe.
    const x64::Label try_hw_rsb = a.new_label(), hw_miss = a.new_label();
    a.cmp(32, field(offsetof(GuestContext, hw_rsb_free)), static_cast<std::int32_t>(kHwRsbEntries));
    a.jcc(x64::Cond::b, try_hw_rsb);
    rt::emit_return_probe(a, x30, miss, true);
    a.bind(try_hw_rsb);
    a.test(64, x30, x30);
    a.jcc_short(x64::Cond::z, hw_miss);
    a.test(32, x30, 3);   // includes kHwRsbPoison
    a.jcc_short(x64::Cond::ne, hw_miss);
    a.mov(32, Gp::rax, field(offsetof(GuestContext, hw_rsb_free)));
    a.cmp(64, x30, ptr(Gp::r15, Gp::rax, 8, ctx_disp(offsetof(GuestContext, hw_rsb_guest))));
    a.jcc_short(x64::Cond::ne, hw_miss);
    a.lea(32, Gp::rdx, ptr(Gp::rax, 1));
    a.mov(32, field(offsetof(GuestContext, hw_rsb_free)), Gp::rdx);
    a.ret();
    a.bind(hw_miss);
    a.mov(64, Gp::rsp, field(offsetof(GuestContext, host_rsp)));
    a.mov(32, field(offsetof(GuestContext, hw_rsb_free)), static_cast<std::int32_t>(kHwRsbEntries));
    a.bind(miss);
    // Tail-called imports can return without a matching BL continuation.
    // Probe the same per-thread slots as a translated RET, keeping globals
    // live. Invalidation already scrubs these slots before arena reuse.
    // refill_live takes RCX = pc, R9 = table and EAX = slot * 4.
    const auto refill = a.new_label();
    a.mov(64, Gp::rcx, x30);
    a.mov(64, Gp::r9, field(offsetof(GuestContext, fast_lookup)));
    a.mov(32, Gp::rax, Gp::rcx);
    a.shr(32, Gp::rax, kFastLookupBits);
    a.xor_(32, Gp::rax, Gp::rcx);
    a.and_(32, Gp::rax, kFastLookupMask4);
    a.cmp(64, Gp::rcx, ptr(Gp::r9, Gp::rax, 4));
    a.jcc_short(x64::Cond::ne, refill);
    a.jmp(ptr(Gp::r9, Gp::rax, 4, 8));
    a.bind(refill);
    a.jmp(field(offsetof(GuestContext, stub_reserved)));
    a.bind(interrupt);   // live state: stub_dispatch_exit stores the convention registers
    a.mov(64, field(offsetof(GuestContext, pc)), x30);
    a.mov(32, field(offsetof(GuestContext, exit_reason)), static_cast<std::int32_t>(ExitReason::interrupt));
    a.jmp(field(offsetof(GuestContext, stub_dispatch_exit)));
}

void install_leaf_code(std::uint64_t guest_pc, x64::Assembler& a) {
    a.finalize();
    void* code = rt::arena_allocate(a.size(), 16);
    std::memcpy(code, a.data(), a.size());
    host::vm::flush_instruction_cache(code, a.size());
    {
        rt::ExclusiveLock lock(rt::g.map);
        rt::g_adapters.emplace(code, code);   // live-state code: no adapter
    }
    rt::install_host_entry(guest_pc, code);
}

enum class LeafInputs { gpr, gpr_sp, gpr_fp };

void register_host_leaf_impl(std::uint64_t guest_pc, std::uint64_t leaf, void* leaf_data, bool has_data,
                             LeafInputs inputs, HostCallback callback, void* user) {
    using x64::Gp;
    using x64::ptr;
    rt::ensure_initialized();
    const auto& conv = translator_register_convention();
    // x0..x9 in convention hosts (TRANSMUTE_FX_GLOBALS): stored to their slots
    // for the leaf, loaded back after it (its results). A declined leaf
    // changed nothing, so the fallback's adapter stores the same values.
    const auto arguments = conv.guest_mask & 0x3ffu;
    const auto each_argument = [&](auto&& fn) {
        for (auto m = arguments; m; m &= m - 1) {
            const auto g = static_cast<unsigned>(std::countr_zero(m));
            fn(ptr(Gp::r15, x_disp(g)), x64::gp(static_cast<unsigned>(conv.host[g])));
        }
    };
    // Pick a Win64/ms_abi callee-saved GPR outside the convention to keep rsp
    // across the call without a stack store/reload store-forwarding stall.
    std::uint32_t conv_hosts = 0;
    for (auto m = conv.guest_mask; m; m &= m - 1)
        conv_hosts |= 1u << static_cast<unsigned>(conv.host[std::countr_zero(m)]);
    Gp rsp_save = Gp::none;
    for (const Gp cand : {Gp::r12, Gp::r14, Gp::rbx, Gp::rbp, Gp::r13}) {
        if (((conv_hosts >> x64::id(cand)) & 1u) == 0) {
            rsp_save = cand;
            break;
        }
    }
    const void* fallback = host_callback_code(callback, user);
    {
        rt::ExclusiveLock lock(rt::g.map);
        fallback = rt::host_entry_adapter(fallback);
    }
    const int lr_host = (conv.guest_mask >> 30) & 1u ? conv.host[30] : -1;
    x64::Assembler a(320);
    const x64::Label slow = a.new_label(), miss = a.new_label(), interrupt = a.new_label(), data = a.new_label();
    if (inputs == LeafInputs::gpr_sp && ((conv.guest_mask >> 31) & 1u))
        a.mov(64, ptr(Gp::r15, x_disp(31)), x64::gp(static_cast<unsigned>(conv.host[31])));
    each_argument([&](x64::Mem slot, Gp host) { a.mov(64, slot, host); });
    // Only an FP leaf reads and writes the context's vectors.
    const auto each_vector = [&](auto&& fn) {
        for (auto m = inputs == LeafInputs::gpr_fp ? conv.vector_mask : 0u; m; m &= m - 1) {
            const auto v = static_cast<unsigned>(std::countr_zero(m));
            fn(ptr(Gp::r15, v_disp(v)), x64::xmm(static_cast<unsigned>(conv.vector_host[v])));
        }
    };
    each_vector([&](x64::Mem slot, x64::Xmm host) { a.movups(slot, host); });
    // Align rsp to 16 bytes + 32-byte shadow space while keeping any HW RSB
    // frames above rsp intact (100% re-entrant).
    if (rsp_save != Gp::none) {
        a.mov(64, rsp_save, Gp::rsp);
        a.and_(64, Gp::rsp, -16);
        a.sub(64, Gp::rsp, 32);
    } else {
        a.mov(64, Gp::rax, Gp::rsp);
        a.and_(64, Gp::rsp, -16);
        a.sub(64, Gp::rsp, 48);
        a.mov(64, ptr(Gp::rsp, 32), Gp::rax);
    }
    a.lea(64, Gp::rcx, ptr(Gp::r15, -kContextBias));
    if (has_data) a.mov_imm64(Gp::rdx, reinterpret_cast<std::uint64_t>(leaf_data));
    a.mov_imm64(Gp::rax, leaf);
    a.call(Gp::rax);
    if (rsp_save != Gp::none) a.mov(64, Gp::rsp, rsp_save);
    else a.mov(64, Gp::rsp, ptr(Gp::rsp, 32));
    a.test(8, Gp::rax, Gp::rax);
    a.jcc(x64::Cond::e, slow);
    each_argument([&](x64::Mem slot, Gp host) { a.mov(64, host, slot); });
    each_vector([&](x64::Mem slot, x64::Xmm host) { a.movups(host, slot); });
    emit_leaf_return(a, lr_host, miss, interrupt);
    a.bind(slow);
    a.jmp(x64::rip(data));
    a.align(8);
    a.bind(data);
    a.dq(reinterpret_cast<std::uint64_t>(fallback));
    install_leaf_code(guest_pc, a);
}
} // namespace

// The leaf entry (process.hpp): entered by jmp from translated code, flushed,
// with the convention registers live and rsp == ctx->host_rsp, so the leaf is
// an ordinary Win64 call that keeps them (and the arena's generic unwind
// entry covers it). It is installed without an adapter; the callback's own
// entry, behind its adapter, is the fallback.
void register_host_leaf(std::uint64_t guest_pc, HostLeaf leaf, HostCallback callback, void* user) {
    register_host_leaf_impl(guest_pc, reinterpret_cast<std::uint64_t>(leaf), nullptr, false, LeafInputs::gpr_sp, callback, user);
}

void register_host_leaf(std::uint64_t guest_pc, HostLeafWithData leaf, void* leaf_data, HostCallback callback, void* user) {
    register_host_leaf_impl(guest_pc, reinterpret_cast<std::uint64_t>(leaf), leaf_data, true, LeafInputs::gpr_sp, callback, user);
}

void register_host_gpr_leaf(std::uint64_t guest_pc, HostLeaf leaf, HostCallback callback, void* user) {
    register_host_leaf_impl(guest_pc, reinterpret_cast<std::uint64_t>(leaf), nullptr, false, LeafInputs::gpr, callback, user);
}

void register_host_fp_leaf(std::uint64_t guest_pc, HostLeaf leaf, HostCallback callback, void* user) {
    register_host_leaf_impl(guest_pc, reinterpret_cast<std::uint64_t>(leaf), nullptr, false, LeafInputs::gpr_fp, callback, user);
}

void register_host_stack_probe(std::uint64_t guest_pc, HostCallback callback, void* user) {
    using x64::Gp;
    using x64::ptr;
    rt::ensure_initialized();
    const auto field = [](std::size_t offset) { return ptr(Gp::r15, ctx_disp(offset)); };
    const auto& conv = translator_register_convention();
    const void* fallback = host_callback_code(callback, user);
    {
        rt::ExclusiveLock lock(rt::g.map);
        fallback = rt::host_entry_adapter(fallback);
    }
    const int lr_host = (conv.guest_mask >> 30) & 1u ? conv.host[30] : -1;
    x64::Assembler a(256);
    const x64::Label slow = a.new_label(), miss = a.new_label(), interrupt = a.new_label(), data = a.new_label();
    // size = (uint32_t)x[9], sp = x[31].
    if ((conv.guest_mask >> 9) & 1u)
        a.mov(32, Gp::rax, x64::gp(static_cast<unsigned>(conv.host[9])));
    else
        a.mov(32, Gp::rax, ptr(Gp::r15, x_disp(9)));
    Gp sp = Gp::rcx;
    if ((conv.guest_mask >> 31) & 1u) sp = x64::gp(static_cast<unsigned>(conv.host[31]));
    else a.mov(64, sp, ptr(Gp::r15, x_disp(31)));
    a.cmp(64, Gp::rax, sp);
    a.jcc(x64::Cond::a, slow);                                           // size > sp
    a.cmp(64, sp, field(offsetof(GuestContext, guest_stack_base)));
    a.jcc(x64::Cond::a, slow);                                           // sp > base
    a.mov(64, Gp::rdx, sp);
    a.sub(64, Gp::rdx, Gp::rax);
    a.cmp(64, Gp::rdx, field(offsetof(GuestContext, guest_stack_limit)));
    a.jcc(x64::Cond::b, slow);                                           // sp - size < limit
    emit_leaf_return(a, lr_host, miss, interrupt);
    a.bind(slow);
    a.jmp(x64::rip(data));
    a.align(8);
    a.bind(data);
    a.dq(reinterpret_cast<std::uint64_t>(fallback));
    install_leaf_code(guest_pc, a);
}

void unregister_host_entry(std::uint64_t guest_pc) {
    rt::ensure_initialized();
    rt::remove_host_entry(guest_pc);
}

std::uint32_t guest_page_protection(std::uint64_t address) noexcept { return rt::saved_page_protection(address); }

void invalidate_guest_code(std::uint64_t address, std::uint64_t size) {
    rt::ensure_initialized();
    if (size == 0) return;
    const auto end = address + size < address ? ~std::uint64_t{0} : address + size;
    rt::drop_reusable(address, end);
    rt::drop_guest_code_copies(address, end);
    rt::g_access_epoch.fetch_add(1, std::memory_order_acq_rel);
    // Common case for data heap discards/unmaps and Mojo IPC buffers: no
    // translated regions, SMC-protected pages, readonly ranges, or shared
    // aliases overlap [first, end). Verify under the shared map lock first so
    // non-code VM operations never stall translators or bump g.epoch.
    const auto first = address & ~(rt::kPage - 1);
    if (!rt::shared_memory_has_alias(first, end)) {
        rt::SharedLock shared(rt::g.map);
        bool needs_exclusive = false;
        if (!rt::g.readonly_ranges.empty()) {
            auto it = rt::g.readonly_ranges.upper_bound(first);
            if (it != rt::g.readonly_ranges.begin() && std::prev(it)->second > first) needs_exclusive = true;
            else if (it != rt::g.readonly_ranges.end() && it->first < end) needs_exclusive = true;
        }
        if (!needs_exclusive) {
            const bool sparse = (end - first) / rt::kPage > rt::g.pages.pages() + rt::g.protected_pages.size();
            if (sparse) {
                for (const auto& [page, saved] : rt::g.protected_pages) {
                    (void)saved;
                    if (page >= first && page < end) {
                        needs_exclusive = true;
                        break;
                    }
                }
                if (!needs_exclusive) {
                    rt::g.pages.for_each_page([&](std::uint64_t page) {
                        if (needs_exclusive || page < first || page >= end) return;
                        rt::g.pages.for_each(page, [&](rt::Region* r) {
                            if (rt::overlaps(*r, address, end)) needs_exclusive = true;
                        });
                    });
                }
            } else {
                for (auto page = first; page < end && !needs_exclusive; page += rt::kPage) {
                    if (!rt::g.protected_pages.empty() && rt::g.protected_pages.count(page)) {
                        needs_exclusive = true;
                        break;
                    }
                    rt::g.pages.for_each(page, [&](rt::Region* r) {
                        if (rt::overlaps(*r, address, end)) needs_exclusive = true;
                    });
                }
            }
        }
        if (!needs_exclusive) {
            bool touches_code = rt::registered_code_overlaps(first, end);
            if (!touches_code) {
                if (end - first > (64u << 20)) {
                    touches_code = true;
                } else {
                    const auto* m = find_guest_module(first);
                    if (m && first < m->text_end && end > m->text_begin) touches_code = true;
                    else if (end > first + rt::kPage) {
                        const auto* m2 = find_guest_module(end - 1);
                        if (m2 && first < m2->text_end && end > m2->text_begin) touches_code = true;
                    }
                }
            }
            if (touches_code) rt::g.epoch.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
    }
    rt::ExclusiveLock lock(rt::g.map);
    rt::invalidate_locked(address, end, true);
}

void guest_protection_lowered(std::uint64_t address, std::uint64_t size) {
    rt::ensure_initialized();
    if (size == 0) return;
    const auto begin = address & ~(rt::kPage - 1);
    const auto end = address + size < address ? ~std::uint64_t{0} : address + size;
    rt::g_access_epoch.fetch_add(1, std::memory_order_acq_rel);
    rt::ExclusiveLock lock(rt::g.map);
    auto& saved = rt::g.protected_pages;
    if (saved.empty()) return;
    if ((end - begin) / rt::kPage > saved.size()) {
        for (auto it = saved.begin(); it != saved.end();) it = it->first >= begin && it->first < end ? saved.erase(it) : std::next(it);
    } else {
        for (auto page = begin; page < end; page += rt::kPage) saved.erase(page);
    }
    rt::g.protected_count.store(saved.size(), std::memory_order_release);
}

void guest_jit_write_window(bool open) {
    rt::ensure_initialized();
    rt::t_jit_window = open;
    if (open || !rt::g_deferred_any.load(std::memory_order_acquire)) return;
    rt::ExclusiveLock lock(rt::g.map);
    rt::check_deferred_pages();
}

void flush_guest_code(std::uint64_t address, std::uint64_t size) {
    rt::ensure_initialized();
    if (size == 0) return;
    const auto end = address + size < address ? ~std::uint64_t{0} : address + size;
    rt::count(rt::g_counters.code_flushes);
    rt::count(rt::g_counters.code_flush_bytes, end - address);
    // Common case for a guest JIT (V8): flushing newly written code that has
    // no overlapping translation yet. Check under the shared map lock first so
    // an empty flush does not stall translators or bump the invalidation epoch.
    const auto first = address & ~(rt::kPage - 1);
    if (!rt::shared_memory_has_alias(first, end)) {
        rt::SharedLock shared(rt::g.map);
        bool needs_exclusive = false;
        const bool sparse = (end - first) / rt::kPage > rt::g.pages.pages() + rt::g.protected_pages.size();
        if (sparse) {
            for (const auto& [page, saved] : rt::g.protected_pages) {
                (void)saved;
                if (page >= first && page < end) {
                    needs_exclusive = true;
                    break;
                }
            }
            if (!needs_exclusive) {
                rt::g.pages.for_each_page([&](std::uint64_t page) {
                    if (needs_exclusive || page < first || page >= end) return;
                    rt::g.pages.for_each(page, [&](rt::Region* r) {
                        if (rt::overlaps(*r, address, end)) needs_exclusive = true;
                    });
                });
            }
        } else {
            for (auto page = first; page < end && !needs_exclusive; page += rt::kPage) {
                if (!rt::g.protected_pages.empty() && rt::g.protected_pages.count(page)) {
                    needs_exclusive = true;
                    break;
                }
                rt::g.pages.for_each(page, [&](rt::Region* r) {
                    if (rt::overlaps(*r, address, end)) needs_exclusive = true;
                });
            }
        }
        if (!needs_exclusive) return;
    }
    rt::ExclusiveLock lock(rt::g.map);
    if (rt::invalidate_locked(address, end, true)) rt::count(rt::g_counters.code_flush_hits);
}

} // namespace transmute::fx

