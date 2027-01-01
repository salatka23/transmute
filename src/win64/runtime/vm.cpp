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
#include <memory>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <vector>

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
// memory and page file fails. Track committed bytes incrementally in O(1).
struct CommitBudget {
    Va used{};
    Va limit{host::commit_limit()};

    bool can_take(Va size) const noexcept {
        return size <= limit && used <= limit - size;
    }
    void add(Va size) noexcept { used += size; }
    void sub(Va size) noexcept { used = used >= size ? used - size : 0; }
};

// PAGE_NOACCESS is a valid committed protection. Reservation state therefore
// cannot be inferred from access bits. Track both state and effective rights
// per run so VirtualQuery, VirtualProtect and recommit avoid scanning Darwin's
// page tables for large sparse reservations (Go 64 MiB arenas, GHC 1 TiB heap).
// Common 1..4-run reservations stay inline with zero extra heap allocations.
enum class State : std::uint8_t { Reserved, Committed };

struct Run {
    State state{State::Reserved};
    std::uint16_t rights{0};
    bool operator==(const Run&) const = default;
};

struct Reservation {
    // A placeholder only holds addresses. A replacement took the place of one
    // and can turn into one again.
    enum class Kind : std::uint8_t { Plain, Placeholder, Replacement };
    struct InlineRun {
        Va start{};
        Run run{};
    };
    static constexpr std::size_t inline_cap = 16;

    Va end{};
    Word initial{};
    Kind kind{Kind::Plain};
    std::uint8_t inline_count{0};
    Va guard_bytes{};
    std::array<InlineRun, inline_cap> inline_runs{};
    std::unique_ptr<std::map<Va, Run>> overflow_runs;
    std::unique_ptr<std::map<Va, bool>> blocked;

    Reservation(Va begin, Va end_, Word initial_, Run first, Kind kind_ = Kind::Plain)
        : end(end_), initial(initial_), kind(kind_), inline_count(1),
          guard_bytes(first.state == State::Committed && (first.rights & Guard) ? (end_ - begin) : 0) {
        inline_runs[0] = {begin, first};
    }

    bool has_guard() const noexcept { return guard_bytes != 0; }
    bool is_inline() const noexcept { return !overflow_runs; }

    bool target_blocked(Va address) const {
        if (!blocked || blocked->empty()) return false;
        const auto after = blocked->upper_bound(address);
        return after != blocked->begin() && std::prev(after)->second;
    }

    void mark_targets(Va first, Va stop, bool invalid) {
        if ((!blocked || blocked->empty()) && !invalid) return;
        if (!blocked) blocked = std::make_unique<std::map<Va, bool>>();
        const bool before = first && target_blocked(first - 1);
        const bool after = stop != end && target_blocked(stop);
        blocked->erase(blocked->lower_bound(first), blocked->upper_bound(stop));
        if (invalid != before) blocked->emplace(first, invalid);
        if (stop != end && invalid != after) blocked->emplace(stop, after);
    }

    Run run_at(Va address, Va& run_end) const noexcept {
        if (is_inline()) {
            std::uint8_t i = 0;
            while (i + 1 < inline_count && inline_runs[i + 1].start <= address) ++i;
            run_end = (i + 1 < inline_count) ? inline_runs[i + 1].start : end;
            return inline_runs[i].run;
        }
        const auto run = std::prev(overflow_runs->upper_bound(address));
        const auto next = std::next(run);
        run_end = next == overflow_runs->end() ? end : next->first;
        return run->second;
    }

    // End of the contiguous State::Committed region starting at `address`.
    Va committed_end(Va address) const noexcept {
        if (is_inline()) {
            std::uint8_t i = 0;
            while (i + 1 < inline_count && inline_runs[i + 1].start <= address) ++i;
            while (i < inline_count && inline_runs[i].run.state == State::Committed) ++i;
            return i < inline_count ? inline_runs[i].start : end;
        }
        auto run = std::prev(overflow_runs->upper_bound(address));
        while (run != overflow_runs->end() && run->second.state == State::Committed) ++run;
        return run == overflow_runs->end() ? end : run->first;
    }

    bool committed(Va address, Va stop) const noexcept {
        if (is_inline()) {
            std::uint8_t i = 0;
            while (i + 1 < inline_count && inline_runs[i + 1].start <= address) ++i;
            for (; i < inline_count && inline_runs[i].start < stop; ++i)
                if (inline_runs[i].run.state != State::Committed) return false;
            return true;
        }
        for (auto run = std::prev(overflow_runs->upper_bound(address));
             run != overflow_runs->end() && run->first < stop; ++run) {
            if (run->second.state != State::Committed) return false;
        }
        return true;
    }

    bool uniform_committed(Va address, Va stop, unsigned rights) const noexcept {
        Va run_end{};
        const auto r = run_at(address, run_end);
        return r.state == State::Committed && r.rights == rights && run_end >= stop;
    }

    // Committed bytes in [address, stop).
    Va charge(Va address, Va stop) const noexcept {
        Va total = 0;
        if (is_inline()) {
            std::uint8_t i = 0;
            while (i + 1 < inline_count && inline_runs[i + 1].start <= address) ++i;
            for (; i < inline_count && inline_runs[i].start < stop; ++i) {
                const Va hi = std::min(stop, (i + 1 < inline_count) ? inline_runs[i + 1].start : end);
                if (inline_runs[i].run.state == State::Committed)
                    total += hi - std::max(address, inline_runs[i].start);
            }
            return total;
        }
        for (auto run = std::prev(overflow_runs->upper_bound(address));
             run != overflow_runs->end() && run->first < stop; ++run) {
            const auto next = std::next(run);
            const auto last = std::min(stop, next == overflow_runs->end() ? end : next->first);
            if (run->second.state == State::Committed) total += last - std::max(address, run->first);
        }
        return total;
    }

    void set_range(Va address, Va stop, Run target) {
        if (is_inline()) {
            std::array<InlineRun, inline_cap + 2> tmp{};
            std::size_t n = 0;
            auto push_tmp = [&](Va s, Run r) {
                if (n && tmp[n - 1].run == r) return;
                tmp[n++] = {s, r};
            };
            bool inserted = false;
            for (std::uint8_t i = 0; i < inline_count; ++i) {
                const Va r_lo = inline_runs[i].start;
                const Va r_hi = (i + 1 < inline_count) ? inline_runs[i + 1].start : end;
                const Run r = inline_runs[i].run;
                if (r_hi <= address) {
                    push_tmp(r_lo, r);
                    continue;
                }
                if (r_lo >= stop) {
                    if (!inserted) {
                        push_tmp(address, target);
                        inserted = true;
                    }
                    push_tmp(r_lo, r);
                    continue;
                }
                const Va ov_lo = std::max(r_lo, address);
                const Va ov_hi = std::min(r_hi, stop);
                const Va ov_len = ov_hi - ov_lo;
                if (r.state == State::Committed && (r.rights & Guard)) guard_bytes -= ov_len;
                if (target.state == State::Committed && (target.rights & Guard)) guard_bytes += ov_len;
                if (r_lo < address) push_tmp(r_lo, r);
                if (!inserted) {
                    push_tmp(address, target);
                    inserted = true;
                }
                if (r_hi > stop) push_tmp(stop, r);
            }
            if (!inserted) push_tmp(address, target);
            if (n <= inline_cap) {
                inline_count = static_cast<std::uint8_t>(n);
                for (std::size_t i = 0; i < n; ++i) inline_runs[i] = tmp[i];
            } else {
                overflow_runs = std::make_unique<std::map<Va, Run>>();
                for (std::size_t i = 0; i < n; ++i)
                    overflow_runs->emplace_hint(overflow_runs->end(), tmp[i].start, tmp[i].run);
                inline_count = 0;
            }
            return;
        }
        auto split = [&](Va at) {
            return overflow_runs->try_emplace(at, std::prev(overflow_runs->upper_bound(at))->second).first;
        };
        auto first = split(address);
        const auto after = stop == end ? overflow_runs->end() : split(stop);
        for (auto it = first; it != after; ++it) {
            const auto next = std::next(it);
            const Va len = (next == overflow_runs->end() ? end : next->first) - it->first;
            if (it->second.state == State::Committed && (it->second.rights & Guard)) guard_bytes -= len;
            if (target.state == State::Committed && (target.rights & Guard)) guard_bytes += len;
        }
        first->second = target;
        if (std::next(first) != after) overflow_runs->erase(std::next(first), after);
        if (first != overflow_runs->begin() && std::prev(first)->second == first->second)
            first = std::prev(overflow_runs->erase(first));
        const auto next = std::next(first);
        if (next != overflow_runs->end() && next->second == first->second)
            overflow_runs->erase(next);
    }

    void commit_range(Memory& memory, Va address, Va stop, unsigned rights) {
        if (!has_guard() && !(rights & (Execute | Guard)) && uniform_committed(address, stop, rights))
            return;
        // Fresh and decommitted pages are already demand-zero. Direct
        // RX recommit must never expose a writable guest interval.
        memory.protect(address, stop - address, rights);
        set_range(address, stop, Run{State::Committed, static_cast<std::uint16_t>(rights)});
    }

    Va decommit(Memory& memory, Va address, Va stop) {
        Va freed = 0;
        Va d_lo = 0, d_hi = 0;
        auto flush_discard = [&] {
            if (d_hi > d_lo) {
                memory.discard(d_lo, d_hi - d_lo, DiscardMode::Decommit);
                freed += d_hi - d_lo;
                d_lo = d_hi = 0;
            }
        };
        auto visit_run = [&](Va r_lo, Va r_hi, const Run& r) {
            if (r.state != State::Committed) {
                flush_discard();
                return;
            }
            const Va lo = std::max(r_lo, address);
            const Va hi = std::min(r_hi, stop);
            if (d_hi == lo) d_hi = hi;
            else {
                flush_discard();
                d_lo = lo;
                d_hi = hi;
            }
        };
        if (is_inline()) {
            std::uint8_t i = 0;
            while (i + 1 < inline_count && inline_runs[i + 1].start <= address) ++i;
            for (; i < inline_count && inline_runs[i].start < stop; ++i) {
                const Va r_hi = (i + 1 < inline_count) ? inline_runs[i + 1].start : end;
                visit_run(inline_runs[i].start, r_hi, inline_runs[i].run);
            }
        } else {
            for (auto it = std::prev(overflow_runs->upper_bound(address));
                 it != overflow_runs->end() && it->first < stop; ++it) {
                const auto next = std::next(it);
                const Va r_hi = next == overflow_runs->end() ? end : next->first;
                visit_run(it->first, r_hi, it->second);
            }
        }
        flush_discard();
        if (freed) set_range(address, stop, Run{State::Reserved, 0});
        return freed;
    }

    Va recompute_guard_bytes() const noexcept {
        Va g = 0;
        if (is_inline()) {
            for (std::uint8_t i = 0; i < inline_count; ++i) {
                const Va r_hi = (i + 1 < inline_count) ? inline_runs[i + 1].start : end;
                if (inline_runs[i].run.state == State::Committed && (inline_runs[i].run.rights & Guard))
                    g += r_hi - inline_runs[i].start;
            }
            return g;
        }
        for (auto it = overflow_runs->begin(); it != overflow_runs->end(); ++it) {
            const auto next = std::next(it);
            const Va r_hi = next == overflow_runs->end() ? end : next->first;
            if (it->second.state == State::Committed && (it->second.rights & Guard))
                g += r_hi - it->first;
        }
        return g;
    }
};

using ReservationMap = std::map<Va, Reservation>;

// Skip known reservations before querying Memory::region() so large sparse
// reservations never trigger Darwin's linear page scan during address search.
Va free_address_in(const Memory& memory, const ReservationMap& reservations,
                   Va first, Va end, Va size, Va alignment, bool from_top) {
    if (first >= end || size > end - first) return 0;
    if (!from_top) {
        auto it = reservations.upper_bound(first);
        while (first < end && size <= end - first) {
            Va at = up(first, alignment);
            if (at < first || at > end - size) return 0;
            // Advance past any reservation overlapping [at, at + size).
            while (it != reservations.end() && it->second.end <= at) ++it;
            if (it != reservations.begin()) {
                const auto prev = std::prev(it);
                if (prev->second.end > at) {
                    first = up(prev->second.end, granule);
                    continue;
                }
            }
            if (it != reservations.end() && it->first < at + size) {
                first = up(it->second.end, granule);
                ++it;
                continue;
            }
            const auto region = memory.region(at);
            if (region.allocation_base) {
                first = up(region.end, granule);
            } else if (region.end - at < size) {
                first = up(region.end, granule);
            } else {
                return at;
            }
        }
        return 0;
    }
    auto it = reservations.lower_bound(end);
    while (first < end && size <= end - first) {
        Va at = down(end - size, alignment);
        if (at < first || at > end - size) return 0;
        while (it != reservations.begin() && std::prev(it)->first >= at + size) --it;
        if (it != reservations.begin()) {
            const auto prev = std::prev(it);
            if (prev->second.end > at) {
                end = down(prev->first, page_size);
                --it;
                continue;
            }
        }
        const auto region = memory.region(at);
        if (region.allocation_base) {
            end = down(region.base, page_size);
        } else if (region.end - at < size) {
            end = at + size - page_size;
        } else {
            return at;
        }
    }
    return 0;
}

// The same search with the limits of MEM_ADDRESS_REQUIREMENTS.
Va free_address(const Memory& memory, const ReservationMap& reservations,
                const VirtualMemory::Placement& where, Va size, bool from_top) {
    const auto alignment = std::max(granule, where.alignment);
    const auto low = std::max(where.lowest, granule);
    const auto high = where.highest ? std::min(where.highest + 1, service_base) : service_base;
    if (memory.guard_window_enabled())
        if (const auto at = free_address_in(memory, reservations,
                                            std::max(low, guard_layout::allocations),
                                            std::min(high, guard_layout::stacks), size, alignment, from_top))
            return at;
    if (const auto at = free_address_in(memory, reservations,
                                        std::max(low, vm_start), std::min(high, vm_end), size, alignment, from_top))
        return at;
    if (const auto at = free_address_in(memory, reservations,
                                        std::max(low, large_start), std::min(high, large_end), size, alignment, from_top))
        return at;
    return free_address_in(memory, reservations, low, high, size, alignment, from_top);
}

// Search ranges used by heaps and resources (separate from reservations).
Va free_address_plain(const Memory& memory, Va first, Va end, Va size) {
    while (first < end && size <= end - first) {
        const auto region = memory.region(first);
        if (!region.allocation_base && region.end - first >= size) return first;
        first = up(region.end, granule);
    }
    return 0;
}

// Per-window allocation cursor and bounded coalesced free-gap cache.
// Eliminates O(N^2) scans when small holes are freed ahead of larger requests.
struct Window {
    static constexpr std::size_t max_gaps = 256;
    struct Gap {
        Va base, size;
    };
    Va start{}, end{};
    Va frontier{};
    Va top{};
    std::vector<Gap> gaps;

    void init(Va s, Va e) {
        start = s;
        end = e;
        frontier = s;
        top = e;
        gaps.clear();
    }

    void forget_top(Va begin, Va stop) noexcept {
        if (begin < end && stop > top) top = end;
    }

    void rewind_frontier() noexcept {
        while (!gaps.empty() && gaps.back().base + gaps.back().size == frontier) {
            frontier = gaps.back().base;
            gaps.pop_back();
        }
    }

    void release(Va lo, Va hi) {
        if (hi <= start || lo >= end) return;
        forget_top(lo, hi);
        lo = std::max(start, lo);
        hi = std::min(end, hi);
        if (lo >= hi) return;
        if (hi == frontier) {
            frontier = lo;
            rewind_frontier();
            return;
        }
        if (lo >= frontier) return;
        auto it = std::lower_bound(gaps.begin(), gaps.end(), lo,
                                   [](const Gap& g, Va v) { return g.base < v; });
        Va new_lo = lo, new_hi = hi;
        if (it != gaps.begin()) {
            auto prev = std::prev(it);
            if (prev->base + prev->size >= new_lo) {
                new_lo = prev->base;
                new_hi = std::max(new_hi, prev->base + prev->size);
                it = gaps.erase(prev);
            }
        }
        while (it != gaps.end() && it->base <= new_hi) {
            new_hi = std::max(new_hi, it->base + it->size);
            it = gaps.erase(it);
        }
        if (new_hi == frontier) {
            frontier = new_lo;
            rewind_frontier();
            return;
        }
        if (gaps.size() < max_gaps) {
            gaps.insert(it, Gap{new_lo, new_hi - new_lo});
        } else {
            auto smallest = std::min_element(gaps.begin(), gaps.end(),
                                             [](const Gap& a, const Gap& b) { return a.size < b.size; });
            if (smallest->size < new_hi - new_lo) {
                gaps.erase(smallest);
                auto ins = std::lower_bound(gaps.begin(), gaps.end(), new_lo,
                                            [](const Gap& g, Va v) { return g.base < v; });
                gaps.insert(ins, Gap{new_lo, new_hi - new_lo});
            }
        }
    }

    void consume_gaps(Va lo, Va hi) {
        if (hi <= start || lo >= end) return;
        lo = std::max(start, down(lo, granule));
        hi = std::min(end, up(hi, granule));
        if (lo <= frontier && hi > frontier) frontier = hi;
        auto it = std::lower_bound(gaps.begin(), gaps.end(), lo,
                                   [](const Gap& g, Va v) { return g.base + g.size <= v; });
        while (it != gaps.end() && it->base < hi) {
            const Va glo = it->base, ghi = it->base + it->size;
            if (lo <= glo && hi >= ghi) {
                it = gaps.erase(it);
            } else if (lo > glo && hi < ghi) {
                it->size = lo - glo;
                it = gaps.insert(std::next(it), Gap{hi, ghi - hi});
                ++it;
            } else if (lo <= glo) {
                it->base = hi;
                it->size = ghi - hi;
                ++it;
            } else {
                it->size = lo - glo;
                ++it;
            }
        }
    }

    Va allocate(const Memory& memory, const ReservationMap& reservations, Va size, bool from_top) {
        if (size > end - start) return 0;
        if (from_top) {
            const auto at = free_address_in(memory, reservations, start, top, size, granule, true);
            if (at && up(at + size, granule) == top) top = at;
            return at;
        }
        const Va need = up(size, granule);
        // 1. Reuse a cached freed gap (first-fit keeps addresses low).
        for (std::size_t i = 0; i < gaps.size();) {
            if (gaps[i].size < need) {
                ++i;
                continue;
            }
            const Va cand = gaps[i].base;
            const auto region = memory.region(cand);
            if (!region.allocation_base && region.end - cand >= size) {
                if (gaps[i].size == need) {
                    gaps.erase(gaps.begin() + static_cast<std::ptrdiff_t>(i));
                } else {
                    gaps[i].base += need;
                    gaps[i].size -= need;
                }
                return cand;
            }
            // An external mapping occupied part of this cached gap; trim it.
            const Va blocked_end = up(region.end, granule);
            const Va ghi = gaps[i].base + gaps[i].size;
            if (blocked_end >= ghi) {
                gaps.erase(gaps.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                gaps[i].base = blocked_end;
                gaps[i].size = ghi - blocked_end;
            }
        }
        // 2. Bump from frontier (O(1) single region check in the common case).
        if (frontier < end && size <= end - frontier) {
            if (const auto at = free_address_in(memory, reservations, frontier, end, size, granule, false)) {
                frontier = up(at + size, granule);
                return at;
            }
            frontier = end;
        }
        // 3. Exhaustive fallback below frontier if evicted gaps exist.
        if (frontier > start) {
            if (const auto at = free_address_in(memory, reservations, start, frontier, size, granule, false)) {
                consume_gaps(at, at + size);
                return at;
            }
        }
        return 0;
    }
};

// One index finds a best-fit extent, the other coalesces neighboring free
// blocks. Live blocks use an O(1) hash map (sorted only in rare heap_items).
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
    bool fixed{}, serialized{true}, has_unaligned_free{};
    Va header = 64;
    Va high_hint = heap_start, low_hint = guard_layout::heap;
    unsigned rights{};
    CommitBudget* budget{};
    std::map<Va, Va> chunks;
    std::unordered_map<Va, Block> blocks;
    std::map<Va, Available> free;
    Sizes sizes;

    void insert(Va address, Va size, Va chunk) {
        if (size) {
            if (address & 15) has_unaligned_free = true;
            free.emplace(address, Available{size, chunk, sizes.emplace(size, address)});
        }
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
            budget->sub(size);
            chunks.erase(chunk);
            if (chunk < heap_start) low_hint = std::min(low_hint, chunk);
            else high_hint = std::min(high_hint, chunk);
        } else {
            insert(address, size, chunk);
        }
    }

    Va grow(Memory& memory, Va size, bool first, bool process = false) {
        auto choose = [&](Va lo, Va hi, Va& hint) {
            auto at = free_address_plain(memory, hint, hi, size);
            if (!at && hint != lo) at = free_address_plain(memory, lo, hi, size);
            if (at) hint = up(at + size, granule);
            return at;
        };
        Va base{};
        if (memory.guard_window_enabled()) {
            if (process) header = size;
            else base = choose(guard_layout::heap, guard_layout::allocations, low_hint);
        }
        if (!base) base = choose(heap_start, vm_start, high_hint);
        if (!base || !budget->can_take(size)) return 0;
        memory.map(base, size, rights);
        try {
            chunks.emplace(base, size);
        } catch (...) {
            memory.unmap(base, size);
            throw;
        }
        budget->add(size);
        // Keep the handle distinct from every guest allocation.
        const Va offset = first ? header : 0;
        insert(base + offset, size - offset, base);
        return base;
    }

    // The address plus the offset is a multiple of the alignment.
    Va allocate(Memory& memory, Va bytes, bool zero, Va alignment = 16, Va offset = 0, Va growth = granule,
                Va preserved = 0) {
        if (bytes >= vm_start - heap_start || (fixed && bytes >= 0x100000) || (alignment & (alignment - 1)) ||
            alignment > max_alignment) return 0;
        alignment = std::max<Va>(16, alignment);
        offset &= alignment - 1;
        const auto capacity = up(std::max<Va>(1, bytes), 16);
        const bool simple = alignment == 16 && offset == 0 && !has_unaligned_free;
        auto place = [&](Va start) { return up(start + offset, alignment) - offset; };
        auto fit = sizes.lower_bound(capacity);
        if (!simple) {
            for (; fit != sizes.end(); ++fit) {
                const auto padding = place(fit->second) - fit->second;
                if (fit->first - capacity >= padding) break;
            }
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
        const auto address = simple ? start : place(start);
        const auto it = free.find(start);
        const auto chunk = it->second.chunk;
        const auto limit = start + it->second.size;
        if (zero && !fresh && bytes > preserved) zero_range(memory, address + preserved, bytes - preserved);
        erase(it);
        if (!simple && address > start) insert(start, address - start, chunk);
        if (limit > address + capacity) insert(address + capacity, limit - address - capacity, chunk);
        blocks.emplace(address, Block{bytes, capacity, chunk});
        return address;
    }

    bool release(Memory& memory, Va address) {
        if (!address) return true;
        const auto it = blocks.find(address);
        if (it == blocks.end()) return false;
        const auto cap = it->second.capacity;
        const auto chunk = it->second.chunk;
        blocks.erase(it);
        put_back(memory, address, cap, chunk);
        return true;
    }

    Va resize(Memory& memory, Va address, Va bytes, bool zero, bool in_place, Va alignment = 16) {
        const auto it = blocks.find(address);
        if (it == blocks.end() || bytes >= vm_start - heap_start || (fixed && bytes >= 0x100000) ||
            (alignment & (alignment - 1)) || alignment > max_alignment) return 0;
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
        const auto old_size = old.size;
        const auto moved = allocate(memory, bytes, zero, alignment, 0, granule, old_size);
        if (!moved) return 0;
        try {
            copy_range(memory, moved, address, std::min(bytes, old_size));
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

enum class VmOp : std::uint8_t {
    VirtualAlloc, VirtualFree, VirtualQuery, VirtualProtect,
    VirtualAllocEx, VirtualFreeEx, VirtualQueryEx, VirtualProtectEx,
    DiscardVirtualMemory, FlushInstructionCache, GetLargePageMinimum,
    GetProcessHeap, GetProcessHeaps,
    HeapAlloc, HeapReAlloc, HeapFree, HeapSize, HeapCreate, HeapDestroy, HeapValidate,
    RtlAllocateHeap, RtlReAllocateHeap, RtlFreeHeap, RtlSizeHeap, RtlValidateHeap,
    RtlGetUserInfoHeap, RtlSetUserValueHeap,
    GlobalAlloc, GlobalReAlloc, GlobalFree, GlobalLock, GlobalUnlock, GlobalSize, GlobalHandle, GlobalFlags,
    LocalAlloc, LocalReAlloc, LocalFree, LocalLock, LocalUnlock, LocalSize, LocalHandle, LocalFlags,
    Malloc, Calloc, Free, Realloc, Recalloc, Expand, Msize, GetHeapHandle,
    AlignedMalloc, AlignedOffsetMalloc, AlignedRealloc, AlignedMsize, AlignedFree
};

std::optional<VmOp> find_vm_op(string_view name) noexcept {
    switch (name.size()) {
    case 4:
        if (name == "free") return VmOp::Free;
        return std::nullopt;
    case 6:
        if (name == "malloc") return VmOp::Malloc;
        if (name == "calloc") return VmOp::Calloc;
        if (name == "_msize") return VmOp::Msize;
        return std::nullopt;
    case 7:
        if (name == "realloc") return VmOp::Realloc;
        if (name == "_expand") return VmOp::Expand;
        return std::nullopt;
    case 8:
        if (name == "HeapFree") return VmOp::HeapFree;
        if (name == "HeapSize") return VmOp::HeapSize;
        return std::nullopt;
    case 9:
        if (name == "HeapAlloc") return VmOp::HeapAlloc;
        if (name == "LocalFree") return VmOp::LocalFree;
        if (name == "LocalLock") return VmOp::LocalLock;
        if (name == "LocalSize") return VmOp::LocalSize;
        if (name == "_recalloc") return VmOp::Recalloc;
        return std::nullopt;
    case 10:
        if (name == "HeapCreate") return VmOp::HeapCreate;
        if (name == "LocalAlloc") return VmOp::LocalAlloc;
        if (name == "LocalFlags") return VmOp::LocalFlags;
        if (name == "GlobalFree") return VmOp::GlobalFree;
        if (name == "GlobalLock") return VmOp::GlobalLock;
        if (name == "GlobalSize") return VmOp::GlobalSize;
        return std::nullopt;
    case 11:
        if (name == "VirtualFree") return VmOp::VirtualFree;
        if (name == "HeapReAlloc") return VmOp::HeapReAlloc;
        if (name == "HeapDestroy") return VmOp::HeapDestroy;
        if (name == "RtlFreeHeap") return VmOp::RtlFreeHeap;
        if (name == "RtlSizeHeap") return VmOp::RtlSizeHeap;
        if (name == "GlobalAlloc") return VmOp::GlobalAlloc;
        if (name == "GlobalFlags") return VmOp::GlobalFlags;
        if (name == "LocalUnlock") return VmOp::LocalUnlock;
        if (name == "LocalHandle") return VmOp::LocalHandle;
        return std::nullopt;
    case 12:
        if (name == "VirtualAlloc") return VmOp::VirtualAlloc;
        if (name == "VirtualQuery") return VmOp::VirtualQuery;
        if (name == "HeapValidate") return VmOp::HeapValidate;
        if (name == "GlobalUnlock") return VmOp::GlobalUnlock;
        if (name == "GlobalHandle") return VmOp::GlobalHandle;
        if (name == "LocalReAlloc") return VmOp::LocalReAlloc;
        return std::nullopt;
    case 13:
        if (name == "VirtualFreeEx") return VmOp::VirtualFreeEx;
        if (name == "GlobalReAlloc") return VmOp::GlobalReAlloc;
        if (name == "_aligned_free") return VmOp::AlignedFree;
        return std::nullopt;
    case 14:
        if (name == "VirtualProtect") return VmOp::VirtualProtect;
        if (name == "VirtualAllocEx") return VmOp::VirtualAllocEx;
        if (name == "VirtualQueryEx") return VmOp::VirtualQueryEx;
        if (name == "GetProcessHeap") return VmOp::GetProcessHeap;
        if (name == "_aligned_msize") return VmOp::AlignedMsize;
        return std::nullopt;
    case 15:
        if (name == "RtlAllocateHeap") return VmOp::RtlAllocateHeap;
        if (name == "RtlValidateHeap") return VmOp::RtlValidateHeap;
        if (name == "GetProcessHeaps") return VmOp::GetProcessHeaps;
        if (name == "_aligned_malloc") return VmOp::AlignedMalloc;
        return std::nullopt;
    case 16:
        if (name == "VirtualProtectEx") return VmOp::VirtualProtectEx;
        if (name == "_get_heap_handle") return VmOp::GetHeapHandle;
        if (name == "_aligned_realloc") return VmOp::AlignedRealloc;
        return std::nullopt;
    case 17:
        if (name == "RtlReAllocateHeap") return VmOp::RtlReAllocateHeap;
        return std::nullopt;
    case 18:
        if (name == "RtlGetUserInfoHeap") return VmOp::RtlGetUserInfoHeap;
        return std::nullopt;
    case 19:
        if (name == "GetLargePageMinimum") return VmOp::GetLargePageMinimum;
        if (name == "RtlSetUserValueHeap") return VmOp::RtlSetUserValueHeap;
        return std::nullopt;
    case 20:
        if (name == "DiscardVirtualMemory") return VmOp::DiscardVirtualMemory;
        return std::nullopt;
    case 21:
        if (name == "FlushInstructionCache") return VmOp::FlushInstructionCache;
        return std::nullopt;
    case 22:
        if (name == "_aligned_offset_malloc") return VmOp::AlignedOffsetMalloc;
        return std::nullopt;
    default:
        return std::nullopt;
    }
}

} // namespace

struct VirtualMemory::Impl {
    Memory& memory;
    std::mutex mutex;
    ReservationMap reservations;
    ReservationMap::iterator last_res{reservations.end()};
    std::map<Va, Va> images;
    struct ResourceView { Va size; bool image; };
    std::map<Va, ResourceView> resources;
    Va next_resource = 0x310000000000;
    std::map<Va, Heap> heaps;
    Heap* process_heap_ptr{};
    struct Movable {
        Va address; // zero: discarded
        Word locks{}, flags{};
        bool system_owned{};
    };
    std::map<Va, Movable> movable; // by handle
    std::unordered_map<Va, Va> handles; // by address
    Window low_window;
    Window vm_window;
    Window large_window;
    bool exiting{};
    // Locks nest in this order only: `mutex`, then an arena of `small`.
    SmallHeap small;
    static constexpr Va run_growth = 1u << 20;

    CommitBudget budget;

    void require_budget(Va size) const {
        if (!budget.can_take(size)) throw Failure{commitment_limit};
    }

    void forget_top(Va begin, Va stop) noexcept {
        low_window.forget_top(begin, stop);
        vm_window.forget_top(begin, stop);
        large_window.forget_top(begin, stop);
    }

    void consume_fixed(Va begin, Va stop) {
        low_window.consume_gaps(begin, stop);
        vm_window.consume_gaps(begin, stop);
        large_window.consume_gaps(begin, stop);
    }

    void release_window(Va begin, Va stop) {
        // Only expose granule-aligned free extents; partial 4 KiB releases
        // keep neighboring live sub-granule reservations untouched.
        const Va lo = (begin & (granule - 1)) ? up(begin, granule) : begin;
        Va hi = up(stop, granule);
        if (hi != stop) {
            const auto next = reservations.lower_bound(stop);
            if (next != reservations.end() && next->first < hi) hi = down(stop, granule);
        }
        forget_top(begin, stop);
        if (lo < hi) {
            low_window.release(lo, hi);
            vm_window.release(lo, hi);
            large_window.release(lo, hi);
        }
    }

    explicit Impl(Memory& memory)
        : memory(memory), small(memory, memory.guard_window_enabled() ? guard_layout::heap : heap_start, vm_start) {
        low_window.init(guard_layout::allocations, guard_layout::stacks);
        vm_window.init(vm_start, vm_end);
        large_window.init(large_start, large_end);
        memory.reserve_low_guard();
        if (create_heap(0, 0, 0) != process_heap) throw std::runtime_error("process heap address unavailable");
        process_heap_ptr = &heaps.at(process_heap);
    }

    ~Impl() {
        for (const auto& [_, heap] : heaps)
            for (const auto& [address, size] : heap.chunks) memory.unmap(address, size);
        for (const auto& [address, res] : reservations)
            memory.unmap(address, res.end - address);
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

    ReservationMap::iterator reservation(Va address) {
        if (last_res != reservations.end() && address >= last_res->first && address < last_res->second.end)
            return last_res;
        const auto next = reservations.upper_bound(address);
        if (next != reservations.begin()) {
            const auto prev = std::prev(next);
            if (address < prev->second.end) {
                last_res = prev;
                return prev;
            }
        }
        return reservations.end();
    }

    // Make `at` the start of a reservation of its own. No page changes.
    void cut(Va at) {
        const auto it = reservation(at);
        if (it == reservations.end() || it->first == at) return;
        auto& low = it->second;
        Va dummy_end{};
        const Run at_run = low.run_at(at, dummy_end);
        Reservation high(at, low.end, low.initial, at_run, low.kind);
        if (low.is_inline()) {
            std::uint8_t low_n = 0;
            std::uint8_t high_n = 0;
            for (std::uint8_t i = 0; i < low.inline_count; ++i) {
                const Va r_lo = low.inline_runs[i].start;
                const Va r_hi = (i + 1 < low.inline_count) ? low.inline_runs[i + 1].start : low.end;
                const Run r = low.inline_runs[i].run;
                if (r_hi <= at) {
                    low.inline_runs[low_n++] = {r_lo, r};
                } else if (r_lo < at) {
                    low.inline_runs[low_n++] = {r_lo, r};
                    high.inline_runs[high_n++] = {at, r};
                } else {
                    high.inline_runs[high_n++] = {r_lo, r};
                }
            }
            low.inline_count = low_n;
            high.inline_count = high_n;
        } else {
            const auto run = low.overflow_runs->try_emplace(at, at_run).first;
            high.overflow_runs = std::make_unique<std::map<Va, Run>>();
            high.overflow_runs->insert(run, low.overflow_runs->end());
            high.inline_count = 0;
            low.overflow_runs->erase(run, low.overflow_runs->end());
        }
        if (low.blocked && !low.blocked->empty()) {
            const bool blocked_at = low.target_blocked(at);
            const auto ub = low.blocked->upper_bound(at);
            if (blocked_at || ub != low.blocked->end()) {
                high.blocked = std::make_unique<std::map<Va, bool>>();
                if (blocked_at) high.blocked->emplace(at, true);
                high.blocked->insert(ub, low.blocked->end());
                low.blocked->erase(low.blocked->lower_bound(at), low.blocked->end());
            }
        }
        const bool had_guard = low.guard_bytes != 0;
        low.end = at;
        if (had_guard) {
            high.guard_bytes = high.recompute_guard_bytes();
            low.guard_bytes -= high.guard_bytes;
        }
        reservations.emplace(at, std::move(high));
    }

    void add_placeholder(Va begin, Va size) {
        memory.map(begin, size, None, MappingOrigin::GuestAllocation);
        last_res = reservations.end();
        reservations.insert_or_assign(begin, Reservation(begin, begin + size, 1,
                                                         Run{State::Reserved, 0}, Reservation::Kind::Placeholder));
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
                require_budget(length);
                memory.protect(address, length, rights);
                budget.add(length);
            }
            const Run run = committed ? Run{State::Committed, static_cast<std::uint16_t>(rights)}
                                      : Run{State::Reserved, 0};
            it->second = Reservation(address, address + length, protect, run, Reservation::Kind::Replacement);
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
            auto& res = it->second;
            Va run_end{};
            const auto run = res.run_at(begin, run_end);
            if (run_end >= stop && run.state == State::Committed) {
                if (res.has_guard() || (rights & (Execute | Guard)) || run.rights != rights) {
                    memory.protect(begin, stop - begin, rights);
                    res.set_range(begin, stop, Run{State::Committed, static_cast<std::uint16_t>(rights)});
                }
            } else {
                const Va delta = (run_end >= stop && run.state == State::Reserved)
                                 ? (stop - begin)
                                 : (stop - begin) - res.charge(begin, stop);
                if (delta) require_budget(delta);
                memory.protect(begin, stop - begin, rights);
                res.set_range(begin, stop, Run{State::Committed, static_cast<std::uint16_t>(rights)});
                budget.add(delta);
            }
            if (rights & Execute) res.mark_targets(begin, stop, protect & targets_modifier);
            return begin;
        }
        auto begin = down(address, granule);
        const auto size = stop - begin;
        const bool fixed_or_placed = address || (where && (where->lowest || where->highest || where->alignment));
        if (address) {
            if (!begin) throw Failure{invalid_address};
            const auto region = memory.region(begin);
            if (region.allocation_base || region.end < stop) throw Failure{invalid_address};
        } else if (where && (where->lowest || where->highest || where->alignment)) {
            begin = free_address(memory, reservations, *where, size, bool(type & top_down));
            if (!begin) throw Failure{no_memory};
        } else {
            const bool from_top = bool(type & top_down);
            if (memory.guard_window_enabled())
                begin = low_window.allocate(memory, reservations, size, from_top);
            if (!begin) begin = vm_window.allocate(memory, reservations, size, from_top);
            if (!begin) begin = large_window.allocate(memory, reservations, size, from_top);
            if (!begin) throw Failure{no_memory};
        }
        const bool committed = type & commit;
        if (committed) require_budget(size);
        const Run run = committed ? Run{State::Committed, static_cast<std::uint16_t>(rights)}
                                  : Run{State::Reserved, 0};
        Reservation info(begin, begin + size, protect, run,
                         holds ? Reservation::Kind::Placeholder : Reservation::Kind::Plain);
        if (committed && (protect & targets_modifier)) info.mark_targets(begin, info.end, true);
        memory.map(begin, size, committed ? rights : None, MappingOrigin::GuestAllocation);
        try {
            auto [inserted, _] = reservations.emplace(begin, std::move(info));
            last_res = inserted;
        } catch (...) {
            memory.unmap(begin, size);
            throw;
        }
        if (committed) budget.add(size);
        if (fixed_or_placed) consume_fixed(begin, begin + size);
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
            last_res = reservations.end();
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
                const auto victim = reservations.find(begin);
                const Va freed = victim->second.charge(begin, stop);
                memory.unmap(begin, stop - begin);
                budget.sub(freed);
                add_placeholder(begin, stop - begin);
            }
        } else if (type == release_all) {
            if (stop > it->second.end) return status_unable;
            if (stop < it->second.end) cut(stop);
            const bool at_base = begin == it->first;
            if (!at_base) cut(begin);
            const auto victim = at_base ? it : reservations.find(begin);
            const Va freed = victim->second.charge(begin, stop);
            memory.unmap(begin, stop - begin);
            last_res = reservations.end();
            reservations.erase(victim);
            budget.sub(freed);
            release_window(begin, stop);
        } else {
            if (stop > it->second.end) return status_unable;
            const Va freed = it->second.decommit(memory, begin, stop);
            budget.sub(freed);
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
        if (!length || length > page_size * 16) throw Failure{invalid_address};
        const auto begin = down(address), stop = up(address + length);
        for (auto page = begin; page < stop; page += page_size)
            if (!memory.mapped(page)) throw Failure{invalid_address};
        if (!old) throw Failure{no_access};
        memory.write(old, protection(memory.rights(begin)));
        if (rights & Write)
            for (auto page = begin; page < stop; page += page_size) stubs(page);
        memory.protect(begin, stop - begin, rights);
        return 1;
    }

    Va virtual_protect(Va address, Va length, Word protect, Va old) {
        if (address >= service_base) return protect_stubs(address, length, protect, old);
        // The pages of an image are this process's own copy from the start.
        if (const auto plain = protect & ~(0x100u | targets_modifier);
            (plain == 8 || plain == 0x80) && !images.empty() &&
            images.contains(memory.region(down(address)).allocation_base))
            protect ^= plain ^ (plain == 8 ? 4 : 0x40);
        const auto rights = access(protect);
        const auto begin = down(address);
        const auto stop = range_end(address, length);
        if (!old) throw Failure{no_access};
        const auto it = reservation(begin);
        if (it != reservations.end()) {
            auto& res = it->second;
            if (stop > res.end) throw Failure{invalid_address};
            Va run_end{};
            const auto run = res.run_at(begin, run_end);
            if (run.state != State::Committed || (run_end < stop && !res.committed(run_end, stop)))
                throw Failure{invalid_address};
            const unsigned old_rights = res.has_guard() ? memory.rights(begin) : run.rights;
            // Validate the guest out-pointer before changing any page rights.
            const Word old_prot = protection(old_rights) | (res.initial & cache_modifiers);
            if (auto* dst = direct_span(memory, old, sizeof(Word), fast_write)) std::memcpy(dst, &old_prot, sizeof(Word));
            else memory.write(old, old_prot);
            const bool same = !res.has_guard() && !(rights & (Execute | Guard)) &&
                              old_rights == rights && run_end >= stop;
            if (!same) {
                memory.protect(begin, stop - begin, rights);
                res.set_range(begin, stop, Run{State::Committed, static_cast<std::uint16_t>(rights)});
            }
            if ((rights & Execute) && !(protect & targets_modifier))
                res.mark_targets(begin, stop, false);
            return 1;
        }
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
        // Validate the guest out-pointer before changing any page rights.
        memory.write(old, protection(memory.rights(begin)));
        memory.protect(begin, stop - begin, rights);
        return 1;
    }

    Va query(Va address, Va destination, Va length) {
        if (length < sizeof(BasicInfo) || address >= service_base + 0x10000000) throw Failure{invalid_parameter};
        const auto start = down(address);
        if (start >= service_base) {
            const auto region = memory.region(start);
            BasicInfo info;
            info.base = start;
            info.state = region.allocation_base ? commit : free_region;
            info.protection = region.allocation_base ? protection(region.rights) : 1;
            if (region.allocation_base) {
                info.allocation = service_base;
                info.allocation_protection = 0x80; // PAGE_EXECUTE_WRITECOPY
                info.type = image_region;
            }
            info.size = std::min(region.end, service_base + 0x10000000) - start;
            memory.write(destination, info);
            return sizeof info;
        }
        // Fast path for VirtualMemory reservations: avoid Memory::region()'s
        // linear page scan for all reserved ranges and non-guarded commits.
        if (const auto held = reservation(start); held != reservations.end()) {
            const auto& res = held->second;
            Va run_end{};
            const auto run = res.run_at(start, run_end);
            BasicInfo info;
            info.base = start;
            info.allocation = held->first;
            info.allocation_protection = res.initial;
            info.type = private_region;
            if (run.state == State::Reserved) {
                info.state = reserve;
                info.protection = 0;
                info.size = std::min(run_end, service_base) - start;
            } else if (!res.has_guard()) {
                info.state = commit;
                info.protection = protection(run.rights) | (res.initial & cache_modifiers);
                info.size = std::min(run_end, service_base) - start;
            } else {
                const auto region = memory.region(start);
                const auto stop = std::min({region.end, service_base, res.committed_end(start)});
                info.state = commit;
                info.protection = protection(region.rights) | (res.initial & cache_modifiers);
                info.size = stop - start;
            }
            if (auto* dst = direct_span(memory, destination, sizeof(info), fast_write)) std::memcpy(dst, &info, sizeof(info));
            else memory.write(destination, info);
            return sizeof(info);
        }
        const auto region = memory.region(start);
        const auto allocation = region.allocation_base;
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
            if (const auto view = resources.find(allocation); view != resources.end()) {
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
    Heap& process() noexcept { return *process_heap_ptr; }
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
            try {
                small.add(run, bytes);
            } catch (...) {
                // Allocation of lazy arena or run metadata failed before publication.
                const auto lock = guard(held);
                process().release(memory, run);
                throw;
            }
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
        if (alignment & (alignment - 1)) return 0;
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
        memory.write<Va>(handle - 8, block.flags | (block.address ? 0 : handle_discarded) | block.locks << 16);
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
        publish(storage + 8, block);
        movable.emplace(storage + 8, block);
        if (address) handles[address] = storage + 8;
        return storage + 8;
    }

    enum class LocalOp : std::uint8_t { Alloc, ReAlloc, Free, Lock, Unlock, Size, Handle, Flags };

    Va local(LocalOp op, Call& call, bool global) {
        constexpr auto held = Held::Yes;
        const auto key = call.arg(0);
        if (op == LocalOp::Alloc) {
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
        if (moves && it->second.system_owned && (op == LocalOp::Free || op == LocalOp::ReAlloc)) {
            call.error(5);
            return op == LocalOp::Free ? key : 0;
        }
        if (op == LocalOp::Free) {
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
        if (op == LocalOp::Unlock && !moves) {
            // Fixed blocks are not locked. GlobalUnlock does not look at them.
            if (stale) call.error(invalid_handle);
            if (global) return 1;
            throw Failure{stale || size(held, pointer) == ~Va{} ? invalid_handle : 158u}; // ERROR_NOT_LOCKED
        }
        const auto bytes = moves && !pointer ? 0 : stale ? ~Va{} : size(held, pointer);
        if (bytes == ~Va{}) {
            if (op != LocalOp::Flags) throw Failure{invalid_handle};
            call.error(invalid_handle);
            return 0x8000; // GMEM_INVALID_HANDLE
        }
        if (op == LocalOp::Size) return bytes;
        if (op == LocalOp::Flags) {
            if (!moves) return 0;
            const auto& block = it->second;
            return block.locks | (block.flags & handle_discardable ? discardable : 0) |
                   (block.flags & handle_shared ? shared : 0) | (block.address ? 0 : 0x4000); // GMEM_DISCARDED
        }
        if (op == LocalOp::Lock) {
            if (!moves) return pointer;
            if (!pointer) throw Failure{157}; // ERROR_DISCARDED
            if (it->second.locks < 0xff) ++it->second.locks;
            publish(key, it->second);
            return pointer;
        }
        if (op == LocalOp::Unlock) {
            if (!it->second.locks) throw Failure{158}; // ERROR_NOT_LOCKED
            const auto left = --it->second.locks;
            publish(key, it->second);
            if (left) return 1;
            call.error(0);
            return 0;
        }
        if (op == LocalOp::Handle) {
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

    Va heap_op(VmOp op, Call& call) {
        const auto handle = call.arg(0);
        if ((op == VmOp::HeapFree || op == VmOp::RtlFreeHeap) && !call.arg(2)) return 1; // whatever the heap
        const bool is_process = handle == process_heap;
        Heap* heap_ptr = is_process ? process_heap_ptr : nullptr;
        std::map<Va, Heap>::iterator it;
        if (!is_process) {
            it = heaps.find(handle);
            if (it == heaps.end()) {
                if (op == VmOp::HeapSize || op == VmOp::RtlSizeHeap) return ~Va{};
                throw Failure{invalid_handle};
            }
            heap_ptr = &it->second;
        }
        auto& heap = *heap_ptr;
        if (op == VmOp::HeapDestroy) {
            if (is_process) throw Failure{invalid_handle};
            for (const auto& [start, size] : heap.chunks) {
                memory.unmap(start, size);
                budget.sub(size);
            }
            heaps.erase(it);
            return 1;
        }
        const auto flags = call.arg(1);
        const auto value = call.arg(2);
        // The value that belongs to a block is the handle of a movable one.
        if (op == VmOp::RtlGetUserInfoHeap || op == VmOp::RtlSetUserValueHeap) {
            const auto bytes = is_process ? size(Held::Yes, value) : heap.size(value);
            if (bytes == ~Va{}) throw Failure{invalid_parameter};
            if (op == VmOp::RtlSetUserValueHeap) {
                handles[value] = call.arg(3);
                return 1;
            }
            const auto found = handles.find(value);
            if (call.arg(3)) memory.write<Va>(call.arg(3), found == handles.end() ? 0 : found->second);
            if (call.arg(4)) memory.write<Word>(call.arg(4), found == handles.end() ? 0 : 0x200);
            return 1;
        }
        if (op == VmOp::HeapValidate || op == VmOp::RtlValidateHeap)
            if (movable.contains(value + 8)) return 0; // the entry of a handle
        if (is_process) {
            constexpr auto held = Held::Yes;
            switch (op) {
            case VmOp::HeapAlloc: case VmOp::RtlAllocateHeap: return allocate(held, value, flags & heap_zero);
            case VmOp::HeapReAlloc: case VmOp::RtlReAllocateHeap:
                return resize(held, value, call.arg(3), flags & heap_zero, flags & heap_in_place);
            case VmOp::HeapSize: case VmOp::RtlSizeHeap: return size(held, value);
            case VmOp::HeapValidate: case VmOp::RtlValidateHeap: return !value || size(held, value) != ~Va{};
            default: return release(held, value);
            }
        }
        switch (op) {
        case VmOp::HeapAlloc: case VmOp::RtlAllocateHeap: return heap.allocate(memory, value, flags & heap_zero);
        case VmOp::HeapReAlloc: case VmOp::RtlReAllocateHeap:
            return heap.resize(memory, value, call.arg(3), flags & heap_zero, flags & heap_in_place);
        case VmOp::HeapSize: case VmOp::RtlSizeHeap: return heap.size(value);
        case VmOp::HeapValidate: case VmOp::RtlValidateHeap: return !value || heap.blocks.contains(value);
        default: return heap.release(memory, value);
        }
    }

    Va invoke(VmOp op, Call& call) {
        constexpr auto held = Held::Yes;
        switch (op) {
        case VmOp::VirtualAlloc:
            return virtual_alloc(call.arg(0), call.arg(1), static_cast<Word>(call.arg(2)), static_cast<Word>(call.arg(3)));
        case VmOp::VirtualFree:
            return virtual_free(call.arg(0), call.arg(1), static_cast<Word>(call.arg(2)));
        case VmOp::VirtualProtect:
            return virtual_protect(call.arg(0), call.arg(1), static_cast<Word>(call.arg(2)), call.arg(3));
        case VmOp::VirtualQuery:
            return query(call.arg(0), call.arg(1), call.arg(2));
        case VmOp::VirtualAllocEx:
            if (call.arg(0) != ~Va{}) throw Failure{invalid_handle};
            return virtual_alloc(call.arg(1), call.arg(2), static_cast<Word>(call.arg(3)), static_cast<Word>(call.arg(4)));
        case VmOp::VirtualFreeEx:
            if (call.arg(0) != ~Va{}) throw Failure{invalid_handle};
            return virtual_free(call.arg(1), call.arg(2), static_cast<Word>(call.arg(3)));
        case VmOp::VirtualProtectEx:
            if (call.arg(0) != ~Va{}) throw Failure{invalid_handle};
            return virtual_protect(call.arg(1), call.arg(2), static_cast<Word>(call.arg(3)), call.arg(4));
        case VmOp::VirtualQueryEx:
            if (call.arg(0) != ~Va{}) throw Failure{invalid_handle};
            return query(call.arg(1), call.arg(2), call.arg(3));
        case VmOp::GetLargePageMinimum:
            return 0;
        case VmOp::DiscardVirtualMemory:
            discard(call.arg(0), call.arg(1), DiscardMode::RequireReadWrite);
            return 0;
        case VmOp::FlushInstructionCache:
            if (call.arg(0) != ~Va{}) throw Failure{invalid_handle};
            memory.flush(call.arg(1), call.arg(1) ? call.arg(2) : 0);
            return 1;
        case VmOp::GetProcessHeap:
        case VmOp::GetHeapHandle:
            return process_heap;
        case VmOp::GetProcessHeaps:
            if (call.arg(0) >= heaps.size()) {
                Va out = call.arg(1);
                each_heap([&](Va handle) {
                    memory.write(out, handle);
                    out += 8;
                });
            }
            return heaps.size();
        case VmOp::HeapCreate:
            return create_heap(static_cast<Word>(call.arg(0)), call.arg(1), call.arg(2));
        case VmOp::HeapAlloc:
        case VmOp::HeapReAlloc:
        case VmOp::HeapFree:
        case VmOp::HeapSize:
        case VmOp::HeapDestroy:
        case VmOp::HeapValidate:
        case VmOp::RtlAllocateHeap:
        case VmOp::RtlReAllocateHeap:
        case VmOp::RtlFreeHeap:
        case VmOp::RtlSizeHeap:
        case VmOp::RtlValidateHeap:
        case VmOp::RtlGetUserInfoHeap:
        case VmOp::RtlSetUserValueHeap:
            return heap_op(op, call);
        case VmOp::GlobalAlloc: return local(LocalOp::Alloc, call, true);
        case VmOp::GlobalReAlloc: return local(LocalOp::ReAlloc, call, true);
        case VmOp::GlobalFree: return local(LocalOp::Free, call, true);
        case VmOp::GlobalLock: return local(LocalOp::Lock, call, true);
        case VmOp::GlobalUnlock: return local(LocalOp::Unlock, call, true);
        case VmOp::GlobalSize: return local(LocalOp::Size, call, true);
        case VmOp::GlobalHandle: return local(LocalOp::Handle, call, true);
        case VmOp::GlobalFlags: return local(LocalOp::Flags, call, true);
        case VmOp::LocalAlloc: return local(LocalOp::Alloc, call, false);
        case VmOp::LocalReAlloc: return local(LocalOp::ReAlloc, call, false);
        case VmOp::LocalFree: return local(LocalOp::Free, call, false);
        case VmOp::LocalLock: return local(LocalOp::Lock, call, false);
        case VmOp::LocalUnlock: return local(LocalOp::Unlock, call, false);
        case VmOp::LocalSize: return local(LocalOp::Size, call, false);
        case VmOp::LocalHandle: return local(LocalOp::Handle, call, false);
        case VmOp::LocalFlags: return local(LocalOp::Flags, call, false);
        case VmOp::Malloc:
            return allocate(held, call.arg(0), false);
        case VmOp::AlignedMalloc:
            return allocate(held, call.arg(0), false, call.arg(1));
        case VmOp::AlignedOffsetMalloc:
            return allocate(held, call.arg(0), false, call.arg(1), call.arg(2));
        case VmOp::Msize:
        case VmOp::AlignedMsize:
            return size(held, call.arg(0));
        case VmOp::Free:
        case VmOp::AlignedFree:
            release(held, call.arg(0));
            return 0;
        case VmOp::Calloc: {
            const auto count = call.arg(0), element = call.arg(1);
            if (element && count > ~Va{} / element) return 0;
            return allocate(held, count * element, true);
        }
        case VmOp::Realloc:
        case VmOp::Recalloc:
        case VmOp::Expand:
        case VmOp::AlignedRealloc: {
            const auto pointer = call.arg(0);
            auto bytes = call.arg(1);
            if (op == VmOp::Recalloc) {
                const auto element = call.arg(2);
                if (element && bytes > ~Va{} / element) return 0;
                bytes *= element;
            }
            const auto alignment = op == VmOp::AlignedRealloc ? call.arg(2) : 16;
            if (!pointer) return allocate(held, bytes, op == VmOp::Recalloc, alignment);
            if (!bytes) {
                release(held, pointer);
                return 0;
            }
            return resize(held, pointer, bytes, op == VmOp::Recalloc, op == VmOp::Expand, alignment);
        }
        }
        return 0;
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
    return find_vm_op(name).has_value();
}

std::optional<Va> VirtualMemory::dispatch(string_view name, Call& call) {
    const auto op = find_vm_op(name);
    if (!op) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    Word error;
    try {
        return impl_->invoke(*op, call);
    } catch (Failure e) {
        error = e.error;
    } catch (const MemoryFault&) {
        error = no_access;
    } catch (const std::bad_alloc&) {
        error = no_memory;
    } catch (const std::system_error&) {
        error = no_memory;
    }
    if (*op == VmOp::DiscardVirtualMemory) return error; // DWORD status, no SetLastError.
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
    return free_address(impl_->memory, impl_->reservations, where, size, false);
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
        impl_->last_res = impl_->reservations.end();
        impl_->reservations.erase(it);
        impl_->forget_top(address, address + size);
        return true;
    } catch (Failure) { return false; }
}

void VirtualMemory::restore_placeholder(Va address, Va size, const std::function<void()>& unmap) {
    std::lock_guard lock(impl_->mutex);
    unmap();
    impl_->add_placeholder(address, size);
}

std::optional<VirtualMemory::Quick> VirtualMemory::quick(string_view name) {
    switch (name.size()) {
    case 4: if (name == "free") return Quick::Free; break;
    case 6:
        if (name == "malloc") return Quick::Malloc;
        if (name == "calloc") return Quick::Calloc;
        break;
    case 7: if (name == "realloc") return Quick::Realloc; break;
    case 8: if (name == "HeapFree") return Quick::HeapFree; break;
    case 9: if (name == "HeapAlloc") return Quick::HeapAlloc; break;
    case 11: if (name == "RtlFreeHeap") return Quick::HeapFree; break;
    case 15: if (name == "RtlAllocateHeap") return Quick::HeapAlloc; break;
    default: break;
    }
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
    const auto it = impl_->reservation(address);
    if (it != impl_->reservations.end()) {
        if (!it->second.has_guard()) {
            Va run_end{};
            const auto r = it->second.run_at(address, run_end);
            if (r.state != State::Committed || (r.rights & (Execute | Guard)) != Execute) return false;
        } else if ((impl_->memory.rights(address) & (Execute | Guard)) != Execute) {
            return false;
        }
        return !it->second.target_blocked(address);
    }
    return (impl_->memory.rights(address) & (Execute | Guard)) == Execute;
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
    if (!size || size % page_size || impl_->resources.size() >= 512) return 0;
    const auto base = free_address_plain(impl_->memory, impl_->next_resource, 0x320000000000, size);
    if (!base) return 0;
    impl_->memory.map(base, size, Read | Write);
    try {
        initialize(base);
        impl_->memory.protect(base, size, Read);
        impl_->resources.emplace(base, Impl::ResourceView{size, image});
        // Do not recycle a tagged HMODULE or HRSRC within the process.
        impl_->next_resource = up(base + size, granule);
        return base;
    } catch (...) {
        impl_->memory.unmap(base, size);
        throw;
    }
}

void VirtualMemory::unmap_resource(Va base) {
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->resources.find(base);
    if (found == impl_->resources.end()) return;
    impl_->memory.unmap(base, found->second.size);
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
    std::vector<std::pair<Va, Heap::Block>> sorted_blocks;
    sorted_blocks.reserve(heap.blocks.size());
    for (const auto& entry : heap.blocks) sorted_blocks.push_back(entry);
    std::sort(sorted_blocks.begin(), sorted_blocks.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<HeapItem> items;
    unsigned region = 0;
    for (const auto& [base, size] : heap.chunks) {
        const Va header = base == handle ? heap.header : 0;
        items.push_back({HeapItem::Region, base, header, 0, region, base + header, base + size});
        auto block = std::lower_bound(sorted_blocks.begin(), sorted_blocks.end(), base,
                                      [](const auto& entry, Va key) { return entry.first < key; });
        auto free = heap.free.lower_bound(base);
        for (;;) {
            const bool busy = block != sorted_blocks.end() && block->second.chunk == base;
            const bool open = free != heap.free.end() && free->second.chunk == base;
            if (!busy && !open) break;
            const bool next = busy && (!open || block->first < free->first);
            if (next && handle == process_heap && impl_->small.owns(block->first)) {
                impl_->small.walk(block->first, [&](const SmallHeap::Slot& slot) {
                    if (slot.size) items.push_back({HeapItem::Busy, slot.address, *slot.size, slot.capacity - *slot.size, region});
                    else items.push_back({HeapItem::Free, slot.address, slot.capacity, 0, region});
                });
                ++block;
            } else if (next) {
                items.push_back({HeapItem::Busy, block->first, block->second.size,
                                 block->second.capacity - block->second.size, region});
                ++block;
            } else {
                items.push_back({HeapItem::Free, free->first, free->second.size, 0, region});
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
    impl_->release(Impl::Held::Yes, handle - 8);
    impl_->movable.erase(it);
}

Va VirtualMemory::allocation_size(Va address) const {
    return impl_->size(Impl::Held::No, address);
}

} // namespace transmute::win64
