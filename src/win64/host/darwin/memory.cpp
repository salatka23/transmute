#include "win64/memory.hpp"
#include "win64/host/darwin/guard_faults.hpp"

#include <arm_neon.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <bitset>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

constexpr Va end_of_user_space = Va{1} << 47;
constexpr Va page_mask = page_size - 1;
constexpr Va host_page = 16384;
constexpr Va host_mask = host_page - 1;

// Copy one guest operand. Direct readers do not take a lock, so a naturally
// aligned operand has to move in one host access on both sides. x86 processors
// with AVX extend that guarantee to aligned 16-byte vectors, and LSE2 gives it
// to Q registers. A library memcpy may split either copy.
inline void copy_operand(void* dst, const void* src, std::size_t n) noexcept {
    switch (n) {
    case 1: std::memcpy(dst, src, 1); return;
    case 2: std::memcpy(dst, src, 2); return;
    case 4: std::memcpy(dst, src, 4); return;
    case 8: std::memcpy(dst, src, 8); return;
    case 16: {
        uint8x16_t value;
        asm volatile("ldr %q0, [%1]" : "=w"(value) : "r"(src) : "memory");
        asm volatile("str %q0, [%1]" : : "w"(value), "r"(dst) : "memory");
        return;
    }
    default: std::memcpy(dst, src, n);
    }
}

// Guest VA [0, flat_span) lives at a constant host offset. Translated code
// and lock-free C++ paths consult one table byte per 4 KiB guest page before
// touching the bytes directly. A table byte is only a fast-path hint: zero
// always selects the exact checked path, which still enforces every right,
// guard and fault.
//
// Darwin charges reservation and teardown linearly in the reserved span
// (about 60 ms to map and 90 ms to unmap 2^46 bytes on an M1), so the window
// is claimed in 4 GiB chunks only where the guest maps memory. A chunk is
// taken with VM_FLAGS_FIXED, never overwriting a host mapping. If a chunk is
// unavailable, guest memory there simply stays on the checked path.
struct FlatSpace {
    static constexpr Va window = Va{1} << 45; // host address of guest VA 0
    static constexpr Va chunk = Va{1} << 32;
    std::byte* base{};
    std::uint8_t* table{};
    std::atomic<bool> owned{false};
    std::bitset<flat_span / chunk> claimed, refused;

    static FlatSpace* claim() {
        static FlatSpace space;
        static const bool ready = [] {
            if (const char* v = std::getenv("TRANSMUTE_FLAT_MEMORY"); v && v[0] == '0') return false;
            if (static_cast<Va>(getpagesize()) != host_page) return false;
            void* t = mmap(nullptr, flat_span / page_size, PROT_READ | PROT_WRITE,
                           MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
            if (t == MAP_FAILED) return false;
            space.base = reinterpret_cast<std::byte*>(window);
            space.table = static_cast<std::uint8_t*>(t);
            return true;
        }();
        if (!ready || space.owned.exchange(true)) return nullptr;
        return &space;
    }

    // Claim every chunk under guest [lo, hi). Called with the owner's VM
    // lock held, so the bitsets need no further synchronization.
    bool reserve(Va lo, Va hi) {
        for (Va c = lo / chunk; c <= (hi - 1) / chunk; ++c) {
            if (claimed[c]) continue;
            if (refused[c]) return false;
            auto address = static_cast<mach_vm_address_t>(window + c * chunk);
            // Anonymous pages are demand-zero. Like fresh(), give the private
            // backing RW (never X) from the start. Only the table grants guest
            // access here. The separate faulting window still starts at NONE.
            constexpr auto rw = VM_PROT_READ | VM_PROT_WRITE;
            if (mach_vm_map(mach_task_self(), &address, chunk, 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE,
                            rw, rw, VM_INHERIT_NONE) != KERN_SUCCESS) {
                refused[c] = true;
                return false;
            }
            claimed[c] = true;
        }
        return true;
    }
    void release() { owned.store(false); }

    // Replace host pages with fresh demand-zero memory. Concurrent stale
    // accesses from a racing guest thread observe zeros instead of SIGBUS.
    void fresh(Va lo, Va hi) {
        if (lo >= hi) return;
        if (mmap(base + lo, hi - lo, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
            throw std::system_error(errno, std::generic_category(), "flat guest release");
    }
    void set(Va address, std::uint8_t value) {
        std::atomic_ref(table[address / page_size]).store(value, std::memory_order_relaxed);
    }
};

// Only the VM owner mutates the sparse window, under its VM lock. Fixed
// Mach mappings without OVERWRITE fail on collision. Only replace ranges
// we already own. Neither the margins nor the holes grant guest access.
struct GuardSpace {
    static constexpr Va window = Va{1} << 44, span = Va{1} << 43;
    // A guarded translation can hoist the base for a full 36-bit VA.
    // Claim that range as a unit on the first low mapping, independently
    // of the smaller reservations used for the flat permission table.
    static constexpr Va chunk = Va{1} << 36, margin = 65536;
    static_assert(window + span + margin <= FlatSpace::window);
    std::bitset<span / chunk> claimed;
    std::atomic<bool> enabled{};
    bool margins{}, low_margin{};
    // Where aliases end. A program runs code that only uses them below 2^36,
    // see reserve_low(). Its DLLs, heaps and stacks above that would each
    // claim a chunk for nothing, and get a second mapping of their pages.
    Va limit = span;
    // Shared by all images, so loading many DLLs cannot multiply read-ahead.
    unsigned prefetch_units = (1u << 20) / Memory::image_unit;

    static bool blank(Va address, Va size, bool replace = false) noexcept {
        auto target = static_cast<mach_vm_address_t>(address);
        const int flags = VM_FLAGS_FIXED | (replace ? VM_FLAGS_OVERWRITE : 0);
        return mach_vm_map(mach_task_self(), &target, size, 0, flags, MACH_PORT_NULL, 0, FALSE,
                           VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) == KERN_SUCCESS;
    }

    explicit GuardSpace(bool ordered) {
        const char* v = std::getenv("TRANSMUTE_GUARD_WINDOW");
        if (ordered || !v || std::strcmp(v, "1") || static_cast<Va>(getpagesize()) != host_page) return;
        if (!blank(window - margin, margin)) return;
        if (!blank(window + span, margin)) {
            mach_vm_deallocate(mach_task_self(), window - margin, margin);
            return;
        }
        margins = true;
        enabled.store(host::install_signal_handlers());
    }
    // A check on the start of an operand alone needs a little room
    // above 2^36. Claim that trailing margin in the same Mach call as
    // the low chunk. A collision simply leaves the usual sparse policy.
    void reserve_low() noexcept {
        if (!enabled.load(std::memory_order_relaxed) || claimed[0] || claimed[1]) return;
        if (blank(window, chunk + margin)) {
            claimed[0] = true;
            low_margin = true;
            limit = chunk;
        }
    }
    ~GuardSpace() {
        if (!margins) return;
        if (low_margin) mach_vm_deallocate(mach_task_self(), window + chunk, margin);
        for (Va c = 0; c < claimed.size(); ++c)
            if (claimed[c]) mach_vm_deallocate(mach_task_self(), window + c * chunk, chunk);
        mach_vm_deallocate(mach_task_self(), window + span, margin);
        mach_vm_deallocate(mach_task_self(), window - margin, margin);
    }
    void disable() noexcept {
        if (!enabled.exchange(false)) return;
        // Previously emitted code may still hold G. Leave only inaccessible
        // reservations behind. Never resume with a stale writable alias.
        for (Va c = 0; c < claimed.size(); ++c) {
            const auto address = window + c * chunk;
            if (claimed[c] && !blank(address, chunk, true) &&
                mach_vm_protect(mach_task_self(), address, chunk, FALSE, VM_PROT_NONE) != KERN_SUCCESS)
                std::terminate();
        }
    }
    bool reserve(Va lo, Va hi) noexcept {
        for (Va c = lo / chunk; c <= (hi - 1) / chunk; ++c) {
            if (claimed[c]) continue;
            // The first margin bytes of the second chunk may already
            // belong to us. Only reserve its tail, without overwriting.
            const Va skip = c == 1 && low_margin ? margin : 0;
            if (!blank(window + c * chunk + skip, chunk - skip)) {
                disable();
                return false;
            }
            if (skip) low_margin = false;
            claimed[c] = true;
        }
        return true;
    }
    void clear(Va lo, Va hi) noexcept {
        if (!blank(window + lo, hi - lo, true)) disable();
    }

    struct Alias {
        Va source{};
        unsigned protection{};
    };
    void apply(Va lo, Va hi, Alias alias, bool remap) noexcept {
        if (!enabled.load(std::memory_order_relaxed)) return;
        if (!alias.protection) {
            if (remap) clear(lo, hi);
            return;
        }
        auto target = static_cast<mach_vm_address_t>(window + lo);
        const auto prot = VM_PROT_READ | ((alias.protection & Write) ? VM_PROT_WRITE : 0);
        if (remap) {
            vm_prot_t current{}, maximum{};
            if (mach_vm_remap(mach_task_self(), &target, hi - lo, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                              mach_task_self(), alias.source, FALSE, &current, &maximum,
                              VM_INHERIT_NONE) != KERN_SUCCESS || (current & prot) != prot) {
                disable();
                return;
            }
            if (current == prot) return;
        }
        if (mach_vm_protect(mach_task_self(), target, hi - lo, FALSE, prot) != KERN_SUCCESS) disable();
    }
};

void require_range(Va base, std::size_t size, unsigned rights = None) {
    if (!size || ((base | size) & page_mask) || base >= end_of_user_space ||
        size > end_of_user_space - base || (rights & ~(Read | Write | Execute | Guard | WriteWatch)))
        throw std::invalid_argument("invalid guest memory range or protection");
}

std::string describe(Va address, unsigned access, bool guard) {
    const char* type = access == Write ? "write" : access == Execute ? "execute" : access == Read ? "read" : "VM";
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "guest %s %s at %#llx", type, guard ? "guard fault" : "fault", address);
    return buffer;
}

// The backing bytes are always non-executable. The guest can have four
// different protections inside a single Darwin page, enforced at every
// access, including instruction fetches and LOCKed read-modify-writes.
struct Page {
    std::uint64_t generation;
    unsigned rights;
    bool translated; // a translator holds the current generation
};

struct Backing {
    Va base;
    std::size_t size;
    Page initial;
    MappingOrigin origin;
    std::unique_ptr<Page, decltype(&std::free)> pages;
    // Image pages can have different initial rights. Keep one byte each
    // and leave their much larger generation/translation records demand-zero.
    std::unique_ptr<std::uint8_t[]> image_rights;
    std::byte* bytes;
    std::shared_ptr<MemoryView> view;
    Va revision{}, revision_epoch{};
    bool flat{}, host_readonly{};
    bool code{}; // some page was translated once
    // An image whose units still wait for their file bytes. `alias` is a
    // second host mapping of the same flat pages, see Impl::materialize().
    Memory::ImageFill fill;
    // One bit per guest page still missing from the private snapshot.
    static_assert(Memory::image_unit == 16 * page_size);
    std::vector<std::uint16_t> pending;
    std::size_t waiting{};
    std::byte* alias{};

    Backing(Va base, std::size_t size, Page initial, MappingOrigin origin,
            std::shared_ptr<MemoryView> external = {}, std::byte* placed = nullptr)
        : base(base), size(size), initial(initial), origin(origin),
          pages(static_cast<Page*>(std::calloc(size / page_size, sizeof(Page))), &std::free),
          view(std::move(external)) {
        if (!pages) throw std::bad_alloc();
        if (placed) {
            // The owner provides and later releases these flat host pages.
            bytes = placed;
            flat = true;
            if (view) revision = view->revision();
            return;
        }
        if (view) {
            bytes = view->bytes().data();
            revision = view->revision();
            if (view->copy_on_write()) copies = std::make_unique<PrivatePages>();
            return;
        }
        void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "guest mmap");
        bytes = static_cast<std::byte*>(p);
    }
    ~Backing() {
        filled();
        if (bytes && !view && !flat) munmap(bytes, size);
    }

    bool unfilled(Va address) const { return fill && pending[(address - base) / Memory::image_unit]; }
    // Drop the source of an image and the second mapping used to fill it.
    void filled() {
        fill = nullptr;
        if (auto* mapped = std::exchange(alias, nullptr)) munmap(mapped, (size + host_mask) & ~host_mask);
    }

    unsigned rights_at(Va address) const {
        const auto i = (address - base) / page_size;
        const auto& meta = pages.get()[i];
        if (meta.generation) return meta.rights;
        return image_rights ? image_rights[i] : initial.rights;
    }
    // Translated code and lock-free paths may access a flat page directly
    // only when no side effect beyond the bytes themselves is required.
    std::uint8_t fast_bits(unsigned rights) const {
        if (!flat || (rights & (Guard | WriteWatch))) return 0;
        std::uint8_t bits = (rights & Read) ? fast_read : 0;
        if (rights & Execute) bits |= fast_exec;
        // A shared view can alias executable pages in this or another
        // process. Its writes must publish the view revision, so only
        // private memory accepts direct stores.
        if ((rights & Write) && !(rights & Execute) && !host_readonly && (!view || view->direct_writes()))
            bits |= fast_write;
        return bits;
    }
    // The same for one page. Without its file bytes it is not accessible.
    std::uint8_t page_bits(Va address, unsigned rights) const { return unfilled(address) ? 0 : fast_bits(rights); }

    // The guest COW unit is exactly 4 KiB, even if the native backing uses
    // 16 KiB pages. Read through the original mapping until the first write.
    using PrivatePages = std::map<Va,std::array<std::byte,page_size>>;
    std::unique_ptr<PrivatePages> copies;

    void read_view(std::byte* ptr, void* dst, std::size_t n, bool locked) {
        if (copies) {
            const auto offset = static_cast<Va>(ptr - bytes);
            if (auto it = copies->find(offset / page_size); it != copies->end()) {
                std::memcpy(dst, it->second.data() + (offset & page_mask), n);
                return;
            }
        }
        if (locked) {
            copy_operand(dst, ptr, n);
            return;
        }
        auto& fence = view->fence();
        const auto before = fence.stamp();
        if (!(before & 1)) {
            copy_operand(dst, ptr, n);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (before == fence.stamp()) return;
        }
        // A writer raced the snapshot. Repeat the copy under its lease.
        std::lock_guard lock(fence);
        copy_operand(dst, ptr, n);
    }

    void write_view(std::byte* ptr, const void* src, std::size_t n, bool locked) {
        std::unique_lock guard(view->fence(), std::defer_lock);
        if (!locked) guard.lock();
        if (copies) {
            const auto offset = static_cast<Va>(ptr - bytes);
            auto [it, first] = copies->try_emplace(offset / page_size);
            if (first) std::memcpy(it->second.data(), bytes + (offset & ~page_mask), page_size);
            ptr = it->second.data() + (offset & page_mask);
        }
        copy_operand(ptr, src, n);
        view->changed();
    }

    Page& page(Va address) {
        // Leave large reservations demand-zero until their first use.
        const auto i = (address - base) / page_size;
        Page& state = pages.get()[i];
        if (!state.generation) {
            state = initial;
            if (image_rights) state.rights = image_rights[i];
        }
        return state;
    }

    // Forget the translated marks of pages about to be unmapped. Data never
    // had any, so large reservations keep their untouched metadata.
    bool retire(Va lo, Va hi) {
        bool stale = false;
        if (code)
            for (Va a = lo; a < hi; a += page_size)
                stale |= std::exchange(pages.get()[(a - base) / page_size].translated, false);
        return stale;
    }
};

struct Segment {
    Va end;
    std::shared_ptr<Backing> storage; // partial unmap can split a mapping
};

} // namespace

MemoryFault::MemoryFault(Va address, unsigned access, bool guard)
    : std::runtime_error(describe(address, access, guard)), address(address), access(access), guard(guard) {}

struct Memory::Impl {
    host::VmMutex mutex;
    std::map<Va, Segment> segments;
    std::uint64_t epoch{1};
    std::atomic<Va> code_revision{1};
    std::atomic<Va> image_revision{1};
    std::atomic<bool> ordered{[] {
        const char* v = std::getenv("TRANSMUTE_TSO");
        return v && v[0] == '1';
    }()};
    FlatSpace* flat{FlatSpace::claim()};
    GuardSpace guard{ordered.load(std::memory_order_relaxed)};
    // Translated code may index any table entry. Engines without the flat
    // space read this shared all-zero table and always take the checked path.
    static const std::uint8_t* zero_table() {
        static const auto* table = [] {
            void* t = mmap(nullptr, flat_span / page_size, PROT_READ, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
            if (t == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "guest access table");
            return static_cast<const std::uint8_t*>(t);
        }();
        return table;
    }

    bool exiting{};
    Impl() = default;
    ~Impl() {
        // Only a subsequent Memory owner needs clean flat pages. At
        // process exit still drop the segment references (shared views
        // can own files), but never recycle this flat or guard window.
        if (exiting) {
            guard.margins = false;
            // The last owner is about to _exit. Leave private anonymous
            // mappings and lazy image aliases to the kernel along with
            // the flat window. Keep normal destruction of ImageFill and
            // MemoryView owners (file mappings and sharing leases).
            for (auto& [base, segment] : segments) {
                auto& store = *segment.storage;
                store.alias = nullptr;
                if (!store.view) store.bytes = nullptr;
            }
            return;
        }
        if (!flat) return;
        try {
            for (auto& [base, segment] : segments)
                if (segment.storage->flat) {
                    // This owner has no concurrent readers during teardown.
                    std::memset(flat->table + base / page_size, 0, (segment.end - base) / page_size);
                    flat->fresh(base & ~host_mask, (segment.end + host_mask) & ~host_mask);
                }
        } catch (...) {
            // Never hand a partially cleared window to another owner.
            return;
        }
        segments.clear();
        flat->release();
    }

    bool flat_range(Va base, std::size_t size) const {
        return flat && size && base < flat_span && size <= flat_span - base &&
               flat->reserve(base & ~host_mask, (base + size + host_mask) & ~host_mask);
    }

    // Refresh table bytes from authoritative page rights.
    void publish(Backing& store, Va lo, Va hi) {
        if (!store.flat) return;
        for (Va a = lo; a < hi; a += page_size) flat->set(a, store.page_bits(a, store.rights_at(a)));
    }

    // Write the file bytes of one image unit before its first access. Until
    // then its table bytes are clear, but another thread can speculatively
    // load an operand before the table byte that allows it, and then use
    // stale zeros. Fill flat pages through the alias: their guest address has
    // no translation before the first allowed access, so nothing can load
    // from it early.
    void materialize(Backing& store, Va address, bool probe = false) {
        const auto unit = (address - store.base) / Memory::image_unit;
        auto& missing = store.pending[unit];
        if (!missing) return;
        const auto offset = unit * Memory::image_unit;
        const auto size = std::min(Memory::image_unit, store.size - offset);
        auto* const dest = store.alias ? store.alias : store.bytes;
        // A probe pins the exact bytes that were compared even if the PE
        // file is later modified. Keep the whole unit off the direct paths
        // until all its pages are ready, including Darwin page neighbors.
        unsigned wanted = missing;
        if (probe) wanted &= 1u << ((address - store.base - offset) / page_size);
        while (wanted) {
            const auto first = std::countr_zero(wanted);
            const auto count = std::countr_one(wanted >> first);
            const auto start = offset + first * page_size;
            store.fill(start, {dest + start, count * page_size});
            const auto run = ((1u << count) - 1) << first;
            missing &= ~run;
            wanted &= ~run;
        }
        if (missing) return;
        if (!--store.waiting) store.filled();
        std::atomic_thread_fence(std::memory_order_release);
        const auto lo = store.base + offset;
        publish(store, lo, lo + size);
        guard_refresh(lo, lo + size, true);
    }
    void materialize(Backing& store) {
        for (Va a = store.base; store.fill && a < store.base + store.size; a += Memory::image_unit) materialize(store, a);
    }

    static std::byte* alias(const Backing& store) {
        mach_vm_address_t target{};
        vm_prot_t current{}, maximum{};
        constexpr auto rw = VM_PROT_READ | VM_PROT_WRITE;
        const auto size = (store.size + host_mask) & ~host_mask;
        if (mach_vm_remap(mach_task_self(), &target, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                          reinterpret_cast<mach_vm_address_t>(store.bytes), FALSE, &current, &maximum,
                          VM_INHERIT_NONE) != KERN_SUCCESS) return nullptr;
        auto* mapped = reinterpret_cast<std::byte*>(target);
        if ((current & rw) == rw) return mapped;
        munmap(mapped, size);
        return nullptr;
    }

    // Where a new private allocation lives in the flat space, or null.
    std::byte* place(Va base, std::size_t size) {
        if (!flat_range(base, size)) return nullptr;
        const Va first = base & ~host_mask, last = (base + size + host_mask) & ~host_mask;
        // A remapped view owns its host pages outright. Keep a private
        // neighbor that would share one of them on the checked path.
        const auto* head = first == base ? nullptr : flat_neighbor(first, base, base + size);
        const auto* tail = last == base + size ? nullptr : flat_neighbor(last - host_page, base, base + size);
        if ((head && head->storage->view) || (tail && tail->storage->view)) return nullptr;
        return flat->base + base;
    }

    // The segments for [lo, hi) are already gone. Zero and release their
    // flat bytes, keeping 4 KiB neighbors that share an edge host page.
    void release(Va lo, Va hi) {
        for (Va a = lo; a < hi; a += page_size) flat->set(a, 0);
        const Va first = lo & ~host_mask, last = (hi + host_mask) & ~host_mask;
        Va inner_lo = first, inner_hi = last;
        if (lo != first && flat_neighbor(first, lo, hi)) {
            std::memset(flat->base + lo, 0, std::min(hi, first + host_page) - lo);
            inner_lo = first + host_page;
        }
        if (hi != last && inner_lo < last && flat_neighbor(last - host_page, lo, hi)) {
            const Va from = std::max(lo, last - host_page);
            std::memset(flat->base + from, 0, hi - from);
            inner_hi = last - host_page;
        }
        if (inner_lo < inner_hi) flat->fresh(inner_lo, inner_hi);
    }

    const Segment* flat_neighbor(Va page, Va lo, Va hi) const {
        auto it = segments.upper_bound(page + host_page - 1);
        while (it != segments.begin()) {
            --it;
            if (it->second.end <= page) break;
            if ((it->first >= hi || it->second.end <= lo) && it->second.storage->flat) return &it->second;
        }
        return nullptr;
    }

    // A direct pointer when one table lookup proves the whole access.
    // Direct copies keep x86 single-copy atomicity for naturally aligned
    // 1, 2, 4, 8 and 16 byte operands. In ordered mode a load is an acquire and
    // a store a release, matching the TSO order of the inline JIT paths.
    void direct_load(void* dst, const std::byte* p, std::size_t size) const {
        const bool order = ordered.load(std::memory_order_relaxed);
        const auto a = reinterpret_cast<std::uintptr_t>(p);
        const int mo = order ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED;
        switch (size) {
        case 1: { auto v = __atomic_load_n(reinterpret_cast<const std::uint8_t*>(p), mo); std::memcpy(dst, &v, 1); return; }
        case 2: if (!(a & 1)) { auto v = __atomic_load_n(reinterpret_cast<const std::uint16_t*>(p), mo); std::memcpy(dst, &v, 2); return; } break;
        case 4: if (!(a & 3)) { auto v = __atomic_load_n(reinterpret_cast<const std::uint32_t*>(p), mo); std::memcpy(dst, &v, 4); return; } break;
        case 8: if (!(a & 7)) { auto v = __atomic_load_n(reinterpret_cast<const std::uint64_t*>(p), mo); std::memcpy(dst, &v, 8); return; } break;
        default: break;
        }
        copy_operand(dst, p, size);
        if (order) std::atomic_thread_fence(std::memory_order_acquire);
    }
    void direct_store(std::byte* p, const void* src, std::size_t size) const {
        const bool order = ordered.load(std::memory_order_relaxed);
        const auto a = reinterpret_cast<std::uintptr_t>(p);
        const int mo = order ? __ATOMIC_RELEASE : __ATOMIC_RELAXED;
        switch (size) {
        case 1: { std::uint8_t v; std::memcpy(&v, src, 1); __atomic_store_n(reinterpret_cast<std::uint8_t*>(p), v, mo); return; }
        case 2: if (!(a & 1)) { std::uint16_t v; std::memcpy(&v, src, 2); __atomic_store_n(reinterpret_cast<std::uint16_t*>(p), v, mo); return; } break;
        case 4: if (!(a & 3)) { std::uint32_t v; std::memcpy(&v, src, 4); __atomic_store_n(reinterpret_cast<std::uint32_t*>(p), v, mo); return; } break;
        case 8: if (!(a & 7)) { std::uint64_t v; std::memcpy(&v, src, 8); __atomic_store_n(reinterpret_cast<std::uint64_t*>(p), v, mo); return; } break;
        default: break;
        }
        if (order) std::atomic_thread_fence(std::memory_order_release);
        copy_operand(p, src, size);
    }

    std::byte* fast(Va address, std::size_t size, std::uint8_t need) const {
        if (!flat || address >= flat_span || !size || size > page_size - (address & page_mask)) return nullptr;
        const auto bits = std::atomic_ref(flat->table[address / page_size]).load(std::memory_order_relaxed);
        return (bits & need) == need ? flat->base + address : nullptr;
    }

    // Writers already hold mutex. Publish changes after the bytes and tag.
    // A clear mark means that no translator has seen the previous tag, so no
    // block or link can depend on it. code_page() sets the mark under the
    // same lock as it reads the tag.
    void invalidated(bool translated, bool image) {
        if (!translated) return;
        if (image) image_revision.store(epoch, std::memory_order_release);
        code_revision.store(epoch, std::memory_order_release);
    }
    void modified(Page& page, Backing& store, Va address) {
        page.generation = ++epoch;
        if (std::exchange(page.translated, false)) {
            invalidated(true, store.origin == MappingOrigin::Internal);
            translation_changed(address, page);
        }
    }

    // Positive translations are valid until a segment is split or
    // removed. Access is serialized by mutex. Never cache permissions,
    // aliases, page generations or guards here.
    struct Translation { Va page{}; Backing* backing{}; };
    std::array<Translation,1024> translations{};

    Backing* find(Va address) {
        const auto page = address / page_size;
        auto& slot = translations[page % translations.size()];
        if (slot.page == page && slot.backing) return slot.backing;
        auto it = segments.upper_bound(address);
        if (it == segments.begin()) return nullptr;
        auto& segment = std::prev(it)->second;
        if (address >= segment.end) return nullptr;
        slot = {page,segment.storage.get()};
        return slot.backing;
    }

    // Sharing a Darwin page is safe only when all four guest subpages
    // describe the same contiguous, aligned host page. In particular a
    // private COW copy may diverge from the address in the original view.
    GuardSpace::Alias guard_alias(Va address) {
        std::array<host::GuardPage, host_page / page_size> pages{};
        Va source{};
        bool readonly = false;
        const Backing* image = nullptr;
        for (std::size_t i = 0; i < pages.size(); ++i) {
            const auto a = address + i * page_size;
            auto* store = find(a);
            if (!store || (store->view && !store->flat) || store->unfilled(a)) return {};
            const auto ptr = reinterpret_cast<Va>(store->bytes + (a - store->base));
            if (!i) source = ptr;
            if ((source & host_mask) || ptr != source + i * page_size) return {};
            const auto& meta = store->pages.get()[(a - store->base) / page_size];
            pages[i] = {store->rights_at(a), meta.translated};
            // PE section boundaries are commonly only 4 KiB aligned.
            // The alias is data-only. Across sections of one image it
            // can grant the intersection of data rights, never the union.
            if (!i && store->image_rights) image = store;
            if (image) {
                if (store != image || (pages[i].rights & (Read | Guard | WriteWatch)) != Read) return {};
                readonly |= !(pages[i].rights & Write);
                pages[i].rights = Read | Write;
            }
            // A normal shared write must still publish the view revision.
            readonly |= store->host_readonly || (store->view && !store->view->direct_writes());
        }
        auto protection = host::guard_protection(pages);
        if (readonly) protection &= ~Write;
        return {source, protection};
    }

    // A brand new allocation has uniform rights and contiguous bytes. Map
    // the interior in one operation without faulting in its Page array.
    // Either edge can share a host page with a different allocation.
    void guard_map(Va lo, Va hi) {
        if (!guard.enabled.load(std::memory_order_relaxed) || lo >= guard.limit) return;
        hi = std::min(hi, guard.limit);
        if (!guard.reserve(lo, hi)) return;
        if (lo & host_mask) {
            const auto first = lo & ~host_mask;
            const auto alias = guard_alias(first);
            if (alias.protection) guard.apply(first, first + host_page, alias, true);
            lo = first + host_page;
        }
        if (lo >= hi) return;
        const auto end = hi & ~host_mask;
        if (lo < end) {
            const auto alias = guard_alias(lo);
            // This range was inaccessible before map(), including for a
            // previously unmapped allocation. Leave reservations alone.
            if (alias.protection) guard.apply(lo, end, alias, true);
        }
        if (end < hi) {
            const auto alias = guard_alias(end);
            if (alias.protection) guard.apply(end, end + host_page, alias, true);
        }
    }

    // Rebuild maximal contiguous runs after permissions or backing change.
    // In particular discard may replace the object behind the same pointer.
    // At first publication every host page contains a previously missing
    // guest page, so an inaccessible run needs no replacement mapping.
    void guard_refresh(Va lo, Va hi, bool fresh = false) {
        if (!guard.enabled.load(std::memory_order_relaxed) || lo >= guard.limit) return;
        lo &= ~host_mask;
        hi = (std::min(hi, guard.limit) + host_mask) & ~host_mask;
        auto run = guard_alias(lo);
        for (Va a = lo + host_page; a < hi; a += host_page) {
            const auto next = guard_alias(a);
            if (run.protection == next.protection &&
                (!run.protection || run.source + (a - lo) == next.source)) continue;
            if (!fresh || run.protection) guard.apply(lo, a, run, true);
            lo = a;
            run = next;
        }
        if (!fresh || run.protection) guard.apply(lo, hi, run, true);
    }
    void translation_changed(Va address, const Page& page) {
        if (!(page.rights & Write) || !guard.enabled.load(std::memory_order_relaxed) ||
            address >= guard.limit) return;
        const auto lo = address & ~host_mask;
        guard.apply(lo, lo + host_page, guard_alias(lo), false);
    }

    // A view always checks its fence and any private COW copy. Only a
    // private mapping can supply a direct page for this held Batch. Split
    // operands, guard consumption and faults use the full transfer path.
    template<bool writing>
    bool scalar(Va address, void* dst, const void* src, std::size_t size, unsigned access,
                std::byte** cacheable_page = nullptr) {
        if (size > 16 || size > page_size - (address & page_mask)) return false;
        auto* storage = find(address);
        if (!storage) return false;
        auto& page = storage->page(address);
        if ((page.rights & (access|Guard)) != access) return false;
        if (storage->view) {
            if constexpr (writing) return false;
            storage->read_view(storage->bytes+(address-storage->base),dst,size,false);
            return true;
        }
        if (storage->fill) materialize(*storage, address);
        auto* page_base = storage->bytes + ((address & ~page_mask) - storage->base);
        auto* bytes = page_base + (address & page_mask);
        if constexpr (writing) dst = bytes;
        else src = bytes;
        switch (size) {
        case 8:  std::memcpy(dst,src,8); break;
        case 1:  std::memcpy(dst,src,1); break;
        case 4:  std::memcpy(dst,src,4); break;
        case 2:  std::memcpy(dst,src,2); break;
        case 16: copy_operand(dst,src,16); break;
        default: return false;
        }
        if constexpr (writing) {
            modified(page, *storage, address);
            if (cacheable_page && !(page.rights & (Execute | WriteWatch))) *cacheable_page = page_base;
        } else {
            if (cacheable_page && access == Read && !(page.rights & WriteWatch)) *cacheable_page = page_base;
        }
        return true;
    }

    // Caller holds the memory lock. A guard is consumed exactly once, and
    // faults name the first inaccessible byte of an unaligned operand.
    template<class F>
    void visit(Va address, std::size_t size, unsigned access, F&& action) {
        if (size && (address >= end_of_user_space || size > end_of_user_space - address))
            throw MemoryFault(address >= end_of_user_space ? address : end_of_user_space, access);
        for (auto end = address + size; address < end;) {
            auto* store = find(address);
            if (!store) throw MemoryFault(address, access);
            auto& page = store->page(address);
            if (access && (page.rights & Guard)) {
                modified(page, *store, address);
                page.rights &= ~Guard;
                if (store->flat) flat->set(address, store->page_bits(address, page.rights));
                guard_refresh(address, address + 1);
                throw MemoryFault(address, access, true);
            }
            if ((page.rights & access) != access) throw MemoryFault(address, access);
            if (access && store->fill) materialize(*store, address);
            const auto length = std::min(end - address, page_size - (address & page_mask));
            auto* data = store->bytes + (address - store->base);
            if constexpr (std::is_invocable_v<F, Page&, std::byte*, std::size_t, Backing&>)
                action(page, data, length, *store);
            else action(page, data, length);
            address += length;
        }
    }

    void validate(Va address, std::size_t size, unsigned access) {
        visit(address, size, access, [](Page&, std::byte*, std::size_t) {});
    }

    template<class F>
    void transfer(Va address, std::size_t size, unsigned access, F&& action) {
        // Preflight crossing stores and reads so an exception cannot expose
        // a partial result. The common single-page case needs one lookup.
        if (size > page_size - (address & page_mask)) validate(address, size, access);
        visit(address, size, access, action);
    }

    struct Transaction {
        std::unique_lock<MemoryFence> first, second;
    };

    // An x64 RMW can touch two different views. Validate all subpages before
    // any side effect and take distinct domain leases in native identity order.
    Transaction transaction(Va address, std::size_t size, unsigned access) {
        MemoryFence *a{}, *b{};
        visit(address,size,access,[&](Page&,std::byte*,std::size_t,Backing& store) {
            if (!store.view) return;
            auto* fence = &store.view->fence();
            if (!a) a = fence;
            else if (a->key() != fence->key()) b = fence;
        });
        Transaction held;
        if (b && b->key() < a->key()) std::swap(a,b);
        if (a) held.first = std::unique_lock(*a);
        if (b) held.second = std::unique_lock(*b);
        return held;
    }

    void load(Va address, void* dst, std::size_t size, unsigned access, bool locked = false) {
        if (!locked && size <= 16 && size > page_size - (address & page_mask)) {
            auto held = transaction(address,size,access);
            load(address,dst,size,access,true);
            return;
        }
        auto* out = static_cast<std::byte*>(dst);
        transfer(address, size, access, [&](Page&, std::byte* bytes, std::size_t n, Backing& store) {
            if (store.view) store.read_view(bytes, out, n, locked);
            else copy_operand(out, bytes, n);
            out += n;
        });
    }

    void store(Va address, const void* src, std::size_t size, bool locked = false) {
        if (!locked && size <= 16 && size > page_size - (address & page_mask)) {
            auto held = transaction(address,size,Write);
            store(address,src,size,true);
            return;
        }
        auto* in = static_cast<const std::byte*>(src);
        transfer(address, size, Write, [&](Page& page, std::byte* bytes, std::size_t n, Backing& store) {
            if (store.view) store.write_view(bytes, in, n, locked);
            else copy_operand(bytes, in, n);
            modified(page, store, store.base + (bytes - store.bytes));
            in += n;
        });
    }
};

Memory::Memory() : impl_(std::make_unique<Impl>()) {}
Memory::~Memory() = default;
void Memory::prepare_process_exit() noexcept { impl_->exiting = true; }

void Memory::map(Va base, std::size_t size, unsigned rights, MappingOrigin origin) {
    require_range(base, size, rights);
    if (origin == MappingOrigin::MappedView) throw std::invalid_argument("missing view backing");
    std::lock_guard lock(impl_->mutex);
    auto& segments = impl_->segments;
    auto next = segments.lower_bound(base);
    if ((next != segments.end() && next->first < base + size) ||
        (next != segments.begin() && std::prev(next)->second.end > base))
        throw std::runtime_error("overlapping guest memory mappings");
    auto* placed = impl_->place(base, size);
    auto backing = std::make_shared<Backing>(base, size, Page{++impl_->epoch, rights, false}, origin,
                                             std::shared_ptr<MemoryView>{}, placed);
    const auto bits = backing->fast_bits(rights);
    segments.emplace_hint(next, base, Segment{base + size, std::move(backing)});
    // Unmapped entries are already clear. In particular a reservation
    // with no rights need not fault in any of the sparse permission table.
    if (bits) std::memset(impl_->flat->table + base / page_size, bits, size / page_size);
    impl_->guard_map(base, base + size);
}

void Memory::map_image(Va base, std::span<const std::uint8_t> rights, std::vector<bool> backed,
                       ImageFill fill, bool lazy) {
    const auto size = rights.size() * page_size;
    unsigned all = None;
    for (const auto right : rights) all |= right;
    require_range(base, size, all);
    if (base % image_unit || backed.size() != (size + image_unit - 1) / image_unit)
        throw std::invalid_argument("invalid guest image layout");
    std::lock_guard lock(impl_->mutex);
    auto& segments = impl_->segments;
    auto next = segments.lower_bound(base);
    if ((next != segments.end() && next->first < base + size) ||
        (next != segments.begin() && std::prev(next)->second.end > base))
        throw std::runtime_error("overlapping guest memory mappings");
    auto* placed = impl_->place(base, size);
    // The loader's own allocation is read-write, see MemoryRegion.
    const Page initial{++impl_->epoch, Read | Write, false};
    auto backing = std::make_shared<Backing>(base, size, initial, MappingOrigin::Internal,
                                             std::shared_ptr<MemoryView>{}, placed);
    backing->image_rights = std::make_unique_for_overwrite<std::uint8_t[]>(rights.size());
    std::memcpy(backing->image_rights.get(), rights.data(), rights.size());
    auto& store = *segments.emplace_hint(next, base, Segment{base + size, std::move(backing)})->second.storage;
    if (lazy && placed && !(store.alias = Impl::alias(store))) lazy = false;
    if (lazy) store.pending.resize(backed.size());
    auto& guard = impl_->guard;
    const bool guarded = guard.enabled.load(std::memory_order_relaxed) && base < guard.limit &&
                         guard.reserve(base, std::min(base + size, guard.limit));
    // A data miss retires the entire guarded block, even after the slow
    // path has filled the unit. Bring in a bounded prefix of image data
    // together. Leave code to the 4 KiB translation probes and keep large
    // constant sections demand-paged beyond this prefix.
    std::size_t ready = 0;
    for (std::size_t unit = 0; unit < backed.size(); ++unit) {
        const auto offset = unit * image_unit;
        const auto length = std::min(image_unit, size - offset);
        // A neighbor can already have touched a partial final host page.
        // Snapshot just that tail now. The preceding complete host pages
        // in the same 64 KiB unit can still wait for first access.
        auto deferred = lazy && backed[unit] ? length & ~host_mask : 0;
        if (deferred && guarded && guard.prefetch_units && unit && base + offset < GuardSpace::chunk) {
            const auto pages = rights.subspan(offset / page_size, length / page_size);
            if (std::ranges::any_of(pages, [](unsigned r) { return r == Read || r == (Read | Write); })) {
                --guard.prefetch_units;
                deferred = 0;
            }
        }
        if (deferred) {
            if (guarded && ready < offset) impl_->guard_refresh(base + ready, base + offset, true);
            ready = offset + length;
            store.pending[unit] = (1u << (deferred / page_size)) - 1;
            ++store.waiting;
            if (deferred < length)
                fill(offset + deferred, {(store.alias ? store.alias : store.bytes) + offset + deferred,
                                         length - deferred});
            continue; // flat bytes are already clear until materialize()
        }
        if (backed[unit]) {
            fill(offset, {(store.alias ? store.alias : store.bytes) + offset, length});
            std::atomic_thread_fence(std::memory_order_release);
        }
        if (placed)
            for (auto i = offset / page_size; i < (offset + length) / page_size; ++i)
                if (const auto bits = store.fast_bits(rights[i])) impl_->flat->set(base + i * page_size, bits);
    }
    if (store.waiting) store.fill = std::move(fill);
    else store.filled();
    if (guarded && ready < size) impl_->guard_refresh(base + ready, base + size, true);
}

void Memory::map_view(Va base, unsigned rights, std::shared_ptr<MemoryView> view) {
    if (!view || !view->bytes().data()) throw std::invalid_argument("invalid view backing");
    const auto size = view->bytes().size();
    require_range(base, size, rights);
    std::lock_guard lock(impl_->mutex);
    auto& segments = impl_->segments;
    auto next = segments.lower_bound(base);
    if ((next != segments.end() && next->first < base + size) ||
        (next != segments.begin() && std::prev(next)->second.end > base))
        throw MemoryFault(base, None);
    // Alias a shared view's native pages into the flat space when it owns
    // whole host pages. Copy-on-write views keep their 4 KiB private copies.
    std::byte* placed = nullptr;
    bool readonly = false;
    const Va rounded = (size + host_mask) & ~host_mask;
    const auto source = reinterpret_cast<std::uintptr_t>(view->bytes().data());
    if (impl_->flat_range(base, rounded) && !view->copy_on_write() && !(base & host_mask) && !(source & host_mask) &&
        (next == segments.end() || next->first >= base + rounded)) {
        auto target = reinterpret_cast<mach_vm_address_t>(impl_->flat->base + base);
        vm_prot_t current{}, maximum{};
        if (mach_vm_remap(mach_task_self(), &target, rounded, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                          mach_task_self(), source, FALSE, &current, &maximum, VM_INHERIT_NONE) == KERN_SUCCESS) {
            placed = impl_->flat->base + base;
            readonly = !(current & VM_PROT_WRITE);
        } else {
            impl_->flat->fresh(base, base + rounded);
        }
    }
    auto backing = std::make_shared<Backing>(base, size, Page{++impl_->epoch, rights, false},
                                             MappingOrigin::MappedView, std::move(view), placed);
    backing->host_readonly = readonly;
    if (placed)
        std::memset(impl_->flat->table + base / page_size, backing->fast_bits(rights), size / page_size);
    segments.emplace_hint(next, base, Segment{base + size, std::move(backing)});
    impl_->guard_map(base, base + size);
}

void Memory::unmap(Va base, std::size_t size) {
    require_range(base, size);
    std::lock_guard lock(impl_->mutex);
    auto& segments = impl_->segments;
    const auto end = base + size;
    // Validate before changing the map. Scan segments instead of touching
    // hundreds of thousands of zero pages for a large reservation.
    auto first = segments.upper_bound(base);
    if (first == segments.begin()) throw MemoryFault(base, None);
    --first;
    auto last = first;
    for (Va pos = base;; ++last) {
        if (last == segments.end() || last->first > pos || last->second.end <= pos)
            throw MemoryFault(pos, None);
        pos = last->second.end;
        if (pos >= end) break;
    }
    const bool single_flat = first == last && first->second.storage->flat;
    std::vector<std::pair<Va,Va>> released;
    for (auto it = first; it != segments.end() && it->first < end; ++it) {
        // The part of an image that stays must not wait for its bytes:
        // the unit can cover addresses that are free for others from here on.
        if (it->first < base || it->second.end > end) impl_->materialize(*it->second.storage);
        if (!single_flat && it->second.storage->flat) {
            const auto lo = std::max(base, it->first), hi = std::min(end, it->second.end);
            if (!released.empty() && released.back().second == lo) released.back().second = hi;
            else released.emplace_back(lo, hi);
        }
    }
    if (last->second.end > end) segments.emplace(end, last->second);
    if (impl_->guard.enabled.load(std::memory_order_relaxed) && base < impl_->guard.limit)
        impl_->guard.clear(base & ~host_mask, (std::min(end, impl_->guard.limit) + host_mask) & ~host_mask);
    bool stale = false, image = false;
    for (auto it = first; it != segments.end() && it->first < end; ++it) {
        auto& store = *it->second.storage;
        if (store.retire(std::max(base, it->first), std::min(end, it->second.end))) {
            stale = true;
            image |= store.origin == MappingOrigin::Internal;
        }
    }
    ++impl_->epoch;
    impl_->invalidated(stale, image);
    if (first->first < base) {
        first->second.end = base;
        ++first;
    }
    // Only positive translations in the removed range can have expired.
    auto& cache = impl_->translations;
    if (size / page_size >= cache.size()) cache.fill({});
    else for (auto page = base / page_size; page < end / page_size; ++page) {
        auto& slot = cache[page % cache.size()];
        if (slot.page == page) slot = {};
    }
    segments.erase(first, segments.lower_bound(end));
    if (single_flat) impl_->release(base, end);
    for (auto [lo, hi] : released) impl_->release(lo, hi);
}

unsigned Memory::protect(Va base, std::size_t size, unsigned rights) {
    require_range(base, size, rights);
    std::lock_guard lock(impl_->mutex);
    // Validate the entire range before changing anything. View rights and
    // holes are properties of segments, not of individual guest pages.
    const auto end = base + size;
    auto& segments = impl_->segments;
    auto first = segments.upper_bound(base);
    if (first == segments.begin()) throw MemoryFault(base, None);
    --first;
    auto last = first;
    for (Va pos = base;; ++last) {
        if (last == segments.end() || last->first > pos || last->second.end <= pos)
            throw MemoryFault(pos, None);
        const auto& store = *last->second.storage;
        if (store.view && (rights & ~(store.initial.rights | Guard | WriteWatch))) throw MemoryFault(base, None);
        pos = last->second.end;
        if (pos >= end) break;
    }
    const auto& backing = *first->second.storage;
    const auto previous = backing.rights_at(base);
    auto& guard = impl_->guard;
    const bool guarded = guard.enabled.load(std::memory_order_relaxed) && base < guard.limit;
    const auto host = base & ~host_mask;
    const bool single = guarded && end <= host + host_page;
    const auto old = single ? impl_->guard_alias(host) : GuardSpace::Alias{};
    bool stale = false, image = false, uniform = true;
    Va at = base;
    for (auto it = first; at < end; ++it) {
        auto& store = *it->second.storage;
        const auto stop = std::min(end, it->second.end);
        const auto bits = store.fast_bits(rights);
        for (; at < stop; at += page_size) {
            auto& page = store.page(at);
            stale |= page.translated;
            image |= page.translated && store.origin == MappingOrigin::Internal;
            uniform &= page.rights == previous;
            if (store.flat && page.rights != rights && !store.unfilled(at)) impl_->flat->set(at, bits);
            page = {++impl_->epoch, rights, false};
        }
    }
    if (guarded && (!uniform || previous != rights || stale)) {
        // A uniform private mapping of whole Darwin pages keeps the same
        // backing object. Reprotect an existing alias in place. A hole,
        // pending image or shared edge needs the full subpage proof.
        if (single) {
            const auto alias = impl_->guard_alias(host);
            if (alias.protection != old.protection)
                guard.apply(host, host + host_page, alias, !old.protection || !alias.protection);
        } else if (uniform && first == last && backing.flat && !backing.view && !backing.fill &&
                   !((base | size) & host_mask) && end <= guard.limit) {
            const auto visible = [](unsigned r) { return (r & (Read | Guard | WriteWatch)) == Read; };
            const auto alias = impl_->guard_alias(base);
            if (alias.protection) guard.apply(base, end, alias, !visible(previous));
            else if (visible(previous)) guard.clear(base, end);
        } else impl_->guard_refresh(base, end);
    }
    impl_->invalidated(stale, image);
    return previous;
}

void Memory::discard(Va base, std::size_t size, DiscardMode mode) {
    require_range(base, size);
    std::lock_guard lock(impl_->mutex);
    const auto after = impl_->segments.upper_bound(base);
    if (after == impl_->segments.begin()) throw MemoryFault(base, None);
    const auto& segment = std::prev(after)->second;
    auto& store = *segment.storage;
    if (segment.end < base + size || store.origin != MappingOrigin::GuestAllocation)
        throw MemoryFault(base, None);
    if (mode == DiscardMode::RequireReadWrite) {
        for (auto page = base; page < base + size; page += page_size)
            if (store.page(page).rights != (Read | Write)) throw MemoryFault(page, Write);
    }

    // Only whole host pages inside this locked private mapping can be replaced
    // by anonymous demand-zero pages. Clear both unaligned guest-page edges
    // in place, preserving their 4 KiB neighbors in the same Darwin page.
    auto* bytes = store.bytes + (base - store.base);
    const auto misalignment = reinterpret_cast<std::uintptr_t>(bytes) & host_mask;
    const auto head = std::min<std::size_t>(size, (host_page - misalignment) & host_mask);
    const auto middle = (size - head) / host_page * host_page;
    if (middle && mmap(bytes + head, middle, PROT_READ | PROT_WRITE,
                       MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
        throw std::system_error(errno, std::generic_category(), "guest discard");
    if (head) std::memset(bytes, 0, head);
    const auto tail = size - head - middle;
    if (tail) std::memset(bytes + head + middle, 0, tail);
    bool stale = false;
    for (auto page = base; page < base + size; page += page_size) {
        auto& state = store.page(page);
        stale |= std::exchange(state.translated,false);
        if (mode == DiscardMode::Decommit) state.rights = None;
        state.generation = ++impl_->epoch;
    }
    impl_->publish(store, base, base + size);
    if (mode == DiscardMode::Decommit) {
        auto& guard = impl_->guard;
        if (guard.enabled.load(std::memory_order_relaxed) && base < guard.limit)
            guard.clear(base & ~host_mask, (std::min(base + size, guard.limit) + host_mask) & ~host_mask);
    } else if (middle || stale) impl_->guard_refresh(base, base + size);
    impl_->invalidated(stale, false); // discard accepts only GuestAllocation
}

bool Memory::mapped(Va address) const {
    std::lock_guard lock(impl_->mutex);
    return impl_->find(address) != nullptr;
}

unsigned Memory::rights(Va address) const {
    std::lock_guard lock(impl_->mutex);
    auto* store = impl_->find(address);
    return store ? store->rights_at(address) : None;
}

MemoryRegion Memory::region(Va address) const {
    if (address >= end_of_user_space) throw MemoryFault(address, None);
    std::lock_guard lock(impl_->mutex);
    auto& segments = impl_->segments;
    auto after = segments.upper_bound(address);
    const auto gap_end = after == segments.end() ? end_of_user_space : after->first;
    if (after == segments.begin()) return {0, gap_end, 0, None};
    const auto& [start, segment] = *std::prev(after);
    if (address >= segment.end) return {segment.end, gap_end, 0, None};
    auto& store = *segment.storage;
    auto lo = address & ~page_mask;
    auto hi = lo + page_size;
    const auto rights = store.rights_at(lo);
    while (lo > start && store.rights_at(lo - page_size) == rights) lo -= page_size;
    while (hi < segment.end && store.rights_at(hi) == rights) hi += page_size;
    return {lo, hi, store.base, rights, store.origin, store.initial.rights};
}

Memory::Batch::Batch(Memory& memory)
    : memory_(memory), lock_(memory.impl_->mutex,std::defer_lock) {}

void Memory::Batch::read(Va address, void* dst, std::size_t size, bool update) {
    if (auto* p = memory_.impl_->fast(address, size, update ? fast_read|fast_write : fast_read)) {
        memory_.impl_->direct_load(dst, p, size);
        return;
    }
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    if (vm.scalar<false>(address,dst,nullptr,size,update ? Read|Write : Read)) return;
    if (update) vm.validate(address,size,Write);
    vm.load(address,dst,size,Read);
}

void Memory::Batch::write(Va address, const void* src, std::size_t size) {
    if (auto* p = memory_.impl_->fast(address, size, fast_write)) {
        memory_.impl_->direct_store(p, src, size);
        return;
    }
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    if (!vm.scalar<true>(address,nullptr,src,size,Write)) vm.store(address,src,size);
}

std::byte* Memory::Batch::read_page(Va address, void* dst, std::size_t size, bool update) {
    if (auto* p = memory_.impl_->fast(address, size, update ? fast_read|fast_write : fast_read)) {
        memory_.impl_->direct_load(dst, p, size);
        return update ? nullptr : p - (address & page_mask);
    }
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    std::byte* page{};
    if (vm.scalar<false>(address,dst,nullptr,size,update ? Read|Write : Read,&page)) return page;
    if (update) vm.validate(address,size,Write);
    vm.load(address,dst,size,Read);
    return nullptr;
}

std::byte* Memory::Batch::write_page(Va address, const void* src, std::size_t size) {
    if (auto* p = memory_.impl_->fast(address, size, fast_write)) {
        memory_.impl_->direct_store(p, src, size);
        return p - (address & page_mask);
    }
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    std::byte* page{};
    if (vm.scalar<true>(address,nullptr,src,size,Write,&page)) return page;
    vm.store(address,src,size);
    return nullptr;
}

void Memory::read(Va address, void* dst, std::size_t size) const {
    if (auto* p = impl_->fast(address, size, fast_read)) {
        impl_->direct_load(dst, p, size);
        return;
    }
    std::lock_guard lock(impl_->mutex);
    if (!impl_->scalar<false>(address,dst,nullptr,size,Read))
        impl_->load(address, dst, size, Read);
}

void Memory::read_for_update(Va address, void* dst, std::size_t size) const {
    if (auto* p = impl_->fast(address, size, fast_read|fast_write)) {
        impl_->direct_load(dst, p, size);
        return;
    }
    std::lock_guard lock(impl_->mutex);
    if (impl_->scalar<false>(address,dst,nullptr,size,Read|Write)) return;
    // Guard consumption and the first inaccessible byte must describe
    // the modifying access in the guest exception record.
    impl_->validate(address, size, Write);
    impl_->load(address, dst, size, Read);
}

void Memory::fetch(Va address, void* dst, std::size_t size) const {
    if (auto* p = impl_->fast(address, size, fast_exec)) {
        // Inline the decoder's full instruction window. Never round up:
        // byte 16 may belong to a different guest page.
        if (size == 15) std::memcpy(dst, p, 15);
        else std::memcpy(dst, p, size);
        return;
    }
    std::lock_guard lock(impl_->mutex);
    impl_->load(address, dst, size, Execute);
}

void Memory::write(Va address, const void* src, std::size_t size) {
    if (auto* p = impl_->fast(address, size, fast_write)) {
        impl_->direct_store(p, src, size);
        return;
    }
    std::lock_guard lock(impl_->mutex);
    if (!impl_->scalar<true>(address,nullptr,src,size,Write))
        impl_->store(address, src, size);
}

void Memory::check_write(Va address, std::size_t size) const {
    if (impl_->fast(address, size, fast_write)) return;
    std::lock_guard lock(impl_->mutex);
    impl_->validate(address,size,Write);
}

void Memory::write_masked(Va address, const void* src, unsigned lane_bytes, unsigned mask) {
    if (!std::has_single_bit(lane_bytes) || lane_bytes > 8)
        throw std::invalid_argument("invalid masked store lane width");
    if (!mask) return;
    std::lock_guard lock(impl_->mutex);
    // Check every selected lane before writing any. The same lock protects
    // mappings, rights, guards and generation updates during both passes.
    for (auto bits = mask; bits; bits &= bits-1) {
        const auto offset = std::countr_zero(bits) * lane_bytes;
        if (offset > UINT64_MAX - address) throw MemoryFault(address,Write);
        impl_->validate(address+offset,lane_bytes,Write);
    }
    const auto* data = static_cast<const std::byte*>(src);
    for (auto bits = mask; bits; bits &= bits-1) {
        const auto offset = std::countr_zero(bits) * lane_bytes;
        impl_->store(address+offset,data+offset,lane_bytes);
    }
}

void Memory::write_segments(Va base, std::span<const std::uint8_t> src, std::span<const Slice> ranges) {
    std::lock_guard lock(impl_->mutex);
    for (const auto& range : ranges) {
        if (range.offset > src.size() || range.size > src.size()-range.offset ||
            (range.write_mask != UINT64_MAX && range.size != 8))
            throw std::invalid_argument("invalid segmented store");
        if (range.offset > UINT64_MAX-base) throw MemoryFault(base,Write);
        if (range.write_mask != UINT64_MAX) impl_->validate(base+range.offset,range.size,Read);
        impl_->validate(base+range.offset,range.size,Write);
    }
    for (const auto& range : ranges) {
        if (!range.size) continue;
        const auto address = base + range.offset;
        const auto* bytes = src.data() + range.offset;
        if (range.write_mask == UINT64_MAX) {
            impl_->store(address,bytes,range.size);
        } else {
            std::uint64_t old, value;
            impl_->load(address,&old,8,Read);
            std::memcpy(&value,bytes,8);
            value = (old & ~range.write_mask) | (value & range.write_mask);
            impl_->store(address,&value,8);
        }
    }
}

void Memory::read_segments(Va base, std::span<std::uint8_t> dst, std::span<const Slice> ranges) const {
    std::lock_guard lock(impl_->mutex);
    for (const auto& range : ranges) {
        if (range.offset > dst.size() || range.size > dst.size()-range.offset ||
            range.write_mask != UINT64_MAX)
            throw std::invalid_argument("invalid segmented load");
        if (range.offset > UINT64_MAX-base) throw MemoryFault(base,Read);
        impl_->validate(base+range.offset,range.size,Read);
    }
    for (const auto& range : ranges)
        if (range.size) impl_->load(base+range.offset,dst.data()+range.offset,range.size,Read);
}

std::uint64_t Memory::atomic_update(Va address, std::size_t bytes,
        const std::function<std::uint64_t(std::uint64_t)>& transform) {
    if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8)
        throw std::invalid_argument("invalid atomic width");
    // Direct stores never take the VM lock, so a LOCKed update on a direct
    // page must be a host atomic over the same bytes. Split operands up to
    // 16 bytes use one wider compare-and-swap.
    const auto window = (address & 7) + bytes <= 8 ? 8u : (address & 15) + bytes <= 16 ? 16u : 0u;
    if (window) {
        const auto aligned = address & ~Va{window - 1};
        if (auto* p = impl_->fast(aligned, window, fast_read|fast_write)) {
            const unsigned shift = static_cast<unsigned>(address - aligned) * 8;
            const auto field = bytes == 8 ? ~std::uint64_t{} : (std::uint64_t{1} << (bytes * 8)) - 1;
            if (window == 8) {
                auto* word = reinterpret_cast<std::uint64_t*>(p);
                auto seen = __atomic_load_n(word, __ATOMIC_RELAXED);
                for (;;) {
                    const auto old = (seen >> shift) & field;
                    const auto next = (seen & ~(field << shift)) | ((transform(old) & field) << shift);
                    if (__atomic_compare_exchange_n(word, &seen, next, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                        return old;
                }
            }
            using Wide = unsigned __int128;
            auto* word = reinterpret_cast<Wide*>(p);
            const Wide mask = Wide{field} << shift;
            Wide seen = __atomic_load_n(word, __ATOMIC_RELAXED);
            for (;;) {
                const auto old = static_cast<std::uint64_t>(seen >> shift) & field;
                const Wide next = (seen & ~mask) | (Wide{transform(old) & field} << shift);
                if (__atomic_compare_exchange_n(word, &seen, next, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                    return old;
            }
        }
    }
    std::lock_guard lock(impl_->mutex);
    auto held = impl_->transaction(address, bytes, Write);
    std::uint64_t old{};
    impl_->load(address, &old, bytes, Read, true);
    const auto value = transform(old);
    impl_->store(address, &value, bytes, true);
    return old;
}

Memory::Pair Memory::compare_exchange_pair(Va address, unsigned bytes, Pair expected, Pair replacement) {
    if (bytes != 8 && bytes != 16) throw std::invalid_argument("invalid compare-exchange width");
    if (bytes == 8) expected[1] = 0;
    using Wide = unsigned __int128;
    if (bytes == 8 && !(address & 7)) {
        if (auto* p = impl_->fast(address, 8, fast_read|fast_write)) {
            auto seen = expected[0];
            __atomic_compare_exchange_n(reinterpret_cast<std::uint64_t*>(p), &seen, replacement[0], false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            return {seen, 0};
        }
    } else if (!(address & 15)) {
        if (auto* p = impl_->fast(address, 16, fast_read|fast_write)) {
            auto* word = reinterpret_cast<Wide*>(p);
            if (bytes == 16) {
                Wide seen = (Wide{expected[1]} << 64) | expected[0];
                const Wide value = (Wide{replacement[1]} << 64) | replacement[0];
                __atomic_compare_exchange_n(word, &seen, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                return {static_cast<Va>(seen), static_cast<Va>(seen >> 64)};
            }
        }
    }
    std::lock_guard lock(impl_->mutex);
    auto held = impl_->transaction(address,bytes,Write);
    Pair observed{};
    impl_->load(address,observed.data(),bytes,Read,true);
    if (bytes == 8) expected[1] = 0;
    const auto& value = observed == expected ? replacement : observed;
    impl_->store(address,value.data(),bytes,true);
    return observed;
}

void Memory::flush_line(Va address) {
    std::lock_guard lock(impl_->mutex);
    impl_->visit(address,1,Read,[&](Page& page, std::byte*, std::size_t, Backing& store) {
        impl_->modified(page, store, address);
    });
}

const std::atomic<Va>& Memory::code_revision() const noexcept { return impl_->code_revision; }
const std::atomic<Va>* Memory::image_revision() const noexcept { return &impl_->image_revision; }

void Memory::order_accesses() {
    if (impl_->ordered.load(std::memory_order_acquire)) return;
    // Measurement only: TRANSMUTE_TSO=0 keeps plain direct accesses even
    // with several guest threads, which is not x86 compatible.
    static const bool never = [] {
        const char* v = std::getenv("TRANSMUTE_TSO");
        return v && v[0] == '0';
    }();
    if (never) return;
    std::lock_guard lock(impl_->mutex);
    if (impl_->ordered.exchange(true, std::memory_order_acq_rel)) return;
    impl_->guard.disable();
    impl_->code_revision.store(++impl_->epoch, std::memory_order_release);
}

bool Memory::ordered() const noexcept { return impl_->ordered.load(std::memory_order_acquire); }

FlatView Memory::checked() { return {nullptr, Impl::zero_table()}; }

FlatView Memory::flat() const {
    if (!impl_->flat) return checked();
    return {impl_->flat->base, impl_->flat->table};
}

void Memory::reserve_low_guard() noexcept {
    if (!guard_window_enabled()) return;
    std::lock_guard lock(impl_->mutex);
    impl_->guard.reserve_low();
}
bool Memory::guard_window_enabled() const noexcept { return impl_->guard.enabled.load(std::memory_order_acquire); }
std::byte* Memory::guard_base() const noexcept {
    return guard_window_enabled() ? reinterpret_cast<std::byte*>(GuardSpace::window) : nullptr;
}
Va Memory::guard_limit() const noexcept { return guard_window_enabled() ? impl_->guard.limit : 0; }
bool Memory::guard_contains(Va address, std::size_t size) const noexcept {
    if (!size || address >= GuardSpace::span || size > GuardSpace::span - address) return false;
    std::lock_guard lock(impl_->mutex);
    if (!guard_window_enabled()) return false;
    if (impl_->guard.low_margin && address + size <= GuardSpace::chunk + GuardSpace::margin) return true;
    for (Va c = address / GuardSpace::chunk; c <= (address + size - 1) / GuardSpace::chunk; ++c)
        if (!impl_->guard.claimed[c]) return false;
    return true;
}

CodePage Memory::code_page(Va address) const {
    std::lock_guard lock(impl_->mutex);
    auto* store = impl_->find(address);
    if (!store) return {};
    auto& page = store->page(address);
    if ((page.rights & Execute) && !page.translated) {
        page.translated = store->code = true;
        impl_->translation_changed(address, page);
    }
    auto tag = page.generation;
    if (store->view) {
        // Any shared write can affect code visible through another view,
        // including views in another process. Retire this view's old tags.
        const auto revision = store->view->revision();
        if (store->revision != revision) {
            store->revision = revision;
            store->revision_epoch = ++impl_->epoch;
        }
        tag = std::max(tag, store->revision_epoch);
    }
    return {tag,store->origin};
}

Memory::ReadWindow Memory::try_read_window(Va base, std::size_t size) const {
    // Checking a wider range must never raise an exception or consume a
    // guard page. The ordinary block handles any unproven access precisely.
    if (!size || size > page_size - (base & page_mask)) return {};
    std::unique_lock lock(impl_->mutex);
    auto* store = impl_->find(base);
    if (!store || store->view) return {};
    const auto rights = store->rights_at(base);
    if ((rights & (Guard | WriteWatch | Read)) != Read) return {};
    if (store->unfilled(base)) {
        impl_->materialize(*store, base, (rights & (Execute | Write)) == Execute);
        if (store->unfilled(base) && store->alias)
            return {std::move(lock),{store->alias + (base - store->base),size}};
    }
    return {std::move(lock),{store->bytes + (base - store->base),size}};
}

Memory::CallSlot Memory::try_call_slot(Va address, Va code, Va generation) {
    if (sizeof(Va) > page_size - (address & page_mask)) return {};
    std::unique_lock lock(impl_->mutex);
    auto* program = impl_->find(code);
    if (!program || program->view || program->page(code).generation != generation) return {};
    auto* store = impl_->find(address);
    if (!store || store->view || store->page(address).rights != (Read|Write)) return {};
    if (store->fill) impl_->materialize(*store, address);
    store->page(address).generation = ++impl_->epoch;
    return {std::move(lock),store->bytes+(address-store->base)};
}

void Memory::flush(Va address, std::size_t size) {
    std::lock_guard lock(impl_->mutex);
    bool stale = false, image = false;
    auto invalidate = [&](Page& page, std::byte* bytes, std::size_t, Backing& store) {
        page.generation = ++impl_->epoch;
        if (std::exchange(page.translated, false)) {
            stale = true;
            image |= store.origin == MappingOrigin::Internal;
            impl_->translation_changed(store.base + (bytes - store.bytes), page);
        }
    };
    if (!address && !size) {
        for (const auto& [base, segment] : impl_->segments)
            impl_->visit(base, segment.end - base, None, invalidate);
    } else {
        impl_->validate(address, size, None);
        impl_->visit(address, size, None, invalidate);
    }
    impl_->invalidated(stale, image);
}

} // namespace transmute::win64
