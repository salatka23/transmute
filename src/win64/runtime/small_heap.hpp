#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace transmute::win64 {

// Small blocks of the process heap. A run is a 64 KiB block of the ordinary
// heap that holds slots of one size. Threads allocate from different arenas,
// each with its own lock, so concurrent malloc and free calls rarely meet.
// All metadata stays outside guest memory. The owner supplies and takes back
// whole runs, which is the only part that needs the lock of the main heap.
class SmallHeap {
public:
    static constexpr Va limit = 1024, run_size = 65536;

    // Runs lie in [first, last).
    SmallHeap(Memory& memory, Va first, Va last);
    ~SmallHeap();

    // Zero when the calling thread's arena needs another run of this size.
    Va allocate(Va bytes, bool zero, Va preserved = 0);
    // Gives the calling thread's arena a run for blocks of this size.
    void add(Va run, Va bytes);

    // Whether the address lies in a run, valid block or not.
    bool owns(Va address) const;
    // Nothing outside a run; SIZE_T(-1) for an invalid pointer inside one.
    std::optional<Va> size(Va address) const;
    struct Released {
        bool owned{}, valid{};
        Va run{}; // nonzero: an empty run to return to the main heap
    };
    Released release(Va address);
    // On a miss, old_size distinguishes an invalid block from one that must move.
    bool resize(Va address, Va bytes, bool zero, Va& old_size);

    // The blocks of a run in address order: address, size, slot size. A free
    // range has no size and covers all of its slots.
    struct Slot { Va address; std::optional<Va> size; Va capacity; };
    void walk(Va run, const std::function<void(const Slot&)>& visit) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
