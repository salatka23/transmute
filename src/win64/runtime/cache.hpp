#pragma once

#include "win64/jit/cache.hpp"

#include <array>
#include <compare>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string_view>

namespace transmute::win64 {

class Files;
class PeImage;

// The loaded records are immutable until all engines have stopped. Each
// engine writes only to its own journal, including during process detach.
class PersistentCache {
public:
    PersistentCache(Files& files, const std::filesystem::path& prefix);
    ~PersistentCache();
    void register_image(Va base, std::u16string_view path, const PeImage& image);
    void discard_image(Va base);
    jit::CodeCache& new_view();
    bool rejected() const { return rejected_; }
    void save();

private:
    using Identity = std::array<std::byte,16>;
    struct Module {
        Identity identity;
        Va size;
    };
    struct Key {
        Identity identity;
        Va base;
        std::uint32_t rva;
        bool ordered;
        auto operator<=>(const Key&) const = default;
    };
    using Records = std::map<Key,jit::CachedBlock>;
    struct View final : jit::CodeCache {
        explicit View(PersistentCache& owner) : owner(owner) {}
        PersistentCache& owner;
        Records journal;
        const jit::CachedBlock* lookup(Va pc, bool ordered) const override;
        bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                      std::span<const std::uint32_t> words, bool ordered) override;
        const jit::CachedBlock* lookup(Va pc) const override { return lookup(pc,false); }
        bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                      std::span<const std::uint32_t> words) override {
            return remember(pc,length,source,words,false);
        }
    };
    std::optional<Key> key(Va pc, bool ordered, std::size_t size) const;
    bool load(std::span<const std::byte> bytes, Records& records) const;
    std::array<std::byte,32> mac(std::span<const std::byte> bytes) const;
    Files& files_;
    std::array<std::byte,32> key_{};
    mutable std::shared_mutex modules_mutex_;
    std::map<Va,Module> modules_;
    Records snapshot_;
    std::mutex journals_mutex_;
    std::vector<std::unique_ptr<View>> views_;
    std::size_t journal_bytes_{}, journal_records_{};
    bool disabled_{}, rejected_{};
};

} // namespace transmute::win64
