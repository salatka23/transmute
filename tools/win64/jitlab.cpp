// jitlab.cpp — Local Windows harness for compiling, lowering, analyzing,
// disassembling, and differentially executing src/win64/jit/* ARM64 blocks
// via transmute::ReferenceEngine (src/a64.cpp) vs src/win64/x64/interpret.cpp.

#include "transmute/a64.hpp"
#include "transmute/jit.hpp"
#include "win64/cpu.hpp"
#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/a64.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/chain.hpp"
#include "win64/jit/loop.hpp"
#include "win64/memory.hpp"
#include "win64/x64/x64.hpp"
#include "win64/x64/x87.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// ============================================================================
// Part 1: Minimal Windows Host Shim for win64::Memory, MemoryFault & JitArena
// ============================================================================

// Clang targeting x86_64-pc-windows-msvc emits calls to compiler-rt 128-bit
// division helpers when compiling __int128_t / __uint128_t division/modulo.
extern "C" {

static inline __uint128_t udivmod128(__uint128_t n, __uint128_t d, __uint128_t* rem) noexcept {
    if (d == 0) {
        if (rem) *rem = 0;
        return 0;
    }
    if (n < d) {
        if (rem) *rem = n;
        return 0;
    }
    auto clz128 = [](__uint128_t v) noexcept -> unsigned {
        const std::uint64_t hi = static_cast<std::uint64_t>(v >> 64);
        if (hi) return static_cast<unsigned>(std::countl_zero(hi));
        return 64u + static_cast<unsigned>(std::countl_zero(static_cast<std::uint64_t>(v)));
    };
    const unsigned shift = clz128(d) - clz128(n);
    d <<= shift;
    __uint128_t q = 0;
    for (unsigned i = 0; i <= shift; ++i) {
        q <<= 1;
        if (n >= d) {
            n -= d;
            q |= 1;
        }
        d >>= 1;
    }
    if (rem) *rem = n;
    return q;
}

__uint128_t __udivti3(__uint128_t a, __uint128_t b) noexcept {
    return udivmod128(a, b, nullptr);
}

__uint128_t __umodti3(__uint128_t a, __uint128_t b) noexcept {
    __uint128_t r = 0;
    udivmod128(a, b, &r);
    return r;
}

__int128_t __divti3(__int128_t a, __int128_t b) noexcept {
    const bool neg_a = a < 0;
    const bool neg_b = b < 0;
    const __uint128_t ua = neg_a ? -static_cast<__uint128_t>(a) : static_cast<__uint128_t>(a);
    const __uint128_t ub = neg_b ? -static_cast<__uint128_t>(b) : static_cast<__uint128_t>(b);
    const __uint128_t uq = udivmod128(ua, ub, nullptr);
    return (neg_a != neg_b) ? static_cast<__int128_t>(-uq) : static_cast<__int128_t>(uq);
}

__int128_t __modti3(__int128_t a, __int128_t b) noexcept {
    const bool neg_a = a < 0;
    const bool neg_b = b < 0;
    const __uint128_t ua = neg_a ? -static_cast<__uint128_t>(a) : static_cast<__uint128_t>(a);
    const __uint128_t ub = neg_b ? -static_cast<__uint128_t>(b) : static_cast<__uint128_t>(b);
    __uint128_t ur = 0;
    udivmod128(ua, ub, &ur);
    return neg_a ? static_cast<__int128_t>(-ur) : static_cast<__int128_t>(ur);
}

} // extern "C"

namespace transmute {
std::optional<DecodedBlock> decode_integer_block(std::uint64_t, std::span<const std::uint32_t>) {
    return std::nullopt;
}
} // namespace transmute

namespace {

struct ArenaRecord {
    std::byte* base{};
    std::size_t capacity{};
};

std::mutex& arena_registry_mutex() {
    static std::mutex m;
    return m;
}

std::vector<ArenaRecord>& arena_registry() {
    static std::vector<ArenaRecord> records;
    return records;
}

bool find_arena_for_ptr(const void* ptr, std::byte*& base_out, std::size_t& cap_out, std::size_t& off_out) {
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    std::lock_guard<std::mutex> lock(arena_registry_mutex());
    for (const auto& rec : arena_registry()) {
        const auto start = reinterpret_cast<std::uintptr_t>(rec.base);
        if (addr >= start && addr < start + rec.capacity) {
            base_out = rec.base;
            cap_out = rec.capacity;
            off_out = static_cast<std::size_t>(addr - start);
            return true;
        }
    }
    return false;
}

constexpr std::size_t kFlatBytes = 8u * 1024u * 1024u;     // 8 MiB direct flat backing [0, 8 MiB)
constexpr std::size_t kFlatTablePages = 65536u;          // 64 KiB page table covering [0, 256 MiB)
constexpr std::size_t kFlatPages = kFlatBytes / transmute::win64::page_size;

} // namespace

namespace transmute::win64 {

MemoryFault::MemoryFault(Va addr, unsigned acc, bool g)
    : std::runtime_error([&] {
          std::ostringstream os;
          os << "guest memory fault at 0x" << std::hex << addr << " (access=0x" << acc
             << (g ? ", guard" : "") << ")";
          return os.str();
      }()),
      address(addr),
      access(acc),
      guard(g) {}

JitArena::JitArena(std::size_t capacity)
    : base_(new std::byte[capacity]{}), capacity_(capacity), used_(0) {
    std::lock_guard<std::mutex> lock(arena_registry_mutex());
    arena_registry().push_back({base_, capacity_});
}

JitArena::~JitArena() {
    {
        std::lock_guard<std::mutex> lock(arena_registry_mutex());
        auto& recs = arena_registry();
        recs.erase(std::remove_if(recs.begin(), recs.end(),
                                  [&](const ArenaRecord& r) { return r.base == base_; }),
                   recs.end());
    }
    delete[] base_;
}

// Only for the trampolines. Blocks run at an address inside ReferenceEngine.
const void* JitArena::publish(std::span<const std::uint32_t> words, std::span<const host::GuardFaultSite> faults) {
    if (!faults.empty()) throw std::logic_error("a trampoline with guarded accesses");
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t bytes = words.size() * sizeof(std::uint32_t);
    const std::size_t off = (used_.load(std::memory_order_relaxed) + 15u) & ~std::size_t{15u};
    if (off + bytes > capacity_) throw Exhausted();
    std::memcpy(base_ + off, words.data(), bytes);
    used_.store(off + bytes, std::memory_order_release);
    return base_ + off;
}

void JitArena::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    used_.store(0, std::memory_order_release);
}

struct Memory::Impl {
    struct Page {
        std::byte* data{};
        std::unique_ptr<std::byte[]> owned;
        unsigned rights{};
        MappingOrigin origin{MappingOrigin::Internal};
        Va alloc_base{};
        unsigned alloc_rights{};
        std::uint64_t generation{1};
        std::shared_ptr<MemoryView> view;
        std::size_t view_offset{};
    };

    mutable host::VmMutex mutex;
    std::vector<std::byte> flat_storage;
    std::vector<std::uint8_t> flat_table;
    std::map<Va, Page> pages;
    std::atomic<Va> code_rev{1};
    std::atomic<Va> image_rev{1};
    std::atomic<bool> ordered_mode{false};
    std::uint64_t next_gen{2};

    Impl() : flat_storage(kFlatBytes), flat_table(kFlatTablePages, 0) {}

    bool image_touched{};
    void retag(Page& page) {
        page.generation = next_gen++;
        image_touched |= page.origin == MappingOrigin::Internal;
    }
    void code_changed() {
        if (std::exchange(image_touched, false)) image_rev.fetch_add(1, std::memory_order_release);
        code_rev.fetch_add(1, std::memory_order_release);
    }

    void update_flat_entry(Va page_va, const Page* p) noexcept {
        const Va vpn = page_va >> 12;
        if (vpn >= kFlatPages) return;
        if (!p || (p->rights & Guard) || p->view) {
            flat_table[vpn] = 0;
            return;
        }
        std::uint8_t bits = 0;
        if (p->rights & Read) bits |= fast_read;
        if ((p->rights & Write) && !(p->rights & Execute)) bits |= fast_write;
        if (p->rights & Execute) bits |= fast_exec;
        flat_table[vpn] = bits;
    }

    Page* find_page_locked(Va page_va) {
        auto it = pages.find(page_va);
        return it == pages.end() ? nullptr : &it->second;
    }

    const Page* find_page_locked(Va page_va) const {
        auto it = pages.find(page_va);
        return it == pages.end() ? nullptr : &it->second;
    }

    void check_range_locked(Va address, std::size_t size, unsigned need) const {
        if (size == 0) return;
        if (size > UINT64_MAX - address) throw MemoryFault(address, need);
        Va cur = address;
        const Va end = address + size;
        while (cur < end) {
            const Va pva = cur & ~(page_size - 1);
            const auto* p = find_page_locked(pva);
            if (!p) throw MemoryFault(cur, need);
            if (p->rights & Guard) throw MemoryFault(cur, need, true);
            if ((p->rights & need) != need) throw MemoryFault(cur, need);
            const Va next = pva + page_size;
            cur = next < cur ? end : std::min(next, end);
        }
    }

    void read_locked(Va address, void* dst, std::size_t size, unsigned need) const {
        if (size == 0) return;
        check_range_locked(address, size, need);
        auto* out = static_cast<std::byte*>(dst);
        std::size_t done = 0;
        while (done < size) {
            const Va cur = address + done;
            const Va pva = cur & ~(page_size - 1);
            const std::size_t poff = static_cast<std::size_t>(cur - pva);
            const std::size_t chunk = std::min(size - done, static_cast<std::size_t>(page_size - poff));
            const auto* p = find_page_locked(pva);
            std::memcpy(out + done, p->data + poff, chunk);
            done += chunk;
        }
    }

    void write_locked(Va address, const void* src, std::size_t size) {
        if (size == 0) return;
        check_range_locked(address, size, Write);
        const auto* in = static_cast<const std::byte*>(src);
        std::size_t done = 0;
        bool touched_exec = false;
        while (done < size) {
            const Va cur = address + done;
            const Va pva = cur & ~(page_size - 1);
            const std::size_t poff = static_cast<std::size_t>(cur - pva);
            const std::size_t chunk = std::min(size - done, static_cast<std::size_t>(page_size - poff));
            auto* p = find_page_locked(pva);
            std::memcpy(p->data + poff, in + done, chunk);
            if (p->rights & Execute) {
                retag(*p);
                touched_exec = true;
            }
            done += chunk;
        }
        if (touched_exec) code_changed();
    }
};

Memory::Memory() : impl_(std::make_unique<Impl>()) {}
Memory::~Memory() = default;

void Memory::map(Va base, std::size_t size, unsigned rights, MappingOrigin origin) {
    if ((base & (page_size - 1)) || (size & (page_size - 1)) || size == 0)
        throw std::invalid_argument("unaligned or empty Memory::map");
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    for (Va off = 0; off < size; off += page_size) {
        const Va pva = base + off;
        Impl::Page p{};
        if (pva < kFlatBytes) {
            p.data = impl_->flat_storage.data() + pva;
            std::memset(p.data, 0, page_size);
        } else {
            p.owned = std::make_unique<std::byte[]>(page_size);
            p.data = p.owned.get();
        }
        p.rights = rights;
        p.origin = origin;
        p.alloc_base = base;
        p.alloc_rights = rights;
        impl_->retag(p);
        auto [it, inserted] = impl_->pages.insert_or_assign(pva, std::move(p));
        impl_->update_flat_entry(pva, &it->second);
    }
    if (rights & Execute) impl_->code_changed();
}

void Memory::map_view(Va base, unsigned rights, std::shared_ptr<MemoryView> view) {
    if (!view || (base & (page_size - 1))) throw std::invalid_argument("invalid Memory::map_view");
    const auto span = view->bytes();
    const std::size_t size = (span.size() + page_size - 1) & ~(page_size - 1);
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    for (std::size_t off = 0; off < size; off += page_size) {
        const Va pva = base + off;
        Impl::Page p{};
        p.data = span.data() + off;
        p.rights = rights;
        p.origin = MappingOrigin::MappedView;
        p.alloc_base = base;
        p.alloc_rights = rights;
        impl_->retag(p);
        p.view = view;
        p.view_offset = off;
        auto [it, _] = impl_->pages.insert_or_assign(pva, std::move(p));
        impl_->update_flat_entry(pva, &it->second);
    }
    if (rights & Execute) impl_->code_changed();
}

void Memory::unmap(Va base, std::size_t size) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    bool touched_exec = false;
    for (Va off = 0; off < size; off += page_size) {
        const Va pva = base + off;
        auto it = impl_->pages.find(pva);
        if (it != impl_->pages.end()) {
            if (it->second.rights & Execute) touched_exec = true;
            impl_->retag(it->second);
            impl_->pages.erase(it);
        }
        impl_->update_flat_entry(pva, nullptr);
    }
    if (touched_exec) impl_->code_changed();
}

unsigned Memory::protect(Va base, std::size_t size, unsigned rights) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    unsigned old = 0;
    bool first = true;
    bool touched_exec = false;
    for (Va off = 0; off < size; off += page_size) {
        const Va pva = base + off;
        auto* p = impl_->find_page_locked(pva);
        if (!p) throw MemoryFault(pva, None);
        if (first) {
            old = p->rights;
            first = false;
        }
        if ((p->rights & Execute) || (rights & Execute)) touched_exec = true;
        p->rights = rights;
        impl_->retag(*p);
        impl_->update_flat_entry(pva, p);
    }
    if (touched_exec) impl_->code_changed();
    return old;
}

void Memory::discard(Va base, std::size_t size, DiscardMode mode) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    for (Va off = 0; off < size; off += page_size) {
        const Va pva = base + off;
        auto* p = impl_->find_page_locked(pva);
        if (!p) continue;
        std::memset(p->data, 0, page_size);
        if (mode == DiscardMode::Decommit) p->rights = None;
        impl_->retag(*p);
        impl_->update_flat_entry(pva, p);
    }
    impl_->code_changed();
}

bool Memory::mapped(Va address) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    return impl_->find_page_locked(address & ~(page_size - 1)) != nullptr;
}

unsigned Memory::rights(Va address) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    const auto* p = impl_->find_page_locked(address & ~(page_size - 1));
    return p ? p->rights : None;
}

MemoryRegion Memory::region(Va address) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    const Va pva = address & ~(page_size - 1);
    const auto* p = impl_->find_page_locked(pva);
    if (!p) return {pva, pva + page_size, 0, None, MappingOrigin::Internal, None};
    Va start = pva;
    while (start >= page_size) {
        const auto* prev = impl_->find_page_locked(start - page_size);
        if (!prev || prev->alloc_base != p->alloc_base || prev->rights != p->rights) break;
        start -= page_size;
    }
    Va end = pva + page_size;
    while (true) {
        const auto* next = impl_->find_page_locked(end);
        if (!next || next->alloc_base != p->alloc_base || next->rights != p->rights) break;
        end += page_size;
    }
    return {start, end, p->alloc_base, p->rights, p->origin, p->alloc_rights};
}

void Memory::read(Va address, void* dst, std::size_t size) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    impl_->read_locked(address, dst, size, Read);
}

void Memory::read_for_update(Va address, void* dst, std::size_t size) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    impl_->read_locked(address, dst, size, Read | Write);
}

void Memory::fetch(Va address, void* dst, std::size_t size) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    impl_->read_locked(address, dst, size, Execute);
}

void Memory::write(Va address, const void* src, std::size_t size) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    impl_->write_locked(address, src, size);
}

void Memory::check_write(Va address, std::size_t size) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    impl_->check_range_locked(address, size, Write);
}

void Memory::write_masked(Va address, const void* src, unsigned lane_bytes, unsigned mask) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    const auto* bytes = static_cast<const std::byte*>(src);
    for (unsigned lane = 0; mask >> lane; ++lane) {
        if ((mask >> lane) & 1u) {
            impl_->check_range_locked(address + lane * lane_bytes, lane_bytes, Write);
        }
    }
    for (unsigned lane = 0; mask >> lane; ++lane) {
        if ((mask >> lane) & 1u) {
            impl_->write_locked(address + lane * lane_bytes, bytes + lane * lane_bytes, lane_bytes);
        }
    }
}

void Memory::write_segments(Va base, std::span<const std::uint8_t> src, std::span<const Slice> ranges) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    for (const auto& r : ranges) impl_->check_range_locked(base + r.offset, r.size, Write);
    for (const auto& r : ranges) {
        if (r.size == 8 && r.write_mask != UINT64_MAX) {
            std::uint64_t cur{}, next{};
            impl_->read_locked(base + r.offset, &cur, 8, Read | Write);
            std::memcpy(&next, src.data() + r.offset, 8);
            const std::uint64_t merged = (cur & ~r.write_mask) | (next & r.write_mask);
            impl_->write_locked(base + r.offset, &merged, 8);
        } else {
            impl_->write_locked(base + r.offset, src.data() + r.offset, r.size);
        }
    }
}

void Memory::read_segments(Va base, std::span<std::uint8_t> dst, std::span<const Slice> ranges) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    for (const auto& r : ranges) impl_->check_range_locked(base + r.offset, r.size, Read);
    for (const auto& r : ranges) impl_->read_locked(base + r.offset, dst.data() + r.offset, r.size, Read);
}

std::uint64_t Memory::atomic_update(Va address, std::size_t bytes,
                                    const std::function<std::uint64_t(std::uint64_t)>& transform) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    std::uint64_t cur = 0;
    impl_->read_locked(address, &cur, bytes, Read | Write);
    const std::uint64_t next = transform(cur);
    impl_->write_locked(address, &next, bytes);
    return cur;
}

Memory::Pair Memory::compare_exchange_pair(Va address, unsigned bytes, Pair expected, Pair replacement) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    Pair cur{};
    impl_->read_locked(address, cur.data(), bytes, Read | Write);
    const bool eq = (bytes == 8) ? (cur[0] == expected[0]) : (cur == expected);
    const Pair to_write = eq ? replacement : cur;
    impl_->write_locked(address, to_write.data(), bytes);
    return cur;
}

void Memory::flush_line(Va address) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    impl_->check_range_locked(address, 1, Read);
    if (auto* p = impl_->find_page_locked(address & ~(page_size - 1))) {
        impl_->retag(*p);
        impl_->code_changed();
    }
}

CodePage Memory::code_page(Va address) const {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    const auto* p = impl_->find_page_locked(address & ~(page_size - 1));
    if (!p) return {};
    return {p->generation, p->origin};
}

const std::atomic<Va>& Memory::code_revision() const noexcept { return impl_->code_rev; }
const std::atomic<Va>* Memory::image_revision() const noexcept { return &impl_->image_rev; }

void Memory::order_accesses() {
    if (!impl_->ordered_mode.exchange(true, std::memory_order_acq_rel)) {
        impl_->code_changed();
    }
}

bool Memory::ordered() const noexcept { return impl_->ordered_mode.load(std::memory_order_acquire); }

void Memory::flush(Va base, std::size_t size) {
    std::lock_guard<host::VmMutex> lock(impl_->mutex);
    for (Va off = 0; off < size; off += page_size) {
        if (auto* p = impl_->find_page_locked((base + off) & ~(page_size - 1))) {
            impl_->retag(*p);
        }
    }
    impl_->code_changed();
}

Memory::Batch::Batch(Memory& memory) : memory_(memory), lock_(memory.impl_->mutex, std::defer_lock) {}

void Memory::Batch::read(Va address, void* dst, std::size_t size, bool update) {
    if (!lock_) lock_.lock();
    memory_.impl_->read_locked(address, dst, size, update ? (Read | Write) : Read);
}

void Memory::Batch::write(Va address, const void* src, std::size_t size) {
    if (!lock_) lock_.lock();
    memory_.impl_->write_locked(address, src, size);
}

std::byte* Memory::Batch::read_page(Va address, void* dst, std::size_t size, bool update) {
    read(address, dst, size, update);
    const Va pva = address & ~(page_size - 1);
    if (update || size > 16 || (address - pva) + size > page_size) return nullptr;
    auto* p = memory_.impl_->find_page_locked(pva);
    if (!p || p->view || (p->rights & (Guard | WriteWatch))) return nullptr;
    return p->data;
}

std::byte* Memory::Batch::write_page(Va address, const void* src, std::size_t size) {
    write(address, src, size);
    const Va pva = address & ~(page_size - 1);
    if (size > 16 || (address - pva) + size > page_size) return nullptr;
    auto* p = memory_.impl_->find_page_locked(pva);
    if (!p || p->view || (p->rights & (Guard | Execute | WriteWatch))) return nullptr;
    return p->data;
}

Memory::ReadWindow Memory::try_read_window(Va base, std::size_t size) const {
    std::unique_lock<host::VmMutex> guard(impl_->mutex);
    if (size == 0 || (base & (page_size - 1)) + size > page_size) return {};
    const auto* p = impl_->find_page_locked(base & ~(page_size - 1));
    if (!p || (p->rights & Guard) || !(p->rights & Read)) return {};
    const std::size_t off = static_cast<std::size_t>(base & (page_size - 1));
    return {std::move(guard), std::span<const std::byte>(p->data + off, size)};
}

Memory::CallSlot Memory::try_call_slot(Va address, Va code, Va generation) {
    std::unique_lock<host::VmMutex> guard(impl_->mutex);
    if ((address & (page_size - 1)) > page_size - 8) return {};
    const auto* cp = impl_->find_page_locked(code & ~(page_size - 1));
    if (!cp || cp->generation != generation) return {};
    auto* p = impl_->find_page_locked(address & ~(page_size - 1));
    if (!p || p->view || (p->rights & (Guard | Execute)) || (p->rights & (Read | Write)) != (Read | Write))
        return {};
    return {std::move(guard), p->data + (address & (page_size - 1))};
}

FlatView Memory::flat() const {
    return {impl_->flat_storage.data(), impl_->flat_table.data()};
}

FlatView Memory::checked() {
    static const std::vector<std::uint8_t> zeros(kFlatTablePages, 0);
    return {nullptr, zeros.data()};
}

} // namespace transmute::win64

// ============================================================================
// Part 2: Corpus, ARM64 Static Metrics, Relocation-Normalized Hash & Disasm
// ============================================================================

namespace {

using namespace transmute::win64;

constexpr Va kGuestCodeBase = 0x00100000ULL;
constexpr Va kGuestTarget1 = 0x00101000ULL;
constexpr Va kGuestTarget2 = 0x00102000ULL;
constexpr Va kGuestTarget3 = 0x00103000ULL;
constexpr Va kGuestStackBase = 0x00200000ULL;
constexpr std::size_t kGuestStackSize = 0x4000u;
constexpr Va kGuestInitialRsp = 0x00202000ULL;
constexpr Va kGuestDataBase = 0x00300000ULL;
constexpr std::size_t kGuestDataSize = 0x4000u;
constexpr Va kGuestSrcPtr = 0x00300000ULL;
constexpr Va kGuestDstPtr = 0x00301000ULL;
constexpr Va kGuestAuxPtr = 0x00302000ULL;

struct CorpusCase {
    std::string name;
    std::string category;
    std::string description;
    std::vector<std::uint8_t> bytes;
    Va budget{64};
    bool is_loop{false};
    std::function<void(Cpu&, Memory&)> setup{};
    // It may fault, as x64 does, and then has to leave the same state.
    bool may_fault{false};
};

struct HelperCounts {
    std::uint32_t vector_io{};
    std::uint32_t commit_fp{};
    std::uint32_t slow_mem{};
    std::uint32_t other{};
    std::uint32_t plain{}; // of vector_io and slow_mem, for memory that generated code can access

    std::uint32_t total() const noexcept { return vector_io + commit_fp + slow_mem + other; }
};

struct StaticMetrics {
    std::size_t guest_bytes{};
    std::size_t guest_insns{};
    std::size_t hot_words{};
    std::size_t cold_words{};
    std::size_t total_words{};
    std::size_t linked_hot_words{};
    std::size_t linked_cold_words{};
    std::size_t linked_total_words{};
    bool lowered_as_loop{};
    HelperCounts helpers{};
    std::uint64_t code_hash{};
};

enum class ExecStatus { Skipped, Pass, Mismatch, UnsupportedA64, RuntimeError };

struct DiffResult {
    ExecStatus status{ExecStatus::Skipped};
    std::uint64_t jit_retired{};
    std::uint64_t blocks_entered{};
    std::uint64_t a64_steps{};
    std::uint64_t guard_faults{};
    HelperCounts dyn_helpers{};
    std::string detail;
};

struct ModeReport {
    bool ordered{};
    StaticMetrics metrics{};
    DiffResult diff{};
    DiffResult linked_diff{};
    std::vector<std::uint32_t> words;
    std::vector<std::uint32_t> linked_words;
};

struct BlockReport {
    std::string name;
    std::string category;
    std::string description;
    std::vector<Decoded> decoded;
    std::vector<std::uint8_t> raw_bytes;
    std::vector<ModeReport> modes;
};

const char* op_name(Op op) {
    switch (op) {
    case Op::Nop: return "NOP";
    case Op::Mov: return "MOV";
    case Op::Movzx: return "MOVZX";
    case Op::Movsx: return "MOVSX";
    case Op::Lea: return "LEA";
    case Op::Xchg: return "XCHG";
    case Op::Add: return "ADD";
    case Op::Adc: return "ADC";
    case Op::Sub: return "SUB";
    case Op::Sbb: return "SBB";
    case Op::Cmp: return "CMP";
    case Op::Test: return "TEST";
    case Op::And: return "AND";
    case Op::Or: return "OR";
    case Op::Xor: return "XOR";
    case Op::Not: return "NOT";
    case Op::Neg: return "NEG";
    case Op::Inc: return "INC";
    case Op::Dec: return "DEC";
    case Op::Imul: return "IMUL";
    case Op::Mul: return "MUL";
    case Op::Div: return "DIV";
    case Op::Idiv: return "IDIV";
    case Op::Shl: return "SHL";
    case Op::Shr: return "SHR";
    case Op::Sar: return "SAR";
    case Op::Rol: return "ROL";
    case Op::Ror: return "ROR";
    case Op::Push: return "PUSH";
    case Op::Pop: return "POP";
    case Op::Call: return "CALL";
    case Op::Ret: return "RET";
    case Op::Jmp: return "JMP";
    case Op::Jcc: return "JCC";
    case Op::Setcc: return "SETCC";
    case Op::Cmov: return "CMOV";
    case Op::Leave: return "LEAVE";
    case Op::Pushf: return "PUSHF";
    case Op::Popf: return "POPF";
    case Op::Simd: return "SIMD";
    case Op::X87: return "X87";
    default: return "OP";
    }
}

const char* status_name(ExecStatus s) {
    switch (s) {
    case ExecStatus::Skipped: return "SKIP";
    case ExecStatus::Pass: return "PASS";
    case ExecStatus::Mismatch: return "FAIL";
    case ExecStatus::UnsupportedA64: return "UNSUP_A64";
    case ExecStatus::RuntimeError: return "ERR";
    }
    return "?";
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                out += buf;
            } else {
                out += c;
            }
            break;
        }
    }
    return out;
}

std::string hex64(std::uint64_t v) {
    std::ostringstream os;
    os << std::hex << std::setw(16) << std::setfill('0') << v;
    return os.str();
}

std::vector<std::uint8_t> parse_hex_bytes(std::string_view input) {
    std::vector<std::uint8_t> out;
    int hi = -1;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (std::isspace(static_cast<unsigned char>(c)) || c == ',' || c == '_' || c == '-') continue;
        if (c == '0' && i + 1 < input.size() && (input[i + 1] == 'x' || input[i + 1] == 'X')) {
            ++i;
            continue;
        }
        int v = -1;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else throw std::runtime_error(std::string("invalid hex character: ") + c);
        if (hi < 0) hi = v;
        else {
            out.push_back(static_cast<std::uint8_t>((hi << 4) | v));
            hi = -1;
        }
    }
    if (hi >= 0) throw std::runtime_error("odd number of hex digits in --hex input");
    if (out.empty()) throw std::runtime_error("empty --hex input");
    return out;
}

std::pair<std::size_t, std::size_t> split_hot_cold(std::span<const std::uint32_t> words) {
    if (words.empty()) return {0, 0};
    constexpr std::uint32_t kRet = 0xd65f03c0u;
    if ((words[0] & 0xffff0000u) == jit::chain_meta_magic) {
        // Linked block: word 0 is metadata, not an emitted ARM64 instruction.
        // The budget TBNZ precedes the block increment. A long block
        // materializes its charge before the SUB.
        std::size_t spent = 1 + jit::guard_words + 1;
        constexpr auto test = 0xb6f80000u | jit::regs::budget; // TBZ or TBNZ x28,#63
        if ((words[spent] & 0xfef8001fu) != test) ++spent;
        if ((words[spent] & 0xfef8001fu) != test) throw std::logic_error("linked budget branch");
        const bool far = !(words[spent] & (1u << 24)); // TBZ over an unconditional branch
        if (far) ++spent;
        const auto distance = far ? words[spent] & 0x03ffffffu : (words[spent] >> 5) & 0x3fffu;
        const std::size_t hot = spent + distance - 1;
        return {hot, words.size() - 1 - hot};
    }
    // Both standalone emitters put all out-of-line paths after the RET.
    for (std::size_t i = 0; i < words.size(); ++i)
        if (words[i] == kRet) return {i + 1, words.size() - (i + 1)};
    return {words.size(), 0};
}

HelperCounts count_helpers(std::span<const std::uint32_t> words) {
    HelperCounts h{};
    // The offset of the last `ldr xN, [xM, #offset]` among the words before one.
    const auto loaded = [&](std::size_t before, unsigned n, unsigned m, unsigned distance) -> std::size_t {
        for (std::size_t back = 1; back <= distance && before >= back; ++back) {
            const std::uint32_t w = words[before - back];
            if ((w & 0xffc003ffu) == (0xf9400000u | (m << 5) | n)) return ((w >> 10) & 0xfffu) * 8u;
        }
        return SIZE_MAX;
    };

    for (std::size_t i = 1; i < words.size(); ++i) {
        const unsigned n = (words[i] >> 5) & 31u;
        if ((words[i] & 0xfffffc1fu) != 0xd63f0000u) continue; // BLR
        // A transfer run caches the scalar entry or its table in x10.
        if (n == 10 || (n == 16 && loaded(i,16,10,1) < offsetof(jit::AccessStubs, vector))) {
            ++h.slow_mem;
            continue;
        }
        if (n < 16 || n > 17) continue;
        // These three do not call C++ unless the memory is special.
        if (i > 1 && loaded(i - 1, n, 20, 1) == offsetof(jit::Frame, access)) {
            const auto stub = loaded(i, n, n, 1);
            if (stub < offsetof(jit::AccessStubs, vector)) ++h.slow_mem;
            else if (stub == offsetof(jit::AccessStubs, vector)) ++h.vector_io;
        } else if (loaded(i, 16, 20, 4) == offsetof(jit::Frame, fp_status)) ++h.commit_fp;
        else ++h.other;
    }
    return h;
}

// Deterministic relocation-normalized FNV-1a 64-bit hash over emitted A64 words.
// Any MOVZ/MOVK sequence or literal materializing a guest code VA inside [code_base, code_base + 0x10000)
// is canonicalized to a base-relative offset so relocating a block keeps the same hash.
std::uint64_t hash_normalized_a64(std::span<const std::uint32_t> words, Va code_base) {
    constexpr std::uint64_t kOffsetBasis = 14695981039346656037ULL;
    constexpr std::uint64_t kPrime = 1099511628211ULL;
    std::uint64_t h = kOffsetBasis;
    auto mix = [&](std::uint64_t v) {
        for (int b = 0; b < 8; ++b) {
            h ^= (v >> (b * 8)) & 0xffu;
            h *= kPrime;
        }
    };
    auto mix32 = [&](std::uint32_t w) {
        for (int b = 0; b < 4; ++b) {
            h ^= (w >> (b * 8)) & 0xffu;
            h *= kPrime;
        }
    };

    std::size_t i = 0;
    if (!words.empty() && (words[0] & 0xffff0000u) == jit::chain_meta_magic) {
        mix32(words[0]);
        i = 1;
    }
    std::vector<std::uint8_t> literals(words.size());
    while (i < words.size()) {
        const std::uint32_t w = words[i];
        if (literals[i]) {
            const auto pc = w | (literals[i] == 2 ? Va{words[i + 1]} << 32 : 0);
            mix(pc - code_base);
            i += literals[i];
            continue;
        }
        if ((w & 0xbf000000u) == 0x18000000u) { // LDR W/X, forward literal
            const auto at = i + ((w >> 5) & 0x7ffffu);
            const unsigned width = (w & 0x40000000u) ? 2 : 1;
            if (at > i && at + width <= words.size()) {
                const auto pc = words[at] | (width == 2 ? Va{words[at + 1]} << 32 : 0);
                if (pc >= code_base && pc < code_base + 0x10000ULL) literals[at] = width;
            }
        }
        // Check for MOVZ Xd, #imm16, LSL #(hw*16): 0xd2800000 (mask 0xff800000)
        if ((w & 0xff800000u) == 0xd2800000u) {
            const std::uint32_t rd = w & 31u;
            const std::uint32_t hw = (w >> 21) & 3u;
            std::uint64_t imm = static_cast<std::uint64_t>((w >> 5) & 0xffffu) << (hw * 16u);
            std::size_t j = i + 1;
            while (j < words.size()) {
                const std::uint32_t kw = words[j];
                // MOVK Xd, #imm16, LSL #(hw*16): 0xf2800000 (mask 0xff800000)
                if ((kw & 0xff800000u) == 0xf2800000u && (kw & 31u) == rd) {
                    const std::uint32_t khw = (kw >> 21) & 3u;
                    const std::uint64_t kimm = static_cast<std::uint64_t>((kw >> 5) & 0xffffu) << (khw * 16u);
                    imm = (imm & ~(0xffffULL << (khw * 16u))) | kimm;
                    ++j;
                } else {
                    break;
                }
            }
            if (imm >= code_base && imm < code_base + 0x10000ULL) {
                // Canonical relocation token: tag + rd + (imm - code_base)
                mix(0x52454c4f43000000ULL | rd);
                mix(imm - code_base);
                i = j;
                continue;
            }
        }
        mix32(w);
        ++i;
    }
    return h;
}

std::vector<Decoded> decode_block_bytes(Memory& mem, Va start_rip, std::span<const std::uint8_t> bytes) {
    mem.write(start_rip, bytes.data(), bytes.size());
    std::vector<Decoded> out;
    Va rip = start_rip;
    const Va end = start_rip + bytes.size();
    while (rip < end) {
        Decoded d = decode(mem, rip);
        if (d.next <= rip || d.next > end) {
            throw std::runtime_error("decoded instruction crosses end of block byte stream");
        }
        if (!jit::supported(d)) {
            std::ostringstream os;
            os << "instruction at 0x" << std::hex << rip << " (op=" << op_name(d.op)
               << ") is not supported by win64::jit";
            throw std::runtime_error(os.str());
        }
        out.push_back(d);
        rip = d.next;
    }
    return out;
}

void init_baseline_state(Cpu& cpu, Memory& mem) {
    cpu = Cpu{};
    cpu.rip = kGuestCodeBase;
    cpu.rflags = 0x202; // IF | reserved bit 1
    cpu.mxcsr = 0x1f80;
    cpu.gpr[Rax] = 0x0123456789abcdefULL;
    cpu.gpr[Rcx] = 0x0000000000000003ULL;
    cpu.gpr[Rdx] = 0x0000000010203040ULL;
    cpu.gpr[Rbx] = kGuestAuxPtr;
    cpu.gpr[Rsp] = kGuestInitialRsp;
    cpu.gpr[Rbp] = kGuestInitialRsp + 0x100;
    cpu.gpr[Rsi] = kGuestSrcPtr;
    cpu.gpr[Rdi] = kGuestDstPtr;
    cpu.gpr[R8]  = 0x0000000000000055ULL;
    cpu.gpr[R9]  = 0x00000000000000aaULL;
    cpu.gpr[R10] = 0x1122334455667788ULL;
    cpu.gpr[R11] = 0xfedcba9876543210ULL;
    cpu.gpr[R12] = 0x0000000000001000ULL;
    cpu.gpr[R13] = 0x0000000000002000ULL;
    cpu.gpr[R14] = 0x0000000000003000ULL;
    cpu.gpr[R15] = 0x0000000000004000ULL;

    // Populate XMM0..7 and YMM_HI0..7 with clean finite floats/doubles & test byte patterns.
    auto set_f32x4 = [](std::uint8_t dst[16], float a, float b, float c, float d) {
        const float vals[4]{a, b, c, d};
        std::memcpy(dst, vals, 16);
    };
    auto set_f64x2 = [](std::uint8_t dst[16], double a, double b) {
        const double vals[2]{a, b};
        std::memcpy(dst, vals, 16);
    };
    set_f32x4(cpu.xmm[0], 1.5f, -2.25f, 3.75f, 4.125f);
    set_f32x4(cpu.ymm_hi[0], 5.5f, -6.25f, 7.75f, 8.125f);
    set_f32x4(cpu.xmm[1], 2.0f, 3.0f, -1.5f, 0.5f);
    set_f32x4(cpu.ymm_hi[1], -0.5f, 1.25f, 2.5f, -3.5f);
    set_f64x2(cpu.xmm[2], 3.25, -4.5);
    set_f64x2(cpu.ymm_hi[2], 1.75, 2.25);
    set_f64x2(cpu.xmm[3], -2.5, 6.0);
    set_f64x2(cpu.ymm_hi[3], 4.0, -1.25);
    set_f64x2(cpu.xmm[4], -10.0, 1.0);
    set_f64x2(cpu.ymm_hi[4], 0.5, -0.5);

    // Map guest code (RWX during setup, then protected RX), target pages, stack (RW), data (RW).
    mem.map(kGuestCodeBase, 0x4000, Read | Write | Execute);
    mem.map(kGuestStackBase, kGuestStackSize, Read | Write);
    mem.map(kGuestDataBase, kGuestDataSize, Read | Write);

    // Deterministic non-zero data pattern in [kGuestSrcPtr, kGuestSrcPtr + 0x1000)
    std::array<std::uint8_t, 256> src_bytes{};
    for (std::size_t i = 0; i < src_bytes.size(); ++i) {
        src_bytes[i] = static_cast<std::uint8_t>((i * 37u + 13u) & 0xffu);
    }
    mem.write(kGuestSrcPtr, src_bytes.data(), src_bytes.size());

    // Pre-populate destination page with distinct pattern so partial overwrites are verified
    std::array<std::uint8_t, 256> dst_bytes{};
    for (std::size_t i = 0; i < dst_bytes.size(); ++i) {
        dst_bytes[i] = static_cast<std::uint8_t>((0xa5u ^ (i * 17u)) & 0xffu);
    }
    mem.write(kGuestDstPtr, dst_bytes.data(), dst_bytes.size());

    // Place canonical jump/call targets in [rdi + rcx*8], [rdi + 0x18], and stack return slots.
    const Va t1 = kGuestTarget1;
    const Va t2 = kGuestTarget2;
    const Va t3 = kGuestTarget3;
    mem.write(kGuestDstPtr + 3 * 8, &t2, 8);
    mem.write(kGuestDstPtr + 0x18, &t3, 8);
    const Va saved_rbx = 0x0000cafe0000babeULL;
    mem.write(kGuestInitialRsp + 0x20, &saved_rbx, 8);
    mem.write(kGuestInitialRsp + 0x28, &t1, 8);
}

// ============================================================================
// Part 3: Differential Execution via transmute::ReferenceEngine
// ============================================================================

struct alignas(4096) PageAlignedCpu {
    Cpu cpu{};
    std::byte pad[4096 - (sizeof(Cpu) % 4096)]{};
};

// Everything that x20 can reach, for both kinds of code.
struct alignas(4096) PageAlignedFrame {
    jit::NativeFrame native{};
    jit::ArenaStubs stubs{};
    jit::AccessStubs access{};
    Va revision{1};
    std::array<Va, 2> direct_revisions{0, 1};
};
static_assert(sizeof(PageAlignedFrame) == 4096);

struct alignas(4096) PageAlignedX87Table {
    std::array<std::uint64_t, x87::count> entries{};
    std::byte pad[4096 - ((sizeof(std::uint64_t) * x87::count) % 4096)]{};
};

std::string compare_state(const Cpu& ref, const Cpu& got, const Memory& mem_ref, const Memory& mem_jit) {
    static constexpr const char* kGprNames[16] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"
    };
    std::ostringstream diff;
    for (unsigned i = 0; i < 16; ++i) {
        if (ref.gpr[i] != got.gpr[i]) {
            diff << kGprNames[i] << " ref=0x" << std::hex << ref.gpr[i] << " jit=0x" << got.gpr[i];
            return diff.str();
        }
    }
    if (ref.rip != got.rip) {
        diff << "rip ref=0x" << std::hex << ref.rip << " jit=0x" << got.rip;
        return diff.str();
    }
    if (ref.rflags != got.rflags) {
        diff << "rflags ref=0x" << std::hex << ref.rflags << " jit=0x" << got.rflags;
        return diff.str();
    }
    if (ref.mxcsr != got.mxcsr) {
        diff << "mxcsr ref=0x" << std::hex << ref.mxcsr << " jit=0x" << got.mxcsr;
        return diff.str();
    }
    for (unsigned i = 0; i < 16; ++i) {
        if (std::memcmp(ref.xmm[i], got.xmm[i], 16) != 0) {
            std::uint64_t rl{}, rh{}, gl{}, gh{};
            std::memcpy(&rl, ref.xmm[i], 8);
            std::memcpy(&rh, ref.xmm[i] + 8, 8);
            std::memcpy(&gl, got.xmm[i], 8);
            std::memcpy(&gh, got.xmm[i] + 8, 8);
            diff << "xmm" << std::dec << i << " ref=" << hex64(rh) << "_" << hex64(rl)
                 << " jit=" << hex64(gh) << "_" << hex64(gl);
            return diff.str();
        }
        if (std::memcmp(ref.ymm_hi[i], got.ymm_hi[i], 16) != 0) {
            std::uint64_t rl{}, rh{}, gl{}, gh{};
            std::memcpy(&rl, ref.ymm_hi[i], 8);
            std::memcpy(&rh, ref.ymm_hi[i] + 8, 8);
            std::memcpy(&gl, got.ymm_hi[i], 8);
            std::memcpy(&gh, got.ymm_hi[i] + 8, 8);
            diff << "ymm_hi" << std::dec << i << " ref=" << hex64(rh) << "_" << hex64(rl)
                 << " jit=" << hex64(gh) << "_" << hex64(gl);
            return diff.str();
        }
    }

    auto cmp_region = [&](Va base, std::size_t size, const char* label) -> std::string {
        std::vector<std::uint8_t> a(size), b(size);
        mem_ref.read(base, a.data(), size);
        mem_jit.read(base, b.data(), size);
        for (std::size_t i = 0; i < size; ++i) {
            if (a[i] != b[i]) {
                std::ostringstream os;
                os << label << "[0x" << std::hex << (base + i) << "] ref=0x"
                   << static_cast<unsigned>(a[i]) << " jit=0x" << static_cast<unsigned>(b[i]);
                return os.str();
            }
        }
        return {};
    };
    if (auto m = cmp_region(kGuestStackBase, kGuestStackSize, "stack"); !m.empty()) return m;
    if (auto m = cmp_region(kGuestDataBase, kGuestDataSize, "data"); !m.empty()) return m;
    return {};
}

std::string describe_fault(const std::exception_ptr& error) {
    if (!error) return "none";
    std::ostringstream os;
    os << std::hex;
    try {
        std::rethrow_exception(error);
    } catch (const CpuFault& e) {
        os << "0x" << e.code << " at 0x" << e.address;
    } catch (const MemoryFault& e) {
        os << "memory 0x" << e.address << " access " << e.access << (e.guard ? " guard" : "");
    } catch (const std::exception& e) {
        os << e.what();
    }
    return os.str();
}

// Linked words run under the native dispatcher. Their exits back to the start of
// the block are patched, once with and once without the guard. Other exits
// miss in an empty table unless the test installs a link or a service.
enum class Entered { Standalone, Linked, Guarded, StaleSelf };

// The alias at jit::guard_window for code lowered with jit::Guard::On. Open, it
// allows every access of the corpus. Closed, all of them fault and continue
// where the host would send them.
enum class Alias { None, Open, Closed };
enum class DispatchProbe { Empty, First, Second, Service, Resume, Cached, StaleCache, Pinned, Residency };

DiffResult run_differential(const CorpusCase& tc, std::span<const std::uint32_t> all_words,
                            bool force_checked, Entered entered = Entered::Standalone,
                            Alias alias = Alias::None, Va hop_limit = 1024, bool patch = true,
                            DispatchProbe probe = DispatchProbe::Empty,
                            std::span<const std::uint32_t> continuation = {}, Va continuation_pc = 0) {
    DiffResult res{};
    const bool linked = entered != Entered::Standalone;
    std::vector<std::uint32_t> words(all_words.begin(), all_words.end());
    std::vector<host::GuardFaultSite> fault_sites;
    if (linked) {
        const auto block = jit::linked_block(all_words);
        fault_sites = block.faults;
        words.assign(block.code.begin(), block.code.end());
        const auto next = (words.size() + jit::guard_words) * 4;
        if (!continuation.empty()) {
            const auto tail = jit::linked_block(continuation);
            if (!tail.faults.empty()) throw std::logic_error("guarded test continuation");
            words.insert(words.end(),tail.code.begin(),tail.code.end());
        }
        words[jit::guard_index_word] |= 1u << 5; // direct_revisions[1]
        for (const auto& exit : block.exits) {
            if (!patch) continue;
            std::size_t to = entered == Entered::Linked ? jit::guard_words * 4 : 0;
            if (!continuation.empty() && exit.target == continuation_pc) to = next;
            else if (exit.target != kGuestCodeBase) continue;
            const auto branch = [&](std::size_t at, std::uint32_t op, std::uint32_t mask, unsigned shift) {
                const auto distance = (static_cast<std::int64_t>(to) - static_cast<std::int64_t>(at)) / 4;
                words[at / 4] = op | ((static_cast<std::uint32_t>(distance) & mask) << shift);
            };
            if (exit.conditional) branch(exit.offset, 0x54000000u | (words[exit.offset / 4] & 15u), 0x7ffffu, 5);
            else branch(exit.offset, exit.call ? 0x94000000u : 0x14000000u, 0x3ffffffu, 0);
        }
    }

    // Clearing 8 MiB each time would take longer than most stress cases.
    static Memory reused_jit, reused_ref;
    std::optional<Memory> new_jit, new_ref;
    Memory& mem_jit = tc.may_fault ? reused_jit : new_jit.emplace();
    Memory& mem_ref = tc.may_fault ? reused_ref : new_ref.emplace();
    auto cpu_box = std::make_unique<PageAlignedCpu>();
    Cpu cpu_ref{};

    init_baseline_state(cpu_box->cpu, mem_jit);
    init_baseline_state(cpu_ref, mem_ref);
    if (tc.setup) {
        tc.setup(cpu_box->cpu, mem_jit);
        tc.setup(cpu_ref, mem_ref);
    }

    mem_jit.write(kGuestCodeBase, tc.bytes.data(), tc.bytes.size());
    mem_ref.write(kGuestCodeBase, tc.bytes.data(), tc.bytes.size());
    mem_jit.protect(kGuestCodeBase, 0x4000, Read | Execute);
    mem_ref.protect(kGuestCodeBase, 0x4000, Read | Execute);

    std::exception_ptr jit_error;
    jit::Frame real_frame = jit::frame(mem_jit, jit_error, tc.budget);
    auto frame_box = std::make_unique<PageAlignedFrame>();
    auto& native = frame_box->native;
    native.frame = real_frame;
    native.frame.failed = 0;
    native.frame.budget = tc.budget;

    // A64 guest virtual address layout inside ReferenceEngine
    constexpr std::uint64_t kA64CodeVa    = 0x0000000100000000ULL;
    constexpr std::uint64_t kA64ArenaVa   = 0x0000000110000000ULL;
    constexpr std::uint64_t kA64ArenaStep = 0x0000000000100000ULL;
    constexpr std::uint64_t kA64CpuVa     = 0x0000000120000000ULL;
    constexpr std::uint64_t kA64FrameVa   = 0x0000000120010000ULL;
    constexpr std::uint64_t kA64X87TabVa  = 0x0000000120020000ULL;
    constexpr std::uint64_t kA64LinksVa   = 0x0000000120030000ULL;
    constexpr std::uint64_t kA64FlatTabVa = 0x0000000200000000ULL;
    constexpr std::uint64_t kA64FlatMemVa = 0x0000001000000000ULL;

    const std::size_t code_bytes_padded =
        std::max<std::size_t>(4096, ((words.size() * 4u) + 4095u) & ~std::size_t{4095u});
    std::vector<std::uint8_t> code_buf(code_bytes_padded, 0);
    std::memcpy(code_buf.data(), words.data(), words.size() * 4u);

    // Translate the trampolines, which use the pointers in Frame::stubs and Frame::access.
    std::vector<ArenaRecord> arenas;
    const auto translate = [&](const void* stub) -> std::uint64_t {
        ArenaRecord arena;
        std::size_t off = 0;
        if (!find_arena_for_ptr(stub, arena.base, arena.capacity, off))
            throw std::logic_error("a trampoline is not in an arena");
        std::size_t i = 0;
        while (i < arenas.size() && arenas[i].base != arena.base) ++i;
        if (i == arenas.size()) arenas.push_back(arena);
        return kA64ArenaVa + i * kA64ArenaStep + off;
    };
    const auto translate_all = [&]<class Stubs>(const Stubs& stubs) {
        auto pointers = std::bit_cast<std::array<const void*, sizeof(Stubs) / sizeof(void*)>>(stubs);
        for (auto& stub : pointers) stub = reinterpret_cast<const void*>(translate(stub));
        return std::bit_cast<Stubs>(pointers);
    };
    frame_box->stubs = translate_all(*real_frame.stubs);
    frame_box->access = translate_all(*real_frame.access);
    for (auto& pair : native.frame.status) {
        pair.add = reinterpret_cast<const void*>(translate(pair.add));
        pair.sub = reinterpret_cast<const void*>(translate(pair.sub));
    }
    native.frame.stubs = reinterpret_cast<const jit::ArenaStubs*>(kA64FrameVa + offsetof(PageAlignedFrame, stubs));
    native.frame.access = reinterpret_cast<const jit::AccessStubs*>(kA64FrameVa + offsetof(PageAlignedFrame, access));

    const std::uint64_t first_pc =
        linked ? reinterpret_cast<std::uint64_t>(frame_box->stubs.chain_runner) : kA64CodeVa;
    transmute::ReferenceEngine engine(transmute::ExecutionStart{first_pc, 256 * 1024});
    engine.set_instruction_limit(2'000'000);
    engine.map_external_memory(kA64CodeVa, code_buf.data(), code_buf.size(), false);
    engine.set_memory_access(kA64CodeVa, true, false, true);

    // Map Cpu & Frame directly into ReferenceEngine's address space.
    engine.map_external_memory(kA64CpuVa, reinterpret_cast<std::uint8_t*>(cpu_box.get()), 4096, true);
    engine.map_external_memory(kA64FrameVa, reinterpret_cast<std::uint8_t*>(frame_box.get()), 4096, true);

    // Map flat_table and flat_storage into ReferenceEngine so inline flat_access executes natively!
    const FlatView fv = mem_jit.flat();
    const std::uint8_t* tab_ptr = force_checked ? Memory::checked().table : fv.table;
    engine.map_external_memory(kA64FlatTabVa, const_cast<std::uint8_t*>(tab_ptr), kFlatTablePages, false);
    engine.map_external_memory(kA64FlatMemVa, reinterpret_cast<std::uint8_t*>(fv.base), kFlatBytes, true);
    native.frame.flat_table = reinterpret_cast<const std::uint8_t*>(kA64FlatTabVa);
    native.frame.flat_base = reinterpret_cast<std::byte*>(kA64FlatMemVa);
    real_frame.flat_table = tab_ptr;

    if (alias == Alias::Open) {
        const auto open = [&](Va base, std::size_t size, bool writable) {
            unsigned rights = Read | Write; // of all guest pages in the 16 KiB of a host page
            for (Va at = base; at < base + size; at += page_size) rights &= mem_jit.rights(at);
            if (rights & Read)
                engine.map_external_memory(jit::guard_window + base,
                                           reinterpret_cast<std::uint8_t*>(fv.base) + base, size,
                                           writable && (rights & Write));
        };
        open(kGuestCodeBase, 0x4000, false);
        open(kGuestStackBase, kGuestStackSize, true);
        open(kGuestDataBase, kGuestDataSize, true);
    }
    struct FaultSites {
        bool added{};
        ~FaultSites() { if (added) host::remove_slab(kA64CodeVa); }
    } registered;
    if (!fault_sites.empty()) {
        registered.added = host::add_slab(kA64CodeVa, code_buf.size(), fault_sites);
        if (!registered.added) {
            res.status = ExecStatus::RuntimeError;
            res.detail = "the guarded accesses were not registered";
            return res;
        }
    }

    for (std::size_t i = 0; i < arenas.size(); ++i) {
        const auto at = kA64ArenaVa + i * kA64ArenaStep;
        engine.map_external_memory(at, reinterpret_cast<std::uint8_t*>(arenas[i].base), arenas[i].capacity, false);
        engine.set_memory_access(at, true, false, true);
    }

    static std::vector<jit::FastLink> no_links(jit::fast_table_size);
    std::vector<jit::FastLink> test_links;
    bool service_called = false, pins_observed = false;
    if (linked) {
        if (probe == DispatchProbe::First || probe == DispatchProbe::Second) {
            test_links.resize(jit::fast_table_size);
            const auto i = jit::link_index(kGuestCodeBase);
            const auto* entry = reinterpret_cast<const void*>(kA64CodeVa);
            test_links[i] = {kGuestCodeBase,entry};
            if (probe == DispatchProbe::Second) {
                test_links[i + jit::fast_sets] = test_links[i];
                test_links[i].key = kGuestCodeBase + 1;
            }
        }
        auto& table = test_links.empty() ? no_links : test_links;
        engine.map_external_memory(kA64LinksVa, reinterpret_cast<std::uint8_t*>(table.data()),
                                   table.size() * sizeof(jit::FastLink), !test_links.empty());
        auto& chain = native.chain;
        chain.table = reinterpret_cast<const jit::FastLink*>(kA64LinksVa);
        chain.rev = reinterpret_cast<const std::atomic<Va>*>(kA64FrameVa + offsetof(PageAlignedFrame, revision));
        chain.direct_revisions =
            reinterpret_cast<const Va*>(kA64FrameVa + offsetof(PageAlignedFrame, direct_revisions));
        // The engine enters even a mutable first block past its guard.
        // Model invalidation before the first self edge.
        if (entered == Entered::StaleSelf) frame_box->direct_revisions[1] = 0;
        chain.hop_limit = hop_limit;
        chain.budget = tc.budget << jit::regs::budget_shift;
        chain.first_entry = reinterpret_cast<const void*>(
            kA64CodeVa + (entered == Entered::Guarded ? 0 : jit::guard_words * 4));
    }

    // Register C++ helper trampolines in ReferenceEngine's synthetic guest-call window.
    auto sync_to_real = [&]() {
        std::memcpy(real_frame.vector_scratch, native.frame.vector_scratch,
                    sizeof(real_frame.vector_scratch));
        real_frame.failed = native.frame.failed;
    };
    auto sync_from_real = [&]() {
        std::memcpy(native.frame.vector_scratch, real_frame.vector_scratch,
                    sizeof(real_frame.vector_scratch));
        native.frame.failed = real_frame.failed;
    };

    // A C++ function may change x0..x17, v0..v7, v16..v31, the upper halves of
    // v8..v15 and NZCV. Trash all of them except its results, so that generated
    // code that relies on one of them fails here.
    using HelperCall = std::function<void(transmute::CpuState&, transmute::GuestMemory&)>;
    std::map<std::uint64_t, HelperCall> helper_calls;
    const auto helper = [&](auto body, unsigned results = 0) {
        const HelperCall call =
            [&res, body, results](transmute::CpuState& s, transmute::GuestMemory& memory) {
                body(s, memory);
                if (s.sp & 15) throw std::runtime_error("misaligned stack in a helper call");
                const std::uint64_t trash = 0xdead0000dead0000ULL ^ (std::uint64_t{res.dyn_helpers.total()} << 20);
                for (unsigned r = results; r <= 17; ++r) s.x[r] = trash + r;
                for (unsigned v = 0; v < 32; ++v) {
                    if (v < 8 || v > 15) s.v[v][0] = trash + 0x100 + v;
                    s.v[v][1] = trash + 0x200 + v;
                }
                s.nzcv = ~s.nzcv & 0xf0000000u;
            };
        const auto address = engine.register_guest_call(call);
        helper_calls.emplace(address, call);
        return address;
    };

    const bool service = probe == DispatchProbe::Service || probe == DispatchProbe::Resume;
    if (service) {
        native.chain.direct_limit = continuation_pc ? continuation_pc : kGuestCodeBase;
        native.chain.service_dispatch = reinterpret_cast<jit::ServiceDispatch>(helper(
            [&](transmute::CpuState& s, transmute::GuestMemory&) {
                service_called = s.x[2] == native.chain.direct_limit;
                s.x[0] = 0;
                if (probe == DispatchProbe::Resume && service_called) {
                    // Resume at the ordinary fallthrough so the x64 interpreter
                    // sees the same instruction stream across this host call.
                    native.chain.direct_limit = UINT64_MAX;
                    const auto next = jit::linked_block(all_words).code.size() + jit::guard_words;
                    native.chain.returns[0] = {continuation_pc,reinterpret_cast<const void*>(kA64CodeVa + next * 4)};
                    s.x[0] = 1;
                }
            }, 1));
    }

    // Generated code should have done this access itself.
    const auto count_plain = [&](Va at, unsigned bytes, std::uint8_t rights) {
        const Va last = at + bytes - 1;
        if (!real_frame.failed && (at | last) / page_size < kFlatTablePages)
            res.dyn_helpers.plain += (tab_ptr[at / page_size] & tab_ptr[last / page_size] & rights) == rights;
    };
    const auto load_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.slow_mem;
            if (probe == DispatchProbe::Residency && !pins_observed) {
                // At the first checked load in block two, Cpu must still
                // contain the initial state. The live values crossed the
                // link and the access stub in their architectural homes.
                for (unsigned g = R10; g <= R15; ++g)
                    if (cpu_box->cpu.gpr[g] != cpu_ref.gpr[g] ||
                        s.x[jit::regs::chain_pin(g)] != cpu_ref.gpr[g] + cpu_ref.gpr[Rax])
                        throw std::runtime_error("lost or spilled extended GPR at link");
                for (unsigned h = 0; h < jit::regs::xmm_pins; ++h) {
                    if (std::memcmp(cpu_box->cpu.xmm[h],cpu_ref.xmm[h],16))
                        throw std::runtime_error("spilled XMM at link");
                    for (unsigned lane = 0; lane < 4; ++lane) {
                        std::uint32_t in{}, got{};
                        std::memcpy(&in,cpu_ref.xmm[h] + 4 * lane,4);
                        std::memcpy(&got,reinterpret_cast<const std::uint8_t*>(&s.v[jit::regs::first_xmm + h]) + 4 * lane,4);
                        if (got != in + in) throw std::runtime_error("lost XMM at link");
                    }
                }
                pins_observed = true;
            }
            const Va at = s.x[1];
            const auto access = static_cast<unsigned>(s.x[2]);
            sync_to_real();
            s.x[0] = real_frame.load(&real_frame, at, access);
            count_plain(at, access & 15, access & jit::load_for_update ? fast_read | fast_write : fast_read);
            sync_from_real();
        }, 1);
    const auto store_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.slow_mem;
            sync_to_real();
            real_frame.store(&real_frame, s.x[1], s.x[2], static_cast<unsigned>(s.x[3]));
            count_plain(s.x[1], static_cast<unsigned>(s.x[3]), fast_write);
            sync_from_real();
        });
    const auto flags_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            s.x[0] = real_frame.flags(s.x[0], static_cast<unsigned>(s.x[1]), s.x[2], s.x[3], s.x[4]);
        }, 1);
    const auto test_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            s.x[0] = real_frame.test(s.x[0], static_cast<std::uint8_t>(s.x[1])) ? 1ULL : 0ULL;
        }, 1);
    const auto vector_io_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.vector_io;
            const auto access = static_cast<unsigned>(s.x[2]);
            sync_to_real();
            jit::vector_memory(&real_frame, s.x[1], access, s.x[3]);
            count_plain(s.x[1], access & 63, access & 0x80 ? fast_write : fast_read);
            sync_from_real();
        });
    const auto fp_status_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory& a64_mem) {
            ++res.dyn_helpers.commit_fp;
            sync_to_real();
            alignas(16) std::uint8_t result_buf[128]{};
            const std::uint64_t res_va = s.x[4];
            std::size_t copy_len = 128;
            // Probe readable bytes on the A64 stack in case SP is near stack_top.
            const auto [stack_lo, stack_hi] = engine.stack_bounds();
            if (res_va >= stack_lo && res_va < stack_hi) {
                copy_len = std::min<std::size_t>(128, static_cast<std::size_t>(stack_hi - res_va));
            }
            a64_mem.read_bytes(res_va, std::span<std::uint8_t>(result_buf, copy_len));
            jit::commit_fp(&real_frame, &cpu_box->cpu, static_cast<unsigned>(s.x[2]),
                           static_cast<unsigned>(s.x[3]), result_buf);
            a64_mem.write_bytes(res_va, std::span<const std::uint8_t>(result_buf, copy_len));
            sync_from_real();
        });
    const auto divide_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            sync_to_real();
            jit::divide_wide(&real_frame, &cpu_box->cpu, static_cast<unsigned>(s.x[2]), s.x[3]);
            sync_from_real();
        });
    const auto atomic_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            sync_to_real();
            s.x[0] = jit::atomic_update(&real_frame, s.x[1], static_cast<unsigned>(s.x[2]),
                                        s.x[3], s.x[4], s.x[5]);
            sync_from_real();
        }, 1);
    const auto trap_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            sync_to_real();
            jit::guest_trap(&real_frame, &cpu_box->cpu, static_cast<unsigned>(s.x[2]));
            sync_from_real();
        });
    const auto timestamp_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            s.x[0] = read_tsc();
        }, 1);
    const auto flush_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            sync_to_real();
            jit::flush_line(&real_frame, s.x[1]);
            sync_from_real();
        });
    const auto compare_pair_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            sync_to_real();
            const auto pair = jit::compare_pair(&real_frame, s.x[1], static_cast<unsigned>(s.x[2]),
                                                s.x[3], s.x[4], s.x[5], s.x[6], s.x[7]);
            s.x[0] = pair[0];
            s.x[1] = pair[1];
            sync_from_real();
        }, 2);
    const auto probe_stack_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            sync_to_real();
            jit::probe_stack(&real_frame, s.x[1]);
            sync_from_real();
        });

    const auto repeat_cb = helper(
        [&](transmute::CpuState& s, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            s.x[0] = jit::repeat_string(&real_frame, s.x[1], s.x[2], s.x[3], static_cast<unsigned>(s.x[4]),
                                        static_cast<unsigned>(s.x[5]));
        }, 1);
    const auto settle_cb = helper(
        [&](transmute::CpuState&, transmute::GuestMemory&) {
            ++res.dyn_helpers.other;
            real_frame.state = native.frame.state;
            jit::settle_flags(&real_frame, &cpu_box->cpu);
            native.frame.state = real_frame.state;
        });

    auto x87_tab = std::make_unique<PageAlignedX87Table>();
    const auto* host_x87 = jit::x87_entries();
    for (std::size_t idx = 0; idx < x87::count; ++idx) {
        x87_tab->entries[idx] = helper(
            [&, idx, host_x87](transmute::CpuState& s, transmute::GuestMemory&) {
                ++res.dyn_helpers.other;
                sync_to_real();
                host_x87[idx](&real_frame, &cpu_box->cpu, s.x[2], static_cast<unsigned>(s.x[3]));
                sync_from_real();
            });
    }
    engine.map_external_memory(kA64X87TabVa, reinterpret_cast<std::uint8_t*>(x87_tab.get()), 4096, false);

    // Patch guest_frame function pointers to A64 synthetic call addresses.
    native.frame.load = reinterpret_cast<decltype(jit::Frame::load)>(load_cb);
    native.frame.store = reinterpret_cast<decltype(jit::Frame::store)>(store_cb);
    native.frame.flags = reinterpret_cast<decltype(jit::Frame::flags)>(flags_cb);
    native.frame.test = reinterpret_cast<decltype(jit::Frame::test)>(test_cb);
    native.frame.vector_io = reinterpret_cast<decltype(jit::Frame::vector_io)>(vector_io_cb);
    native.frame.fp_status = reinterpret_cast<decltype(jit::Frame::fp_status)>(fp_status_cb);
    native.frame.divide = reinterpret_cast<decltype(jit::Frame::divide)>(divide_cb);
    native.frame.atomic = reinterpret_cast<decltype(jit::Frame::atomic)>(atomic_cb);
    native.frame.trap = reinterpret_cast<decltype(jit::Frame::trap)>(trap_cb);
    native.frame.x87 = reinterpret_cast<decltype(jit::Frame::x87)>(kA64X87TabVa);
    native.frame.timestamp = reinterpret_cast<decltype(jit::Frame::timestamp)>(timestamp_cb);
    native.frame.flush = reinterpret_cast<decltype(jit::Frame::flush)>(flush_cb);
    native.frame.compare_exchange = reinterpret_cast<decltype(jit::Frame::compare_exchange)>(compare_pair_cb);
    native.frame.check_stack = reinterpret_cast<decltype(jit::Frame::check_stack)>(probe_stack_cb);

    native.frame.repeat = reinterpret_cast<decltype(jit::Frame::repeat)>(repeat_cb);
    native.frame.settle = reinterpret_cast<decltype(jit::Frame::settle)>(settle_cb);
    if (probe == DispatchProbe::Pinned) {
        native.frame.read_window = reinterpret_cast<const std::byte*>(kA64FlatMemVa + kGuestSrcPtr);
        native.frame.call_slot = reinterpret_cast<std::byte*>(kA64FlatMemVa + kGuestInitialRsp - 8);
    }

    // Install the same checked operand stubs as the native runner. Give
    // them private translations of the two data pages, with the flat table
    // disabled. A stale hit must go to the corresponding C++ callback.
    std::vector<jit::TlbEntry> tlb;
    if (probe == DispatchProbe::Cached || probe == DispatchProbe::StaleCache) {
        constexpr Va base = kA64LinksVa + 0x200000, generation = Va{3} << 36;
        constexpr auto offset = jit::read_tlb_size * sizeof(jit::TlbEntry);
        tlb.resize(2 * jit::read_tlb_size);
        native.frame.load = frame_box->stubs.fast_load;
        native.frame.store = frame_box->stubs.fast_store;
        auto& chain = native.chain;
        chain.slow_load = reinterpret_cast<jit::SlowLoadFn>(load_cb);
        chain.slow_store = reinterpret_cast<jit::SlowStoreFn>(store_cb);
        chain.read_tlb = reinterpret_cast<jit::TlbEntry*>(base);
        chain.write_tlb = reinterpret_cast<jit::TlbEntry*>(base + offset);
        chain.tlb_tag_hi = probe == DispatchProbe::Cached ? generation : generation * 2;
        for (const Va page : {kGuestSrcPtr,kGuestDstPtr}) {
            const auto vpn = page >> 12;
            const jit::TlbEntry entry{generation | vpn,reinterpret_cast<std::byte*>(kA64FlatMemVa + page)};
            tlb[vpn % jit::read_tlb_size] = entry;
            tlb[jit::read_tlb_size + vpn % jit::write_tlb_size] = entry;
        }
        engine.map_external_memory(base,reinterpret_cast<std::uint8_t*>(tlb.data()),2 * offset,true);
    }

    engine.set_initial_register(0, kA64CpuVa);
    engine.set_initial_register(1, kA64FrameVa);
    // Generated code must return these, and never touch x18 at all.
    const auto saved_value = [](unsigned r) { return 0x5afe0000c0de0000ULL + r; };
    for (unsigned r = 18; r < 30; ++r) engine.set_initial_register(r, saved_value(r));

    // What run() does, with the host's part in a guarded access that faults.
    const auto run_with_alias = [&] {
        transmute::CpuState s = engine.state();
        const auto done = s.x[30];
        for (; s.pc != done; ++res.a64_steps) {
            if (res.a64_steps == 2'000'000) throw std::runtime_error("too many A64 instructions");
            if (const auto call = helper_calls.find(s.pc); call != helper_calls.end()) {
                call->second(s, engine);
                s.pc = s.x[30];
                continue;
            }
            const auto word = engine.read32(s.pc);
            const auto next = host::lookup_fault_redirect(s.pc);
            try {
                engine.step_external(s, word);
            } catch (const std::exception&) {
                if (!next) throw;
                s.pc = next;
                ++res.guard_faults;
            }
        }
        if (tc.may_fault) return s;
        if (alias == Alias::Open && res.guard_faults) throw std::runtime_error("the open alias refused an access");
        if (alias == Alias::Closed && !fault_sites.empty() && !res.guard_faults)
            throw std::runtime_error("no guarded access faulted");
        return s;
    };

    try {
        transmute::CpuState end;
        if (alias == Alias::None) {
            res.a64_steps = engine.run(2'000'000).instructions;
            end = engine.state();
        } else {
            end = run_with_alias();
        }
        const auto& chain = native.chain;
        res.blocks_entered = chain.budget & jit::regs::max_chain_blocks;
        res.jit_retired = linked ? tc.budget - (chain.budget >> jit::regs::budget_shift) - chain.withheld : end.x[0];
        if (linked && res.jit_retired > tc.budget) throw std::runtime_error("linked budget underflow");
        for (unsigned r = 18; r < 30; ++r) {
            if (end.x[r] == saved_value(r)) continue;
            throw std::runtime_error("x" + std::to_string(r) + " not preserved");
        }
        for (unsigned v = 8; v < 16; ++v)
            if (end.v[v][0]) throw std::runtime_error("d" + std::to_string(v) + " not preserved");
        if (end.fpcr) throw std::runtime_error("FPCR not restored");
        if (probe == DispatchProbe::Residency && !pins_observed) throw std::runtime_error("pin probe bypassed");
        if (service && !service_called) throw std::runtime_error("service was bypassed");
        if (chain.guard_fault != (res.guard_faults ? kGuestCodeBase : 0))
            throw std::runtime_error("a faulted access was not reported");
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        if (msg.find("unsupported ARM64") != std::string::npos ||
            msg.find("unsupported AArch64") != std::string::npos ||
            msg.find("is unsupported") != std::string::npos) {
            res.status = ExecStatus::UnsupportedA64;
        } else {
            res.status = ExecStatus::RuntimeError;
        }
        // Only the start of the access table is mapped here. A random pointer
        // can lead to the rest.
        static constexpr std::string_view kOutside = "read outside mapped memory at ";
        if (const auto at = msg.find(kOutside); tc.may_fault && at != std::string::npos) {
            const auto address = std::strtoull(msg.c_str() + at + kOutside.size(), nullptr, 16);
            if (address >= kA64FlatTabVa + kFlatTablePages && address < kA64FlatTabVa + flat_span / page_size)
                res.status = ExecStatus::Skipped;
        }
        res.detail = msg;
        return res;
    }

    if (native.frame.failed && !tc.may_fault) {
        res.status = ExecStatus::RuntimeError;
        if (jit_error) {
            try {
                std::rethrow_exception(jit_error);
            } catch (const std::exception& e) {
                res.detail = std::string("JIT raised guest fault: ") + e.what();
            }
        } else {
            res.detail = "JIT set frame.failed=1";
        }
        return res;
    }

    // Run reference x64 interpreter for the exact retired instruction count.
    try {
        for (std::uint64_t step = 0; step < res.jit_retired; ++step) {
            Decoded d = decode(mem_ref, cpu_ref.rip);
            interpret(cpu_ref, mem_ref, d);
        }
    } catch (const std::exception& e) {
        res.status = ExecStatus::RuntimeError;
        res.detail = std::string("x64 reference interpreter threw: ") + e.what() + ", JIT: " + describe_fault(jit_error);
        return res;
    }
    if (tc.may_fault) {
        std::exception_ptr ref_error;
        if (native.frame.failed) try {
            const Decoded d = decode(mem_ref, cpu_ref.rip);
            interpret(cpu_ref, mem_ref, d);
        } catch (...) {
            ref_error = std::current_exception();
        }
        const auto expected = describe_fault(ref_error), got = describe_fault(native.frame.failed ? jit_error : nullptr);
        if (expected != got) {
            res.status = ExecStatus::Mismatch;
            res.detail = "fault ref=" + expected + " jit=" + got;
            return res;
        }
    }
    // The comparison reads all pages, including protected pages which a
    // successful masked transfer was required to leave alone.
    for (auto* memory : {&mem_jit, &mem_ref}) {
        memory->protect(kGuestStackBase, kGuestStackSize, Read | Write);
        memory->protect(kGuestDataBase, kGuestDataSize, Read | Write);
    }

    const std::string mismatch = compare_state(cpu_ref, cpu_box->cpu, mem_ref, mem_jit);
    if (!mismatch.empty()) {
        res.status = ExecStatus::Mismatch;
        res.detail = mismatch;
    } else {
        res.status = ExecStatus::Pass;
    }
    return res;
}

// ============================================================================
// Part 4: Disassembly via llvm-objdump.exe
// ============================================================================

std::string find_objdump(const std::string& override_path) {
    if (!override_path.empty()) return override_path;
    const std::filesystem::path default_path = R"(D:\dev\transmute\artifacts\tools\llvm\bin\llvm-objdump.exe)";
    if (std::filesystem::exists(default_path)) return default_path.string();
    return "llvm-objdump.exe";
}

void write_minimal_aarch64_elf(const std::filesystem::path& path,
                               std::span<const std::uint32_t> code) {
    // Minimal ELF64 relocatable AArch64 object (null, .text, .shstrtab) so
    // llvm-objdump -d disassembles raw ARM64 instruction words cleanly.
    static constexpr char kShStrTab[] = "\0.text\0.shstrtab\0";
    const std::uint64_t code_off = 64;
    const std::uint64_t code_size = code.size() * sizeof(std::uint32_t);
    const std::uint64_t str_off = code_off + code_size;
    const std::uint64_t str_size = sizeof(kShStrTab);
    const std::uint64_t sh_off = (str_off + str_size + 7u) & ~std::uint64_t{7u};

    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sh_off + 3u * 64u), 0);
    auto put16 = [&](std::size_t off, std::uint16_t v) { std::memcpy(buf.data() + off, &v, 2); };
    auto put32 = [&](std::size_t off, std::uint32_t v) { std::memcpy(buf.data() + off, &v, 4); };
    auto put64 = [&](std::size_t off, std::uint64_t v) { std::memcpy(buf.data() + off, &v, 8); };

    // Elf64_Ehdr
    buf[0] = 0x7f; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 2;    // ELFCLASS64
    buf[5] = 1;    // ELFDATA2LSB
    buf[6] = 1;    // EV_CURRENT
    put16(16, 1);  // ET_REL
    put16(18, 183);// EM_AARCH64
    put32(20, 1);  // EV_CURRENT
    put64(40, sh_off);
    put16(52, 64); // e_ehsize
    put16(58, 64); // e_shentsize
    put16(60, 3);  // e_shnum
    put16(62, 2);  // e_shstrndx

    if (code_size) std::memcpy(buf.data() + code_off, code.data(), static_cast<std::size_t>(code_size));
    std::memcpy(buf.data() + str_off, kShStrTab, static_cast<std::size_t>(str_size));

    // Section 1: .text (SHT_PROGBITS = 1, SHF_ALLOC|SHF_EXECINSTR = 6)
    const std::size_t sh1 = static_cast<std::size_t>(sh_off + 64u);
    put32(sh1 + 0, 1);          // sh_name = ".text"
    put32(sh1 + 4, 1);          // SHT_PROGBITS
    put64(sh1 + 8, 6);          // SHF_ALLOC | SHF_EXECINSTR
    put64(sh1 + 24, code_off);  // sh_offset
    put64(sh1 + 32, code_size); // sh_size
    put64(sh1 + 48, 4);         // sh_addralign

    // Section 2: .shstrtab (SHT_STRTAB = 3)
    const std::size_t sh2 = static_cast<std::size_t>(sh_off + 128u);
    put32(sh2 + 0, 7);          // sh_name = ".shstrtab"
    put32(sh2 + 4, 3);          // SHT_STRTAB
    put64(sh2 + 24, str_off);   // sh_offset
    put64(sh2 + 32, str_size);  // sh_size
    put64(sh2 + 48, 1);         // sh_addralign

    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
}

void print_disassembly(std::span<const std::uint32_t> words, const std::string& objdump_path) {
    std::span<const std::uint32_t> code = words;
    if (!words.empty() && (words[0] & 0xffff0000u) == jit::chain_meta_magic) {
        std::cout << "  ; chain_meta = 0x" << std::hex << words[0] << std::dec << "\n";
        code = words.subspan(1);
    }
    const auto tmp_path = std::filesystem::temp_directory_path() / // of this process alone
        ("jitlab_disasm_" + std::to_string(std::random_device{}()) + ".o");
    write_minimal_aarch64_elf(tmp_path, code);

#ifdef _WIN32
    // Wrap whole command in outer quotes for Windows cmd.exe / _popen quoting rules.
    const std::string cmd = "\"\"" + objdump_path +
                            "\" -d --no-show-raw-insn \"" + tmp_path.string() + "\"\"";
    FILE* pipe = _popen(cmd.c_str(), "r");
#else
    const std::string cmd = "\"" + objdump_path + "\" -d --no-show-raw-insn \"" + tmp_path.string() + "\"";
    FILE* pipe = popen(cmd.c_str(), "r");
#endif
    if (!pipe) {
        for (std::size_t i = 0; i < code.size(); ++i) {
            std::cout << "  " << std::setw(4) << std::setfill(' ') << (i * 4) << ": 0x"
                      << std::hex << std::setw(8) << std::setfill('0') << code[i] << std::dec << "\n";
        }
        return;
    }
    char line[512];
    bool printing = false;
    while (std::fgets(line, sizeof(line), pipe)) {
        std::string_view sv(line);
        if (sv.find("<.text>:") != std::string_view::npos) {
            printing = true;
            continue;
        }
        if (printing && !sv.empty() && sv != "\n" && sv != "\r\n") {
            std::cout << "  " << sv;
        }
    }
#ifdef _WIN32
    _pclose(pipe);
#else
    pclose(pipe);
#endif
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
}

// ============================================================================
// Part 5: Built-in Representative Benchmark & Differential Corpus
// ============================================================================

std::vector<CorpusCase> build_corpus() {
    std::vector<CorpusCase> c;

    // --- 1. Integer ALU & branchy loop blocks ---
    c.push_back({
        "int_alu_chain", "int_alu",
        "ADD/SUB/LEA(scaled)/SHL/XOR/CMP/CMOVA/SETE/ADD",
        {
            0x48, 0x01, 0xc8,                   // add rax, rcx
            0x48, 0x29, 0xd0,                   // sub rax, rdx
            0x4c, 0x8d, 0x44, 0x88, 0x18,       // lea r8, [rax + rcx*4 + 0x18]
            0x49, 0xc1, 0xe0, 0x03,             // shl r8, 3
            0x4c, 0x31, 0xc0,                   // xor rax, r8
            0x48, 0x39, 0xc8,                   // cmp rax, rcx
            0x48, 0x0f, 0x47, 0xc2,             // cmova rax, rdx
            0x0f, 0x94, 0xc1,                   // sete cl
            0x48, 0x83, 0xc0, 0x07,             // add rax, 7
        },
        64, false, {}
    });

    c.push_back({
        "int_branchy_loop", "int_alu",
        "Self-looping ADD/ADD/SUB/JNE (16 iterations with a patched back edge in linked mode)",
        {
            0x48, 0x01, 0xd0,                   // add rax, rdx
            0x48, 0x83, 0xc2, 0x05,             // add rdx, 5
            0x48, 0x83, 0xe9, 0x01,             // sub rcx, 1
            0x75, 0xf3,                         // jne -13 (back to 0x100000)
        },
        64, true,
        [](Cpu& cpu, Memory&) {
            cpu.gpr[Rax] = 1;
            cpu.gpr[Rdx] = 3;
            cpu.gpr[Rcx] = 16;
        }
    });

    c.push_back({
        "int_lea_branch", "int_alu",
        "ADD/LEA(scaled)/SUB/JNE non-loop block (Emitter register cache + NZCV branch)",
        {
            0x48, 0x01, 0xd0,                   // add rax, rdx
            0x48, 0x8d, 0x54, 0x10, 0x05,       // lea rdx, [rax + rdx + 5]
            0x48, 0x83, 0xe9, 0x01,             // sub rcx, 1
            0x75, 0x10,                         // jne +0x10
        },
        64, false, {}
    });

    c.push_back({
        "int_indexed_load_alu", "int_alu",
        "Indexed loads [rsi+rcx*8+disp] + ADD/LEA/CMP/JL",
        {
            0x48, 0x8b, 0x44, 0xce, 0x08,       // mov rax, [rsi + rcx*8 + 8]
            0x48, 0x03, 0x44, 0xce, 0x10,       // add rax, [rsi + rcx*8 + 16]
            0x48, 0x8d, 0x54, 0xc8, 0x20,       // lea rdx, [rax + rcx*8 + 0x20]
            0x48, 0x3b, 0xc2,                   // cmp rax, rdx
            0x7c, 0x10,                         // jl +0x10
        },
        64, false, {}
    });

    c.push_back({
        "int_rmw_and_flags", "int_alu",
        "RMW memory ADD/INC + SUB/CMP/JAE",
        {
            0x48, 0x01, 0x07,                   // add [rdi], rax
            0xff, 0x47, 0x08,                   // inc dword [rdi + 8]
            0x48, 0x2b, 0x47, 0x10,             // sub rax, [rdi + 16]
            0x48, 0x39, 0x07,                   // cmp [rdi], rax
            0x73, 0x0c,                         // jae +0x0c
        },
        64, false, {}
    });

    // --- 2. Memory-heavy flat & ordered (TSO) scalar loads/stores ---
    c.push_back({
        "mem_scalar_aligned", "memory",
        "Aligned 1/2/4/8-byte scalar loads & stores",
        {
            0x0f, 0xb6, 0x06,                   // movzx eax, byte [rsi]
            0x0f, 0xb7, 0x4e, 0x02,             // movzx ecx, word [rsi + 2]
            0x8b, 0x56, 0x04,                   // mov edx, dword [rsi + 4]
            0x4c, 0x8b, 0x46, 0x08,             // mov r8, qword [rsi + 8]
            0x88, 0x07,                         // mov byte [rdi], al
            0x66, 0x89, 0x4f, 0x02,             // mov word [rdi + 2], cx
            0x89, 0x57, 0x04,                   // mov dword [rdi + 4], edx
            0x4c, 0x89, 0x47, 0x08,             // mov qword [rdi + 8], r8
        },
        64, false, {}
    });

    c.push_back({
        "mem_scalar_unaligned", "memory",
        "Unaligned 2/4/8-byte scalar loads & stores (exercises TSO slow path)",
        {
            0x66, 0x8b, 0x46, 0x01,             // mov ax, word [rsi + 1]
            0x8b, 0x4e, 0x03,                   // mov ecx, dword [rsi + 3]
            0x48, 0x8b, 0x56, 0x05,             // mov rdx, qword [rsi + 5]
            0x66, 0x89, 0x47, 0x01,             // mov word [rdi + 1], ax
            0x89, 0x4f, 0x03,                   // mov dword [rdi + 3], ecx
            0x48, 0x89, 0x57, 0x05,             // mov qword [rdi + 5], rdx
        },
        64, false, {}
    });

    c.push_back({
        "mem_copy_unrolled", "memory",
        "Unrolled 32-byte (4x64b) memory copy + pointer advance",
        {
            0x48, 0x8b, 0x06,                   // mov rax, [rsi]
            0x48, 0x8b, 0x4e, 0x08,             // mov rcx, [rsi + 8]
            0x48, 0x8b, 0x56, 0x10,             // mov rdx, [rsi + 16]
            0x4c, 0x8b, 0x46, 0x18,             // mov r8, [rsi + 24]
            0x48, 0x89, 0x07,                   // mov [rdi], rax
            0x48, 0x89, 0x4f, 0x08,             // mov [rdi + 8], rcx
            0x48, 0x89, 0x57, 0x10,             // mov [rdi + 16], rdx
            0x4c, 0x89, 0x47, 0x18,             // mov [rdi + 24], r8
            0x48, 0x83, 0xc6, 0x20,             // add rsi, 32
            0x48, 0x83, 0xc7, 0x20,             // add rdi, 32
        },
        64, false, {}
    });

    // --- 3. SIMD / AVX2 memory + movemask blocks ---
    c.push_back({
        "simd_avx2_scan", "simd_avx2",
        "VMOVDQU ymm0,[rsi] + VPCMPEQB + VPMOVMSKB + TEST/JNZ",
        {
            0xc5, 0xfe, 0x6f, 0x06,             // vmovdqu ymm0, [rsi]
            0xc5, 0xfd, 0x74, 0xca,             // vpcmpeqb ymm1, ymm0, ymm2
            0xc5, 0xfd, 0xd7, 0xc1,             // vpmovmskb eax, ymm1
            0x85, 0xc0,                         // test eax, eax
            0x75, 0x14,                         // jnz +0x14
        },
        64, false,
        [](Cpu& cpu, Memory& mem) {
            // Make a couple of bytes in ymm2 match [rsi] so movemask is non-zero.
            std::uint8_t buf[32]{};
            mem.read(kGuestSrcPtr, buf, 32);
            std::memset(cpu.xmm[2], 0x42, 16);
            std::memset(cpu.ymm_hi[2], 0x42, 16);
            cpu.xmm[2][3] = buf[3];
            cpu.ymm_hi[2][7] = buf[16 + 7];
        }
    });

    c.push_back({
        "simd_avx2_arith_mem", "simd_avx2",
        "VMOVDQU load + VPADDD ymm + VMOVDQU store",
        {
            0xc5, 0xfe, 0x6f, 0x06,             // vmovdqu ymm0, [rsi]
            0xc5, 0xfd, 0xfe, 0xc1,             // vpaddd ymm0, ymm0, ymm1
            0xc5, 0xfe, 0x7f, 0x07,             // vmovdqu [rdi], ymm0
        },
        64, false, {}
    });

    c.push_back({
        "simd_ssse3_pshufb", "simd_avx2",
        "MOVDQU load + PSHUFB + PADDD + MOVDQU store",
        {
            0xf3, 0x0f, 0x6f, 0x06,             // movdqu xmm0, [rsi]
            0x66, 0x0f, 0x38, 0x00, 0xc1,       // pshufb xmm0, xmm1
            0x66, 0x0f, 0xfe, 0xc2,             // paddd xmm0, xmm2
            0xf3, 0x0f, 0x7f, 0x07,             // movdqu [rdi], xmm0
        },
        64, false,
        [](Cpu& cpu, Memory&) {
            const std::uint8_t mask[16]{15, 14, 13, 12, 0x80, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
            std::memcpy(cpu.xmm[1], mask, 16);
        }
    });

    c.push_back({
        "simd_sse2_movemask", "simd_avx2",
        "MOVDQU + PCMPEQB + PMOVMSKB + OR",
        {
            0xf3, 0x0f, 0x6f, 0x06,             // movdqu xmm0, [rsi]
            0x66, 0x0f, 0x74, 0xc1,             // pcmpeqb xmm0, xmm1
            0x66, 0x0f, 0xd7, 0xc0,             // pmovmskb eax, xmm0
            0x09, 0xc2,                         // or edx, eax
        },
        64, false,
        [](Cpu& cpu, Memory& mem) {
            std::uint8_t buf[16]{};
            mem.read(kGuestSrcPtr, buf, 16);
            std::memset(cpu.xmm[1], 0x99, 16);
            cpu.xmm[1][0] = buf[0];
            cpu.xmm[1][15] = buf[15];
        }
    });

    // --- 4. Scalar & packed FP blocks ---
    c.push_back({
        "fp_scalar_addss_mulsd", "fp",
        "ADDSS + MULSD + UCOMISD + JA",
        {
            0xf3, 0x0f, 0x58, 0xc1,             // addss xmm0, xmm1
            0xf2, 0x0f, 0x59, 0xd3,             // mulsd xmm2, xmm3
            0x66, 0x0f, 0x2e, 0xd4,             // ucomisd xmm2, xmm4
            0x77, 0x08,                         // ja +8
        },
        64, false, {}
    });

    c.push_back({
        "fp_avx2_fma_cvt", "fp",
        "VFMADD231PS ymm0,ymm1,ymm2 + VCVTTPS2DQ ymm3,ymm0",
        {
            0xc4, 0xe2, 0x75, 0xb8, 0xc2,       // vfmadd231ps ymm0, ymm1, ymm2
            0xc5, 0xfe, 0x5b, 0xd8,             // vcvttps2dq ymm3, ymm0
        },
        64, false,
        [](Cpu& cpu, Memory&) {
            const float a[8]{1.25f, -2.5f, 3.75f, 4.5f, -5.25f, 6.5f, -7.75f, 8.25f};
            const float b[8]{2.0f, 3.0f, -1.5f, 0.5f, 1.5f, -2.0f, 0.25f, 4.0f};
            const float d[8]{0.5f, -1.0f, 2.25f, 3.0f, -4.0f, 5.5f, 6.0f, -7.5f};
            std::memcpy(cpu.xmm[0], a, 16);
            std::memcpy(cpu.ymm_hi[0], a + 4, 16);
            std::memcpy(cpu.xmm[1], b, 16);
            std::memcpy(cpu.ymm_hi[1], b + 4, 16);
            std::memcpy(cpu.xmm[2], d, 16);
            std::memcpy(cpu.ymm_hi[2], d + 4, 16);
        }
    });

    c.push_back({
        "fp_sse2_packed_cvt", "fp",
        "ADDPS + MULPS + CVTTPS2DQ",
        {
            0x0f, 0x58, 0xc1,                   // addps xmm0, xmm1
            0x0f, 0x59, 0xc2,                   // mulps xmm0, xmm2
            0xf3, 0x0f, 0x5b, 0xd8,             // cvttps2dq xmm3, xmm0
        },
        64, false,
        [](Cpu& cpu, Memory&) {
            const float v2[4]{1.5f, -2.0f, 0.75f, 4.25f};
            std::memcpy(cpu.xmm[2], v2, 16);
        }
    });

    c.push_back({
        "fp_scalar_mem", "fp",
        "MOVSS load + ADDSS [rsi+4] + MULSS + MOVSS store",
        {
            0xf3, 0x0f, 0x10, 0x06,             // movss xmm0, [rsi]
            0xf3, 0x0f, 0x58, 0x46, 0x04,       // addss xmm0, [rsi + 4]
            0xf3, 0x0f, 0x59, 0xc1,             // mulss xmm0, xmm1
            0xf3, 0x0f, 0x11, 0x07,             // movss [rdi], xmm0
        },
        64, false,
        [](Cpu& cpu, Memory& mem) {
            const float pair[2]{3.5f, -1.25f};
            mem.write(kGuestSrcPtr, pair, sizeof(pair));
            const float scale = 2.5f;
            std::memcpy(cpu.xmm[1], &scale, sizeof(scale));
        }
    });

    // --- 5. Call/return & indirect jump blocks ---
    c.push_back({
        "ctrl_direct_call", "control",
        "SUB rsp,0x28 + LEA rcx,[rdi+0x10] + CALL rel32",
        {
            0x48, 0x83, 0xec, 0x28,             // sub rsp, 0x28
            0x48, 0x8d, 0x4f, 0x10,             // lea rcx, [rdi + 0x10]
            0xe8, 0x40, 0x00, 0x00, 0x00,       // call +0x40
        },
        64, false, {}
    });

    c.push_back({
        "ctrl_ret_epilogue", "control",
        "MOV rax,rcx + ADD rsp,0x20 + POP rbx + RET",
        {
            0x48, 0x89, 0xc8,                   // mov rax, rcx
            0x48, 0x83, 0xc4, 0x20,             // add rsp, 0x20
            0x5b,                               // pop rbx
            0xc3,                               // ret
        },
        64, false, {}
    });

    c.push_back({
        "ctrl_indirect_jmp", "control",
        "MOV rax,[rdi+rcx*8] + JMP rax",
        {
            0x48, 0x8b, 0x04, 0xcf,             // mov rax, [rdi + rcx*8]
            0xff, 0xe0,                         // jmp rax
        },
        64, false, {}
    });

    c.push_back({
        "ctrl_indirect_call", "control",
        "PUSH rbp + MOV rbp,rsp + CALL qword [rdi+0x18]",
        {
            0x55,                               // push rbp
            0x48, 0x89, 0xe5,                   // mov rbp, rsp
            0xff, 0x57, 0x18,                   // call qword [rdi + 0x18]
        },
        64, false, {}
    });

    return c;
}

// ============================================================================
// Part 6: CLI Driver, Table & JSON Reporting
// ============================================================================

struct Options {
    bool json{false};
    bool disasm{false};
    bool no_exec{false};
    bool force_checked{false};
    bool verbose{false};
    bool show_linked{false};
    bool guard{false};
    std::string mode{"both"}; // plain | ordered | both
    std::string filter;
    std::string hex_input;
    std::optional<std::uint64_t> state;
    std::string objdump_path;
};

void print_usage() {
    std::cout
        << "Usage: jitlab.exe [options]\n"
        << "Options:\n"
        << "  --mode <plain|ordered|both>  Lowering mode(s) to evaluate (default: both)\n"
        << "  --filter <substr>            Only run corpus blocks matching substring\n"
        << "  --hex <bytes>                Decode, lower & verify custom x64 hex bytes\n"
        << "  --state <n>                  Start --hex from the random state of a --stress-diff failure\n"
        << "  --json                       Emit machine-readable JSON report\n"
        << "  --disasm                     Disassemble emitted ARM64 via llvm-objdump\n"
        << "  --objdump <path>             Path to llvm-objdump.exe\n"
        << "  --linked                     Include linked=true word counts in table\n"
        << "  --checked                    Zero flat_table (force all flat accesses to slow path)\n"
        << "  --guard                      Lower plain linked code for the guarded alias, and run it with\n"
        << "                               the alias open and with every access to it faulting\n"
        << "  --no-exec                    Skip ReferenceEngine differential execution\n"
        << "  --bench-lower <rounds>       Time lower_into on predecoded blocks, with --linked/--guard as selected\n"
        << "  --stress-fit <n>             Lower 64-instruction blocks of every supported instruction form and n\n"
        << "                               random ones in all modes. Fails if one does not fit\n"
        << "  --stress-diff <n>            Run n random blocks against the interpreter, with operands that cross\n"
           "                               pages, some of which are read-only or not accessible\n"
        << "  --seed <n>                   Seed of the stress modes (default: 1)\n"
        << "  --verbose                    Print decoded x64 ops and failure diagnostics\n"
        << "  --help                       Show this help message\n";
}

// Time the same lowering entry point as the engine, excluding decoding,
// publication and execution. Keep the output buffer across translations.
void bench_lower(const std::vector<CorpusCase>& cases, const Options& opt, unsigned rounds) {
    Memory code;
    code.map(kGuestCodeBase, 0x4000, Read | Write | Execute);
    std::vector<std::vector<Decoded>> corpus;
    for (const auto& tc : cases) corpus.push_back(decode_block_bytes(code, kGuestCodeBase, tc.bytes));
    std::vector<std::uint32_t> out;
    for (bool ordered : {false, true}) {
        if (opt.mode == (ordered ? "plain" : "ordered")) continue;
        const auto guard = opt.guard && !ordered ? jit::Guard::On : jit::Guard::Off;
        const auto pass = [&] {
            std::uint64_t words = 0;
            for (const auto& block : corpus) {
                jit::lower_into(block, out, opt.show_linked, ordered, false, guard);
                words += out.size();
            }
            return words;
        };
        const auto expected = pass();
        std::uint64_t words = 0;
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < rounds; ++i) words += pass();
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        if (words != expected * rounds) throw std::logic_error("inconsistent lowering size");
        const auto blocks = corpus.size() * rounds;
        std::cout << "[bench-lower] " << (ordered ? "ordered" : "plain")
                  << (opt.show_linked ? " linked" : " standalone") << (guard == jit::Guard::On ? " guard" : "")
                  << " blocks=" << blocks << " words=" << words << " seconds=" << elapsed.count()
                  << " blocks/s=" << static_cast<std::uint64_t>(blocks / elapsed.count()) << "\n";
    }
}

ModeReport analyze_mode(const CorpusCase& tc, std::span<const Decoded> decoded,
                        bool ordered, const Options& opt) {
    ModeReport rep{};
    rep.ordered = ordered;
    rep.words = jit::lower(decoded, /*linked=*/false, /*ordered=*/ordered);
    const bool guard = opt.guard && !ordered;
    rep.linked_words = jit::lower(decoded, /*linked=*/true, /*ordered=*/ordered, /*guest=*/false,
                                  guard ? jit::Guard::On : jit::Guard::Off);

    const auto [hot, cold] = split_hot_cold(rep.words);
    const auto [lhot, lcold] = split_hot_cold(rep.linked_words);

    rep.metrics.guest_bytes = tc.bytes.size();
    rep.metrics.guest_insns = decoded.size();
    rep.metrics.hot_words = hot;
    rep.metrics.cold_words = cold;
    rep.metrics.total_words = hot + cold;
    rep.metrics.linked_hot_words = lhot;
    rep.metrics.linked_cold_words = lcold;
    rep.metrics.linked_total_words = lhot + lcold;
    // Both the general emitter and Loop::compile can emit a local back edge.
    rep.metrics.lowered_as_loop = decoded.back().op == Op::Jcc && decoded.back().dst.imm == decoded.front().rip &&
        std::ranges::any_of(std::span(rep.words).first(hot), [](std::uint32_t w) {
            return (w & 0xff800010u) == 0x54800000u; // B.cond with a negative displacement
        });
    rep.metrics.helpers = count_helpers(rep.words);
    rep.metrics.code_hash = hash_normalized_a64(rep.words, kGuestCodeBase);

    if (!opt.no_exec) {
        rep.diff = run_differential(tc, rep.words, opt.force_checked);
        if (jit::has_chain_meta(rep.linked_words)) {
            // The last of these runs is the one in the table.
            using Run = std::pair<Entered, Alias>;
            const auto runs = guard ? std::vector<Run>{{Entered::Guarded, Alias::Closed}, {Entered::Linked, Alias::Closed},
                                                       {Entered::Guarded, Alias::Open}, {Entered::Linked, Alias::Open}}
                                    : std::vector<Run>{{Entered::Guarded, Alias::None}, {Entered::Linked, Alias::None}};
            for (const auto& [entered, alias] : runs) {
                rep.linked_diff = run_differential(tc, rep.linked_words, opt.force_checked, entered, alias);
                if (rep.linked_diff.status != ExecStatus::Pass) break;
            }
        }
    }
    return rep;
}

void print_json(const std::vector<BlockReport>& reports) {
    std::cout << "{\n  \"blocks\": [\n";
    for (std::size_t bi = 0; bi < reports.size(); ++bi) {
        const auto& b = reports[bi];
        std::cout << "    {\n";
        std::cout << "      \"name\": \"" << json_escape(b.name) << "\",\n";
        std::cout << "      \"category\": \"" << json_escape(b.category) << "\",\n";
        std::cout << "      \"description\": \"" << json_escape(b.description) << "\",\n";
        std::cout << "      \"guest_bytes\": " << b.raw_bytes.size() << ",\n";
        std::cout << "      \"guest_insns\": " << b.decoded.size() << ",\n";
        std::cout << "      \"modes\": [\n";
        for (std::size_t mi = 0; mi < b.modes.size(); ++mi) {
            const auto& m = b.modes[mi];
            const double ratio = m.metrics.guest_insns
                                     ? static_cast<double>(m.metrics.total_words) /
                                           static_cast<double>(m.metrics.guest_insns)
                                     : 0.0;
            std::cout << "        {\n";
            std::cout << "          \"mode\": \"" << (m.ordered ? "ordered" : "plain") << "\",\n";
            std::cout << "          \"lowered_as_loop\": " << (m.metrics.lowered_as_loop ? "true" : "false") << ",\n";
            std::cout << "          \"hot_words\": " << m.metrics.hot_words << ",\n";
            std::cout << "          \"cold_words\": " << m.metrics.cold_words << ",\n";
            std::cout << "          \"total_words\": " << m.metrics.total_words << ",\n";
            std::cout << "          \"linked_hot_words\": " << m.metrics.linked_hot_words << ",\n";
            std::cout << "          \"linked_cold_words\": " << m.metrics.linked_cold_words << ",\n";
            std::cout << "          \"linked_total_words\": " << m.metrics.linked_total_words << ",\n";
            std::cout << "          \"words_per_insn\": " << std::fixed << std::setprecision(2) << ratio << ",\n";
            std::cout << "          \"helpers\": {"
                      << "\"vector_io\": " << m.metrics.helpers.vector_io
                      << ", \"commit_fp\": " << m.metrics.helpers.commit_fp
                      << ", \"slow_mem\": " << m.metrics.helpers.slow_mem
                      << ", \"other\": " << m.metrics.helpers.other << "},\n";
            std::cout << "          \"code_hash\": \"" << hex64(m.metrics.code_hash) << "\",\n";
            std::cout << "          \"diff\": {"
                      << "\"status\": \"" << status_name(m.diff.status) << "\""
                      << ", \"retired\": " << m.diff.jit_retired
                      << ", \"a64_steps\": " << m.diff.a64_steps
                      << ", \"dyn_helpers\": {"
                      << "\"vector_io\": " << m.diff.dyn_helpers.vector_io
                      << ", \"commit_fp\": " << m.diff.dyn_helpers.commit_fp
                      << ", \"slow_mem\": " << m.diff.dyn_helpers.slow_mem
                      << ", \"other\": " << m.diff.dyn_helpers.other << "}";
            if (!m.diff.detail.empty()) {
                std::cout << ", \"detail\": \"" << json_escape(m.diff.detail) << "\"";
            }
            std::cout << "},\n          \"linked_diff\": {"
                      << "\"status\": \"" << status_name(m.linked_diff.status) << "\""
                      << ", \"retired\": " << m.linked_diff.jit_retired
                      << ", \"a64_steps\": " << m.linked_diff.a64_steps;
            if (!m.linked_diff.detail.empty()) {
                std::cout << ", \"detail\": \"" << json_escape(m.linked_diff.detail) << "\"";
            }
            std::cout << "}\n";
            std::cout << "        }" << (mi + 1 < b.modes.size() ? "," : "") << "\n";
        }
        std::cout << "      ]\n";
        std::cout << "    }" << (bi + 1 < reports.size() ? "," : "") << "\n";
    }
    std::cout << "  ]\n}\n";
}

void print_table(const std::vector<BlockReport>& reports, const Options& opt) {
    std::cout << std::left
              << std::setw(23) << "Block"
              << std::setw(8)  << "Mode"
              << std::right
              << std::setw(5)  << "x64B"
              << std::setw(5)  << "Insn"
              << std::setw(6)  << "Hot"
              << std::setw(6)  << "Cold"
              << std::setw(6)  << "Tot"
              << std::setw(7)  << "W/In";
    if (opt.show_linked) std::cout << std::setw(7) << "LnkTot";
    std::cout << "  "
              << std::setw(4) << "vIO"
              << std::setw(4) << "cFP"
              << std::setw(4) << "sMm"
              << std::setw(4) << "Oth"
              << "  " << std::left << std::setw(17) << "Hash(FNV64)"
              << std::setw(10) << "Diff"
              << std::right << std::setw(7) << "A64Op";
    if (opt.show_linked) std::cout << "  " << std::left << std::setw(10) << "LnkDiff" << std::right << std::setw(7) << "LnkOp";
    std::cout << "\n";

    const int width = 116 + (opt.show_linked ? 26 : 0);
    std::cout << std::string(width, '-') << "\n";

    struct Totals {
        std::size_t blocks{}, guest_bytes{}, guest_insns{}, hot{}, cold{}, total{}, linked_total{};
        HelperCounts helpers{};
        std::size_t pass{}, fail{}, unsup{}, err{}, skip{}, linked_pass{}, linked_fail{};
        std::uint64_t steps{}, linked_steps{};
    };
    Totals plain_tot{}, ord_tot{};

    for (const auto& b : reports) {
        for (const auto& m : b.modes) {
            auto& t = m.ordered ? ord_tot : plain_tot;
            ++t.blocks;
            t.guest_bytes += m.metrics.guest_bytes;
            t.guest_insns += m.metrics.guest_insns;
            t.hot += m.metrics.hot_words;
            t.cold += m.metrics.cold_words;
            t.total += m.metrics.total_words;
            t.linked_total += m.metrics.linked_total_words;
            t.helpers.vector_io += m.metrics.helpers.vector_io;
            t.helpers.commit_fp += m.metrics.helpers.commit_fp;
            t.helpers.slow_mem += m.metrics.helpers.slow_mem;
            t.helpers.other += m.metrics.helpers.other;
            t.steps += m.diff.a64_steps;
            t.linked_steps += m.linked_diff.a64_steps;
            t.linked_pass += m.linked_diff.status == ExecStatus::Pass;
            t.linked_fail += m.linked_diff.status != ExecStatus::Pass && m.linked_diff.status != ExecStatus::Skipped;
            switch (m.diff.status) {
            case ExecStatus::Pass: ++t.pass; break;
            case ExecStatus::Mismatch: ++t.fail; break;
            case ExecStatus::UnsupportedA64: ++t.unsup; break;
            case ExecStatus::RuntimeError: ++t.err; break;
            case ExecStatus::Skipped: ++t.skip; break;
            }

            const double ratio = m.metrics.guest_insns
                                     ? static_cast<double>(m.metrics.total_words) /
                                           static_cast<double>(m.metrics.guest_insns)
                                     : 0.0;
            std::string mode_tag = m.ordered ? "tso" : (m.metrics.lowered_as_loop ? "loop" : "plain");

            std::cout << std::left
                      << std::setw(23) << b.name
                      << std::setw(8)  << mode_tag
                      << std::right
                      << std::setw(5)  << m.metrics.guest_bytes
                      << std::setw(5)  << m.metrics.guest_insns
                      << std::setw(6)  << m.metrics.hot_words
                      << std::setw(6)  << m.metrics.cold_words
                      << std::setw(6)  << m.metrics.total_words
                      << std::setw(7)  << std::fixed << std::setprecision(1) << ratio;
            if (opt.show_linked) std::cout << std::setw(7) << m.metrics.linked_total_words;
            std::cout << "  "
                      << std::setw(4) << m.metrics.helpers.vector_io
                      << std::setw(4) << m.metrics.helpers.commit_fp
                      << std::setw(4) << m.metrics.helpers.slow_mem
                      << std::setw(4) << m.metrics.helpers.other
                      << "  " << std::left << std::setw(17) << hex64(m.metrics.code_hash)
                      << std::setw(10) << status_name(m.diff.status)
                      << std::right << std::setw(7) << m.diff.a64_steps;
            if (opt.show_linked)
                std::cout << "  " << std::left << std::setw(10) << status_name(m.linked_diff.status)
                          << std::right << std::setw(7) << m.linked_diff.a64_steps;
            std::cout << "\n";

            for (const auto* diff : {&m.diff, &m.linked_diff}) {
                if (!diff->detail.empty() && (opt.verbose || diff->status != ExecStatus::Pass))
                    std::cout << "    -> " << (diff == &m.diff ? "" : "linked: ") << diff->detail << "\n";
            }
        }
    }

    std::cout << std::string(width, '-') << "\n";
    auto print_tot = [&](const char* label, const Totals& t) {
        if (!t.blocks) return;
        const double ratio = t.guest_insns
                                 ? static_cast<double>(t.total) / static_cast<double>(t.guest_insns)
                                 : 0.0;
        std::cout << std::left
                  << std::setw(23) << label
                  << std::setw(8)  << (std::to_string(t.blocks) + "blk")
                  << std::right
                  << std::setw(5)  << t.guest_bytes
                  << std::setw(5)  << t.guest_insns
                  << std::setw(6)  << t.hot
                  << std::setw(6)  << t.cold
                  << std::setw(6)  << t.total
                  << std::setw(7)  << std::fixed << std::setprecision(1) << ratio;
        if (opt.show_linked) std::cout << std::setw(7) << t.linked_total;
        std::cout << "  "
                  << std::setw(4) << t.helpers.vector_io
                  << std::setw(4) << t.helpers.commit_fp
                  << std::setw(4) << t.helpers.slow_mem
                  << std::setw(4) << t.helpers.other
                  << "  " << std::left << "PASS=" << t.pass
                  << " FAIL=" << t.fail
                  << " UNSUP=" << t.unsup
                  << " ERR=" << t.err
                  << " A64Op=" << t.steps
                  << " LINKED PASS=" << t.linked_pass << " FAIL=" << t.linked_fail
                  << " LnkOp=" << t.linked_steps
                  << "\n";
    };
    print_tot("TOTAL (plain)", plain_tot);
    print_tot("TOTAL (ordered/TSO)", ord_tot);

    if (opt.disasm || opt.verbose) {
        const std::string objdump = find_objdump(opt.objdump_path);
        for (const auto& b : reports) {
            std::cout << "\n=== " << b.name << " (" << b.description << ") ===\n";
            if (opt.verbose || opt.disasm) {
                std::cout << "  x64 decoded (" << b.decoded.size() << " insns, "
                          << b.raw_bytes.size() << " bytes):\n";
                for (const auto& d : b.decoded) {
                    std::cout << "    0x" << std::hex << d.rip << std::dec << ": "
                              << op_name(d.op) << " (" << (d.next - d.rip) << "B)";
                    if (d.op == Op::Simd) {
                        std::cout << " [map=" << static_cast<unsigned>(d.simd_map)
                                  << " var=0x" << std::hex << d.variant << std::dec
                                  << " vec=" << d.vector_bits << "b"
                                  << (d.vex ? " VEX" : "") << "]";
                    }
                    std::cout << "\n";
                }
            }
            if (opt.disasm) {
                for (const auto& m : b.modes) {
                    std::cout << "  -- ARM64 (" << (m.ordered ? "ordered/TSO" : "plain")
                              << ", hot=" << m.metrics.hot_words
                              << ", cold=" << m.metrics.cold_words
                              << ", hash=" << hex64(m.metrics.code_hash) << ") --\n";
                    print_disassembly(m.words, objdump);
                    if (opt.show_linked) {
                        std::cout << "  -- linked --\n";
                        print_disassembly(m.linked_words, objdump);
                    }
                }
            }
        }
    }
}

// ============================================================================
// Part 7: Stress over every supported instruction form
// ============================================================================

struct Random {
    std::uint64_t state;
    std::uint64_t next() {
        std::uint64_t z = state += 0x9e3779b97f4a7c15ULL;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    unsigned below(unsigned n) { return static_cast<unsigned>(next() % n); }
};

struct Form {
    std::vector<std::uint8_t> bytes;
    Decoded d;
};

// One encoding for each supported operation and shape of its operands, found by
// decoding the opcode maps. Memory operands lie in the mapped data and stack.
std::vector<Form> instruction_forms(Random& rng) {
    Memory mem;
    mem.map(kGuestCodeBase, 0x1000, Read | Write | Execute);
    std::map<std::array<unsigned, 16>, Form> forms;
    const auto shape = [](const Operand& o) {
        const auto& m = o.mem;
        return static_cast<unsigned>(o.kind) | o.width << 4 | o.high << 16 |
               (o.kind == Kind::Mem ? (m.base != no_reg) << 17 | (m.index != no_reg) << 18 | m.rip_relative << 19 : 0) |
               (o.kind == Kind::Reg ? (o.reg >= jit::regs::pinned_count) << 20 : 0);
    };
    const auto attempt = [&](std::vector<std::uint8_t> head, unsigned reg, unsigned mode) {
        static constexpr std::array<std::uint8_t, 4> kPointers{6, 7, 3, 5}; // RSI, RDI, RBX, RBP
        const auto rm = kPointers[rng.below(4)];
        const auto field = static_cast<std::uint8_t>(reg << 3);
        const auto disp = [&](unsigned bytes) {
            const unsigned value = rng.below(bytes == 1 ? 0x70 : 0xc00);
            for (unsigned i = 0; i < bytes; ++i) head.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
        };
        switch (mode) {
        case 0: head.push_back(static_cast<std::uint8_t>(0xc0 | field | rng.below(8))); break;
        case 1: head.push_back(0x40 | field | rm); disp(1); break;
        case 2: head.push_back(0x80 | field | rm); disp(4); break;
        case 3: head.push_back(0x44 | field); head.push_back(static_cast<std::uint8_t>(0x08 | rm)); disp(1); break; // + RCX
        default: head.push_back(0x44 | field); head.push_back(0x24); disp(1); break;                              // RSP
        }
        for (unsigned i = 0; i < 9; ++i) head.push_back(static_cast<std::uint8_t>(rng.below(256)));
        head.resize(15);
        mem.write(kGuestCodeBase, head.data(), head.size());
        Decoded d;
        try {
            d = decode(mem, kGuestCodeBase);
        } catch (const std::exception&) {
            return;
        }
        if (!jit::supported(d)) return;
        const unsigned aux = d.op == Op::Simd || d.op == Op::Enter ? static_cast<unsigned>(d.aux.imm & 255) : 0;
        const std::array<unsigned, 16> key{
            static_cast<unsigned>(d.op), d.variant, d.simd_map, d.vex, d.rex_w, d.vector_bits, d.lock, d.rep, d.addr32,
            shape(d.dst), shape(d.src), shape(d.aux), d.op == Op::Simd ? d.cc : 0u, aux & 15u, 0, 0};
        head.resize(static_cast<std::size_t>(d.next - d.rip));
        forms.try_emplace(key, Form{std::move(head), d});
    };
    static constexpr std::array<int, 4> kPrefixes{-1, 0x66, 0xf2, 0xf3};
    static constexpr std::array<int, 4> kRex{-1, 0x48, 0x44, 0x41};
    static constexpr std::array<std::array<int, 2>, 4> kMaps{{{-1, -1}, {0x0f, -1}, {0x0f, 0x38}, {0x0f, 0x3a}}};
    for (unsigned op = 0; op < 256; ++op)
        for (unsigned reg = 0; reg < 8; ++reg)
            for (const unsigned mode : {0u, 1u + rng.below(4)}) {
                for (const auto& map : kMaps)
                    for (const int prefix : kPrefixes)
                        for (const int rex : kRex)
                            for (const bool lock : {false, true}) {
                                if (lock && (prefix > 0 || !mode || map[1] > 0)) continue;
                                std::vector<std::uint8_t> head;
                                for (const int b : {lock ? 0xf0 : -1, prefix, rex, map[0], map[1], static_cast<int>(op)})
                                    if (b >= 0) head.push_back(static_cast<std::uint8_t>(b));
                                attempt(std::move(head), reg, mode);
                            }
                for (unsigned vex = 0; vex < 3 * 16; ++vex) { // map, then W, L and pp
                    const auto low = vex & 15u;
                    attempt({0xc4, static_cast<std::uint8_t>(0x60 | (rng.below(2) << 7) | (vex / 16 + 1)),
                             static_cast<std::uint8_t>((low & 8) << 4 | rng.below(16) << 3 | (low & 7)),
                             static_cast<std::uint8_t>(op)}, reg, mode);
                    attempt({0xc4, static_cast<std::uint8_t>(0x60 | (rng.below(2) << 7) | (vex / 16 + 1)),
                             static_cast<std::uint8_t>((low & 8) << 4 | 0x78 | (low & 7)),
                             static_cast<std::uint8_t>(op)}, reg, mode);
                }
            }
    std::vector<Form> out;
    out.reserve(forms.size());
    for (auto& [_, form] : forms) out.push_back(std::move(form));
    return out;
}

std::string describe(const Decoded& d) {
    std::ostringstream os;
    os << op_name(d.op) << "#" << static_cast<unsigned>(d.op);
    if (d.op == Op::Simd)
        os << "[" << (d.vex ? "v" : "") << unsigned{d.simd_map} << ":" << std::hex << d.variant << std::dec << "/"
           << d.vector_bits << "]";
    if (d.lock) os << " lock";
    for (const auto* o : {&d.dst, &d.src, &d.aux}) {
        static constexpr const char* kKinds[]{"-", "r", "i", "m", "x", "mm"};
        os << " " << kKinds[static_cast<unsigned>(o->kind)] << o->width;
    }
    return os.str();
}

// Lower blocks of the full 64 instructions in every mode. All of them have to
// fit, whatever they contain. Careful code keeps nothing from one instruction
// to the next, so it fits any block if it fits 64 of each form.
int stress_fit(Random& rng, unsigned random_blocks) {
    const auto forms = instruction_forms(rng);
    std::vector<const Form*> inside, last;
    for (const auto& f : forms) (jit::ends_block(f.d, true) ? last : inside).push_back(&f);
    std::vector<const Form*> crowded; // vector loads, and FP that starts a group
    for (const auto* f : inside)
        if (f->d.op == Op::Simd && f->d.dst.kind == Kind::Xmm && !f->d.mmx()) crowded.push_back(f);

    struct Failure { unsigned count{}; std::string example; };
    struct Result {
        std::map<std::string, Failure> failures;
        std::size_t blocks{}, largest{};
        std::string largest_name;
    };
    const auto lower = [](Result& to, std::span<const Decoded> block, const std::string& name, bool careful) {
        for (unsigned mode = 0; mode < 8; ++mode) {
            const bool linked = mode & 1, ordered = mode & 2, guest = mode & 4;
            if (guest && !linked) continue;
            for (const auto guard : {jit::Guard::Off, jit::Guard::On}) {
                if (guard == jit::Guard::On && (!linked || ordered)) continue;
                ++to.blocks;
                try {
                    const auto words = jit::lower(block, linked, ordered, guest, guard, careful);
                    if (words.size() > to.largest) {
                        to.largest = words.size();
                        to.largest_name = name;
                    }
                    if (linked) (void)jit::linked_block(words);
                } catch (const std::exception& e) {
                    auto& f = to.failures[e.what()];
                    if (!f.count++) f.example = name + (linked ? " linked" : "") + (ordered ? " ordered" : "") +
                        (guest ? " guest" : "") + (guard == jit::Guard::On ? " guarded" : "") + (careful ? " careful" : "");
                }
            }
        }
    };
    std::vector<std::pair<std::vector<Decoded>, std::string>> work;
    const auto add = [&](std::vector<Decoded> block, std::string name) {
        Va pc = kGuestCodeBase;
        for (auto& d : block) {
            const Va length = d.next - d.rip;
            d.rip = pc;
            d.next = pc += length;
        }
        work.emplace_back(std::move(block), std::move(name));
    };
    for (const auto* f : inside) // the same instruction again and again
        add(std::vector<Decoded>(64, f->d), "64x " + describe(f->d));
    for (const auto* f : last) {
        std::vector<Decoded> block(63, inside[rng.below(static_cast<unsigned>(inside.size()))]->d);
        block.push_back(f->d);
        add(std::move(block), "63x + " + describe(f->d));
    }
    for (unsigned i = 0; i < random_blocks; ++i) {
        const auto& from = i & 1 ? crowded : inside;
        std::vector<Decoded> block;
        for (unsigned n = 0; n < 64; ++n) block.push_back(from[rng.below(static_cast<unsigned>(from.size()))]->d);
        if (i & 2) block.back() = last[rng.below(static_cast<unsigned>(last.size()))]->d;
        add(std::move(block), "random block " + std::to_string(i) + (i & 1 ? " (vectors)" : ""));
    }
    std::vector<Result> results(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u));
    {
        std::atomic<std::size_t> next{};
        std::vector<std::jthread> threads;
        for (auto& to : results) threads.emplace_back([&] {
            for (std::size_t i; (i = next++) < work.size();)
                for (const bool careful : {false, true}) lower(to, work[i].first, work[i].second, careful);
        });
    }
    Result all;
    for (const auto& one : results) {
        all.blocks += one.blocks;
        if (one.largest > all.largest) {
            all.largest = one.largest;
            all.largest_name = one.largest_name;
        }
        for (const auto& [what, f] : one.failures) {
            auto& to = all.failures[what];
            if (!to.count) to.example = f.example;
            to.count += f.count;
        }
    }
    const auto& failures = all.failures;
    std::cout << "[stress-fit] " << forms.size() << " forms, " << all.blocks << " blocks of 64 lowered, largest "
              << all.largest << " words (" << all.largest_name << ")\n";
    for (const auto& [what, f] : failures)
        std::cout << "  FAIL x" << f.count << ": " << what << " <- " << f.example << "\n";
    std::cout << (failures.empty() ? "[stress-fit] PASS\n" : "[stress-fit] FAIL\n");
    return failures.empty() ? 0 : 1;
}

// Pointers just below page boundaries, some of which lead to pages without
// some rights, and otherwise random state.
void random_state(std::uint64_t seed, Cpu& cpu, Memory& mem) {
    Random rng{seed};
    const auto floating = [&](std::uint8_t* out) {
        for (unsigned i = 0; i < 4; ++i) {
            const float value = static_cast<float>(static_cast<int>(rng.below(4096)) - 2048) / 16.0f;
            std::memcpy(out + 4 * i, &value, 4);
        }
        if (rng.below(2)) {
            const double value = static_cast<double>(rng.below(4096)) / 32.0;
            std::memcpy(out + 8 * rng.below(2), &value, 8);
        }
    };
    const auto fill = [&](std::uint8_t* out, bool numbers) {
        if (numbers) return floating(out);
        for (unsigned i = 0; i < 2; ++i) {
            const auto value = rng.next();
            std::memcpy(out + 8 * i, &value, 8);
        }
    };
    const bool numbers = rng.below(4) != 0;
    std::vector<std::uint8_t> bytes(kGuestDataSize);
    for (const Va base : {kGuestStackBase, kGuestDataBase}) {
        for (std::size_t i = 0; i < bytes.size(); i += 16) fill(bytes.data() + i, numbers);
        mem.write(base, bytes.data(), bytes.size());
    }
    for (unsigned i = 0; i < 16; ++i) {
        fill(cpu.xmm[i], numbers);
        fill(cpu.ymm_hi[i], numbers);
        cpu.gpr[i] = rng.next() >> rng.below(64);
    }
    const bool aligned = rng.below(4) == 0;
    const auto pointer = [&](Va base) {
        const Va at = base + page_size * (1 + rng.below(3)) - rng.below(0xa0);
        return aligned ? at & ~Va{31} : at;
    };
    for (const auto r : {Rsi, Rdi, Rbx, R11, R13, R14, R15}) cpu.gpr[r] = pointer(kGuestDataBase);
    for (const auto r : {Rsp, Rbp}) cpu.gpr[r] = pointer(kGuestStackBase);
    if (rng.below(4) == 0) cpu.gpr[Rdi] = cpu.gpr[Rsi] + rng.below(48); // overlapping copies
    cpu.gpr[Rcx] = rng.below(rng.below(4) ? 16 : 200);
    cpu.rflags = 0x202 | (rng.next() & 0x8d5) | (rng.below(8) ? 0 : 0x400);
    cpu.mxcsr = 0x1f80 | rng.below(64);
    if (rng.below(8) == 0) cpu.mxcsr = (cpu.mxcsr ^ rng.below(0x10000)) | 0x1f80;
    if (rng.below(2)) {
        const Va page = (rng.below(4) ? kGuestDataBase : kGuestStackBase) + page_size * rng.below(4);
        mem.protect(page, page_size, rng.below(2) ? static_cast<unsigned>(Read) : static_cast<unsigned>(None));
    }
}

// Small sequences that the random generator rarely assembles. Keep these
// separate from both the scored corpus and the seeded random block stream.
bool check_emitter_sequences() {
    Memory code;
    code.map(kGuestCodeBase, 0x4000, Read | Write | Execute);
    unsigned tests = 0, failures = 0;
    {
        Memory m;
        m.map(kGuestSrcPtr,2 * page_size,Read | Write);
        std::exception_ptr error;
        jit::NativeFrame native{jit::frame(m,error,1),{}};
        Memory::Batch batch(m);
        std::array<jit::TlbEntry,jit::read_tlb_size> reads{};
        std::array<jit::TlbEntry,jit::write_tlb_size> writes{};
        native.chain.read_tlb = reads.data();
        native.chain.write_tlb = writes.data();
        native.chain.tlb_tag_hi = Va{3} << 36;
        auto& frame = native.frame;
        frame.batch = &batch;
        frame.load = frame.stubs->fast_load;
        frame.store = frame.stubs->fast_store;
        jit::vector_memory(&frame,kGuestSrcPtr+3,16,kGuestCodeBase);
        jit::vector_memory(&frame,kGuestDstPtr+7,16 | 0x80,kGuestCodeBase);
        const auto src = kGuestSrcPtr >> 12, dst = kGuestDstPtr >> 12;
        const auto& r = reads[src % reads.size()];
        const auto& w = writes[dst % writes.size()];
        if (error || !r.host || !w.host || r.tag != (native.chain.tlb_tag_hi | src) ||
            w.tag != (native.chain.tlb_tag_hi | dst)) throw std::logic_error("vector page fill");
        frame.ordinary();
        if (batch.held() || frame.load == frame.stubs->fast_load) throw std::logic_error("page cache release");
        ++tests;
    }
    for (const bool ordered : {false,true}) for (const bool masked : {false,true}) {
        CorpusCase tc;
        // YMM load and store, then a dword RMW. Preserve the compare across
        // both vector stubs and make the update consume its carry.
        tc.bytes = parse_hex_bytes(masked ? "48 39 c8 c4 e2 75 8c 06 c4 e2 f5 8e 07 11 47 04" :
                                            "48 39 c8 c5 fe 6f 06 c5 fe 7f 07 11 47 04");
        const auto decoded = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
        const auto words = jit::lower(decoded,true,ordered);
        for (auto probe : {DispatchProbe::Cached,DispatchProbe::StaleCache}) {
            for (const bool split : {false,true}) {
                tc.setup = [split](Cpu& cpu,Memory&) {
                    cpu.xmm[1][7] = cpu.ymm_hi[1][15] = 0x80;
                    if (split) cpu.gpr[Rsi] += page_size - 13;
                };
                const auto r = run_differential(tc,words,true,Entered::Linked,Alias::None,1024,true,probe);
                const bool stale = probe == DispatchProbe::StaleCache;
                ++tests;
                if (r.status == ExecStatus::Pass && r.jit_retired == decoded.size() &&
                    r.dyn_helpers.vector_io == (stale ? 2u : unsigned(split)) &&
                    r.dyn_helpers.slow_mem == (stale ? 2u : 0u)) continue;
                ++failures;
                std::cout << "  FAIL cached operands ordered=" << ordered << " masked=" << masked << " stale=" << stale
                          << " split=" << split << " vIO=" << r.dyn_helpers.vector_io
                          << " sMm=" << r.dyn_helpers.slow_mem << " " << r.detail << "\n";
            }
        }
    }
    // Generate every rotation and element width independently of the
    // encoder. Include runs that wrap bit zero and the 32-bit aliases.
    for (unsigned size = 2; size <= 64; size *= 2) {
        for (unsigned ones = 1; ones < size; ++ones) {
            std::uint64_t mask = (Va{1} << ones) - 1;
            for (unsigned i = size; i < 64; i *= 2) mask |= mask << i;
            for (unsigned r = 0; r < size; ++r) {
                const unsigned expected = ((size == 64 ? 1u : 0u) << 22) | (r << 16) |
                    ((((-2u * size) & 63) | (ones - 1)) << 10);
                if (a64::logical_immediate(mask) != expected ||
                    (size <= 32 && a64::logical_immediate(static_cast<unsigned>(mask),false) != expected))
                    throw std::logic_error("A64 logical immediate encoding");
                mask = std::rotr(mask,1);
            }
        }
    }
    for (Va invalid : {0ULL,~0ULL,5ULL,0x8000000000000005ULL,0x8081808180818081ULL})
        if (a64::logical_immediate(invalid)) throw std::logic_error("invalid A64 logical immediate");
    const auto check = [&](const char* hex, std::function<void(Cpu&, Memory&)> setup = {},
                           int fault_at = -1, bool direct_fp = false) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes(hex);
        tc.setup = std::move(setup);
        tc.may_fault = fault_at >= 0;
        const auto decoded = decode_block_bytes(code, kGuestCodeBase, tc.bytes);
        const auto retired = tc.may_fault ? static_cast<std::size_t>(fault_at) : decoded.size();
        for (const bool ordered : {false, true}) for (const bool linked : {false, true}) {
            const auto words = jit::lower(decoded, linked, ordered);
            for (const bool checked : {false, true}) {
                ++tests;
                const auto result = run_differential(tc, words, checked, linked ? Entered::Linked : Entered::Standalone);
                if (result.status == ExecStatus::Pass && result.jit_retired == retired &&
                    (!direct_fp || (!result.dyn_helpers.commit_fp && (checked ||
                        (!result.dyn_helpers.vector_io && !result.dyn_helpers.slow_mem))))) continue;
                ++failures;
                std::cout << "  FAIL " << hex << " ordered=" << ordered << " linked=" << linked
                          << " checked=" << checked << " retired=" << result.jit_retired << "/" << retired
                          << " cFP=" << result.dyn_helpers.commit_fp << " " << result.detail << "\n";
            }
        }
    };
    check("505152535b5a5958"); // descending PUSHes and ascending POPs
    check("4883c4105b5d5ec3"); // ADD / POPs / RET
    check("4883c4085b5d5ec3", {}, 4); // noncanonical return target
    check("480fbe06480fbf4e02486356040fbe4608"); // signed loads to X and W
    check("488b06488b4e084883c610488b5610488d7610488b5e08"); // ADD and LEA move the base
    check("8b0648ffc68b4e0348ffce8b56084883ee088b5e14"); // INC, DEC and SUB rebase the window
    check("488b04ce48ffc1488b14ce4883c61048ffc9488b1cce4883ee084c8b04ce"); // advance both base and scaled index
    check("488b44ce08488d74ce10488b164883c608488b5e08"); // fold the index into the new base
    check("488b04ce488d74ce08488b16", [](Cpu& cpu, Memory& m) {
        cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 32;
        m.protect(kGuestDstPtr,page_size,None);
    }, 2);
    check("488b04ce31c9488b14ce"); // 32-bit index write invalidates the window
    check("488b04ce488b54ce08488904cf488954cf08"); // indexed qword pairs
    check("8b040e8b54310489040f89543904"); // swapped base/index, dword pairs
    check("4863048e4863548e04"); // sign-extending dword pair
    check("488b04ce488b54ce08", [](Cpu& cpu, Memory& m) {
        cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 8 - 8 * cpu.gpr[Rcx];
        m.protect(kGuestSrcPtr + page_size, page_size, None);
    }, 1); // a paired load must retire only the first element
    check("480fba263f480fba6e083f0f924610660fba760f0e0fba7e0407"); // BT/BTS/BTR/BTC, same window
    check("480fab0e480fb30e480fbb0e", [](Cpu& cpu, Memory&) {
        cpu.gpr[Rcx] = -65ULL; // signed bit index, two qwords before RSI
        cpu.gpr[Rsi] += 19;
    });
    check("4883c001480fba2e3f", [](Cpu&, Memory& m) {
        m.protect(kGuestSrcPtr, page_size, Read);
    }, 1); // a refused BTS preserves all flags
    check("480fc14e01480fb15601"); // unaligned XADD then failed CMPXCHG
    check("488b4601480fb15601"); // successful CMPXCHG
    check("480fb15601", [](Cpu&, Memory& m) {
        m.protect(kGuestSrcPtr, page_size, Read);
    }, 0); // even an unsuccessful comparison needs write permission
    check("480fc10e", [](Cpu& cpu, Memory& m) {
        cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 3;
        m.protect(kGuestSrcPtr + page_size, page_size, Read);
    }, 0);
    check("488b04ce4883c101488b14ce", [](Cpu& cpu, Memory& m) {
        cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 32;
        m.protect(kGuestSrcPtr + page_size, page_size, None);
    }, 2); // second access faults with the advanced RCX
    check("488b044948ffc1488b1449", [](Cpu& cpu, Memory&) {
        cpu.gpr[Rcx] = kGuestSrcPtr / 3 + 1;
    }); // same register supplies base and index
    check("4c8bd64c8bd94b8b04da49ffc34b8b14da"); // both address registers unpinned
    check("ffe0", [](Cpu& cpu, Memory&) { cpu.gpr[Rax] = 0xffff800000001234ULL; });
    check("ffd0", [](Cpu& cpu, Memory&) { cpu.gpr[Rax] = 0x800000000000ULL; }, 0);
    check("ffe0", {}, 0); // indirect JMP through a pin, noncanonical
    check("ffd4"); // CALL RSP must branch to the pre-push value
    check("ffd3"); // CALL through an unmodified pin
    check("488b06488b8e0008000048899600080000"); // shared read/write window spanning 2 KiB
    check("4839d1488b06f30f584608488b5e100f92c0", [](Cpu& cpu, Memory&) {
        cpu.mxcsr |= 0x8000; // replay must preserve both the CMP and the RSI window
    });
    check("4883ec085051", [](Cpu&, Memory& m) {
        m.protect(kGuestInitialRsp - page_size, page_size, Read);
    }, 1);
    check("5051", [](Cpu& cpu, Memory& m) {
        cpu.gpr[Rsp] += 8;
        m.protect(kGuestInitialRsp - page_size, page_size, Read);
    }, 1);
    check("5b59", [](Cpu& cpu, Memory& m) {
        cpu.gpr[Rsp] -= 8;
        m.protect(kGuestInitialRsp, page_size, None);
    }, 1);
    check("4839c8480f47c20f94c14883c007"); // CMOV overwrites a CMP input before SETE
    check("4883c0ff0f9cc10f90c2"); // SF, OF and AF of a negative immediate
    check("4801c80f46c20f94c1"); // ADD / CMOVBE / SETE
    check("85c00f95c00f49d14801c8"); // TEST / SETNE / CMOVNS / ADD
    check("09c80f99c00f94c14801d0"); // OR / SETNS / SETE / ADD
    check("4883e9010f92c00f94c24801d0"); // SUB / SETB / SETE / ADD
    check("660f3817c07506"); // PTEST of the same operand, then JNZ
    check("c4e27d0ec17506"); // VTESTPS, then JNZ
    check("f20f12c1f30f12d3f30f16e5"); // MOVDDUP, MOVSLDUP, MOVSHDUP
    check("0f12060f1646080f13070f1747080f12c10f16c2"); // MOVLPS/HPS and both register shuffles
    check("660f124601660f164609660f1307660f174708");
    check("c5f01206c5f0164608c5f012c2c5f016c2"); // VEX merge operand differs from destination
    check("0f12060f164608", [](Cpu& cpu, Memory& m) {
        cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 8;
        m.protect(kGuestSrcPtr + page_size, page_size, None);
    }, 1);
    check("c4e37d46c101c4e37d060680"); // aliased lane swap, then a memory permute with zeroing
    check("f30f53c1f30f52d3c5fc53e1"); // RCPSS, RSQRTSS and VRCPPS
    check("c4e37540c27f", {}, -1, true); // masked VDPPS across both halves
    check("660f3a41d333", {}, -1, true); // DPPD
    check("c4e27596c2", {}, -1, true); // VFMADDSUB132PS
    check("c4e27db8c0", {}, -1, true); // all three FMA operands alias
    check("c5fc28d8c4e275b8c2", {}, -1, true); // ymm3 needs the old addend
    check("c5fc28c3c4e275b8c2", [](Cpu& cpu, Memory&) { cpu.mxcsr |= 0x8000; }); // exact replay
    // Two rounded scalars share their upper lanes. A later VBLENDVPS
    // spills both halves, reusing the same temporary to assemble them.
    check("c463fd0acbb0c4611560c7c4e37d0aeb08c4e31d4ac2ab", [](Cpu& cpu, Memory& mem) {
        random_state(13582760052274410812ULL, cpu, mem);
    });
    check("c4e2f597c2", {}, -1, true); // VFMSUBADD132PD
    check("f20fd0c1f20f7cc1", {}, -1, true); // ADDSUBPS, HADDPS
    check("0f2ec10f44c20f9ac14801d0", {}, -1, true); // UCOMISS / CMOV / SETP
    check("0f2ec10f42d10f9ac04801d0", {}, -1, true); // CMOVB / SETP with only NZCV live
    for (const auto bits : {0xc004000000000000ULL,0x400a000000000000ULL,0x7ff8000000000123ULL}) {
        const auto fp_input = [bits](Cpu& cpu, Memory&) { std::memcpy(cpu.xmm[3], &bits, sizeof(bits)); };
        check("660f2ed30f44c10f45d10f94c10f95c30f9ac24801d0", fp_input, -1, true);
        check("660f2fd30f4ec10f4fd10f9ec10f9fc37506", fp_input);
    }
    check("660f3a0bc301660f3a0ad002660f3a0bda03", {}, -1, true); // ROUNDSD/SS, directed with PE
    check("660f3a08d001660f3a09da02c4e37d08c003", {}, -1, true); // ROUNDPS/PD, VROUNDPS
    check("660f3a0bc301", [](Cpu& cpu, Memory&) { cpu.mxcsr |= 0x2000; }); // replay under nondefault RC
    check("0fae1f0fae17f20f58d3", {}, -1, true); // STMXCSR / LDMXCSR and FP arithmetic
    check("660fefc04839c80fae16", {}, 2); // reserved MXCSR bits, dirty XMM and flags
    check("0fae16f20f58d3", [](Cpu&, Memory& mem) {
        const unsigned control = 0x3f80;
        mem.write(kGuestSrcPtr, &control, sizeof(control));
    }); // changed MXCSR forces exact replay
    check("f20f1006f20f2cc0660f3a22c101660f3a16c202f20f114701", [](Cpu&, Memory& mem) {
        const double value = -12.75;
        mem.write(kGuestSrcPtr, &value, sizeof(value));
    }, -1, true); // MOVSD / CVTTSD2SI / PINSRD / PEXTRD / unaligned store
    check("660f3a20c107660f3a14c40f660fc4c203660fc5c003"); // PINSRB/W, PEXTRB/W
    check("66480f3a22c10166490f3a16c201"); // PINSRQ then PEXTRQ to an unpinned register
    check("f20f104601f20f114703", {}, -1, true); // unaligned MOVSD, both directions
    check("48014603480fbf4e05488b56074889570b", {}, -1, true); // misaligned RMW, signed and unsigned reads
    for (const bool high : {false,true}) {
        const auto selected = [high](Cpu& cpu, Memory& mem) {
            cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 16;
            std::memset(cpu.xmm[1], high ? 0 : 0xff, 16);
            std::memset(cpu.ymm_hi[1], high ? 0xff : 0, 16);
            mem.protect(kGuestSrcPtr + (high ? 0 : page_size), page_size, None);
        };
        check("c4e2758c06",selected,-1,true); // VPMASKMOVD load
        check("c4e2f58e06",selected,-1,true); // VPMASKMOVQ store
    }
    check("c5f5efc9c4e2758c0ec4e2758e06", [](Cpu& cpu, Memory&) {
        cpu.gpr[Rsi] = UINT64_MAX; // empty mask, including an aliased load
    }, -1, true);
    check("c4e2758e06", [](Cpu& cpu, Memory& mem) {
        cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 3;
        std::memset(cpu.xmm[1], 0xff, 16);
        mem.protect(kGuestSrcPtr + page_size, page_size, Read);
    }, 0); // a selected lane straddles the boundary
    check("0f2ec17406", [](Cpu& cpu, Memory&) {
        cpu.mxcsr |= 0x8000; // force exact replay, unordered sets both ZF and PF
        const std::uint32_t nan = 0x7fc01234;
        std::memcpy(cpu.xmm[0], &nan, sizeof(nan));
    });
    const auto quiet_nan = [](Cpu& cpu, Memory&) {
        const std::uint32_t nan = 0x7fc01234;
        std::memcpy(cpu.ymm_hi[1], &nan, sizeof(nan));
    };
    check("c4e275b8c2",quiet_nan); // FMA replay preserves payloads even without an sNaN
    check("c4e275a806",[](Cpu&, Memory& mem) {
        for (Va i = 0; i < 32; i += 4) mem.write<std::uint32_t>(kGuestSrcPtr + i,0x3f800000u);
    },-1,true); // FMA213 with a memory addend
    check("c5f4c2c20bc5f4c2da0fc5f4c2e210c5f4c2ea1f",{},-1,true);
    check("c5f4c2c210",quiet_nan);
    check("c5f4c2c21b",quiet_nan);
    check("c5f2c2c203c5f2c2c208c5f2c2c20cc5f2c2c20f",{},-1,true);
    check("c5f3c2c210c5f3c2c21f",{},-1,true);
    check("c5fc50c1c57d50d1",[](Cpu& cpu, Memory&) { // VMOVMSKPS/PD including unpinned R10
        const std::uint32_t masks[]{0x80000000,0x7fc01234,0,0xffffffff,0,0x80000001,0x80000000,0};
        std::memcpy(cpu.xmm[1],masks,16);
        std::memcpy(cpu.ymm_hi[1],masks + 4,16);
    },-1,true);
    check("f20f58c1488d7608f20f59d3488b0e",{},-1,true); // independent LEA, dependent load
    check("f20f58c14889d0f20f59d3",[](Cpu& cpu, Memory&) { cpu.mxcsr |= 0x8000; }); // replay MOV
    check("f20f5ec1",[](Cpu& cpu, Memory&) {
        cpu.mxcsr &= ~0x400u; // bit 10 cannot be mistaken for an inexact result
        const double a = 1.0, b = 2.0;
        std::memcpy(cpu.xmm[0],&a,sizeof(a));
        std::memcpy(cpu.xmm[1],&b,sizeof(b));
    });
    for (const bool first : {false,true}) {
        check("f20f5ec189d0f20f5ed3",[first](Cpu& cpu, Memory&) {
            cpu.mxcsr &= ~0x200u; // unmask divide-by-zero
            const double one = 1.0, zero = 0.0;
            for (auto r : {0,1,2,3}) std::memcpy(cpu.xmm[r],&one,sizeof(one));
            std::memcpy(cpu.xmm[first ? 1 : 3],&zero,sizeof(zero));
        },first ? 0 : 2);
    }
    check("c4e37538c001c4e37d39c001c4e37d390701",{},-1,true); // overlapping insert/extract
    check("c4e375180601c4e37d19c001c4e27d5a06c4e37502c0f0",{},-1,true);
    check("c4e3750c0600",[](Cpu&, Memory& mem) {
        mem.protect(kGuestSrcPtr,page_size,None);
    },0); // a disabled blend source still faults
    // CMP rcx,3 / JE join / MOV eax,edx / LEA rsi,[rsi+8] / join: SETE dl / MOV rbx,[rsi]
    // A skipped MOV must preserve the high dword and a skipped LEA the old address.
    for (const bool skip : {false,true}) for (const bool ordered : {false,true}) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes("4883f903740689d0488d76080f94c2488b1e");
        tc.setup = [skip](Cpu& cpu, Memory&) { cpu.gpr[Rcx] = skip ? 3 : 1; };
        const auto decoded = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
        const auto words = jit::lower(decoded,true,ordered);
        for (const bool checked : {false,true}) {
            const auto r = run_differential(tc,words,checked,Entered::Linked);
            ++tests;
            if (r.status == ExecStatus::Pass && r.jit_retired == decoded.size() - (skip ? 2 : 0) &&
                r.blocks_entered == 1) continue;
            ++failures;
            std::cout << "  FAIL forward skip=" << skip << " retired=" << r.jit_retired << " " << r.detail << "\n";
        }
    }
    // Keep CMP live across a longer arm using the same read window.
    for (const bool skip : {false,true}) for (const bool ordered : {false,true}) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes("488b064883f903741e 89d089d089d089d089d089d089d0"
                                   "89d089d089d089d089d089d0 488b5e08 0f94c2488b5e10");
        tc.setup = [skip](Cpu& cpu,Memory&) { cpu.gpr[Rcx] = skip ? 3 : 1; };
        const auto decoded = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
        const auto words = jit::lower(decoded,true,ordered);
        for (const bool checked : {false,true}) {
            const auto r = run_differential(tc,words,checked,Entered::Linked);
            ++tests;
            if (r.status == ExecStatus::Pass && r.jit_retired == decoded.size() - (skip ? 14 : 0) &&
                r.blocks_entered == 1) continue;
            ++failures;
            std::cout << "  FAIL long join skip=" << skip << " retired=" << r.jit_retired << " " << r.detail << "\n";
        }
    }
    // Both arms join with live flags. An inaccessible skipped load cannot fault,
    // and a load at the join must also work if the other arm opened a window.
    for (const bool skip : {false,true}) for (const bool ordered : {false,true}) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes("4883f9037407488b064883c0010f94c2488b5e08");
        tc.setup = [skip](Cpu& cpu, Memory& m) {
            cpu.gpr[Rcx] = skip ? 3 : 1;
            cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 8;
            if (skip) m.protect(kGuestSrcPtr, page_size, None);
        };
        const auto decoded = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
        const auto words = jit::lower(decoded,true,ordered);
        for (const bool checked : {false,true}) {
            const auto r = run_differential(tc,words,checked,Entered::Linked);
            ++tests;
            if (r.status == ExecStatus::Pass && r.jit_retired == decoded.size() - (skip ? 2 : 0) &&
                r.blocks_entered == 1) continue;
            ++failures;
            std::cout << "  FAIL forward load skip=" << skip << " retired=" << r.jit_retired << " " << r.detail << "\n";
        }
    }
    // Two forward branches with the same join, and a vector join where
    // skipping PCMPEQB leaves arbitrary bytes for PMOVMSKB.
    for (const bool simd : {false,true}) for (const unsigned n : {1u,2u,3u}) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes(simd ? "c5fd6f064883f9037404c5fd74c1c5fdd7c0" :
                                          "4883f903740c4883f90274064801d04889d30f94c2");
        tc.setup = [n](Cpu& cpu, Memory&) { cpu.gpr[Rcx] = n; };
        const auto decoded = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
        const auto skipped = simd ? unsigned(n == 3) : (n - 1) * 2;
        for (const bool ordered : {false,true}) {
            const auto words = jit::lower(decoded,true,ordered);
            const auto r = run_differential(tc,words,false,Entered::Linked);
            ++tests;
            if (r.status == ExecStatus::Pass && r.jit_retired == decoded.size() - skipped && r.blocks_entered == 1) continue;
            ++failures;
            std::cout << "  FAIL join simd=" << simd << " n=" << n << " " << r.detail << "\n";
        }
    }
    // Test the pinned entry as well as the ordinary linked head used for
    // short trips. The call's callee and the loop latch follow the head.
    for (const bool calls : {false,true}) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes(calls ? "4883f9027405e8060000004883e90175ef4801d0c3" :
                                           "83e00f8b14864883e90175f4");
        auto head = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
        if (calls) head.resize(2);
        unsigned cost = 0;
        jit::LoopRead read;
        const auto pinned = calls ? jit::lower_call_loop(code,head,cost) : jit::lower_indexed_loop(head,read);
        if (pinned.empty() || (calls ? cost != 7 : read.base != Rsi || read.bytes != 64))
            throw std::logic_error("missing pinned loop entry");
        for (const bool linked : {false,true}) {
            tc.budget = linked ? 12 : 3;
            const auto words = linked ? jit::lower(head,true) : pinned;
            const auto r = run_differential(tc,words,false,linked ? Entered::Linked : Entered::Standalone,
                                            Alias::None,1024,true,linked ? DispatchProbe::Empty : DispatchProbe::Pinned);
            ++tests;
            if (r.status == ExecStatus::Pass && r.jit_retired == (calls ? (linked ? 2 : 18) : 12)) continue;
            ++failures;
            std::cout << "  FAIL pinned loop calls=" << calls << " linked=" << linked
                      << " retired=" << r.jit_retired << " " << r.detail << "\n";
        }
    }
    // Test the retire and hop counts independently of the interpreter.
    // A differential comparison alone also accepts a prematurely stopped loop.
    for (const char* hex : {"4883e90175fa", "4801d04883e90175f7", "4839c075fb"}) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes(hex);
        const auto decoded = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
        const auto words = jit::lower(decoded);
        for (const auto grant : {1u,2u,8u}) {
            tc.budget = grant;
            const auto r = run_differential(tc,words,false);
            const auto iterations = decoded.front().op == Op::Cmp ? 1u : std::min(grant,3u);
            ++tests;
            if (r.status == ExecStatus::Pass && r.jit_retired == iterations * decoded.size()) continue;
            ++failures;
            std::cout << "  FAIL counted " << hex << " grant=" << grant << " " << r.detail << "\n";
        }
    }
    const auto loop = [&](const char* name, const char* hex, bool ordered, bool fault = false,
                          unsigned exit_after = 0) {
        CorpusCase tc;
        tc.bytes = parse_hex_bytes(hex);
        tc.may_fault = fault;
        const auto decoded = decode_block_bytes(code, kGuestCodeBase, tc.bytes);
        const auto length = decoded.size();
        const auto words = jit::lower(decoded, true, ordered);
        if (!jit::has_chain_meta(words)) throw std::logic_error("expected a linked test loop");
        auto run = [&](Va iterations, Va budget, Va hops, Va expected, Entered entered, bool patch, bool checked) {
            tc.budget = budget;
            tc.setup = [=](Cpu& cpu, Memory& mem) {
                cpu.gpr[Rcx] = cpu.gpr[R9] = iterations;
                if (fault) {
                    cpu.gpr[Rsi] = kGuestSrcPtr + page_size - 2;
                    mem.protect(kGuestSrcPtr + page_size, page_size, None);
                }
            };
            const auto r = run_differential(tc, words, checked, entered, Alias::None, hops, patch);
            ++tests;
            const auto refund = exit_after && expected == iterations ? length - exit_after : 0;
            if (r.status != ExecStatus::Pass || r.jit_retired != expected * length - refund ||
                r.blocks_entered != expected + (fault ? 1 : 0)) {
                ++failures;
                std::cout << "  FAIL " << name << " budget=" << budget << " hops=" << hops
                          << " retired=" << r.jit_retired << " blocks=" << r.blocks_entered
                          << " checked=" << checked << " " << r.detail << "\n";
            }
            return r.a64_steps;
        };
        if (fault) {
            for (const bool checked : {false,true}) run(8, 8 * length, 8, 2, Entered::Linked, true, checked);
            return;
        }
        const Va grant = 32 * length;
        run(32, grant, 32, 1, Entered::StaleSelf, true, false);
        for (const auto entered : {Entered::Guarded,Entered::Linked}) {
            for (const bool checked : {false,true}) {
                run(32, length - 1, 32, 0, entered, true, checked);
                run(32, 4 * length - 1, 32, 3, entered, true, checked);
                run(32, grant, 1, 1, entered, true, checked);
                run(32, grant, 5, 5, entered, true, checked);
                run(32, grant, 32, 1, entered, false, checked);
            }
        }
        const auto a = run(8, 8 * length, 32, 8, Entered::Linked, true, false);
        const auto b = run(16, 16 * length, 32, 16, Entered::Linked, true, false);
        std::cout << "[loop] " << name << (ordered ? " tso" : " plain") << " 8/16 iterations "
                  << a << "/" << b << " A64, " << (b - a) / 8 << " per extra iteration\n";
        if (!ordered) {
            const auto guarded = jit::lower(decoded, true, false, false, jit::Guard::On);
            for (const auto alias : {Alias::Closed,Alias::Open}) {
                const auto r = run_differential(tc, guarded, false, Entered::Linked, alias, 5);
                const bool uses_memory = std::ranges::any_of(decoded, [](const Decoded& d) {
                    return d.dst.kind == Kind::Mem || (d.src.kind == Kind::Mem && d.op != Op::Lea);
                });
                const Va expected = alias == Alias::Closed && uses_memory ? 1 : 5;
                ++tests;
                if (r.status != ExecStatus::Pass || r.jit_retired != expected * length || r.blocks_entered != expected) {
                    ++failures;
                    std::cout << "  FAIL " << name << " alias=" << static_cast<int>(alias)
                              << " retired=" << r.jit_retired << " blocks=" << r.blocks_entered << " " << r.detail << "\n";
                }
            }
        }
    };
    if (jit::link_options().direct) {
        // An unpatched self edge must still find either way of the link
        // table and a service must still run when both ways are empty.
        for (const char* hex : {"ebfe", "ffe3"}) {
            CorpusCase tc;
            tc.bytes = parse_hex_bytes(hex);
            tc.budget = 16;
            tc.setup = [](Cpu& cpu, Memory&) { cpu.gpr[Rbx] = kGuestCodeBase; };
            const auto words = jit::lower(decode_block_bytes(code, kGuestCodeBase, tc.bytes), true, true);
            for (auto probe : {DispatchProbe::First, DispatchProbe::Second, DispatchProbe::Service}) {
                const auto r = run_differential(tc, words, false, Entered::Linked, Alias::None, 3, false, probe);
                ++tests;
                if (r.status != ExecStatus::Pass || r.jit_retired != (probe == DispatchProbe::Service ? 1u : 3u)) {
                    ++failures;
                    std::cout << "  FAIL dispatch " << hex << " probe=" << static_cast<int>(probe)
                              << " retired=" << r.jit_retired << " " << r.detail << "\n";
                }
            }
        }
        for (const bool ordered : {false,true}) {
            // All six high GPRs and eight XMMs are dirty on a direct
            // edge. Force a C++ memory call (which poisons volatile
            // registers) before consuming them. Also fault on this load.
            for (const bool fault : {false,true}) {
                CorpusCase pins;
                pins.bytes = parse_hex_bytes(
                    "4901c2 4901c3 4901c4 4901c5 4901c6 4901c7 "
                    "660ffec0 660ffec9 660ffed2 660ffedb 660ffee4 660ffeed 660ffef6 660ffeff "
                    "488b1e 4d01da 4d01ec 4d01fe 660ffec1 660ffed3 660ffee5 660ffef7");
                pins.may_fault = fault;
                pins.setup = [fault](Cpu& cpu,Memory&) {
                    if (fault) cpu.gpr[Rsi] = 0;
                    for (unsigned h = 0; h < jit::regs::xmm_pins; ++h)
                        for (unsigned i = 0; i < 16; ++i) cpu.xmm[h][i] = static_cast<std::uint8_t>(17 * h + i + 1);
                };
                const auto ops = decode_block_bytes(code,kGuestCodeBase,pins.bytes);
                const auto head = jit::lower(std::span(ops).first(14),true,ordered);
                const auto next = jit::lower(std::span(ops).subspan(14),true,ordered);
                const auto r = run_differential(pins,head,true,Entered::Linked,Alias::None,32,true,
                                                DispatchProbe::Residency,next,ops[14].rip);
                ++tests;
                if (r.status != ExecStatus::Pass || r.jit_retired != (fault ? 14 : ops.size()) ||
                    r.blocks_entered != 2 || !r.dyn_helpers.slow_mem) {
                    ++failures;
                    std::cout << "  FAIL linked pins ordered=" << ordered << " fault=" << fault
                              << " retired=" << r.jit_retired << " " << r.detail << "\n";
                }
            }
            // Exercise both orders of acquiring the banks and borrowing
            // their registers. Poison volatile GPRs and upper halves during
            // service reentry, then consume both banks and the flat base.
            const auto across = [&](const char* hex, unsigned split, DispatchProbe probe = DispatchProbe::Empty,
                                    bool exact = false, bool guard = false) {
                CorpusCase tc;
                tc.bytes = parse_hex_bytes(hex);
                tc.setup = [exact](Cpu& cpu,Memory&) {
                    if (exact) cpu.mxcsr |= 0x8000;
                    for (unsigned g = R10; g <= R15; ++g) cpu.gpr[g] = 0x100 + g;
                    for (unsigned h = 0; h < jit::regs::xmm_pins; ++h)
                        for (unsigned i = 0; i < 16; ++i) cpu.xmm[h][i] = static_cast<std::uint8_t>(17 * h + i + 1);
                };
                const auto ops = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
                const auto head = jit::lower(std::span(ops).first(split),true,ordered,false,
                                             guard ? jit::Guard::On : jit::Guard::Off);
                const auto tail = jit::lower(std::span(ops).subspan(split),true,ordered);
                const auto r = run_differential(tc,head,false,Entered::Linked,guard ? Alias::Open : Alias::None,
                                                32,probe != DispatchProbe::Resume,probe,tail,ops[split].rip);
                ++tests;
                if (r.status != ExecStatus::Pass || r.jit_retired != ops.size() || r.blocks_entered != 2) {
                    ++failures;
                    std::cout << "  FAIL bank transition " << hex << " ordered=" << ordered
                              << " retired=" << r.jit_retired << " " << r.detail << "\n";
                }
            };
            across("4901c2 4901c3 4901c4 4901c5 4901c6 4901c7 660ffec1 0fa2 f3480fb8c0 488b1e",7);
            across("0fa2 488b1e 4901c2 660ffec1 488b0e",2);
            across("660ffec1 660ffefa 660f3a62d300 488b0e",2); // PCMPISTRM writes XMM0
            across("660ffec1 c5fc77 488b0e",1); // VZEROALL
            across("660ffec1 4901c7 ba01000000 48f7f1 488b0e",2); // full 128-bit DIV
            across("4901c6 4901c7 f20f58c1 488b0e",2,DispatchProbe::Empty,true);
            across("4901c6 660ffec1 488b0e 4d01f7 660ffed0",2,DispatchProbe::Resume);
            if (!ordered) across("4989f7 498b07 498b5f08 498b4f10",3,DispatchProbe::Empty,false,true);
            if (jit::link_options().traces) {
                for (const char* hex : {"4883f903 7403 488b06","4883f903 7407 0fb6c2 480fbecb 0f94c2"}) {
                    CorpusCase trace;
                    trace.bytes = parse_hex_bytes(hex);
                    const auto ops = decode_block_bytes(code,kGuestCodeBase,trace.bytes);
                    auto words = jit::lower(ops,true,ordered);
                    const auto skipped = ops.size() == 3 ? 1u : 2u;
                    for (const bool skip : {false,true}) {
                        trace.setup = [skip](Cpu& cpu,Memory&) {
                            cpu.gpr[Rcx] = skip ? 3 : 5;
                            if (skip) cpu.gpr[Rsi] = 0; // the untaken load must not fault
                        };
                        const auto r = run_differential(trace,words,false,Entered::Linked);
                        ++tests;
                        if (r.status != ExecStatus::Pass || r.jit_retired != ops.size() - (skip ? skipped : 0) ||
                            jit::linked_block(words).exits.size() != 1) {
                            ++failures;
                            std::cout << "  FAIL trace join " << hex << " skip=" << skip << " " << r.detail << "\n";
                        }
                    }
                    words.front() &= ~jit::chain_meta_lazy_pins;
                    if (jit::matches_link_options(words,jit::Guard::Off)) throw std::logic_error("old chain ABI accepted");
                }
            }
            // Patch both the self edge and the fallthrough to a second
            // block. ADC consumes the loop's final carry and pinned GPRs.
            CorpusCase tc;
            tc.bytes = parse_hex_bytes("4801d04883c2054883e90175f34811d0");
            const auto decoded = decode_block_bytes(code,kGuestCodeBase,tc.bytes);
            const auto split = std::span(decoded);
            const auto body = jit::lower(split.first(4),true,ordered);
            const auto tail = jit::lower(split.last(1),true,ordered);
            for (const auto grant : {12u,13u,32u}) {
                tc.budget = grant;
                const auto r = run_differential(tc,body,false,Entered::Linked,Alias::None,32,true,
                                                DispatchProbe::Empty,tail,decoded.back().rip);
                ++tests;
                if (r.status != ExecStatus::Pass || r.jit_retired != (grant == 12 ? 12u : 13u) ||
                    r.blocks_entered != (grant == 12 ? 3u : 4u)) {
                    ++failures;
                    std::cout << "  FAIL patched continuation budget=" << grant << " retired=" << r.jit_retired
                              << " blocks=" << r.blocks_entered << " " << r.detail << "\n";
                }
            }
            loop("int_branchy_loop", "4801d04883c2054883e90175f3", ordered);
            loop("packed_sum", "660ffec14883e90175f6", ordered); // PADDD xmm0,xmm1
            loop("scalar_sum", "f20f58c14883e90175f6", ordered); // ADDSD xmm0,xmm1
            loop("wide_sum", "c5fdfec14883e90175f6", ordered); // VPADDD ymm0,ymm0,ymm1
            loop("two_wide_sums", "c5fdfec1c5edfed34883e90175f2", ordered);
            loop("four_sums", "660ffec4660ffecd660ffed6660ffedf4883e90175ea", ordered);
            loop("six_sums", "660ffec6660ffecf660ffed6660ffedf660ffee6660ffeef4883e90175e2", ordered);
            loop("rotate_four", "660f6fe0660f6fc1660f6fca660f6fd3660f6fdc4883e90175e6", ordered);
            loop("wide_fma", "c4e275b8c24883e90175f5", ordered);
            loop("sum_fault", "0fb606660ffec14883c6014883e90175ef", ordered, true);
            // CMP rcx,1 / JE exit / ADD rax,rdx / SUB rcx,1 / back edge
            loop("trace_jmp", "4883f90174094801d04883e901ebf1", ordered, false, 2);
            loop("trace_jcc", "4883f90174094801d04883e90175f1", ordered, false, 2);
            loop("byte_scan", "0fb6064883c60183f8ff75f4", ordered);
            loop("byte_scan_fault", "0fb6064883c60183f8ff75f4", ordered, true);
            // MOV opens a window before ADD borrows x14 for its memory
            // operand. DEC keeps the carry. The next iteration needs a
            // valid table again, even if the ADD was the last access.
            loop("window_carry", "8b06035608ffc975f7", ordered);
            loop("sse2_search", "f30f6f06660f74c1660fd7c04883c6104883e90175ea", ordered);
            loop("mem_copy_unrolled", "488b06488b4e08488b56104c8b461848890748894f08488957104c894718"
                 "4883c6204883c7204983e90175d4", ordered);
        }
    }
    std::cout << "[emitter] " << tests << " sequence checks, " << failures << " failures\n";
    return failures == 0;
}

// Run random blocks against the interpreter in random modes.
int stress_diff(Random& rng, unsigned count) {
    if (!check_emitter_sequences()) return 1;
    const auto forms = instruction_forms(rng);
    // Few blocks would get far if most of them changed their pointers.
    const auto moves_pointer = [](const Decoded& d) {
        const auto r = d.dst.reg;
        return d.dst.kind == Kind::Reg && (r == Rsp || r == Rbp || r == Rsi || r == Rdi || r == Rbx || r == Rcx);
    };
    std::vector<const Form*> any, last, strings, vectors, memory;
    std::array<std::vector<const Form*>, 16> based;
    for (const auto& f : forms) {
        const auto& d = f.d;
        if (d.op == Op::Rdtsc || d.op == Op::Rdtscp || d.op == Op::Cpuid || d.op == Op::Rdpid) continue;
        if (jit::ends_block(d, true)) {
            last.push_back(&f);
            if (d.op == Op::Movs || d.op == Op::Stos) strings.push_back(&f);
            continue;
        }
        any.push_back(&f);
        if (moves_pointer(d) || d.op == Op::Leave || d.op == Op::Enter || d.op == Op::Div || d.op == Op::Idiv) continue;
        const bool uses_memory = d.dst.kind == Kind::Mem || (d.src.kind == Kind::Mem && d.op != Op::Lea);
        if (uses_memory) memory.push_back(&f);
        if (d.op == Op::Simd && !d.mmx()) vectors.push_back(&f);
        const auto& m = d.dst.kind == Kind::Mem ? d.dst.mem : d.src.mem;
        if (uses_memory && m.base != no_reg && m.index == no_reg) based[m.base].push_back(&f);
        else if (!uses_memory && rng.below(16) == 0)
            for (auto& forms_of : based) forms_of.push_back(&f);
    }
    const auto pick = [&](const std::vector<const Form*>& from) {
        return from[rng.below(static_cast<unsigned>(from.size()))];
    };

    struct Mode { bool ordered, checked, careful; Entered entered; Alias alias; };
    const auto run = [&](const std::vector<const Form*>& block, const Mode& mode, std::uint64_t seed) {
        CorpusCase tc;
        for (const auto* f : block) tc.bytes.insert(tc.bytes.end(), f->bytes.begin(), f->bytes.end());
        tc.budget = 512;
        tc.may_fault = true;
        tc.setup = [seed](Cpu& cpu, Memory& mem) { random_state(seed, cpu, mem); };
        static Memory code;
        code.map(kGuestCodeBase, 0x4000, Read | Write | Execute);
        const auto decoded = decode_block_bytes(code, kGuestCodeBase, tc.bytes);
        const bool linked = mode.entered != Entered::Standalone;
        std::vector<std::uint32_t> words;
        try {
            words = jit::lower(decoded, linked, mode.ordered, false,
                               mode.alias == Alias::None ? jit::Guard::Off : jit::Guard::On, mode.careful);
        } catch (const std::exception& e) {
            DiffResult failed;
            failed.status = ExecStatus::RuntimeError;
            failed.detail = e.what();
            return failed;
        }
        return run_differential(tc, words, mode.checked, mode.entered, mode.alias);
    };
    std::map<ExecStatus, unsigned> results;
    std::uint64_t retired = 0, steps = 0;
    HelperCounts helpers;
    unsigned shown = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto* from = &any;
        switch (rng.below(8)) {
        case 0: break;
        case 1: from = &memory; break;
        case 2: case 3: from = &vectors; break;
        default: from = &based[std::array{Rsi, Rdi, Rbx, Rbp, Rsp}[rng.below(5)]];
        }
        std::vector<const Form*> block;
        for (unsigned n = rng.below(4) ? 1 + rng.below(12) : 1 + rng.below(63); n; --n) block.push_back(pick(*from));
        if (rng.below(8) == 0) block.assign(1, pick(strings));
        else if (rng.below(4) == 0) block.push_back(pick(last));
        Mode mode{rng.below(3) == 0, rng.below(16) == 0, rng.below(8) == 0, static_cast<Entered>(rng.below(3)), Alias::None};
        if (!mode.ordered && mode.entered != Entered::Standalone && rng.below(3) == 0)
            mode.alias = rng.below(4) ? Alias::Open : Alias::Closed;
        const auto seed = rng.next();
        const auto result = run(block, mode, seed);
        ++results[result.status];
        retired += result.jit_retired;
        steps += result.a64_steps;
        helpers.slow_mem += result.dyn_helpers.slow_mem;
        helpers.vector_io += result.dyn_helpers.vector_io;
        helpers.commit_fp += result.dyn_helpers.commit_fp;
        helpers.other += result.dyn_helpers.other;
        helpers.plain += result.dyn_helpers.plain;
        if (result.status == ExecStatus::Pass || result.status == ExecStatus::Skipped ||
            result.status == ExecStatus::UnsupportedA64 || ++shown > 12) continue;
        // Drop whatever is not needed for the failure.
        auto detail = result.detail;
        for (std::size_t at = block.size(); at-- > 0 && block.size() > 1;) {
            auto fewer = block;
            fewer.erase(fewer.begin() + static_cast<std::ptrdiff_t>(at));
            const auto again = run(fewer, mode, seed);
            if (again.status != result.status) continue;
            block = std::move(fewer);
            detail = again.detail;
        }
        std::cout << "  " << status_name(result.status) << " #" << i << (mode.ordered ? " ordered" : " plain")
                  << (mode.checked ? " checked" : "") << (mode.careful ? " careful" : "")
                  << " entered=" << static_cast<int>(mode.entered) << " alias=" << static_cast<int>(mode.alias)
                  << ": " << detail << "\n    --state " << seed << " --hex ";
        for (const auto* f : block)
            for (const auto b : f->bytes) std::cout << std::hex << std::setw(2) << std::setfill('0') << unsigned{b};
        std::cout << std::dec << std::setfill(' ') << "\n   ";
        for (const auto* f : block) std::cout << " " << describe(f->d) << ";";
        std::cout << "\n";
    }
    std::cout << "[stress-diff] " << count << " blocks, " << retired << " x64 and " << steps << " A64 instructions, helpers sMm "
              << helpers.slow_mem << " vIO " << helpers.vector_io << " (" << helpers.plain << " in plain memory) cFP " << helpers.commit_fp << " other "
              << helpers.other << ":";
    for (const auto& [status, n] : results) std::cout << " " << status_name(status) << "=" << n;
    const bool passed = results[ExecStatus::Mismatch] + results[ExecStatus::RuntimeError] + helpers.plain == 0;
    std::cout << (passed ? "\n[stress-diff] PASS\n" : "\n[stress-diff] FAIL\n");
    return passed ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    Options opt{};
    std::optional<unsigned> fit, diff, bench;
    Random rng{1};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--json") opt.json = true;
        else if (arg == "--disasm") opt.disasm = true;
        else if (arg == "--no-exec") opt.no_exec = true;
        else if (arg == "--checked") opt.force_checked = true;
        else if (arg == "--verbose") opt.verbose = true;
        else if (arg == "--linked") opt.show_linked = true;
        else if (arg == "--guard") opt.guard = opt.show_linked = true;
        else if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--mode" && i + 1 < argc) {
            opt.mode = argv[++i];
            if (opt.mode != "plain" && opt.mode != "ordered" && opt.mode != "both") {
                std::cerr << "Invalid --mode '" << opt.mode << "' (expected plain|ordered|both)\n";
                return 2;
            }
        } else if (arg == "--filter" && i + 1 < argc) {
            opt.filter = argv[++i];
        } else if (arg == "--hex" && i + 1 < argc) {
            opt.hex_input = argv[++i];
        } else if (arg == "--state" && i + 1 < argc) {
            opt.state = std::strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--objdump" && i + 1 < argc) {
            opt.objdump_path = argv[++i];
        } else if (arg == "--seed" && i + 1 < argc) {
            rng.state = std::strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--bench-lower" && i + 1 < argc) {
            bench = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 0));
            if (!*bench) return 2;
        } else if (arg == "--stress-fit" && i + 1 < argc) {
            fit = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 0));
        } else if (arg == "--stress-diff" && i + 1 < argc) {
            diff = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 0));
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage();
            return 2;
        }
    }

    try {
        if (fit) return stress_fit(rng, *fit);
        if (diff) return stress_diff(rng, *diff);
        std::vector<CorpusCase> cases;
        if (!opt.hex_input.empty()) {
            cases.push_back({
                "cli_hex", "custom", "User-supplied --hex x64 bytes",
                parse_hex_bytes(opt.hex_input), 64, false, {}
            });
            if (opt.state) {
                cases.back().setup = [seed = *opt.state](Cpu& cpu, Memory& mem) { random_state(seed, cpu, mem); };
                cases.back().may_fault = true;
            }
        } else {
            cases = build_corpus();
            if (!opt.filter.empty()) {
                std::vector<CorpusCase> filtered;
                for (auto& tc : cases) {
                    if (tc.name.find(opt.filter) != std::string::npos ||
                        tc.category.find(opt.filter) != std::string::npos) {
                        filtered.push_back(std::move(tc));
                    }
                }
                cases = std::move(filtered);
            }
        }

        if (cases.empty()) {
            std::cerr << "No corpus blocks matched filter '" << opt.filter << "'.\n";
            return 1;
        }

        if (bench) {
            bench_lower(cases, opt, *bench);
            return 0;
        }

        std::vector<BlockReport> reports;
        reports.reserve(cases.size());

        bool any_mismatch_or_err = false;
        for (const auto& tc : cases) {
            Memory decode_mem;
            decode_mem.map(kGuestCodeBase, 0x4000, Read | Write | Execute);
            auto decoded = decode_block_bytes(decode_mem, kGuestCodeBase, tc.bytes);

            BlockReport br{};
            br.name = tc.name;
            br.category = tc.category;
            br.description = tc.description;
            br.raw_bytes = tc.bytes;
            br.decoded = decoded;

            if (opt.mode == "plain" || opt.mode == "both") {
                br.modes.push_back(analyze_mode(tc, decoded, /*ordered=*/false, opt));
            }
            if (opt.mode == "ordered" || opt.mode == "both") {
                br.modes.push_back(analyze_mode(tc, decoded, /*ordered=*/true, opt));
            }
            for (const auto& m : br.modes) {
                for (const auto status : {m.diff.status, m.linked_diff.status})
                    if (status != ExecStatus::Pass && status != ExecStatus::Skipped) any_mismatch_or_err = true;
            }
            reports.push_back(std::move(br));
        }

        if (opt.json) print_json(reports);
        else print_table(reports, opt);

        return any_mismatch_or_err ? 1 : 0;
    } catch (const std::exception& e) {
        std::cerr << "jitlab error: " << e.what() << "\n";
        return 1;
    }
}
