#pragma once

#include "win64/host/darwin/guard_faults.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <stdexcept>

namespace transmute::win64 {

// One process-wide MAP_JIT mapping, partitioned into independently owned
// arenas. Entries are immutable except for branch words that their owner
// patches. Retire all users before destroying an arena.
class JitArena {
public:
    struct Exhausted : std::runtime_error {
        Exhausted() : std::runtime_error("process JIT mapping exhausted") {}
    };
    explicit JitArena(std::size_t capacity = 16 * 1024 * 1024);
    ~JitArena();
    JitArena(const JitArena&) = delete;
    JitArena& operator=(const JitArena&) = delete;

    // `faults` are the instructions that may fault on a guarded access and
    // where they continue, as byte offsets from the start of the words. They
    // stay registered with the host until reset().
    const void* publish(std::span<const std::uint32_t> words, std::span<const host::GuardFaultSite> faults = {});
    // Publish several blocks under one write window and one I-cache range.
    // entries[i] receives the 16-byte aligned entry of blocks[i]. Nothing is
    // written unless all blocks fit. `faults` has one element per block, or none.
    void publish_batch(std::span<const std::span<const std::uint32_t>> blocks,
                       std::span<const void*> entries,
                       std::span<const std::span<const host::GuardFaultSite>> faults = {});

    // Replace single instructions in published code. Only the thread that
    // executes the arena may patch it, and never from inside generated code.
    struct Patch {
        void* site;
        std::uint32_t word;
    };
    struct Publication {
        std::span<const std::byte> code;
        std::span<const host::GuardFaultSite> faults;
        const void* entry{};
    };
    // Resolve links once the destinations and fault sites are known, before
    // opening the write window. The planner reads originals from code, never
    // from the as-yet unwritten entries. Patches may include older callers.
    using Planner = std::function<std::span<const Patch>()>;
    void publish_batch(std::span<Publication> blocks, const Planner& plan = {}) {
        stage(blocks, plan);
        seal();
    }
    // The same in steps, so that a large image goes through the host's cache
    // in pieces but costs one I-cache maintenance. Nothing may run the staged
    // code, or older code that a planner linked to it, before seal().
    void stage(std::span<Publication> blocks, const Planner& plan = {});
    void seal() noexcept;
    // Before a thread runs code that another one has published or patched.
    static void adopt() noexcept;
    static void patch_words(std::span<const Patch> patches) noexcept;
    static void patch_word(void* site, std::uint32_t word) noexcept {
        const Patch patch{site, word};
        patch_words({&patch, 1});
    }
    // The owner must first retire every published entry and link.
    void reset();
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t used() const noexcept { return used_.load(std::memory_order_relaxed); }

private:
    std::byte* base_;
    std::size_t capacity_;
    std::atomic<std::size_t> used_{0};
    std::size_t sealed_{}; // staged code follows, up to used_
    bool guarded_{};       // host::remove_slab() is due
    std::mutex mutex_;
};

} // namespace transmute::win64
