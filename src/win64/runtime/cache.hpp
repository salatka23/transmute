#pragma once

#include "win64/jit/cache.hpp"

#include <array>
#include <atomic>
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

// The file is a chain of segments, one for each run that translated
// something. A segment has an authenticated index and the records themselves.
// A launch maps the file and reads only the indexes. A record is copied and
// checked when an engine asks for it.
//
// The loaded segments are immutable until all engines have stopped. Each
// engine writes only to its own view, including during process detach.
class PersistentCache {
public:
    PersistentCache(Files& files, const std::filesystem::path& prefix);
    ~PersistentCache();
    void register_image(Va base, std::u16string_view path, const PeImage& image);
    void discard_image(Va base);
    jit::CodeCache& new_view();
    // The file, or a record that was looked up, was damaged or of another runner.
    bool rejected() const { return rejected_; }
    void save();
    // After save and worker shutdown, leave the private per-block
    // allocations to _exit. The cache itself still wipes its key.
    void prepare_process_exit() noexcept;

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
    // An index entry as it is in the file. The source bytes of the record
    // and then its words start at the offset, after the index.
    struct Entry {
        Identity identity;
        Va base;
        std::uint32_t rva, ordered, length, source_size, word_count, offset;
        std::array<std::byte,16> digest;
        Key key() const { return {identity,base,rva,ordered!=0}; }
    };
    struct Segment {
        std::vector<Entry> index; // sorted by key
        std::span<const std::byte> payload;
        const Entry* find(const Key& key) const;
        // Empty when the entry does not fit the segment.
        std::span<const std::byte> record(const Entry& entry) const;
    };
    using Records = std::map<Key,jit::CachedBlock>;
    struct View final : jit::CodeCache {
        explicit View(PersistentCache& owner) : owner(owner) {}
        PersistentCache& owner;
        Records journal;
        mutable Records restored;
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
    std::optional<jit::CachedBlock> restore(const Key& key);
    // Maps the file of an open state directory, unless it is mapped already.
    // The caller holds the prefix lock.
    void open(int directory);
    bool read_segments();
    void unmap();
    std::array<std::byte,32> mac(std::initializer_list<std::span<const std::byte>> parts) const;
    std::array<std::byte,16> digest(const Entry& entry, std::span<const std::byte> source,
                                    std::span<const std::byte> words) const;
    Files& files_;
    std::array<std::byte,32> key_{};
    mutable std::shared_mutex modules_mutex_;
    std::map<Va,Module> modules_;
    std::span<const std::byte> mapped_;
    std::uint64_t inode_{};
    std::vector<Segment> segments_; // the newest is the last
    std::mutex journals_mutex_;
    std::vector<std::unique_ptr<View>> views_;
    std::size_t journal_bytes_{}, journal_records_{};
    bool disabled_{};
    std::atomic<bool> rejected_{};
};

} // namespace transmute::win64
