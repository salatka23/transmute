#pragma once

#include "win64/engine.hpp"

#include <array>
#include <atomic>
#include <compare>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string_view>

struct dispatch_group_s;

namespace transmute::win64 {

class Files;
class PeImage;

// The file is a chain of segments, one for each run that translated
// something. Authenticate each segment's index and payload together, on
// a private snapshot that cannot change underneath a running engine.
//
// The loaded segments are immutable until all engines have stopped. Each
// engine writes only to its own view, including during process detach.
class PersistentCache {
public:
    PersistentCache(Files& files, const std::filesystem::path& prefix);
    ~PersistentCache();
    void register_image(Va base, std::u16string_view path, const PeImage& image);
    void discard_image(Va base);
    PageCodeCache& new_view();
    // The file, or a record that was looked up, was damaged or of another runner.
    bool rejected() const { return rejected_; }
    void save();
    // After save and worker shutdown, leave private journals and payloads
    // to _exit. The cache itself still closes the file and wipes its key.
    void prepare_process_exit() noexcept;

private:
    using Identity = std::array<std::byte,16>;
    struct Module {
        Identity identity;
        Va size;
    };
    // Code from private memory of the program has the name of its page for an
    // identity, no base, and its offset in the page for an RVA.
    struct Key {
        Identity identity;
        Va base;
        std::uint32_t rva;
        bool ordered;
        auto operator<=>(const Key&) const = default;
    };
    // Keep the shared image prefix once per run, as on disk. Only the
    // payload offset needs to be added to each 12-byte disk entry.
    struct Entry {
        std::uint32_t rva;
        std::uint16_t ordered, length, source_size, word_count;
        std::uint32_t offset;
        std::size_t size() const { return source_size + word_count*sizeof(std::uint32_t); }
    };
    struct Segment {
        struct Run {
            Identity identity;
            Va base;
            std::uint32_t first, count;
        };
        std::vector<Run> runs;
        std::unique_ptr<Entry[]> storage;
        std::span<const Entry> index; // sorted by (rva, ordered) within a run
        std::span<const std::byte> payload;
        std::span<const Entry> image(const Key& key) const;
        const Entry* find(const Key& key, std::size_t* next = nullptr) const;
        // Empty when the entry does not fit the segment.
        std::span<const std::byte> record(const Entry& entry) const;
        jit::CachedBlockView view(const Entry& entry, std::size_t verified_end = 0) const;
    };
    // Same byte layout as a v5 payload record. The local view consumes
    // unaligned words as bytes too, so no second allocation is needed.
    struct Record {
        std::uint16_t length, source_size;
        std::uint32_t size;
        std::unique_ptr<std::byte[]> data;
        std::span<const std::byte> bytes() const { return {data.get(),size}; }
    };
    using Records = std::map<Key,Record>;
    struct View final : PageCodeCache {
        explicit View(PersistentCache& owner) : owner(owner) {}
        PersistentCache& owner;
        Records journal;
        // Per-engine hints. Only copy module values, never retain an
        // iterator or a reference across loader changes.
        mutable std::size_t next_entry{};
        mutable std::uint64_t revision{};
        mutable Va module_base{};
        mutable Module module{};
        std::optional<Key> key_for(Va pc, bool ordered, std::size_t size) const;
        std::set<Key> preloaded; // one attempt per image and access mode (rva = 0)
        std::size_t expected() const override { return owner.expected_; }
        void preload(Va pc, bool ordered, const Visitor& visit) override;
        jit::CachedBlockView lookup(Va pc, bool ordered) const override;
        bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                      std::span<const std::uint32_t> words, bool ordered) override;
        bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                      std::span<const std::uint32_t> words) override {
            return remember(pc,length,source,words,false);
        }
        std::vector<Block> pages; // that lower_pages() has not had yet
        void remember(Block&& block) override;
        void preload(std::span<const Page> names, bool ordered, const PageVisitor& visit) override;
    };
    static Key page_key(const PageCodeCache::Page& page, std::uint32_t offset, bool ordered);
    // Lower these blocks in the background. Only save() waits for it.
    void lower_pages(std::vector<PageCodeCache::Block>&& blocks);
    void add_page(const PageCodeCache::Block& block);
    jit::CachedBlockView restore(const Key& key, std::size_t* next = nullptr) const;
    void read_early();
    // No engine may run any more. What read_early() has left takes a lookup.
    void finish_background() noexcept;
    // Read the file under the prefix lock unless we already have this snapshot.
    void open(int directory, std::uint64_t device);
    bool read_segments();
    void clear_segments();
    std::array<std::byte,32> mac(std::initializer_list<std::span<const std::byte>> parts) const;
    Files& files_;
    std::array<std::byte,32> key_{};
    mutable std::shared_mutex modules_mutex_;
    std::map<Va,Module> modules_;
    std::atomic<std::uint64_t> modules_revision_{1};
    std::unique_ptr<std::byte[]> snapshot_;
    std::size_t snapshot_size_{};
    std::uint64_t inode_{};
    std::vector<Segment> segments_; // the newest is the last
    std::mutex journals_mutex_;
    std::vector<std::unique_ptr<View>> views_;
    std::size_t journal_bytes_{}, journal_records_{};
    dispatch_group_s* background_; // work for the other cores. It uses segments_ and pages_.
    std::atomic<bool> reading_early_{true};
    std::size_t expected_{};
    std::atomic<std::size_t> page_count_{}; // of blocks offered to lower_pages()
    Records pages_;                         // what it has made of them
    bool disabled_{};
    std::atomic<bool> rejected_{};
};

} // namespace transmute::win64
