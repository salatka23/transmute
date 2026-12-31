#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;

// Process-local Windows reservations and heaps. All guest-visible storage
// uses Memory so interpreter, translated code and native services observe the
// same permissions, guards and translation generations.
class VirtualMemory {
public:
    static constexpr Va process_heap = 0x20000000000;

    explicit VirtualMemory(Memory& memory);
    ~VirtualMemory();
    // Only on the final path to _exit, after all guest threads have stopped.
    void prepare_process_exit() noexcept;
    VirtualMemory(const VirtualMemory&) = delete;
    VirtualMemory& operator=(const VirtualMemory&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    // The heap calls programs make most, without the lock of the address
    // space for small blocks. Nothing: use dispatch(), which also reports
    // failures; the call has had no effect.
    enum class Quick { Malloc, Free, Calloc, Realloc, HeapAlloc, HeapFree };
    static std::optional<Quick> quick(std::string_view name);
    std::optional<Va> quick(Quick op, Call& call);

    // MEM_ADDRESS_REQUIREMENTS: zero fields set no limit. `highest` is the
    // last address that may be used.
    struct Placement { Va lowest{}, highest{}, alignment{}; };
    struct Outcome { Va address{}; std::uint32_t error{}; };
    // VirtualAlloc2, including the allocation types for placeholders.
    Outcome allocate_pages(Va address, Va size, std::uint32_t type, std::uint32_t protect, const Placement& where);
    // NtFreeVirtualMemory: returns its status and rounds the range to the
    // pages that were freed.
    std::uint32_t free_pages(Va& address, Va& size, std::uint32_t type);
    // Unused addresses within the limits, or zero.
    Va free_range(Va size, const Placement& where) const;
    // Runs `map`, which must fill exactly these addresses, in place of the
    // placeholder there. False: there is no such placeholder.
    bool replace_placeholder(Va address, Va size, const std::function<void()>& map);
    // Runs `unmap` and leaves a placeholder in its place.
    void restore_placeholder(Va address, Va size, const std::function<void()>& unmap);

    // Guest-only control-flow target policy for private allocations. This
    // tracks page metadata independently of the generated Darwin code.
    bool valid_call_target(Va address) const;
    // Told of each page of service stubs that the program makes writable.
    void bind_stubs(std::function<void(Va)> opened);
    void register_image(Va base, std::size_t size);
    void unregister_image(Va base);
    std::vector<Va> heap_handles() const;
    // Whether a heap takes its lock, that is, HeapLock has an effect.
    std::optional<bool> serialized(Va heap) const;
    // A heap's regions in address order, each followed by its blocks in
    // address order. Nothing for an invalid handle.
    struct HeapItem {
        enum Kind { Region, Busy, Free } kind;
        Va address, size, overhead;
        unsigned region;
        Va first{}, last{}; // Region: its first block and its end
    };
    std::optional<std::vector<HeapItem>> heap_items(Va handle) const;

    // Data views have separate allocation identities. The initializer may
    // fill Memory only and runs before VirtualProtect can see the new view.
    Va map_resource(std::size_t size, bool image, const std::function<void(Va)>& initialize);
    void unmap_resource(Va base);

    // CRT-like operations against the default process heap. A failed resize
    // preserves the old block. A zero-sized resize releases a non-null block.
    Va allocate(std::size_t bytes, bool zero = false);
    bool release(Va address);
    Va resize(Va address, std::size_t bytes, bool zero = false);
    Va allocation_size(Va address) const;

    // SetClipboardData transfers a movable allocation to the system. The
    // guest can still read it with GlobalLock, but cannot resize or free it.
    bool take_global(Va handle);
    void release_global(Va handle); // SIZE_T(-1) for an invalid pointer

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
