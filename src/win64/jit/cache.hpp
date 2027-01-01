#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <span>
#include <vector>

namespace transmute::win64::jit {

// The engine's link table goes on behind the two ways that chain.hpp lays out
// for generated code. Each set has this many more entries there, next to each
// other (128 bytes, a cache line of the host). A set fills from the front, so
// an empty way ends it.
inline constexpr std::size_t spill_ways = 8;

// Only trusted position-independent words produced by this exact runner
// may enter the arena. The runtime owns persistence and authentication.
// A PC match alone is insufficient. Verify the entire guest byte range
// under the same translation generation before using the entry.
struct CachedBlock {
    unsigned length;
    std::vector<std::uint8_t> source;
    std::vector<std::uint32_t> words;
    bool from_disk{}; // process-local provenance, never serialized
};

// v5 packs the words immediately after the guest bytes. Neither end is
// necessarily word-aligned, so borrow them as bytes until arena publication.
struct CachedBlockView {
    unsigned length{};
    std::span<const std::uint8_t> source;
    std::span<const std::byte> words;
    bool from_disk{};

    explicit operator bool() const { return length != 0; }
    static CachedBlockView of(const CachedBlock& block) {
        return {block.length,block.source,std::as_bytes(std::span(block.words)),block.from_disk};
    }
};

class CodeCache {
    // Plain-only clients (including translation-invalidation probes) must
    // never receive an ordered request through the legacy interface.
    virtual const CachedBlock* lookup(Va) const { return nullptr; }
public:
    virtual ~CodeCache() = default;
    // A hit stays valid until the next operation on this view. One from disk
    // does for as long as the view, so an engine can collect several.
    virtual CachedBlockView lookup(Va pc, bool ordered) const {
        const auto* hit = ordered ? nullptr : lookup(pc);
        return hit ? CachedBlockView::of(*hit) : CachedBlockView{};
    }
    virtual bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                          std::span<const std::uint32_t> words) = 0;

    // Offer distinct disk records for this image and access mode, starting
    // with pc. A false result stops the scan at the engine's slab budget.
    // The backing store must outlive the scan, including the final batch
    // consumed before the next cache operation.
    using Visitor = std::function<bool(Va, CachedBlockView)>;
    virtual void preload(Va, bool, const Visitor&) {}

    virtual bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                          std::span<const std::uint32_t> words, bool ordered) {
        return !ordered && remember(pc,length,source,words);
    }
};

} // namespace transmute::win64::jit
