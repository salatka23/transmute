#pragma once

#include "win64/memory.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;

// Short, synchronous bulk operations only. Never retain a pointer across a
// guest call or a wait. Ordered memory, guards and translated writes use
// Memory's normal accessors.
inline std::byte* direct_span(Memory& memory, Va address, Va size, std::uint8_t permission) {
    if (!size || address >= flat_span || size > flat_span - address || memory.ordered()) return nullptr;
    const auto view = memory.flat();
    if (!view.base) return nullptr;
    const auto last = (address + size - 1) / page_size;
    for (auto page = address / page_size; page <= last; ++page)
        if ((__atomic_load_n(&view.table[page], __ATOMIC_RELAXED) & permission) != permission) return nullptr;
    return view.base + address;
}

// Sequential CRT readers can reuse a permission check within one guest
// page. Split UTF-16 units still need a single checked read of both bytes.
class GuestReader {
    Memory& memory_;
    Va page_{-Va(page_size)};
    const std::byte* data_{};
public:
    explicit GuestReader(Memory& memory) : memory_(memory) {}

    template<class T> T read(Va address) {
        if (address - page_ >= page_size) {
            page_ = address & ~(page_size - 1);
            data_ = direct_span(memory_,page_,page_size,fast_read);
        }
        if (!data_ || address - page_ > page_size - sizeof(T)) return memory_.read<T>(address);
        T value;
        std::memcpy(&value,data_ + (address - page_),sizeof(T));
        return value;
    }

    template<class T> Va length(Va address, Va limit) {
        Va n = 0;
        while (n < limit) {
            if constexpr (sizeof(T) == 1) {
                const auto at = address + n;
                const auto count = std::min(limit-n,page_size-at%page_size);
                if (const auto* p = direct_span(memory_,at,count,fast_read)) {
                    if (const auto* end = static_cast<const std::byte*>(std::memchr(p,0,count)))
                        return n + (end-p);
                    n += count;
                    continue;
                }
                for (const auto end = n+count; n < end; ++n)
                    if (!memory_.read<T>(address+n)) return n;
            } else {
                if (!read<T>(address+n*sizeof(T))) break;
                ++n;
            }
        }
        return n;
    }
};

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
