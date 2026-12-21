#include "win64/host/darwin/jit_arena.hpp"

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <bitset>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>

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

    void release(std::byte* address, std::size_t bytes) {
        const auto start = static_cast<std::size_t>(address - base_) / granule;
        const auto count = (bytes + granule - 1) / granule;
        std::lock_guard lock(mutex_);
        madvise(address, count * granule, MADV_FREE);
        for (std::size_t i = 0; i < count; ++i) occupied_.reset(start + i);
    }
};

CodeMapping& mapping() {
    static CodeMapping shared;
    return shared;
}

} // namespace

JitArena::JitArena(std::size_t capacity) : base_(mapping().allocate(capacity)), capacity_(capacity) {}
JitArena::~JitArena() { mapping().release(base_, capacity_); }

void JitArena::reset() {
    std::lock_guard lock(mutex_);
    used_.store(0,std::memory_order_relaxed);
}

const void* JitArena::publish(std::span<const std::uint32_t> words) {
    std::lock_guard lock(mutex_);
    const auto offset = (used() + 15) & ~std::size_t{15};
    if (words.empty() || offset > capacity_ || words.size() > (capacity_ - offset) / sizeof(words[0]))
        throw std::runtime_error("empty or oversized JIT publication");
    auto* entry = base_ + offset;
    // No calls to guest code, allocation or throwing operations while writable.
    pthread_jit_write_protect_np(0);
    std::memcpy(entry, words.data(), words.size_bytes());
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(entry, words.size_bytes());
    used_.store(offset + words.size_bytes(), std::memory_order_relaxed);
    return entry;
}

} // namespace transmute::win64
