// Glue to run guest code (language handlers, filters, table callbacks) and to
// hold the structures those handlers read in guest-accessible memory.

#include "fx/seh/dispatch.hpp"
#include "fx/host/vm.hpp"

#include <cstdio>
#include <cstdlib>

namespace transmute::fx::seh {
namespace {

// Per-thread bump allocator with stack discipline: every entry point releases
// what it allocated when it exits, so nested dispatches never free structures
// an outer dispatch is still using.
constexpr std::size_t kScratchLimit = 4u << 20;
constexpr std::size_t kScratchChunk = 16u << 10;

struct ScratchArena {
    std::uint8_t* base = nullptr;
    std::size_t committed = 0;
    std::size_t used = 0;
    ~ScratchArena() {
        if (base) host::vm::release(base);
    }
};

thread_local ScratchArena g_scratch;

} // namespace

std::uint64_t invoke_guest_function(std::uint64_t function, std::span<const std::uint64_t> args) {
    return call_guest(function, args);
}

std::uint64_t invoke_guest_function(std::uint64_t function, std::initializer_list<std::uint64_t> args) {
    return call_guest(function, std::span<const std::uint64_t>(args.begin(), args.size()));
}

std::uint64_t allocate_guest_scratch(std::size_t size, std::size_t alignment) {
    ScratchArena& arena = g_scratch;
    const std::size_t offset = (arena.used + (alignment - 1)) & ~(alignment - 1);
    if (offset > kScratchLimit || size > kScratchLimit - offset) {
        std::fprintf(stderr, "fx seh: exception scratch memory exhausted (nesting too deep)\n");
        std::abort();
    }
    // Guest handlers can keep pointers into an outer dispatch. Reserve once
    // so growing the committed prefix never moves those objects.
    const std::size_t end = offset + size;
    if (!arena.base || end > arena.committed) {
        if (!arena.base)
            arena.base = static_cast<std::uint8_t*>(host::vm::reserve(nullptr, kScratchLimit, host::vm::kReadWrite));
        const std::size_t next = end ? (end + kScratchChunk - 1) & ~(kScratchChunk - 1) : kScratchChunk;
        if (!arena.base || !host::vm::commit(arena.base + arena.committed, next - arena.committed,
                                              host::vm::kReadWrite)) {
            std::fprintf(stderr, "fx seh: cannot allocate exception scratch memory\n");
            std::abort();
        }
        arena.committed = next;
    }
    arena.used = end;
    return reinterpret_cast<std::uint64_t>(arena.base + offset);
}

std::size_t guest_scratch_mark() { return g_scratch.used; }

void guest_scratch_release(std::size_t mark) {
    // Reuse committed pages for subsequent throws. Decommitting on every
    // outermost exit would make repeated deep exceptions fault them back in.
    if (mark <= g_scratch.used) g_scratch.used = mark;
}

void free_guest_scratch() {
    auto& arena = g_scratch;
    if (arena.base) host::vm::release(arena.base);
    arena.base = nullptr;
    arena.committed = arena.used = 0;
}

} // namespace transmute::fx::seh
