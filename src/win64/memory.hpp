#pragma once

#include "win64/host/darwin/vm_mutex.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace transmute::win64 {

using Va = std::uint64_t;
inline constexpr Va page_size = 4096;
// WriteWatch keeps the page on checked paths without consuming a one-shot Guard.
enum Access : unsigned { None = 0, Read = 1, Write = 2, Execute = 4, Guard = 8, WriteWatch = 16 };

namespace host {

// Missing subpages have rights None. A host mapping never grants execute
// permission, and a write-only guest page cannot safely grant host reads.
struct GuardPage {
    unsigned rights{};
    bool translated{};
};
constexpr unsigned guard_protection(const std::array<GuardPage, 4>& pages) noexcept {
    const unsigned rights = pages[0].rights;
    if (!(rights & Read) || (rights & (Guard | WriteWatch))) return None;
    unsigned protection = rights & (Read | Write);
    for (const auto& page : pages) {
        if (page.rights != rights) return None;
        if (page.translated) protection = Read;
    }
    return protection;
}

} // namespace host

// Guest VA [0, flat_span) may be backed at host address base + VA. One
// table byte per 4 KiB guest page grants direct access without the VM
// lock. A clear bit always selects the checked path.
inline constexpr Va flat_span = Va{1} << 46;
inline constexpr std::uint8_t fast_read = 1, fast_write = 2, fast_exec = 4;
struct FlatView {
    std::byte* base{};                // null when this Memory has no flat space
    const std::uint8_t* table{};      // flat_span / page_size bytes
};

// Allocation provenance survives protection changes, decommit and splits.
// It does not grant any access rights.
enum class MappingOrigin { Internal, GuestAllocation, MappedView };
enum class DiscardMode { RequireReadWrite, PreserveRights, Decommit };

struct CodePage {
    std::uint64_t generation{};
    MappingOrigin origin{};
};

struct MemoryRegion {
    Va base, end, allocation_base;
    unsigned rights;
    MappingOrigin origin{};
    unsigned allocation_rights{};
};

// A shared-memory transaction domain. Equivalent native aliases in different
// processes expose the same key. An unchanged even stamp permits a read
// without entering the kernel. Writers hold the lock over their entire RMW.
class MemoryFence {
public:
    using Key = std::array<Va,2>;
    virtual ~MemoryFence() = default;
    virtual Key key() const noexcept = 0;
    virtual Va stamp() const noexcept = 0;
    virtual void lock() = 0;
    virtual void unlock() noexcept = 0;
};

// A native backing retained by a guest mapping. The guest sees only its own
// virtual address and page permissions. Aliases share a revision counter.
class MemoryView {
public:
    virtual ~MemoryView() = default;
    virtual std::span<std::byte> bytes() const noexcept = 0;
    virtual MemoryFence& fence() const noexcept = 0;
    virtual bool copy_on_write() const noexcept = 0;
    virtual Va revision() const noexcept = 0;
    virtual void changed() noexcept = 0;
    virtual void flush(std::size_t offset, std::size_t length) = 0;
    // A view that never aliases guest code and needs no revision may take
    // direct stores in the flat space (host GPU memory mapped by Vulkan).
    virtual bool direct_writes() const noexcept { return false; }
};

struct MemoryFault : std::runtime_error {
    Va address;
    unsigned access;
    bool guard;
    MemoryFault(Va address, unsigned access, bool guard = false);
};

// All addresses crossing this interface are guest VAs. No pointer returned to
// a Windows program ever aliases the Darwin JIT arena or a host C++ object.
class Memory {
public:
    Memory();
    ~Memory();
    // Permanently retire the process-wide window instead of recycling it.
    // Only valid for the last owner, immediately before _exit.
    void prepare_process_exit() noexcept;
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;

    // Page-aligned, nonempty mappings. Protect returns the first page's old rights.
    void map(Va base, std::size_t size, unsigned rights, MappingOrigin origin = MappingOrigin::Internal);
    void map_view(Va base, unsigned rights, std::shared_ptr<MemoryView> view);
    // A program image, private and Internal, with final rights for each page.
    // `fill` writes the initial bytes of one image_unit into zeroed memory.
    // It runs once for each unit marked in `backed`, under the memory lock,
    // and may not reenter Memory. With `lazy` it runs on the first access,
    // otherwise before this returns. Memory drops it after the last unit.
    static constexpr Va image_unit = 65536;
    using ImageFill = std::function<void(std::size_t offset, std::span<std::byte> unit)>;
    void map_image(Va base, std::span<const std::uint8_t> rights, std::vector<bool> backed,
                   ImageFill fill, bool lazy);
    void unmap(Va base, std::size_t size);
    unsigned protect(Va base, std::size_t size, unsigned rights);
    // Replace private guest pages without changing provenance or reservation.
    // Decommit revokes access under the same lock as replacement and invalidation.
    void discard(Va base, std::size_t size, DiscardMode mode);
    bool mapped(Va address) const;
    unsigned rights(Va address) const;
    // Maximal uniform run inside a single allocation, or a gap (allocation_base=0).
    MemoryRegion region(Va address) const;

    // Check the whole range before any store, including cross-page stores.
    void read(Va address, void* dst, std::size_t size) const;
    // Check an ordinary read-modify-write destination as a write at
    // first access. Only the read is serialized here. LOCK instructions
    // use atomic_update or compare_exchange_pair for the whole operation.
    void read_for_update(Va address, void* dst, std::size_t size) const;
    void fetch(Va address, void* dst, std::size_t size) const;
    void write(Va address, const void* src, std::size_t size);
    // Check an exception-suppressed store without modifying guest bytes
    // or invalidating code. Permissions and one-shot guards still apply.
    void check_write(Va address, std::size_t size) const;
    // Bit i selects lane i in both source and destination. Inactive lanes
    // are never touched, including guard checks and invalidation tags.
    void write_masked(Va address, const void* src, unsigned lane_bytes, unsigned mask);

    // Noncontiguous guest records. Offsets apply to both the guest base
    // and the host buffer. Validate the entire transfer before copying.
    // A masked 8-byte write merges selected bits under the same lock.
    struct Slice {
        std::size_t offset, size;
        std::uint64_t write_mask{UINT64_MAX};
    };
    void write_segments(Va base, std::span<const std::uint8_t> src, std::span<const Slice> ranges);
    void read_segments(Va base, std::span<std::uint8_t> dst, std::span<const Slice> ranges) const;

    template<class T> T read(Va address) const {
        static_assert(std::is_trivially_copyable_v<T>);
        T value;
        read(address, &value, sizeof(value));
        return value;
    }
    template<class T> void write(Va address, const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        write(address, &value, sizeof(value));
    }

    // LOCKed operations share synchronization with all regular memory access.
    // The transform runs under the memory lock and may not reenter Memory.
    std::uint64_t atomic_update(Va address, std::size_t bytes,
        const std::function<std::uint64_t(std::uint64_t)>& transform);

    // The pair is an 8- or 16-byte little-endian value. Unused high
    // words are zero for an 8-byte access. Both outcomes write back.
    using Pair = std::array<Va,2>;
    Pair compare_exchange_pair(Va address, unsigned bytes, Pair expected, Pair replacement);
    // CLFLUSH requires read access to the addressed byte and invalidates
    // the containing guest code page at the translation cache granularity.
    void flush_line(Va address);

    // Translation tags must not be reused across writes, protection changes,
    // manual cache flushes or unmap/remap of the same guest code page.
    // Reading the tag of an executable page also marks it as translated until
    // its next change, see code_revision().
    CodePage code_page(Va address) const;
    // Changes of translated private pages are published here. A page whose tag
    // nobody has read since its last change stays silent. Load the revision
    // before the tags. Code whose tags still match then stays valid for as
    // long as the revision does. This cannot cover shared aliases. Revalidate
    // those on every entry.
    const std::atomic<Va>& code_revision() const noexcept;
    // Only translated Internal pages (the engine's private image code).
    // Check ordered() separately. Guest JIT code and shared aliases cannot
    // use this counter to validate their translations.
    const std::atomic<Va>* image_revision() const noexcept;

    // x86 TSO for direct accesses. A single guest thread may use plain host
    // loads and stores. Before a second guest thread can run, the runtime
    // switches the memory, permanently, to ordered direct accesses and bumps
    // the code revision so translators re-emit. TRANSMUTE_TSO=1 starts in
    // ordered mode.
    void order_accesses();
    bool ordered() const noexcept;
    std::uint64_t generation(Va address) const { return code_page(address).generation; }
    void flush(Va address, std::size_t size);

    // A translated run may retain the VM lock for a bounded sequence of
    // ordinary operands. The first access acquires it lazily. Drop it before
    // calling any other Memory API, invoking services or raising guest faults.
    class Batch {
        Memory& memory_;
        std::unique_lock<host::VmMutex> lock_;
    public:
        explicit Batch(Memory& memory);
        void release() { if (lock_) lock_.unlock(); }
        bool held() const { return lock_.owns_lock(); }
        void read(Va address, void* dst, std::size_t size, bool update);
        void write(Va address, const void* src, std::size_t size);
        // Perform the access and, if the target is a single-page private
        // mapping whose permissions permit caching for the duration of this
        // held Batch lock, return the host pointer to the 4 KiB page base.
        // Shared views, guards, split operands and executable writes return null.
        std::byte* read_page(Va address, void* dst, std::size_t size, bool update);
        std::byte* write_page(Va address, const void* src, std::size_t size);
    };

    // Non-faulting probe for a statically bounded read-only JIT region.
    // The guard keeps mapping, protection and bytes stable. Hold it only
    // across a bounded run of pure operations that cannot reenter Memory.
    struct ReadWindow {
        std::unique_lock<host::VmMutex> guard;
        std::span<const std::byte> bytes;
    };
    ReadWindow try_read_window(Va base, std::size_t size) const;

    // A linked local CALL/RET can access exactly one pinned guest slot.
    // Executable, guarded, inaccessible and split pages stay on the
    // ordinary path where faults and code invalidation are precise.
    struct CallSlot {
        std::unique_lock<host::VmMutex> guard;
        std::byte* ptr{};
    };
    CallSlot try_call_slot(Va address, Va code, Va generation);

    // Direct access for translated code. Without a flat space the table is
    // all zero, so every access takes the checked path.
    FlatView flat() const;
    // A view whose table is all zero: every access takes the checked path.
    static FlatView checked();

    // Opt-in plain-mode alias. guard_limit() is the address envelope, NOT
    // a reservation. Prove the whole operand is in a range previously
    // checked by guard_contains() before using a hoisted base. Claimed
    // chunks stay reserved until destruction, even after fallback. Split
    // stores and read-for-update checks still require the checked path.
    bool guard_window_enabled() const noexcept;
    std::byte* guard_base() const noexcept;
    Va guard_limit() const noexcept;
    bool guard_contains(Va address, std::size_t size) const noexcept;

private:
    friend class VirtualMemory;
    // Reserve room for a trailing operand crossing the low VA limit.
    // Plain Memory users keep their original, sparse chunk semantics.
    void reserve_low_guard() noexcept;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
