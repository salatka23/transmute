#include "win64/runtime/small_heap.hpp"

#include <os/lock.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <new>
#include <vector>

namespace transmute::win64 {
namespace {

using Index = std::uint16_t;
constexpr Index none = 0xffff, vacant = 0xffff;
constexpr Va slot_unit = 16;
constexpr unsigned class_count = SmallHeap::limit / slot_unit, arena_count = 16;
unsigned class_of(Va bytes) { return unsigned((std::max<Va>(bytes,1) - 1) / slot_unit); }

class SpinLock {
public:
    void lock() { os_unfair_lock_lock(&lock_); }
    void unlock() { os_unfair_lock_unlock(&lock_); }
private:
    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
};

struct Arena;
struct Run {
    Arena* arena{};
    Run *previous{}, *next{}; // among the runs of its class with free slots
    std::atomic<Va> base{};   // zero while unused
    Va slot{};
    Index count{}, used{}, fresh{}, head{none}; // slots from `fresh` on were never used
    std::vector<Index> sizes, links;            // requested size or vacant; free list
};
struct alignas(128) Arena {
    SpinLock mutex;
    std::array<Run*,class_count> open{};
    std::deque<Run> runs;
    std::vector<Run*> spare;

    void link(Run* run) {
        auto& first = open[run->slot / slot_unit - 1];
        run->previous = nullptr;
        run->next = first;
        if (first) first->previous = run;
        first = run;
    }
    void unlink(Run* run) {
        if (run->previous) run->previous->next = run->next;
        else open[run->slot / slot_unit - 1] = run->next;
        if (run->next) run->next->previous = run->previous;
        run->previous = run->next = nullptr;
    }
};

unsigned own_arena() {
    static std::atomic<unsigned> next{};
    thread_local const unsigned index = next.fetch_add(1,std::memory_order_relaxed) % arena_count;
    return index;
}

} // namespace

struct SmallHeap::Impl {
    Memory& memory;
    Va first, last;
    std::array<Arena,arena_count> arenas;
    // One entry per 64 KiB of the range, zero-filled on demand by the host.
    std::atomic<Run*>* table{};
    std::size_t table_bytes;

    Impl(Memory& memory, Va first, Va last)
        : memory(memory), first(first), last(last), table_bytes((last - first) / run_size * sizeof(*table)) {
        void* p = mmap(nullptr,table_bytes,PROT_READ | PROT_WRITE,MAP_PRIVATE | MAP_ANON,-1,0);
        if (p == MAP_FAILED) throw std::bad_alloc();
        table = static_cast<std::atomic<Run*>*>(p);
    }
    ~Impl() { munmap(table,table_bytes); }

    std::atomic<Run*>& cell(Va address) const { return table[(address - first) / run_size]; }
    Run* run_at(Va address) const {
        return address < first || address >= last ? nullptr : cell(address).load(std::memory_order_acquire);
    }

    // Calls visit(run, slot index) for an allocated block, under the lock of
    // its arena. A run object keeps its arena for ever, but another thread may
    // have retired the run in the meantime.
    template<class F> bool with_block(Va address, F visit) const {
        auto* run = run_at(address);
        if (!run) return false;
        std::lock_guard lock(run->arena->mutex);
        const auto base = run->base.load(std::memory_order_relaxed);
        if (base != (address & ~(run_size - 1)) || (address - base) % run->slot) return false;
        const auto index = Index((address - base) / run->slot);
        if (index >= run->count || run->sizes[index] == vacant) return false;
        visit(*run,index);
        return true;
    }

    void clear(Va address, Va bytes) {
        static constexpr std::array<std::byte,limit> zeros{};
        if (bytes) memory.write(address,zeros.data(),bytes);
    }
};

SmallHeap::SmallHeap(Memory& memory, Va first, Va last) : impl_(std::make_unique<Impl>(memory,first,last)) {}
SmallHeap::~SmallHeap() = default;

Va SmallHeap::allocate(Va bytes, bool zero) {
    auto& arena = impl_->arenas[own_arena()];
    Va address;
    {
        std::lock_guard lock(arena.mutex);
        auto* run = arena.open[class_of(bytes)];
        if (!run) return 0;
        Index index;
        if (run->head != none) {
            index = run->head;
            run->head = run->links[index];
        } else index = run->fresh++;
        run->sizes[index] = Index(bytes);
        if (++run->used == run->count) arena.unlink(run);
        address = run->base.load(std::memory_order_relaxed) + index * run->slot;
    }
    if (zero) {
        try { impl_->clear(address,bytes); }
        catch (...) { release(address); throw; }
    }
    return address;
}

void SmallHeap::add(Va base, Va bytes) {
    auto& arena = impl_->arenas[own_arena()];
    std::lock_guard lock(arena.mutex);
    Run* run;
    if (!arena.spare.empty()) {
        run = arena.spare.back();
        arena.spare.pop_back();
    } else run = &arena.runs.emplace_back();
    run->arena = &arena;
    run->slot = (class_of(bytes) + 1) * slot_unit;
    run->count = Index(run_size / run->slot);
    run->used = run->fresh = 0;
    run->head = none;
    run->sizes.assign(run->count,vacant);
    run->links.assign(run->count,none);
    run->base.store(base,std::memory_order_relaxed);
    arena.link(run);
    impl_->cell(base).store(run,std::memory_order_release);
}

bool SmallHeap::owns(Va address) const { return impl_->run_at(address) != nullptr; }

std::optional<Va> SmallHeap::size(Va address) const {
    std::optional<Va> result;
    impl_->with_block(address,[&](const Run& run, Index index) { result = run.sizes[index]; });
    return result;
}

SmallHeap::Released SmallHeap::release(Va address) {
    Released result;
    result.valid = impl_->with_block(address,[&](Run& run, Index index) {
        auto& arena = *run.arena;
        run.sizes[index] = vacant;
        run.links[index] = run.head;
        run.head = index;
        if (run.used-- == run.count) arena.link(&run);
        // Keep one run of each size for the next allocation.
        if (run.used || (!run.previous && !run.next)) return;
        arena.unlink(&run);
        result.run = run.base.exchange(0,std::memory_order_relaxed);
        impl_->cell(result.run).store(nullptr,std::memory_order_release);
        arena.spare.push_back(&run);
    });
    return result;
}

bool SmallHeap::resize(Va address, Va bytes, bool zero) {
    bool fits = false;
    Va old{};
    impl_->with_block(address,[&](Run& run, Index index) {
        if (bytes > run.slot) return;
        fits = true;
        old = run.sizes[index];
        run.sizes[index] = Index(bytes);
    });
    if (fits && zero && bytes > old) impl_->clear(address + old,bytes - old);
    return fits;
}

void SmallHeap::walk(Va address, const std::function<void(const Slot&)>& visit) const {
    auto* run = impl_->run_at(address);
    if (!run) return;
    std::vector<Index> sizes;
    Va base, slot;
    {
        std::lock_guard lock(run->arena->mutex);
        base = run->base.load(std::memory_order_relaxed);
        slot = run->slot;
        if (base != address) return;
        sizes = run->sizes;
    }
    for (std::size_t i = 0; i < sizes.size();) {
        if (sizes[i] != vacant) {
            visit({base + i * slot,sizes[i],slot});
            ++i;
            continue;
        }
        const auto start = i;
        while (i < sizes.size() && sizes[i] == vacant) ++i;
        visit({base + start * slot,std::nullopt,(i - start) * slot});
    }
}

} // namespace transmute::win64
