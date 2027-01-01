#include "win64/runtime/small_heap.hpp"

#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace transmute::win64 {
namespace {

using Index = std::uint16_t;
constexpr Index none = 0x7fff, vacant = 0x8000;
constexpr Va slot_unit = 16;
static_assert(SmallHeap::limit < vacant && SmallHeap::run_size / slot_unit < none);
static_assert(SmallHeap::limit <= page_size);
static_assert((SmallHeap::run_size & (SmallHeap::run_size - 1)) == 0);
constexpr unsigned run_shift = 16;
static_assert((Va{1} << run_shift) == SmallHeap::run_size);
constexpr unsigned arena_count = 16;

// 48 segregated size classes covering 16..4096 bytes (exact 16B steps up to
// 256B, then <=11.1% internal fragmentation up to 4 KiB). Every slot size is
// a multiple of 16 bytes, preserving Win64 16-byte heap alignment.
struct ClassInfo {
    std::uint16_t slot;      // bytes per slot (16..4096)
    std::uint16_t count;     // slots per 64 KiB run (16..4096)
    std::uint32_t recip;     // ceil(2^24 / (slot / 16)) for division-free index
};

constexpr unsigned class_count = 48;

consteval std::array<ClassInfo, class_count> make_classes() {
    std::array<ClassInfo, class_count> c{};
    unsigned idx = 0;
    auto add = [&](unsigned bytes) {
        const unsigned u = bytes / slot_unit;
        const std::uint32_t recip = static_cast<std::uint32_t>(((std::uint64_t{1} << 24) + u - 1) / u);
        c[idx++] = {static_cast<std::uint16_t>(bytes), static_cast<std::uint16_t>(SmallHeap::run_size / bytes), recip};
    };
    for (unsigned s = 16; s <= 256; s += 16) add(s);      // 16 classes: 16..256 (step 16)
    for (unsigned s = 288; s <= 512; s += 32) add(s);     // 8 classes:  288..512 (step 32)
    for (unsigned s = 576; s <= 1024; s += 64) add(s);    // 8 classes:  576..1024 (step 64)
    for (unsigned s = 1152; s <= 2048; s += 128) add(s);  // 8 classes:  1152..2048 (step 128)
    for (unsigned s = 2304; s <= 4096; s += 256) add(s);  // 8 classes:  2304..4096 (step 256)
    return c;
}
constexpr auto classes = make_classes();

// 256-byte O(1) lookup mapping ((max(bytes, 1) - 1) >> 4) -> size class [0..47].
consteval std::array<std::uint8_t, SmallHeap::limit / slot_unit> make_class_map() {
    std::array<std::uint8_t, SmallHeap::limit / slot_unit> m{};
    unsigned cls = 0;
    for (unsigned u = 0; u < m.size(); ++u) {
        const unsigned bytes = (u + 1) * slot_unit;
        while (classes[cls].slot < bytes) ++cls;
        m[u] = static_cast<std::uint8_t>(cls);
    }
    return m;
}
constexpr auto class_map = make_class_map();

inline unsigned class_of(Va bytes) {
    const auto unit = static_cast<unsigned>((bytes ? bytes - 1 : 0) >> 4);
    return class_map[unit];
}

// An arena normally has just its allocating thread. A remote free, walk,
// or another thread assigned the same arena can still arrive at any time.
// The contended state passes the wake obligation along to the next owner.
class ArenaLock {
    static constexpr unsigned idle = 0, held = 1, contended = 2;
    std::atomic<unsigned> state{};

    [[gnu::noinline]] void slow_lock() {
        while (state.exchange(contended, std::memory_order_acquire) != idle)
            state.wait(contended, std::memory_order_relaxed);
    }

public:
    void lock() {
        unsigned expected = idle;
        if (!state.compare_exchange_strong(expected, held, std::memory_order_acquire,
                                           std::memory_order_relaxed)) [[unlikely]] slow_lock();
    }
    void unlock() {
        if (state.exchange(idle, std::memory_order_release) == contended) [[unlikely]] state.notify_one();
    }
};

struct Arena;
struct Run {
    // Hot lookup & allocation metadata packed in the first cache line.
    Arena* arena{};
    Va base{};
    std::unique_ptr<Index[]> slots; // uninitialized beyond `fresh`; no zero-init on resize
    std::uint32_t recip{};
    std::uint16_t slot{};
    Index count{}, used{}, fresh{}, head{none};
    Index slots_cap{};
    std::uint8_t size_class{};
    Run *previous{}, *next{}; // among the runs of its class with free slots
};

struct alignas(128) Arena {
    ArenaLock mutex;
    std::array<Run*, class_count> open{};
    std::array<Run*, class_count> open_tail{};
    std::array<std::uint16_t, class_count> open_count{};
    std::deque<Run> runs;
    std::vector<Run*> spare;

    void link_front(Run* run) {
        const auto cls = run->size_class;
        auto& first = open[cls];
        run->previous = nullptr;
        run->next = first;
        if (first) first->previous = run;
        else open_tail[cls] = run;
        first = run;
        ++open_count[cls];
    }

    void link_back(Run* run) {
        const auto cls = run->size_class;
        auto& last = open_tail[cls];
        run->next = nullptr;
        run->previous = last;
        if (last) last->next = run;
        else open[cls] = run;
        last = run;
        ++open_count[cls];
    }

    void unlink(Run* run) {
        const auto cls = run->size_class;
        if (run->previous) run->previous->next = run->next;
        else open[cls] = run->next;
        if (run->next) run->next->previous = run->previous;
        else open_tail[cls] = run->previous;
        run->previous = run->next = nullptr;
        --open_count[cls];
    }

    // Demote an emptied kept run to the tail so allocations pack partially
    // used runs first, keeping the warm reserve empty until needed.
    void move_to_back(Run* run) {
        if (!run->next) return;
        unlink(run);
        link_back(run);
    }
};

unsigned own_arena() {
    static std::atomic<unsigned> next{};
    thread_local unsigned index = arena_count;
    if (index >= arena_count) [[unlikely]] {
        index = next.fetch_add(1, std::memory_order_relaxed) % arena_count;
    }
    return index;
}

} // namespace

struct SmallHeap::Impl {
    // Reserve the sparse table on first use. Both the table and the
    // separately initialized arenas live until all heap users have stopped.
    using Cell = std::atomic<Run*>;

    Memory& memory;
    const FlatView flat_view;
    Va first, span;
    Arena primary_arena;
    std::array<std::atomic<Arena*>, arena_count - 1> extra_arenas{};
    std::atomic<Cell*> table{};
    const std::size_t table_bytes;
    std::mutex init_mutex;

    Impl(Memory& memory, Va first, Va last)
        : memory(memory), flat_view(memory.flat()), first(first), span(last - first),
          table_bytes(span / run_size * sizeof(Cell)) {}
    ~Impl() {
        for (auto& a : extra_arenas) delete a.load(std::memory_order_relaxed);
        if (auto* p = table.load(std::memory_order_relaxed)) munmap(p, table_bytes);
    }

    Arena* try_arena(unsigned idx) noexcept {
        if (idx == 0) return &primary_arena;
        return extra_arenas[idx - 1].load(std::memory_order_acquire);
    }

    Arena& ensure_arena(unsigned idx) {
        if (idx == 0) return primary_arena;
        auto& slot = extra_arenas[idx - 1];
        if (auto* a = slot.load(std::memory_order_acquire)) return *a;
        std::lock_guard lock(init_mutex);
        if (auto* a = slot.load(std::memory_order_relaxed)) return *a;
        auto* a = new Arena();
        slot.store(a, std::memory_order_release);
        return *a;
    }

    Cell& ensure_cell(Va address) {
        auto* p = table.load(std::memory_order_acquire);
        if (!p) [[unlikely]] {
            std::lock_guard lock(init_mutex);
            p = table.load(std::memory_order_relaxed);
            if (!p) {
                void* mapping = mmap(nullptr, table_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                if (mapping == MAP_FAILED) throw std::bad_alloc();
                p = static_cast<Cell*>(mapping);
                table.store(p, std::memory_order_release);
            }
        }
        return p[(address - first) >> run_shift];
    }

    Cell& cell(Va address) const {
        return table.load(std::memory_order_relaxed)[(address - first) >> run_shift];
    }
    Run* run_at(Va address) const {
        const Va delta = address - first;
        if (delta >= span) return nullptr;
        const auto* p = table.load(std::memory_order_acquire);
        return p ? p[delta >> run_shift].load(std::memory_order_acquire) : nullptr;
    }

    // Calls visit(run, slot index) for an allocated block, under the lock of
    // its arena. Uses precomputed reciprocal multiplication for O(1)
    // division-free slot alignment and index validation.
    template<class F> bool with_block(Run* run, Va address, F visit) const {
        if (!run) return false;
        std::lock_guard lock(run->arena->mutex);
        if (run->base != (address & ~(run_size - 1))) return false;
        const unsigned offset = static_cast<unsigned>(address & (run_size - 1));
        const unsigned u = offset >> 4;
        const unsigned q = static_cast<unsigned>((std::uint64_t{u} * run->recip) >> 24);
        if (q * run->slot != offset) [[unlikely]] return false;
        const auto index = Index(q);
        if (index >= run->fresh || (run->slots[index] & vacant)) [[unlikely]] return false;
        visit(*run, index);
        return true;
    }

    void clear(Va address, Va bytes) {
        if (!bytes) return;
        // Direct lock-free memset in plain mode when every touched 4 KiB page
        // grants fast_write (handles cross-page small blocks without VM lock).
        if (flat_view.base && !memory.ordered() && address < flat_span && bytes <= flat_span - address) [[likely]] {
            const auto first_page = address / page_size;
            const auto last_page = (address + bytes - 1) / page_size;
            bool direct = (__atomic_load_n(&flat_view.table[first_page], __ATOMIC_RELAXED) & fast_write) != 0;
            if (direct && last_page != first_page) {
                direct = (__atomic_load_n(&flat_view.table[last_page], __ATOMIC_RELAXED) & fast_write) != 0;
            }
            if (direct) [[likely]] {
                std::memset(flat_view.base + address, 0, bytes);
                return;
            }
        }
        static constexpr std::array<std::byte, limit> zeros{};
        memory.write(address, zeros.data(), bytes);
    }
};

SmallHeap::SmallHeap(Memory& memory, Va first, Va last) : impl_(std::make_unique<Impl>(memory, first, last)) {}
SmallHeap::~SmallHeap() = default;

Va SmallHeap::allocate(Va bytes, bool zero, Va preserved) {
    auto* arena_ptr = impl_->try_arena(own_arena());
    if (!arena_ptr) [[unlikely]] return 0;
    auto& arena = *arena_ptr;
    const unsigned cls = class_of(bytes);
    Va address;
    {
        std::lock_guard lock(arena.mutex);
        auto* run = arena.open[cls];
        if (!run) [[unlikely]] return 0;
        Index index;
        if (run->head != none) {
            index = run->head;
            run->head = run->slots[index] & none;
        } else {
            index = run->fresh++;
        }
        run->slots[index] = Index(bytes);
        if (++run->used == run->count) [[unlikely]] arena.unlink(run);
        address = run->base + Va(index) * run->slot;
    }
    if (zero && bytes > preserved) {
        try { impl_->clear(address + preserved, bytes - preserved); }
        catch (...) { release(address); throw; }
    }
    return address;
}

void SmallHeap::add(Va base, Va bytes) {
    // Ensure the backing table and arena before taking arena.mutex
    // so mmap/alloc failures leave arena state untouched and locks never nest.
    auto& slot = impl_->ensure_cell(base);
    auto& arena = impl_->ensure_arena(own_arena());
    const unsigned cls = class_of(bytes);
    const auto& info = classes[cls];
    std::lock_guard lock(arena.mutex);
    Run* run;
    if (!arena.spare.empty()) {
        run = arena.spare.back();
        arena.spare.pop_back();
    } else {
        run = &arena.runs.emplace_back();
    }
    if (!run->arena) run->arena = &arena;
    run->size_class = static_cast<std::uint8_t>(cls);
    run->slot = info.slot;
    run->recip = info.recip;
    run->count = info.count;
    run->used = run->fresh = 0;
    run->head = none;
    if (run->slots_cap < info.count) {
        run->slots.reset(new Index[info.count]);
        run->slots_cap = info.count;
    }
    run->base = base;
    arena.link_front(run);
    slot.store(run, std::memory_order_release);
}

bool SmallHeap::owns(Va address) const { return impl_->run_at(address) != nullptr; }

std::optional<Va> SmallHeap::size(Va address) const {
    auto* owner = impl_->run_at(address);
    if (!owner) return std::nullopt;
    Va result = ~Va{};
    impl_->with_block(owner, address, [&](const Run& run, Index index) { result = run.slots[index]; });
    return result;
}

SmallHeap::Released SmallHeap::release(Va address) {
    Released result;
    auto* owner = impl_->run_at(address);
    result.owned = owner != nullptr;
    result.valid = impl_->with_block(owner, address, [&](Run& run, Index index) {
        auto& arena = *run.arena;
        if (run.used-- == run.count) [[unlikely]] arena.link_front(&run);
        if (run.used) {
            run.slots[index] = vacant | run.head;
            run.head = index;
            return;
        }
        // Emptied run: reset bump allocator for sequential reuse. Keep up to
        // two open runs per class (demoting empty runs to the tail so
        // partially used runs fill first) to absorb bulk alloc/free churn
        // without ping-ponging into the main heap lock.
        run.fresh = 0;
        run.head = none;
        if (arena.open_count[run.size_class] <= 2) {
            arena.move_to_back(&run);
            return;
        }
        arena.unlink(&run);
        result.run = std::exchange(run.base, 0);
        impl_->cell(result.run).store(nullptr, std::memory_order_release);
        arena.spare.push_back(&run);
    });
    return result;
}

bool SmallHeap::resize(Va address, Va bytes, bool zero, Va& old_size) {
    bool fits = false;
    old_size = ~Va{};
    impl_->with_block(impl_->run_at(address), address, [&](Run& run, Index index) {
        old_size = run.slots[index];
        if (bytes > run.slot) return;
        // Keep the original size if clearing the tail faults.
        if (zero && bytes > old_size) impl_->clear(address + old_size, bytes - old_size);
        run.slots[index] = Index(bytes);
        fits = true;
    });
    return fits;
}

void SmallHeap::walk(Va address, const std::function<void(const Slot&)>& visit) const {
    auto* run = impl_->run_at(address);
    if (!run) return;
    std::vector<Index> sizes;
    Va base, slot;
    {
        std::lock_guard lock(run->arena->mutex);
        base = run->base;
        slot = run->slot;
        if (base != address) return;
        sizes.assign(run->slots.get(), run->slots.get() + run->fresh);
        sizes.resize(run->count, vacant);
    }
    for (std::size_t i = 0; i < sizes.size();) {
        if (!(sizes[i] & vacant)) {
            visit({base + i * slot, sizes[i], slot});
            ++i;
            continue;
        }
        const auto start = i;
        while (i < sizes.size() && (sizes[i] & vacant)) ++i;
        visit({base + start * slot, std::nullopt, (i - start) * slot});
    }
}

} // namespace transmute::win64
