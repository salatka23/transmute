#pragma once

#include "win64/jit/cache.hpp"

#include <array>
#include <filesystem>
#include <map>

namespace transmute::win64 {

class Files;

// Attached only to the initial guest thread. Entries cover read-only code
// in the main image. Worker and generated-code blocks stay ephemeral.
class PersistentCache final : public jit::CodeCache {
public:
    PersistentCache(Files& files, const std::filesystem::path& prefix, Va base, Va size);
    ~PersistentCache() override;
    const jit::CachedBlock* lookup(Va pc) const override;
    bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                  std::span<const std::uint32_t> words) override;
    bool rejected() const { return rejected_; }
    void save();

private:
    bool load(std::span<const std::byte> bytes);
    std::array<std::byte,32> mac(std::span<const std::byte> bytes) const;
    Files& files_;
    Va base_, size_;
    std::array<std::byte,32> key_{};
    std::map<Va,jit::CachedBlock> records_;
    std::size_t footprint_{};
    bool dirty_{}, rejected_{};
};

} // namespace transmute::win64
