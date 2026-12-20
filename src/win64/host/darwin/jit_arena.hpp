#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>

namespace transmute::win64 {

// One process-wide MAP_JIT mapping, partitioned into independently owned
// arenas. Entries are immutable. Retire all users before destroying an arena.
class JitArena {
public:
    explicit JitArena(std::size_t capacity = 16 * 1024 * 1024);
    ~JitArena();
    JitArena(const JitArena&) = delete;
    JitArena& operator=(const JitArena&) = delete;

    const void* publish(std::span<const std::uint32_t> words);
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t used() const noexcept { return used_.load(std::memory_order_relaxed); }

private:
    std::byte* base_;
    std::size_t capacity_;
    std::atomic<std::size_t> used_{0};
    std::mutex mutex_;
};

} // namespace transmute::win64
