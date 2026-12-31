#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <span>
#include <vector>

namespace transmute::win64::jit {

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

class CodeCache {
public:
    virtual ~CodeCache() = default;
    virtual const CachedBlock* lookup(Va pc) const = 0;
    virtual bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                          std::span<const std::uint32_t> words) = 0;

    // Offer distinct disk records for this image and access mode, starting
    // with pc. A false result stops the scan at the engine's slab budget.
    // Simple caches keep the on-demand interface.
    using Visitor = std::function<bool(Va, CachedBlock&&)>;
    virtual void preload(Va, bool, const Visitor&) {}

    // Plain-only clients (including translation-invalidation probes) must
    // never receive an ordered request through the legacy interface.
    virtual const CachedBlock* lookup(Va pc, bool ordered) const {
        return ordered ? nullptr : lookup(pc);
    }
    virtual bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                          std::span<const std::uint32_t> words, bool ordered) {
        return !ordered && remember(pc,length,source,words);
    }
};

} // namespace transmute::win64::jit
