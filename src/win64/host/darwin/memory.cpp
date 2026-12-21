#include "win64/memory.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <system_error>

namespace transmute::win64 {
namespace {

constexpr Va end_of_user_space = Va{1} << 47;
constexpr Va page_mask = page_size - 1;

void require_range(Va base, std::size_t size, unsigned rights = None) {
    if (!size || ((base | size) & page_mask) || base >= end_of_user_space ||
        size > end_of_user_space - base || (rights & ~(Read | Write | Execute | Guard)))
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
};

struct Backing {
    Va base;
    std::size_t size;
    Page initial;
    MappingOrigin origin;
    std::unique_ptr<Page, decltype(&std::free)> pages;
    std::byte* bytes;
    std::shared_ptr<MemoryView> view;
    Va revision{}, revision_epoch{};

    Backing(Va base, std::size_t size, Page initial, MappingOrigin origin,
            std::shared_ptr<MemoryView> external = {})
        : base(base), size(size), initial(initial), origin(origin),
          pages(static_cast<Page*>(std::calloc(size / page_size, sizeof(Page))), &std::free),
          view(std::move(external)) {
        if (!pages) throw std::bad_alloc();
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
    ~Backing() { if (!view) munmap(bytes, size); }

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
            std::memcpy(dst, ptr, n);
            return;
        }
        auto& fence = view->fence();
        const auto before = fence.stamp();
        if (!(before & 1)) {
            std::memcpy(dst, ptr, n);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (before == fence.stamp()) return;
        }
        // A writer raced the snapshot. Repeat the copy under its lease.
        std::lock_guard lock(fence);
        std::memcpy(dst, ptr, n);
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
        std::memcpy(ptr, src, n);
        view->changed();
    }

    Page& page(Va address) {
        // Leave large reservations demand-zero until their first use.
        Page& state = pages.get()[(address - base) / page_size];
        if (!state.generation) state = initial;
        return state;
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

    // Writers already hold mutex. Publish changes after the bytes and tag.
    void modified(Page& page) {
        page.generation = ++epoch;
        if (page.rights & Execute) code_revision.store(epoch,std::memory_order_release);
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
        auto* page_base = storage->bytes + ((address & ~page_mask) - storage->base);
        auto* bytes = page_base + (address & page_mask);
        if constexpr (writing) dst = bytes;
        else src = bytes;
        switch (size) {
        case 8:  std::memcpy(dst,src,8); break;
        case 1:  std::memcpy(dst,src,1); break;
        case 4:  std::memcpy(dst,src,4); break;
        case 2:  std::memcpy(dst,src,2); break;
        case 16: std::memcpy(dst,src,16); break;
        default: return false;
        }
        if constexpr (writing) {
            modified(page);
            if (cacheable_page && !(page.rights & Execute)) *cacheable_page = page_base;
        } else {
            if (cacheable_page && access == Read) *cacheable_page = page_base;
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
                page.rights &= ~Guard;
                modified(page);
                throw MemoryFault(address, access, true);
            }
            if ((page.rights & access) != access) throw MemoryFault(address, access);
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
            else std::memcpy(out, bytes, n);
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
            else std::memcpy(bytes, in, n);
            in += n;
            modified(page);
        });
    }
};

Memory::Memory() : impl_(std::make_unique<Impl>()) {}
Memory::~Memory() = default;

void Memory::map(Va base, std::size_t size, unsigned rights, MappingOrigin origin) {
    require_range(base, size, rights);
    if (origin == MappingOrigin::MappedView) throw std::invalid_argument("missing view backing");
    std::lock_guard lock(impl_->mutex);
    auto& segments = impl_->segments;
    auto next = segments.lower_bound(base);
    if ((next != segments.end() && next->first < base + size) ||
        (next != segments.begin() && std::prev(next)->second.end > base))
        throw std::runtime_error("overlapping guest memory mappings");
    auto backing = std::make_shared<Backing>(base, size, Page{++impl_->epoch, rights}, origin);
    segments.emplace_hint(next, base, Segment{base + size, std::move(backing)});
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
    auto backing = std::make_shared<Backing>(base, size, Page{++impl_->epoch, rights},
                                             MappingOrigin::MappedView, std::move(view));
    segments.emplace_hint(next, base, Segment{base + size, std::move(backing)});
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
    if (last->second.end > end) segments.emplace(end, last->second);
    if (first->first < base) {
        first->second.end = base;
        ++first;
    }
    impl_->translations.fill({});
    segments.erase(first, segments.lower_bound(end));
    impl_->code_revision.store(++impl_->epoch,std::memory_order_release);
}

unsigned Memory::protect(Va base, std::size_t size, unsigned rights) {
    require_range(base, size, rights);
    std::lock_guard lock(impl_->mutex);
    impl_->visit(base, size, None, [&](Page&, std::byte*, std::size_t, Backing& store) {
        if (store.view && (rights & ~(store.initial.rights | Guard))) throw MemoryFault(base, None);
    });
    const auto previous = impl_->find(base)->page(base).rights;
    impl_->visit(base, size, None, [&](Page& page, std::byte*, std::size_t) {
        page = {++impl_->epoch, rights};
    });
    impl_->code_revision.store(impl_->epoch,std::memory_order_release);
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
    static const std::size_t host_page = static_cast<std::size_t>(getpagesize());
    const auto offset = base - store.base;
    const auto head = std::min<std::size_t>(size, (host_page - offset % host_page) % host_page);
    const auto middle = (size - head) / host_page * host_page;
    auto* bytes = store.bytes + offset;
    if (middle && mmap(bytes + head, middle, PROT_READ | PROT_WRITE,
                       MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
        throw std::system_error(errno, std::generic_category(), "guest discard");
    if (head) std::memset(bytes, 0, head);
    const auto tail = size - head - middle;
    if (tail) std::memset(bytes + head + middle, 0, tail);
    for (auto page = base; page < base + size; page += page_size) {
        auto& state = store.page(page);
        if (mode == DiscardMode::Decommit) state.rights = None;
        state.generation = ++impl_->epoch;
    }
    impl_->code_revision.store(impl_->epoch,std::memory_order_release);
}

bool Memory::mapped(Va address) const {
    std::lock_guard lock(impl_->mutex);
    return impl_->find(address) != nullptr;
}

unsigned Memory::rights(Va address) const {
    std::lock_guard lock(impl_->mutex);
    auto* store = impl_->find(address);
    return store ? store->page(address).rights : None;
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
    const auto rights_at = [&](Va page) {
        const auto& meta = store.pages.get()[(page - store.base) / page_size];
        return meta.generation ? meta.rights : store.initial.rights;
    };
    const auto rights = rights_at(lo);
    while (lo > start && rights_at(lo - page_size) == rights) lo -= page_size;
    while (hi < segment.end && rights_at(hi) == rights) hi += page_size;
    return {lo, hi, store.base, rights, store.origin, store.initial.rights};
}

Memory::Batch::Batch(Memory& memory)
    : memory_(memory), lock_(memory.impl_->mutex,std::defer_lock) {}

void Memory::Batch::read(Va address, void* dst, std::size_t size, bool update) {
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    if (vm.scalar<false>(address,dst,nullptr,size,update ? Read|Write : Read)) return;
    if (update) vm.validate(address,size,Write);
    vm.load(address,dst,size,Read);
}

void Memory::Batch::write(Va address, const void* src, std::size_t size) {
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    if (!vm.scalar<true>(address,nullptr,src,size,Write)) vm.store(address,src,size);
}

std::byte* Memory::Batch::read_page(Va address, void* dst, std::size_t size, bool update) {
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    std::byte* page{};
    if (vm.scalar<false>(address,dst,nullptr,size,update ? Read|Write : Read,&page)) return page;
    if (update) vm.validate(address,size,Write);
    vm.load(address,dst,size,Read);
    return nullptr;
}

std::byte* Memory::Batch::write_page(Va address, const void* src, std::size_t size) {
    if (!lock_) lock_.lock();
    auto& vm = *memory_.impl_;
    std::byte* page{};
    if (vm.scalar<true>(address,nullptr,src,size,Write,&page)) return page;
    vm.store(address,src,size);
    return nullptr;
}

void Memory::read(Va address, void* dst, std::size_t size) const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->scalar<false>(address,dst,nullptr,size,Read))
        impl_->load(address, dst, size, Read);
}

void Memory::read_for_update(Va address, void* dst, std::size_t size) const {
    std::lock_guard lock(impl_->mutex);
    if (impl_->scalar<false>(address,dst,nullptr,size,Read|Write)) return;
    // Guard consumption and the first inaccessible byte must describe
    // the modifying access in the guest exception record.
    impl_->validate(address, size, Write);
    impl_->load(address, dst, size, Read);
}

void Memory::fetch(Va address, void* dst, std::size_t size) const {
    std::lock_guard lock(impl_->mutex);
    impl_->load(address, dst, size, Execute);
}

void Memory::write(Va address, const void* src, std::size_t size) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->scalar<true>(address,nullptr,src,size,Write))
        impl_->store(address, src, size);
}

void Memory::check_write(Va address, std::size_t size) const {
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
    impl_->visit(address,1,Read,[&](Page& page, std::byte*, std::size_t) {
        impl_->modified(page);
    });
}

const std::atomic<Va>& Memory::code_revision() const noexcept { return impl_->code_revision; }

CodePage Memory::code_page(Va address) const {
    std::lock_guard lock(impl_->mutex);
    auto* store = impl_->find(address);
    if (!store) return {};
    auto tag = store->page(address).generation;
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
    if (!store || store->view || (store->page(base).rights & (Guard|Read)) != Read) return {};
    return {std::move(lock),{store->bytes + (base - store->base),size}};
}

Memory::CallSlot Memory::try_call_slot(Va address, Va code, Va generation) {
    if (sizeof(Va) > page_size - (address & page_mask)) return {};
    std::unique_lock lock(impl_->mutex);
    auto* program = impl_->find(code);
    if (!program || program->view || program->page(code).generation != generation) return {};
    auto* store = impl_->find(address);
    if (!store || store->view || store->page(address).rights != (Read|Write)) return {};
    store->page(address).generation = ++impl_->epoch;
    return {std::move(lock),store->bytes+(address-store->base)};
}

void Memory::flush(Va address, std::size_t size) {
    std::lock_guard lock(impl_->mutex);
    auto invalidate = [&](Page& page, std::byte*, std::size_t) { page.generation = ++impl_->epoch; };
    if (!address && !size) {
        for (const auto& [base, segment] : impl_->segments)
            impl_->visit(base, segment.end - base, None, invalidate);
    } else {
        impl_->validate(address, size, None);
        impl_->visit(address, size, None, invalidate);
    }
    impl_->code_revision.store(impl_->epoch,std::memory_order_release);
}

} // namespace transmute::win64
