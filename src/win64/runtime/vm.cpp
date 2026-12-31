#include "win64/runtime/vm.hpp"
#include "win64/runtime/guard_layout.hpp"
#include "win64/runtime/small_heap.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/metrics.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <functional>
#include <map>
#include <unordered_map>
#include <mutex>
#include <system_error>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using std::string_view;

constexpr Va granule = 65536;
constexpr Va heap_start = VirtualMemory::process_heap;
constexpr Va vm_start = 0x30000000000;
constexpr Va vm_end = 0x40000000000;
// Reservations that cannot fit the 1 TiB window above (GHC's runtime
// reserves 1 TiB + 1 MiB for its heap up front) come from this range,
// which nothing else maps. Windows offers 128 TiB of user address space.
constexpr Va address_max = 0x7ffffffeffff; // lpMaximumApplicationAddress
constexpr Va large_start = 0x100000000000, large_end = 0x300000000000;
constexpr Word commit = 0x1000, reserve = 0x2000, decommit = 0x4000, release_all = 0x8000;
constexpr Word free_region = 0x10000, private_region = 0x20000, image_region = 0x1000000;
constexpr Word top_down = 0x100000, guard = 0x100, reset = 0x80000;
// VirtualAlloc2 only: reserve a placeholder, or allocate in place of one.
constexpr Word reserve_placeholder = 0x40000, replace_flag = 0x4000;
// With MEM_RELEASE: join placeholders, or leave one where the pages were.
constexpr Word coalesce_flag = 1, preserve_flag = 2;
// PAGE_TARGETS_INVALID for VirtualAlloc and PAGE_TARGETS_NO_UPDATE for
// VirtualProtect share the same bit. Neither grants write or execute access.
constexpr Word targets_modifier = 0x40000000;
// PAGE_NOCACHE and PAGE_WRITECOMBINE belong to a whole allocation. They only
// describe how a processor caches it, so they are remembered and reported.
constexpr Word cache_modifiers = 0x600;
constexpr Word commitment_limit = 1455;
constexpr Word invalid_handle = 6, no_memory = 8, invalid_parameter = 87, invalid_address = 487, no_access = 998;
constexpr Word heap_zero = 8, heap_in_place = 16;
// What NtFreeVirtualMemory returns. VirtualFree has fewer error codes.
constexpr Word status_conflict = 0xc0000018, status_unable = 0xc000001a, status_not_at_base = 0xc000009f,
               status_not_allocated = 0xc00000a0, status_size = 0xc00000f1, status_type = 0xc00000f2,
               status_parameter = 0xc000000d;

constexpr Va down(Va n, Va alignment = page_size) { return n & ~(alignment - 1); }
constexpr Va up(Va n, Va alignment = page_size) { return down(n + alignment - 1, alignment); }

struct Failure {
    Word error;
};

Word win32_error(Word status) {
    switch (status) {
    case status_conflict: case status_not_at_base: case status_not_allocated: return invalid_address;
    default: return invalid_parameter;
    }
}

unsigned access(Word protection) {
    unsigned rights = protection & guard ? Guard : None;
    if ((protection & targets_modifier) && !(protection & 0x70)) throw Failure{invalid_parameter};
    if (protection & cache_modifiers) {
        if (rights || (protection & 1) || (protection & cache_modifiers) == cache_modifiers) throw Failure{invalid_parameter};
        protection &= ~cache_modifiers;
    }
    switch (protection & ~(guard | targets_modifier)) {
    case 1: if (!rights) return None; break;
    case 2: return rights | Read;
    case 4: return rights | Read | Write;
    case 0x10: return rights | Execute;
    case 0x20: return rights | Execute | Read;
    case 0x40: return rights | Execute | Read | Write;
    }
    throw Failure{invalid_parameter};
}

Word protection(unsigned rights) {
    const Word flag = rights & Guard ? guard : 0;
    if (rights & Execute) return flag | (rights & Write ? 0x40 : rights & Read ? 0x20 : 0x10);
    return flag | (rights & Write ? 4 : rights & Read ? 2 : 1);
}

Va range_end(Va address, Va length) {
    if (!length || address >= service_base || length > service_base - address)
        throw Failure{invalid_parameter};
    return up(address + length);
}

// The same search with the limits of MEM_ADDRESS_REQUIREMENTS.
Va free_address(const Memory& memory, const VirtualMemory::Placement& where, Va size, bool from_top) {
    const auto alignment = std::max(granule, where.alignment);
    const auto low = std::max(where.lowest, granule);
    const auto high = where.highest ? std::min(where.highest + 1, service_base) : service_base;
    const auto search = [&](Va first, Va end) -> Va {
        while (first < end && size <= end - first) {
            Va at = from_top ? down(end - size, alignment) : up(first, alignment);
            if (at < first || at > end - size) return 0;
            // Move past the mapping that ends (or starts) inside the candidate.
            const auto region = memory.region(at);
            if (region.allocation_base) {
                if (from_top) end = down(region.base); else first = region.end;
            } else if (region.end - at < size) {
                if (from_top) end = at + size - page_size; else first = region.end;
            } else return at;
        }
        return 0;
    };
    // Prefer the ranges that hold other allocations, away from images.
    if (memory.guard_window_enabled())
        if (const auto at = search(std::max(low, guard_layout::allocations), std::min(high, guard_layout::stacks))) return at;
    if (const auto at = search(std::max(low, vm_start), std::min(high, vm_end))) return at;
    if (const auto at = search(std::max(low, large_start), std::min(high, large_end))) return at;
    return search(low, high);
}

// Search only ranges owned by this runtime. Fixed requests are checked
// separately against the entire software guest address space.
Va free_address(const Memory& memory, Va first, Va end, Va size, bool from_top = false) {
    while (first < end && size <= end - first) {
        const auto region = memory.region(from_top ? end - 1 : first);
        if (!region.allocation_base) {
            if (from_top) {
                const auto base = down(end - size, granule);
                if (base >= first && base >= region.base) return base;
            } else if (region.end - first >= size) {
                return first;
            }
        }
        if (from_top) end = down(region.base);
        else first = up(region.end, granule);
    }
    return 0;
}

void zero_range(Memory& memory, Va address, Va size) {
    if (auto* dst = direct_span(memory, address, size, fast_write)) {
        std::memset(dst, 0, size);
        return;
    }
    static constexpr std::array<std::byte, 65536> zeros{};
    while (size) {
        const auto n = std::min<Va>(size, zeros.size());
        memory.write(address, zeros.data(), n);
        address += n;
        size -= n;
    }
}

void copy_range(Memory& memory, Va destination, Va source, Va size) {
    auto* dst = direct_span(memory, destination, size, fast_write);
    const auto* src = dst ? direct_span(memory, source, size, fast_read) : nullptr;
    if (dst && src) {
        std::memmove(dst, src, size);
        return;
    }
    std::array<std::byte, 16384> buffer;
    while (size) {
        const auto n = std::min<Va>(size, buffer.size());
        memory.read(source, buffer.data(), n);
        memory.write(destination, buffer.data(), n);
        source += n;
        destination += n;
        size -= n;
    }
}

// Windows promises storage for every committed page, so a commit beyond
// memory and page file fails. `left` only falls; what was freed counts again
// once it runs out and everything is added up anew.
struct CommitBudget {
    std::function<Va()> used;
    Va left{};
    bool take(Va size) {
        if (size > left) {
            const auto total = used(), limit = host::commit_limit();
            left = limit > total ? limit - total : 0;
            if (size > left) return false;
        }
        left -= size;
        return true;
    }
};

// PAGE_NOACCESS is a valid committed protection. Reservation state therefore
// cannot be inferred from access bits. Store boundaries rather than one entry
// per guest page so a large sparse reservation stays cheap.
enum class State { Reserved, Committed };

struct Reservation {
    // A placeholder only holds addresses. A replacement took the place of one
    // and can turn into one again.
    enum class Kind { Plain, Placeholder, Replacement };
    Va end;
    Word initial;
    std::map<Va, State> runs;
    std::map<Va, bool> blocked;
    Kind kind{Kind::Plain};

    bool target_blocked(Va address) const {
        const auto after = blocked.upper_bound(address);
        return after != blocked.begin() && std::prev(after)->second;
    }

    void mark_targets(Va first, Va stop, bool invalid) {
        if (blocked.empty() && !invalid) return;
        const bool before = first && target_blocked(first - 1);
        const bool after = stop != end && target_blocked(stop);
        blocked.erase(blocked.lower_bound(first),blocked.upper_bound(stop));
        if (invalid != before) blocked.emplace(first,invalid);
        if (stop != end && invalid != after) blocked.emplace(stop,after);
    }

    auto split(Va address) {
        return runs.try_emplace(address, std::prev(runs.upper_bound(address))->second).first;
    }

    bool committed(Va address, Va stop) const {
        const auto run = std::prev(runs.upper_bound(address));
        const auto after = std::next(run);
        return run->second == State::Committed && (after == runs.end() || after->first >= stop);
    }

    // Committed bytes in the range.
    Va charge(Va address, Va stop) const {
        Va total = 0;
        for (auto run = std::prev(runs.upper_bound(address)); run != runs.end() && run->first < stop; ++run) {
            const auto next = std::next(run);
            const auto last = std::min(stop, next == runs.end() ? end : next->first);
            if (run->second == State::Committed) total += last - std::max(address, run->first);
        }
        return total;
    }

    void change(Memory& memory, Va address, Va stop, bool make_accessible, unsigned rights = None) {
        auto first = split(address);
        const auto after = stop == end ? runs.end() : split(stop);
        for (auto it = first; it != after; ++it) {
            const auto next = std::next(it);
            const auto size = (next == runs.end() ? end : next->first) - it->first;
            if (make_accessible) {
                // Fresh and decommitted pages are already demand-zero. Direct
                // RX recommit must never expose a writable guest interval.
                memory.protect(it->first, size, rights);
                it->second = State::Committed;
            } else if (it->second == State::Committed) {
                memory.discard(it->first, size, DiscardMode::Decommit);
                it->second = State::Reserved;
            }
        }
        if (first != runs.begin()) --first;
        for (auto it = std::next(first); it != runs.end() && it->first <= stop;) {
            if (std::prev(it)->second == it->second) it = runs.erase(it);
            else ++it;
        }
    }

    Va query_end(Va address) const {
        auto run = std::prev(runs.upper_bound(address));
        const bool accessible = run->second == State::Committed;
        while (++run != runs.end()) {
            if ((run->second == State::Committed) != accessible) return run->first;
        }
        return end;
    }
};

// One index finds a best-fit extent, the other coalesces neighboring free
// blocks. All metadata stays outside guest storage and is scoped to one heap.
struct Heap {
    static constexpr Va max_alignment = Va{1} << 30;
    using Sizes = std::multimap<Va, Va>;
    struct Available {
        Va size, chunk;
        Sizes::iterator by_size;
    };
    struct Block {
        Va size, capacity, chunk;
    };
    bool fixed{}, serialized{true};
    Va header = 64;
    Va high_hint = heap_start, low_hint = guard_layout::heap;
    unsigned rights{};
    CommitBudget* budget{};
    std::map<Va, Va> chunks;
    std::map<Va, Block> blocks;
    std::map<Va, Available> free;
    Sizes sizes;

    void insert(Va address, Va size, Va chunk) {
        if (size) free.emplace(address, Available{size, chunk, sizes.emplace(size, address)});
    }

    void erase(std::map<Va, Available>::iterator it) {
        sizes.erase(it->second.by_size);
        free.erase(it);
    }

    void put_back(Memory& memory, Va address, Va size, Va chunk) {
        auto next = free.lower_bound(address);
        if (next != free.begin()) {
            const auto prior = std::prev(next);
            if (prior->second.chunk == chunk && prior->first + prior->second.size == address) {
                address = prior->first;
                size += prior->second.size;
                erase(prior);
            }
        }
        if (next != free.end() && next->second.chunk == chunk && address + size == next->first) {
            size += next->second.size;
            erase(next);
        }
        if (address == chunk && size == chunks.at(chunk)) {
            memory.unmap(chunk, size);
            chunks.erase(chunk);
            if (chunk < heap_start) low_hint = std::min(low_hint,chunk);
            else high_hint = std::min(high_hint,chunk);
        } else {
            insert(address, size, chunk);
        }
    }

    Va grow(Memory& memory, Va size, bool first, bool process = false) {
        // Preserve the public process heap handle and its backing page.
        // In guarded mode dedicate its first granule to the header so
        // actual blocks, even the first one, come from the low arena.
        // Avoid walking every previous chunk on each growth. The address
        // space is shared with other heaps and fixed VirtualAlloc requests,
        // so validate the hint and retry from the beginning on exhaustion.
        auto choose = [&](Va first, Va end, Va& hint) {
            auto at = free_address(memory,hint,end,size);
            if (!at && hint != first) at = free_address(memory,first,end,size);
            if (at) hint = up(at+size,granule);
            return at;
        };
        Va base{};
        if (memory.guard_window_enabled()) {
            if (process) header = size;
            else base = choose(guard_layout::heap, guard_layout::allocations, low_hint);
        }
        if (!base) base = choose(heap_start, vm_start, high_hint);
        if (!base || !budget->take(size)) return 0;
        memory.map(base, size, rights);
        chunks.emplace(base, size);
        // Keep the handle distinct from every guest allocation.
        const Va offset = first ? header : 0;
        insert(base + offset, size - offset, base);
        return base;
    }

    // The address plus the offset is a multiple of the alignment.
    Va allocate(Memory& memory, Va bytes, bool zero, Va alignment = 16, Va offset = 0, Va growth = granule,
                Va preserved = 0) {
        if (bytes >= vm_start - heap_start || (fixed && bytes >= 0x100000) || (alignment & (alignment-1)) ||
            alignment > max_alignment) return 0;
        alignment = std::max<Va>(16, alignment);
        offset &= alignment-1;
        auto place = [&](Va start) { return up(start + offset, alignment) - offset; };
        const auto capacity = up(std::max<Va>(1, bytes), 16);
        auto fit = sizes.lower_bound(capacity);
        for (; fit != sizes.end(); ++fit) {
            const auto padding = place(fit->second) - fit->second;
            if (fit->first - capacity >= padding) break;
        }
        const bool fresh = fit == sizes.end();
        Va start;
        if (fresh) {
            if (fixed) return 0;
            start = grow(memory, std::max(growth, up(capacity + (offset || alignment > granule ? alignment : 0), granule)),
                         false);
            if (!start) return 0;
        } else {
            start = fit->second;
        }
        const auto address = place(start);
        const auto it = free.find(start);
        const auto chunk = it->second.chunk;
        const auto limit = start + it->second.size;
        if (zero && !fresh && bytes > preserved) zero_range(memory, address + preserved, bytes - preserved);
        erase(it);
        insert(start, address - start, chunk);
        insert(address + capacity, limit - address - capacity, chunk);
        blocks.emplace(address, Block{bytes, capacity, chunk});
        return address;
    }

    bool release(Memory& memory, Va address) {
        if (!address) return true;
        const auto it = blocks.find(address);
        if (it == blocks.end()) return false;
        put_back(memory, address, it->second.capacity, it->second.chunk);
        blocks.erase(it);
        return true;
    }

    Va resize(Memory& memory, Va address, Va bytes, bool zero, bool in_place, Va alignment = 16) {
        const auto it = blocks.find(address);
        if (it == blocks.end() || bytes >= vm_start - heap_start || (fixed && bytes >= 0x100000) ||
            (alignment & (alignment-1)) || alignment > max_alignment) return 0;
        alignment = std::max<Va>(16, alignment);
        auto& old = it->second;
        const auto capacity = up(std::max<Va>(1, bytes), 16);
        const auto next = capacity > old.capacity ? free.find(address + old.capacity) : free.end();
        const auto space = next != free.end() && next->second.chunk == old.chunk ? next->second.size : 0;
        if (!(address % alignment) && capacity <= old.capacity + space) {
            if (zero && bytes > old.size) zero_range(memory, address + old.size, bytes - old.size);
            if (capacity > old.capacity) {
                erase(next);
                insert(address + capacity, old.capacity + space - capacity, old.chunk);
            } else if (capacity < old.capacity) {
                put_back(memory, address + capacity, old.capacity - capacity, old.chunk);
            }
            old.size = bytes;
            old.capacity = capacity;
            return address;
        }
        if (in_place) return 0;
        const auto moved = allocate(memory, bytes, zero, alignment, 0, granule, old.size);
        if (!moved) return 0;
        try {
            copy_range(memory, moved, address, std::min(bytes, old.size));
        } catch (...) {
            release(memory, moved);
            throw;
        }
        release(memory, address);
        return moved;
    }

    Va size(Va pointer) const {
        const auto it = blocks.find(pointer);
        return it == blocks.end() ? ~Va{} : it->second.size;
    }
};

// Use explicit padding so only these 48 guest bytes are written.
struct BasicInfo {
    Va base{}, allocation{};
    Word allocation_protection{}, partition{};
    Va size{};
    Word state{}, protection{}, type{}, padding{};
};
static_assert(sizeof(BasicInfo) == 48 && offsetof(BasicInfo, size) == 24);

} // namespace

struct VirtualMemory::Impl {
    Memory& memory;
    std::mutex mutex;
    std::map<Va, Reservation> reservations;
    std::map<Va, Va> images;
    struct ResourceView { Va size; bool image; };
    std::map<Va, ResourceView> resources;
    Va next_resource = 0x310000000000;
    std::map<Va, Heap> heaps;
    struct Movable {
        Va address; // zero: discarded
        Word locks{}, flags{};
        bool system_owned{};
    };
    std::map<Va, Movable> movable; // by handle
    std::unordered_map<Va, Va> handles; // by address
    Va vm_hint = vm_start;
    Va low_hint = guard_layout::allocations;
    Va vm_top = vm_end, low_top = guard_layout::stacks;

    void forget_top(Va begin, Va stop) {
        if (begin < vm_end && stop > vm_top) vm_top = vm_end;
        if (begin < guard_layout::stacks && stop > low_top) low_top = guard_layout::stacks;
    }
    bool exiting{};
    // Locks nest in this order only: `mutex`, then an arena of `small`.
    SmallHeap small;
    static constexpr Va run_growth = 1u << 20;

    CommitBudget budget{[this] {
        Va total = 0;
        for (const auto& [address, r] : reservations) total += r.charge(address, r.end);
        for (const auto& [_, heap] : heaps)
            for (const auto& [chunk, size] : heap.chunks) total += size;
        return total;
    }};
    void take(Va size) {
        if (!budget.take(size)) throw Failure{commitment_limit};
    }

    explicit Impl(Memory& memory)
        : memory(memory), small(memory, memory.guard_window_enabled() ? guard_layout::heap : heap_start, vm_start) {
        memory.reserve_low_guard();
        if (create_heap(0, 0, 0) != process_heap) throw std::runtime_error("process heap address unavailable");
    }

    ~Impl() {
        for (const auto& [_, heap] : heaps)
            for (const auto& [address, size] : heap.chunks) memory.unmap(address, size);
        for (const auto& [address, reservation] : reservations)
            memory.unmap(address, reservation.end - address);
    }

    Va create_heap(Word flags, Va initial, Va maximum) {
        if ((flags & ~0x40001u) || (maximum && initial > maximum) ||
            initial >= vm_start - heap_start || maximum >= vm_start - heap_start)
            throw Failure{invalid_parameter};
        Heap heap;
        heap.fixed = maximum != 0;
        heap.serialized = !(flags & 1); // HEAP_NO_SERIALIZE
        heap.rights = Read | Write;
        if (flags & 0x40000) heap.rights |= Execute;
        heap.budget = &budget;
        const auto size = maximum ? up(maximum) : up(std::max<Va>(initial, granule), granule);
        const auto handle = heap.grow(memory, size, true, heaps.empty());
        if (!handle) throw Failure{no_memory};
        heaps.emplace(handle, std::move(heap));
        return handle;
    }

    auto reservation(Va address) {
        const auto next = reservations.upper_bound(address);
        if (next != reservations.begin() && address < std::prev(next)->second.end) return std::prev(next);
        return reservations.end();
    }

    // Make `at` the start of a reservation of its own. No page changes.
    void cut(Va at) {
        const auto it = reservation(at);
        if (it == reservations.end() || it->first == at) return;
        auto& low = it->second;
        Reservation high{low.end, low.initial, {}, {}, low.kind};
        const auto run = low.split(at);
        high.runs.insert(run, low.runs.end());
        if (low.target_blocked(at)) high.blocked.emplace(at, true);
        high.blocked.insert(low.blocked.upper_bound(at), low.blocked.end());
        low.runs.erase(run, low.runs.end());
        low.blocked.erase(low.blocked.lower_bound(at), low.blocked.end());
        low.end = at;
        reservations.emplace(at, std::move(high));
    }

    void add_placeholder(Va begin, Va size) {
        memory.map(begin, size, None, MappingOrigin::GuestAllocation);
        reservations.insert_or_assign(begin, Reservation{begin + size, 1, {{begin, State::Reserved}}, {},
                                                         Reservation::Kind::Placeholder});
    }

    // The placeholder with exactly this range.
    auto placeholder(Va address, Va size) {
        const auto it = reservations.find(address);
        if (it == reservations.end() || it->second.kind != Reservation::Kind::Placeholder ||
            it->second.end - address != size) throw Failure{invalid_address};
        return it;
    }

    Va discard(Va address, Va length, DiscardMode mode) {
        if (mode == DiscardMode::RequireReadWrite && ((address | length) & (page_size - 1)))
            throw Failure{invalid_parameter};
        const auto begin = down(address);
        const auto stop = range_end(address, length);
        const auto owner = reservation(begin);
        if (owner == reservations.end() || stop > owner->second.end) throw Failure{invalid_address};
        // Pages that hold nothing have nothing to lose.
        if (!owner->second.committed(begin, stop)) {
            if (mode == DiscardMode::PreserveRights) return begin;
            throw Failure{invalid_address};
        }
        memory.discard(begin, stop - begin, mode);
        return begin;
    }

    // Public VirtualAlloc semantics use 64 KiB reservation addresses and
    // 4 KiB commit boundaries regardless of Darwin's native page size.
    Va virtual_alloc(Va address, Va length, Word type, Word protect, const Placement* where = nullptr) {
        if (type == reset) {
            (void)access(protect); // Valid but ignored. Retain the current protection.
            return discard(address, length, DiscardMode::PreserveRights);
        }
        if (type & 0x20000000) throw Failure{1314}; // large pages unavailable
        if (where && (type & replace_flag)) {
            type &= ~replace_flag;
            if (!(type & reserve) || (type & ~(commit | reserve)) || !address || ((address | length) & (page_size - 1)))
                throw Failure{invalid_parameter};
            const auto rights = access(protect);
            const auto it = placeholder(address, length);
            const bool committed = type & commit;
            if (committed) {
                take(length);
                memory.protect(address, length, rights);
            }
            it->second = Reservation{address + length, protect,
                {{address, committed ? State::Committed : State::Reserved}}, {}, Reservation::Kind::Replacement};
            if (committed && (protect & targets_modifier)) it->second.mark_targets(address, address + length, true);
            return address;
        }
        const bool holds = where && (type & reserve_placeholder);
        if (holds) {
            type &= ~reserve_placeholder;
            if (!(type & reserve) || (type & commit) || protect != 1) throw Failure{invalid_parameter};
        }
        if (!(type & (commit | reserve)) || (type & ~(commit | reserve | top_down)))
            throw Failure{invalid_parameter};
        const auto rights = access(protect);
        const auto stop = range_end(address, length);
        if (address && !(type & reserve)) {
            const auto begin = down(address);
            const auto it = reservation(begin);
            // A view's pages, SEC_RESERVE ones too, have storage from the
            // start. Committing them only sets their protection.
            if (it == reservations.end()) {
                const auto view = memory.region(begin);
                if (!view.allocation_base || view.origin != MappingOrigin::MappedView) throw Failure{invalid_address};
                for (auto at = view; at.end < stop;) {
                    at = memory.region(at.end);
                    if (at.allocation_base != view.allocation_base) throw Failure{invalid_address};
                }
                if (rights & ~(view.allocation_rights | Guard)) throw Failure{5};
                memory.protect(begin, stop - begin, rights);
                return begin;
            }
            if (it->second.end < stop || it->second.kind == Reservation::Kind::Placeholder)
                throw Failure{invalid_address};
            take(stop - begin - it->second.charge(begin, stop));
            it->second.change(memory, begin, stop, true, rights);
            if (rights & Execute) it->second.mark_targets(begin,stop,protect & targets_modifier);
            return begin;
        }
        auto begin = down(address, granule);
        const auto size = stop - begin;
        if (address) {
            if (!begin) throw Failure{invalid_address};
            const auto region = memory.region(begin);
            if (region.allocation_base || region.end < stop) throw Failure{invalid_address};
        } else if (where && (where->lowest || where->highest || where->alignment)) {
            begin = free_address(memory, *where, size, bool(type & top_down));
            if (!begin) throw Failure{no_memory};
        } else {
            auto choose = [&](Va first, Va end, Va hint, Va top) {
                if (type & top_down) return free_address(memory, first, top, size, true);
                auto at = free_address(memory, hint, end, size);
                if (!at && hint != first) at = free_address(memory, first, end, size);
                return at;
            };
            if (memory.guard_window_enabled())
                begin = choose(guard_layout::allocations, guard_layout::stacks, low_hint, low_top);
            if (!begin) begin = choose(vm_start, vm_end, vm_hint, vm_top);
            if (!begin) begin = free_address(memory, large_start, large_end, size, bool(type & top_down));
            if (!begin) throw Failure{no_memory};
        }
        const bool committed = type & commit;
        if (committed) take(size);
        Reservation info{begin + size, protect, {{begin, committed ? State::Committed : State::Reserved}}, {}};
        if (committed && (protect & targets_modifier)) info.mark_targets(begin,info.end,true);
        if (holds) info.kind = Reservation::Kind::Placeholder;
        memory.map(begin, size, committed ? rights : None, MappingOrigin::GuestAllocation);
        try {
            reservations.emplace(begin, std::move(info));
        } catch (...) {
            memory.unmap(begin, size);
            throw;
        }
        if (!address && (!where || !(where->lowest || where->highest || where->alignment))) {
            if (type & top_down) {
                // Skip only a contiguous suffix of occupied allocation
                // granules. A smaller request must still see any gap.
                auto& top = begin < vm_start ? low_top : vm_top;
                if (up(begin + size,granule) == top) top = begin;
            } else if (begin < vm_start) low_hint = up(begin + size, granule);
            else if (begin < vm_end) vm_hint = up(begin + size, granule);
        }
        return begin;
    }

    // NtFreeVirtualMemory. `address` and `length` receive the pages it freed.
    Word free_pages(Va& address, Va& length, Word type) {
        using Kind = Reservation::Kind;
        const auto extra = type & (coalesce_flag | preserve_flag);
        type &= ~(coalesce_flag | preserve_flag);
        if ((type != release_all && type != decommit) || (extra && type != release_all) || extra == 3) return status_type;
        if (extra && !length) return status_size;
        const auto begin = down(address);
        if (begin >= service_base || length > service_base - address) return status_parameter;
        const auto it = reservation(begin);
        if (it == reservations.end())
            return begin >= granule && memory.region(begin).allocation_base ? status_parameter : status_not_allocated;
        if (!length && begin != it->first) return status_not_at_base;
        const auto stop = length ? up(address + length) : it->second.end;
        if (extra == coalesce_flag) {
            auto last = it;
            while (last != reservations.end() && last->second.kind == Kind::Placeholder && last->second.end < stop) {
                const auto next = std::next(last);
                if (next == reservations.end() || next->first != last->second.end) return status_conflict;
                last = next;
            }
            if (last == it || last == reservations.end() || it->first != begin || last->second.end != stop ||
                last->second.kind != Kind::Placeholder) return status_conflict;
            memory.unmap(begin, stop - begin);
            reservations.erase(it, std::next(last));
            add_placeholder(begin, stop - begin);
        } else if (extra) {
            const bool whole = begin == it->first && stop == it->second.end;
            if (stop > it->second.end) return status_unable;
            if (it->second.kind == Kind::Plain || (it->second.kind == Kind::Placeholder && whole)) return status_conflict;
            const bool replaced = it->second.kind == Kind::Replacement;
            if (stop < it->second.end) cut(stop);
            cut(begin);
            if (replaced) {
                memory.unmap(begin, stop - begin);
                add_placeholder(begin, stop - begin);
            }
        } else if (type == release_all) {
            if (stop > it->second.end) return status_unable;
            if (stop < it->second.end) cut(stop);
            const bool at_base = begin == it->first;
            if (!at_base) cut(begin);
            memory.unmap(begin, stop - begin);
            if (at_base) reservations.erase(it);
            else reservations.erase(begin);
            forget_top(begin,stop);
            if (begin >= guard_layout::allocations && begin < low_hint) low_hint = up(begin, granule);
            if (begin >= vm_start && begin < vm_hint) vm_hint = up(begin, granule);
        } else {
            if (stop > it->second.end) return status_unable;
            it->second.change(memory, begin, stop, false);
            it->second.mark_targets(begin, stop, false);
            address = begin;
            if (length) length = stop - begin;
            return 0;
        }
        address = begin;
        length = stop - begin;
        return 0;
    }

    Va virtual_free(Va address, Va length, Word type) {
        if (type == release_all && length) throw Failure{invalid_parameter};
        if (const auto status = free_pages(address, length, type)) throw Failure{win32_error(status)};
        return 1;
    }

    std::function<void(Va)> stubs; // told of a page of services that becomes writable

    // The addresses of services hold short stubs, in the system's range.
    Va protect_stubs(Va address, Va length, Word protect, Va old) {
        const auto rights = access(protect & ~targets_modifier);
        if (!length || length > page_size*16) throw Failure{invalid_address};
        const auto begin = down(address), stop = up(address+length);
        for (auto page = begin; page < stop; page += page_size)
            if (!memory.mapped(page)) throw Failure{invalid_address};
        if (!old) throw Failure{no_access};
        memory.write(old,protection(memory.rights(begin)));
        if (rights & Write)
            for (auto page = begin; page < stop; page += page_size) stubs(page);
        memory.protect(begin,stop-begin,rights);
        return 1;
    }

    Va virtual_protect(Va address, Va length, Word protect, Va old) {
        if (address >= service_base) return protect_stubs(address,length,protect,old);
        // The pages of an image are this process's own copy from the start.
        if (const auto plain = protect & ~(0x100u | targets_modifier);
            (plain == 8 || plain == 0x80) && images.contains(memory.region(down(address)).allocation_base))
            protect ^= plain ^ (plain == 8 ? 4 : 0x40);
        const auto rights = access(protect);
        const auto begin = down(address);
        const auto stop = range_end(address, length);
        if (!old) throw Failure{no_access};
        const auto it = reservation(begin);
        if (it != reservations.end()) {
            if (stop > it->second.end || !it->second.committed(begin, stop)) throw Failure{invalid_address};
        } else {
            // Stacks, heaps and image sections are also eligible. Adjacent
            // allocations must never be treated as one reservation.
            const auto first = memory.region(begin);
            if (!first.allocation_base) throw Failure{invalid_address};
            if (resources.contains(first.allocation_base) && (rights & (Write | Execute)))
                throw Failure{5}; // A resource mapping is never executable or writable.
            if (first.origin == MappingOrigin::MappedView && (rights & ~(first.allocation_rights | Guard)))
                throw Failure{5}; // A view cannot acquire rights not granted at map time.
            for (auto end = first.end; end < stop;) {
                const auto next = memory.region(end);
                if (first.allocation_base != next.allocation_base) throw Failure{invalid_address};
                end = next.end;
            }
        }
        // Validate the guest out-pointer before changing any page rights.
        const Word cached = it != reservations.end() ? it->second.initial & cache_modifiers : 0;
        memory.write(old, protection(memory.rights(begin)) | cached);
        memory.protect(begin, stop - begin, rights);
        if (it != reservations.end() && (rights & Execute) && !(protect & targets_modifier))
            it->second.mark_targets(begin,stop,false);
        return 1;
    }

    Va query(Va address, Va destination, Va length) {
        if (length < sizeof(BasicInfo) || address >= service_base+0x10000000) throw Failure{invalid_parameter};
        const auto start = down(address);
        const auto region = memory.region(start);
        if (start >= service_base) {
            BasicInfo info;
            info.base = start;
            info.state = region.allocation_base ? commit : free_region;
            info.protection = region.allocation_base ? protection(region.rights) : 1;
            if (region.allocation_base) {
                info.allocation = service_base;
                info.allocation_protection = 0x80; // PAGE_EXECUTE_WRITECOPY
                info.type = image_region;
            }
            info.size = std::min(region.end,service_base+0x10000000)-start;
            memory.write(destination,info);
            return sizeof info;
        }
        const auto held = reservation(start);
        const auto allocation = held != reservations.end() ? held->first : region.allocation_base;
        auto stop = std::min(region.end, service_base);
        BasicInfo info;
        info.base = start;
        if (!allocation) {
            info.state = free_region;
            info.protection = 1; // PAGE_NOACCESS
        } else {
            info.allocation = allocation;
            info.state = commit;
            info.protection = protection(region.rights);
            info.type = private_region;
            if (held != reservations.end()) {
                const auto& reservation = held->second;
                info.allocation_protection = reservation.initial;
                stop = std::min(stop, reservation.query_end(start));
                info.protection |= reservation.initial & cache_modifiers;
                if (!reservation.committed(start, start + page_size)) {
                    info.state = reserve;
                    info.protection = 0;
                }
            } else if (const auto view = resources.find(allocation); view != resources.end()) {
                info.type = view->second.image ? image_region : 0x40000;
                info.allocation_protection = 2; // PAGE_READONLY
                stop = std::min(stop, allocation + view->second.size);
            } else if (region.origin == MappingOrigin::MappedView) {
                info.type = 0x40000; // MEM_MAPPED
                info.allocation_protection = protection(region.allocation_rights);
            } else if (const auto image = images.find(allocation); image != images.end()) {
                info.type = image_region;
                info.allocation_protection = 0x80; // PAGE_EXECUTE_WRITECOPY
                stop = std::min(stop, allocation + image->second);
            } else {
                info.allocation_protection = protection(memory.rights(allocation) & ~Guard);
            }
        }
        info.size = stop - start;
        memory.write(destination, info);
        return sizeof(info);
    }

    // Blocks of the process heap. `Held` says whether the caller owns `mutex`.
    // Only a small block that fits a run already present needs no lock.
    enum class Held : bool { No, Yes };
    Heap& process() { return heaps.at(process_heap); }
    std::unique_lock<std::mutex> guard(Held held) {
        return held == Held::Yes ? std::unique_lock<std::mutex>() : std::unique_lock(mutex);
    }
    Va allocate(Held held, Va bytes, bool zero, Va alignment = 16, Va offset = 0, Va preserved = 0) {
        if (bytes > SmallHeap::limit || alignment > 16 || !std::has_single_bit(alignment) || offset & 15) {
            const auto lock = guard(held);
            return process().allocate(memory, bytes, zero, alignment, offset, granule, preserved);
        }
        for (;;) {
            if (const auto address = small.allocate(bytes, zero, preserved)) return address;
            Va run;
            {
                const auto lock = guard(held);
                run = process().allocate(memory, SmallHeap::run_size, false, granule, 0, run_growth);
            }
            if (!run) return 0;
            small.add(run, bytes);
        }
    }
    bool release(Held held, Va address) {
        if (!address) return true;
        const auto released = small.release(address);
        if (!released.owned) {
            const auto lock = guard(held);
            return process().release(memory, address);
        }
        if (released.run) {
            const auto lock = guard(held);
            process().release(memory, released.run);
        }
        return released.valid;
    }
    Va size(Held held, Va address) {
        if (const auto size = small.size(address)) return *size;
        const auto lock = guard(held);
        return process().size(address);
    }
    Va resize(Held held, Va address, Va bytes, bool zero, bool in_place, Va alignment = 16) {
        if (!small.owns(address)) {
            const auto lock = guard(held);
            return process().resize(memory, address, bytes, zero, in_place, alignment);
        }
        if (alignment & (alignment-1)) return 0;
        Va old;
        if (address % std::max<Va>(16, alignment)) old = small.size(address).value_or(~Va{});
        else if (small.resize(address, bytes, zero, old)) return address;
        if (old == ~Va{} || in_place) return 0;
        const auto moved = allocate(held, bytes, zero, alignment, 0, old);
        if (!moved) return 0;
        try {
            copy_range(memory, moved, address, std::min(bytes, old));
        } catch (...) {
            release(held, moved);
            throw;
        }
        release(held, address);
        return moved;
    }

    // GlobalAlloc and LocalAlloc. The handle of a movable block points behind
    // the flags of an entry {flags, address} that some programs read.
    static constexpr Word handle_live = 3, handle_discardable = 4, handle_discarded = 8, handle_shared = 0x8000;
    static constexpr Word modify = 0x80, moveable = 2, zeroed = 0x40, discardable = 0x100, shared = 0x2000;
    void publish(Va handle, const Movable& block) {
        memory.write<Va>(handle-8, block.flags | (block.address ? 0 : handle_discarded) | block.locks << 16);
        memory.write<Va>(handle, block.address);
    }
    Va new_handle(Va address, Word flags) {
        constexpr auto held = Held::Yes;
        const auto storage = allocate(held, 16, true);
        if (!storage) {
            release(held, address);
            throw Failure{no_memory};
        }
        Movable block{address};
        block.flags = handle_live | (flags & discardable ? handle_discardable : 0) | (flags & shared ? handle_shared : 0);
        publish(storage+8, block);
        movable.emplace(storage+8, block);
        if (address) handles[address] = storage+8;
        return storage+8;
    }

    Va local(string_view name, Call& call, bool global) {
        constexpr auto held = Held::Yes;
        const auto key = call.arg(0);
        if (name == "Alloc") {
            const auto flags = static_cast<Word>(key);
            const auto bytes = call.arg(1);
            // A movable block of no size starts out discarded.
            if ((flags & moveable) && movable.size() >= 0x10000) throw Failure{no_memory}; // the documented limit
            if ((flags & moveable) && !bytes) return new_handle(0, flags);
            const auto pointer = allocate(held, bytes, flags & zeroed);
            return pointer && (flags & moveable) ? new_handle(pointer, flags) : pointer;
        }
        const auto it = movable.find(key);
        const bool moves = it != movable.end();
        const auto pointer = moves ? it->second.address : key;
        // What is left of a freed handle, which no pointer looks like.
        const bool stale = !moves && (key & 15) == 8;
        if (moves && it->second.system_owned && (name == "Free" || name == "ReAlloc")) {
            call.error(5);
            return name == "Free" ? key : 0;
        }
        if (name == "Free") {
            if (stale || !release(held, pointer)) {
                call.error(invalid_handle);
                return key;
            }
            if (moves) {
                handles.erase(pointer);
                release(held, key - 8);
                movable.erase(it);
            }
            return 0;
        }
        if (name == "Unlock" && !moves) {
            // Fixed blocks are not locked. GlobalUnlock does not look at them.
            if (stale) call.error(invalid_handle);
            if (global) return 1;
            throw Failure{stale || size(held, pointer) == ~Va{} ? invalid_handle : 158u}; // ERROR_NOT_LOCKED
        }
        const auto bytes = moves && !pointer ? 0 : stale ? ~Va{} : size(held, pointer);
        if (bytes == ~Va{}) {
            if (name != "Flags") throw Failure{invalid_handle};
            call.error(invalid_handle);
            return 0x8000; // GMEM_INVALID_HANDLE
        }
        if (name == "Size") return bytes;
        if (name == "Flags") {
            if (!moves) return 0;
            const auto& block = it->second;
            return block.locks | (block.flags & handle_discardable ? discardable : 0) |
                   (block.flags & handle_shared ? shared : 0) | (block.address ? 0 : 0x4000); // GMEM_DISCARDED
        }
        if (name == "Lock") {
            if (!moves) return pointer;
            if (!pointer) throw Failure{157}; // ERROR_DISCARDED
            if (it->second.locks < 0xff) ++it->second.locks;
            publish(key, it->second);
            return pointer;
        }
        if (name == "Unlock") {
            if (!it->second.locks) throw Failure{158}; // ERROR_NOT_LOCKED
            const auto left = --it->second.locks;
            publish(key, it->second);
            if (left) return 1;
            call.error(0);
            return 0;
        }
        if (name == "Handle") {
            if (moves) return key;
            const auto found = handles.find(pointer);
            return found == handles.end() ? pointer : found->second;
        }

        // ReAlloc
        const auto wanted = call.arg(1);
        const auto flags = static_cast<Word>(call.arg(2));
        if (flags & modify) { // changes what the block is, not its size
            if (moves) {
                if (flags & discardable) it->second.flags |= handle_discardable;
                publish(key, it->second);
                return key;
            }
            if (!global) return key; // LocalReAlloc never turns a fixed block into another kind
            if (!(flags & moveable)) {
                if (flags & discardable) throw Failure{invalid_parameter};
                return key;
            }
            const auto copy = allocate(held, bytes, false);
            if (!copy) throw Failure{no_memory};
            copy_range(memory, copy, pointer, bytes);
            const auto handle = new_handle(copy, flags);
            release(held, pointer);
            return handle;
        }
        if (flags & discardable) throw Failure{invalid_parameter};
        if (moves && !wanted) { // discards the block
            if (it->second.locks || !(flags & moveable)) throw Failure{invalid_parameter};
            handles.erase(pointer);
            release(held, pointer);
            it->second.address = 0;
            publish(key, it->second);
            return key;
        }
        const bool in_place = !(flags & moveable) && (!moves || it->second.locks);
        const auto resized = pointer ? resize(held, pointer, wanted, flags & zeroed, in_place)
                                     : allocate(held, wanted, flags & zeroed);
        if (!resized) throw Failure{no_memory};
        if (!moves) return resized;
        handles.erase(pointer);
        handles[resized] = key;
        it->second.address = resized;
        publish(key, it->second);
        return key;
    }

    // The process heap leads both GetProcessHeaps and Toolhelp snapshots
    // even if a private heap was placed at a lower address.
    template<class Visit> void each_heap(Visit visit) const {
        visit(process_heap);
        for (const auto& [handle, _] : heaps)
            if (handle != process_heap) visit(handle);
    }

    Va heap_api(string_view name, Call& call) {
        if (name == "GetProcessHeap" || name == "_get_heap_handle") return process_heap;
        if (name == "GetProcessHeaps") {
            if (call.arg(0) >= heaps.size()) {
                Va out = call.arg(1);
                each_heap([&](Va handle) {
                    memory.write(out, handle);
                    out += 8;
                });
            }
            return heaps.size();
        }
        if (name == "HeapCreate") return create_heap(call.arg(0), call.arg(1), call.arg(2));
        const auto handle = call.arg(0);
        const auto it = heaps.find(handle);
        if ((name == "HeapFree" || name == "RtlFreeHeap") && !call.arg(2)) return 1; // whatever the heap
        if (it == heaps.end()) {
            if (name == "HeapSize" || name == "RtlSizeHeap") return ~Va{};
            throw Failure{invalid_handle};
        }
        auto& heap = it->second;
        if (name == "HeapDestroy") {
            if (handle == process_heap) throw Failure{invalid_handle};
            for (const auto& [start, size] : heap.chunks) memory.unmap(start, size);
            heaps.erase(it);
            return 1;
        }
        const auto flags = call.arg(1);
        const auto value = call.arg(2);
        // The value that belongs to a block is the handle of a movable one.
        if (name == "RtlGetUserInfoHeap" || name == "RtlSetUserValueHeap") {
            const auto bytes = handle == process_heap ? size(Held::Yes, value) : heap.size(value);
            if (bytes == ~Va{}) throw Failure{invalid_parameter};
            const auto found = handles.find(value);
            if (name == "RtlSetUserValueHeap") {
                handles[value] = call.arg(3);
                return 1;
            }
            if (call.arg(3)) memory.write<Va>(call.arg(3), found == handles.end() ? 0 : found->second);
            if (call.arg(4)) memory.write<Word>(call.arg(4), found == handles.end() ? 0 : 0x200);
            return 1;
        }
        if (name == "HeapValidate" || name == "RtlValidateHeap")
            if (movable.contains(value+8)) return 0; // the entry of a handle
        if (handle == process_heap) {
            constexpr auto held = Held::Yes;
            if (name == "HeapAlloc" || name == "RtlAllocateHeap") return allocate(held, value, flags & heap_zero);
            if (name == "HeapReAlloc" || name == "RtlReAllocateHeap")
                return resize(held, value, call.arg(3), flags & heap_zero, flags & heap_in_place);
            if (name == "HeapSize" || name == "RtlSizeHeap") return size(held, value);
            if (name == "HeapValidate" || name == "RtlValidateHeap") return !value || size(held, value) != ~Va{};
            return release(held, value);
        }
        if (name == "HeapAlloc" || name == "RtlAllocateHeap")
            return heap.allocate(memory, value, flags & heap_zero);
        if (name == "HeapReAlloc" || name == "RtlReAllocateHeap")
            return heap.resize(memory, value, call.arg(3), flags & heap_zero, flags & heap_in_place);
        if (name == "HeapSize" || name == "RtlSizeHeap") return heap.size(value);
        if (name == "HeapValidate" || name == "RtlValidateHeap") return !value || heap.blocks.contains(value);
        return heap.release(memory, value);
    }

    Va crt(string_view name, Call& call) {
        constexpr auto held = Held::Yes;
        const auto pointer = call.arg(0);
        if (name == "malloc") return allocate(held, pointer, false);
        if (name == "_aligned_malloc") return allocate(held, pointer, false, call.arg(1));
        if (name == "_aligned_offset_malloc")
            return allocate(held, pointer, false, call.arg(1), call.arg(2));
        if (name == "_msize" || name == "_aligned_msize") return size(held, pointer);
        if (name == "free" || name == "_aligned_free") {
            release(held, pointer);
            return 0;
        }
        if (name == "calloc") {
            const auto element = call.arg(1);
            if (element && pointer > ~Va{} / element) return 0;
            return allocate(held, pointer * element, true);
        }
        auto bytes = call.arg(1);
        if (name == "_recalloc") {
            const auto element = call.arg(2);
            if (element && bytes > ~Va{} / element) return 0;
            bytes *= element;
        }
        const auto alignment = name == "_aligned_realloc" ? call.arg(2) : 16;
        if (!pointer) return allocate(held, bytes, name == "_recalloc", alignment);
        if (!bytes) {
            release(held, pointer);
            return 0;
        }
        return resize(held, pointer, bytes, name == "_recalloc", name == "_expand", alignment);
    }

    Va invoke(string_view name, Call& call) {
        if (name == "GetLargePageMinimum") return 0;
        if (name == "DiscardVirtualMemory") {
            discard(call.arg(0), call.arg(1), DiscardMode::RequireReadWrite);
            return 0;
        }
        if (name == "FlushInstructionCache") {
            if (call.arg(0) != ~Va{}) throw Failure{invalid_handle};
            memory.flush(call.arg(1), call.arg(1) ? call.arg(2) : 0);
            return 1;
        }
        if (name.starts_with("Virtual")) {
            const unsigned i = name.ends_with("Ex") ? 1 : 0;
            if (i && call.arg(0) != ~Va{}) throw Failure{invalid_handle};
            if (i) name.remove_suffix(2);
            if (name == "VirtualAlloc")
                return virtual_alloc(call.arg(i), call.arg(i + 1), call.arg(i + 2), call.arg(i + 3));
            if (name == "VirtualFree") return virtual_free(call.arg(i), call.arg(i + 1), call.arg(i + 2));
            if (name == "VirtualProtect")
                return virtual_protect(call.arg(i), call.arg(i + 1), call.arg(i + 2), call.arg(i + 3));
            return query(call.arg(i), call.arg(i + 1), call.arg(i + 2));
        }
        if (name.starts_with("Local")) return local(name.substr(5), call, false);
        if (name.starts_with("Global")) return local(name.substr(6), call, true);
        if (name.starts_with("Heap") || name.starts_with("Rtl") || name.starts_with("GetProcessHeap") ||
            name == "_get_heap_handle") return heap_api(name, call);
        return crt(name, call);
    }
};

VirtualMemory::VirtualMemory(Memory& memory) : impl_(std::make_unique<Impl>(memory)) {}
VirtualMemory::~VirtualMemory() {
    // All users have now been destroyed. This leaves only process-private
    // heap metadata and reservations. Memory still drops any shared views.
    if (impl_->exiting) impl_.release();
}
void VirtualMemory::prepare_process_exit() noexcept { impl_->exiting = true; }

bool VirtualMemory::supports(string_view name) {
    static constexpr string_view names[] = {
        "VirtualAlloc", "VirtualFree", "VirtualQuery", "VirtualProtect", "DiscardVirtualMemory",
        "VirtualAllocEx", "VirtualFreeEx", "VirtualQueryEx", "VirtualProtectEx",
        "FlushInstructionCache", "GetLargePageMinimum", "GetProcessHeap", "GetProcessHeaps",
        "HeapAlloc", "HeapReAlloc", "HeapFree", "HeapSize", "HeapCreate", "HeapDestroy", "HeapValidate",
        "RtlAllocateHeap", "RtlReAllocateHeap", "RtlFreeHeap", "RtlSizeHeap", "RtlValidateHeap",
        "RtlGetUserInfoHeap", "RtlSetUserValueHeap",
        "GlobalAlloc", "GlobalReAlloc", "GlobalFree", "GlobalLock", "GlobalUnlock", "GlobalSize", "GlobalHandle", "GlobalFlags",
        "LocalAlloc", "LocalReAlloc", "LocalFree", "LocalLock", "LocalUnlock", "LocalSize", "LocalHandle", "LocalFlags",
        "malloc", "calloc", "free", "realloc", "_recalloc", "_expand", "_msize", "_get_heap_handle",
        "_aligned_malloc", "_aligned_offset_malloc", "_aligned_realloc", "_aligned_msize", "_aligned_free"
    };
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

std::optional<Va> VirtualMemory::dispatch(string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    Word error;
    try {
        return impl_->invoke(name, call);
    } catch (Failure e) {
        error = e.error;
    } catch (const MemoryFault&) {
        error = no_access;
    } catch (const std::bad_alloc&) {
        error = no_memory;
    } catch (const std::system_error&) {
        error = no_memory;
    }
    if (name == "DiscardVirtualMemory") return error; // DWORD status, no SetLastError.
    call.error(error);
    return 0;
}

VirtualMemory::Outcome VirtualMemory::allocate_pages(Va address, Va size, Word type, Word protect,
                                                    const Placement& where) {
    const bool limited = where.lowest || where.highest || where.alignment;
    if (limited && (address || !(type & reserve))) return {0, invalid_parameter};
    if (where.lowest & (granule - 1) || (where.highest + 1) & (page_size - 1) & -Va(where.highest != 0) ||
        where.lowest > address_max || where.highest > address_max || (where.highest && where.highest <= where.lowest) ||
        (where.alignment && (where.alignment < granule || !std::has_single_bit(where.alignment))))
        return {0, invalid_parameter};
    std::lock_guard lock(impl_->mutex);
    try {
        return {impl_->virtual_alloc(address, size, type, protect, &where), 0};
    } catch (Failure e) {
        return {0, e.error};
    } catch (const std::bad_alloc&) {
    } catch (const std::system_error&) {
    }
    return {0, no_memory};
}

Word VirtualMemory::free_pages(Va& address, Va& size, Word type) {
    std::lock_guard lock(impl_->mutex);
    return impl_->free_pages(address, size, type);
}

Va VirtualMemory::free_range(Va size, const Placement& where) const {
    std::lock_guard lock(impl_->mutex);
    return free_address(impl_->memory, where, size, false);
}

bool VirtualMemory::replace_placeholder(Va address, Va size, const std::function<void()>& map) {
    std::lock_guard lock(impl_->mutex);
    try {
        const auto it = impl_->placeholder(address, size);
        impl_->memory.unmap(address, size);
        try { map(); }
        catch (...) {
            impl_->memory.map(address, size, None, MappingOrigin::GuestAllocation);
            throw;
        }
        impl_->reservations.erase(it);
        impl_->forget_top(address,address+size);
        return true;
    } catch (Failure) { return false; }
}

void VirtualMemory::restore_placeholder(Va address, Va size, const std::function<void()>& unmap) {
    std::lock_guard lock(impl_->mutex);
    unmap();
    impl_->add_placeholder(address, size);
}

std::optional<VirtualMemory::Quick> VirtualMemory::quick(string_view name) {
    static constexpr std::pair<string_view,Quick> names[]{
        {"malloc",Quick::Malloc},{"free",Quick::Free},{"calloc",Quick::Calloc},{"realloc",Quick::Realloc},
        {"HeapAlloc",Quick::HeapAlloc},{"RtlAllocateHeap",Quick::HeapAlloc},{"HeapFree",Quick::HeapFree},
        {"RtlFreeHeap",Quick::HeapFree},
    };
    for (const auto& [key,op] : names) if (key == name) return op;
    return std::nullopt;
}

std::optional<Va> VirtualMemory::quick(Quick op, Call& call) {
    constexpr auto held = Impl::Held::No;
    const auto allocate = [&](Va bytes, bool zero) -> std::optional<Va> {
        const auto address = impl_->allocate(held, bytes, zero);
        return address ? std::optional(address) : std::nullopt;
    };
    const auto first = call.arg(0);
    try {
        switch (op) {
        case Quick::Malloc: return allocate(first, false);
        case Quick::Calloc: {
            Va bytes;
            if (__builtin_mul_overflow(first, call.arg(1), &bytes)) return std::nullopt;
            return allocate(bytes, true);
        }
        case Quick::Free: return impl_->release(held, first) ? std::optional<Va>(0) : std::nullopt;
        case Quick::Realloc: {
            const auto bytes = call.arg(1);
            if (!first) return allocate(bytes, false);
            if (!bytes) {
                impl_->release(held, first);
                return 0;
            }
            const auto address = impl_->resize(held, first, bytes, false, false);
            return address ? std::optional(address) : std::nullopt;
        }
        case Quick::HeapAlloc:
            if (first != process_heap) return std::nullopt;
            return allocate(call.arg(2), call.arg(1) & heap_zero);
        case Quick::HeapFree:
            if (first != process_heap || !impl_->release(held, call.arg(2))) return std::nullopt;
            return 1;
        }
    } catch (const MemoryFault&) {
    } catch (const std::bad_alloc&) {
    } catch (const std::system_error&) {
    }
    return std::nullopt; // the ordinary service reports the failure
}

bool VirtualMemory::valid_call_target(Va address) const {
    std::lock_guard lock(impl_->mutex);
    if ((impl_->memory.rights(address) & (Execute | Guard)) != Execute) return false;
    const auto it = impl_->reservation(address);
    return it == impl_->reservations.end() || !it->second.target_blocked(address);
}

void VirtualMemory::bind_stubs(std::function<void(Va)> opened) { impl_->stubs = std::move(opened); }

void VirtualMemory::register_image(Va base, std::size_t size) {
    std::lock_guard lock(impl_->mutex);
    impl_->images.insert_or_assign(base, size);
}

void VirtualMemory::unregister_image(Va base) {
    std::lock_guard lock(impl_->mutex);
    impl_->images.erase(base);
}

Va VirtualMemory::map_resource(std::size_t size, bool image, const std::function<void(Va)>& initialize) {
    std::lock_guard lock(impl_->mutex);
    if (!size || size%page_size || impl_->resources.size() >= 512) return 0;
    const auto base = free_address(impl_->memory,impl_->next_resource,0x320000000000,size);
    if (!base) return 0;
    impl_->memory.map(base,size,Read|Write);
    try {
        initialize(base);
        impl_->memory.protect(base,size,Read);
        impl_->resources.emplace(base,Impl::ResourceView{size,image});
        // Do not recycle a tagged HMODULE or HRSRC within the process.
        impl_->next_resource = up(base+size,granule);
        return base;
    } catch (...) {
        impl_->memory.unmap(base,size);
        throw;
    }
}

void VirtualMemory::unmap_resource(Va base) {
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->resources.find(base);
    if (found == impl_->resources.end()) return;
    impl_->memory.unmap(base,found->second.size);
    impl_->resources.erase(found);
}

std::optional<bool> VirtualMemory::serialized(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->heaps.find(handle);
    return it == impl_->heaps.end() ? std::nullopt : std::optional(it->second.serialized);
}

std::vector<Va> VirtualMemory::heap_handles() const {
    std::lock_guard lock(impl_->mutex);
    std::vector<Va> result;
    result.reserve(impl_->heaps.size());
    impl_->each_heap([&](Va handle) { result.push_back(handle); });
    return result;
}

std::optional<std::vector<VirtualMemory::HeapItem>> VirtualMemory::heap_items(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->heaps.find(handle);
    if (found == impl_->heaps.end()) return std::nullopt;
    const auto& heap = found->second;
    std::vector<HeapItem> items;
    unsigned region = 0;
    for (const auto& [base,size] : heap.chunks) {
        const Va header = base == handle ? heap.header : 0;
        items.push_back({HeapItem::Region,base,header,0,region,base+header,base+size});
        auto block = heap.blocks.lower_bound(base);
        auto free = heap.free.lower_bound(base);
        for (;;) {
            const bool busy = block != heap.blocks.end() && block->second.chunk == base;
            const bool open = free != heap.free.end() && free->second.chunk == base;
            if (!busy && !open) break;
            const bool next = busy && (!open || block->first < free->first);
            if (next && handle == process_heap && impl_->small.owns(block->first)) {
                impl_->small.walk(block->first, [&](const SmallHeap::Slot& slot) {
                    if (slot.size) items.push_back({HeapItem::Busy,slot.address,*slot.size,slot.capacity-*slot.size,region});
                    else items.push_back({HeapItem::Free,slot.address,slot.capacity,0,region});
                });
                ++block;
            } else if (next) {
                items.push_back({HeapItem::Busy,block->first,block->second.size,
                                 block->second.capacity-block->second.size,region});
                ++block;
            } else {
                items.push_back({HeapItem::Free,free->first,free->second.size,0,region});
                ++free;
            }
        }
        ++region;
    }
    return items;
}

Va VirtualMemory::allocate(std::size_t bytes, bool zero) {
    return impl_->allocate(Impl::Held::No, bytes, zero);
}

bool VirtualMemory::release(Va address) {
    return impl_->release(Impl::Held::No, address);
}

Va VirtualMemory::resize(Va address, std::size_t bytes, bool zero) {
    constexpr auto held = Impl::Held::No;
    if (!address) return impl_->allocate(held, bytes, zero);
    if (!bytes) {
        impl_->release(held, address);
        return 0;
    }
    return impl_->resize(held, address, bytes, zero, false);
}

bool VirtualMemory::take_global(Va handle) {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->movable.find(handle);
    if (it == impl_->movable.end() || it->second.system_owned) return false;
    it->second.system_owned = true;
    return true;
}

void VirtualMemory::release_global(Va handle) {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->movable.find(handle);
    if (it == impl_->movable.end() || !it->second.system_owned) return;
    impl_->handles.erase(it->second.address);
    impl_->release(Impl::Held::Yes, it->second.address);
    impl_->release(Impl::Held::Yes, handle-8);
    impl_->movable.erase(it);
}

Va VirtualMemory::allocation_size(Va address) const {
    return impl_->size(Impl::Held::No, address);
}

} // namespace transmute::win64
