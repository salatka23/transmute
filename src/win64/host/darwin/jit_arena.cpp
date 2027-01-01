#include "win64/host/darwin/jit_arena.hpp"

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <bitset>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

// Hardened Runtime permits a single MAP_JIT region. Reserve address space
// once, fault in physical pages only as needed and recycle whole slices.
class CodeMapping {
    static constexpr std::size_t granule = 64 * 1024;
    static constexpr std::size_t size = 1024 * 1024 * 1024;
    std::bitset<size / granule> occupied_;
    std::byte* base_;
    std::mutex mutex_;

public:
    CodeMapping() {
        // Without per-thread write protection (macOS guests of the
        // Virtualization framework, such as hosted CI runners) the kernel
        // maps MAP_JIT memory writable and executable at once, and
        // pthread_jit_write_protect_np does nothing. publish() works
        // unchanged either way.
        void* mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (mapping == MAP_FAILED)
            throw std::system_error(errno, std::generic_category(), "mmap(MAP_JIT)");
        base_ = static_cast<std::byte*>(mapping);
    }
    ~CodeMapping() { munmap(base_, size); }

    std::byte* allocate(std::size_t bytes) {
        if (!bytes || bytes > size) throw std::runtime_error("invalid JIT arena capacity");
        const auto count = (bytes + granule - 1) / granule;
        std::lock_guard lock(mutex_);
        std::size_t run = 0;
        for (std::size_t i = 0; i < occupied_.size(); ++i) {
            run = occupied_[i] ? 0 : run + 1;
            if (run == count) {
                const auto start = i + 1 - count;
                for (auto j = start; j <= i; ++j) occupied_.set(j);
                return base_ + start * granule;
            }
        }
        throw JitArena::Exhausted{};
    }

    void release(std::byte* address, std::size_t capacity, std::size_t used) {
        const auto start = static_cast<std::size_t>(address - base_) / granule;
        const auto count = (capacity + granule - 1) / granule;
        // The slice stays occupied until the advice completes, so unrelated
        // workers can allocate without waiting for this kernel call.
        if (used) {
            const auto page = static_cast<std::size_t>(getpagesize());
            madvise(address, (used + page - 1) & ~(page - 1), MADV_FREE);
        }
        std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < count; ++i) occupied_.reset(start + i);
    }
};

CodeMapping& mapping() {
    static CodeMapping shared;
    return shared;
}

} // namespace

JitArena::JitArena(std::size_t capacity) : base_(mapping().allocate(capacity)), capacity_(capacity) {}
JitArena::~JitArena() {
    if (guarded_) host::remove_slab(reinterpret_cast<std::uintptr_t>(base_));
    mapping().release(base_, capacity_, used());
}

void JitArena::reset() {
    std::lock_guard lock(mutex_);
    if (std::exchange(guarded_, false)) host::remove_slab(reinterpret_cast<std::uintptr_t>(base_));
    used_.store(0,std::memory_order_relaxed);
}

const void* JitArena::publish(std::span<const std::uint32_t> words, std::span<const host::GuardFaultSite> faults) {
    Publication block{std::as_bytes(words),faults};
    publish_batch({&block,1});
    return block.entry;
}

void JitArena::publish_batch(std::span<const std::span<const std::uint32_t>> blocks,
                             std::span<const void*> entries,
                             std::span<const std::span<const host::GuardFaultSite>> faults) {
    if (blocks.size() != entries.size() || (!faults.empty() && faults.size() != blocks.size()))
        throw std::logic_error("JIT batch without its entries");
    std::vector<Publication> batch(blocks.size());
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        batch[i].code = std::as_bytes(blocks[i]);
        if (!faults.empty()) batch[i].faults = faults[i];
    }
    publish_batch(batch);
    for (std::size_t i = 0; i < blocks.size(); ++i) entries[i] = batch[i].entry;
}

void JitArena::publish_batch(std::span<Publication> blocks, const Planner& plan) {
    if (blocks.empty()) return;
    std::lock_guard lock(mutex_);
    const auto align = [](std::size_t at) { return (at + 15) & ~std::size_t{15}; };
    const auto first = align(used());
    auto end = first;
    std::vector<host::GuardFaultSite> sites; // by their offsets in this arena
    for (auto& block : blocks) {
        const auto offset = align(end);
        if (block.code.empty() || block.code.size() % 4 || offset > capacity_ || block.code.size() > capacity_ - offset)
            throw std::runtime_error("empty or oversized JIT publication");
        block.entry = base_ + offset;
        end = offset + block.code.size();
        const auto start = static_cast<std::uint32_t>(offset);
        for (const auto [at, slow] : block.faults) sites.push_back({start + at, start + slow});
    }
    if (!sites.empty()) {
        if (!host::add_slab(reinterpret_cast<std::uintptr_t>(base_), capacity_, sites))
            throw std::runtime_error("JIT fault site registration");
        guarded_ = true;
    }
    const auto patches = plan ? plan() : std::span<const Patch>{};
    const auto inside = [&](const Patch& patch) {
        const auto* site = static_cast<const std::byte*>(patch.site);
        return site >= base_ + first && site < base_ + end;
    };
    bool external = false;
    // No calls to guest code, allocation or throwing operations while writable.
    pthread_jit_write_protect_np(0);
    for (const auto& block : blocks)
        std::memcpy(const_cast<void*>(block.entry),block.code.data(),block.code.size());
    for (const auto& patch : patches) {
        std::atomic_ref(*static_cast<std::uint32_t*>(patch.site)).store(patch.word, std::memory_order_relaxed);
        external |= !inside(patch);
    }
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(base_ + first, end - first);
    // A previous slab can be hundreds of MiB away. Never invalidate the gap.
    if (external)
        for (const auto& patch : patches)
            if (!inside(patch)) sys_icache_invalidate(patch.site,sizeof(patch.word));
    used_.store(end, std::memory_order_relaxed);
}

void JitArena::patch_words(std::span<const Patch> patches) noexcept {
    if (patches.empty()) return;
    pthread_jit_write_protect_np(0);
    auto* lo = static_cast<std::byte*>(patches[0].site);
    auto* hi = lo;
    for (const auto& patch : patches) {
        std::atomic_ref(*static_cast<std::uint32_t*>(patch.site)).store(patch.word, std::memory_order_relaxed);
        auto* p = static_cast<std::byte*>(patch.site);
        if (p < lo) lo = p;
        if (p > hi) hi = p;
    }
    pthread_jit_write_protect_np(1);
    const auto span = static_cast<std::size_t>(hi - lo) + sizeof(std::uint32_t);
    if (patches.size() > 1 && span <= patches.size() * 512) {
        sys_icache_invalidate(lo, span);
    } else {
        for (const auto& patch : patches) sys_icache_invalidate(patch.site, sizeof(patch.word));
    }
}

} // namespace transmute::win64
