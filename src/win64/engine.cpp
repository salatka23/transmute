#include "win64/engine.hpp"

#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/a64.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/cache.hpp"
#include "win64/jit/calls.hpp"
#include "win64/jit/chain.hpp"
#include "win64/jit/loop.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace transmute::win64 {

namespace {
// The bounds of a chain over flat memory. By default they are all that the
// block counter in x28 has room for.
struct ChainBounds {
    static Va read(const char* name) {
        const char* v = std::getenv(name);
        return v ? std::min<Va>(std::strtoull(v, nullptr, 0), jit::regs::max_chain_blocks) : jit::regs::max_chain_blocks;
    }
    // Unguarded image loops may enter one block per guest instruction.
    // The dispatcher polls for attention and stop between bounded grants.
    // A dispatch always runs its first block, even with a zero limit.
    Va instructions = read("TRANSMUTE_CHAIN_LIMIT");
    // Only guards count hops, so setting this gives every block one. By default
    // the instructions alone bound a grant: no block has less than one.
    Va hops = std::max<Va>(read("TRANSMUTE_CHAIN_HOPS"), 1);
    bool hops_set = std::getenv("TRANSMUTE_CHAIN_HOPS") != nullptr;
};
const ChainBounds& chain_bounds() {
    static const ChainBounds bounds;
    return bounds;
}

// Under --profile the frame's helper pointers lead here first. Each guest
// thread runs one engine, whose counters `probe` names while it runs.
struct Probe {
    Counters* counters{};
    jit::FlagFn flags{};
};
thread_local Probe probe;

// Runtime attaches its main cache view before starting guest workers.
// Only the first live view scans images. Later views still restore on demand.
std::atomic<unsigned> attached_translators{};

void counted_vector_io(jit::Frame* f, Va address, unsigned access, Va rip) {
    ++probe.counters->vector_io_calls;
    jit::vector_memory(f, address, access, rip);
}
void counted_commit_fp(jit::Frame* f, Cpu* cpu, unsigned descriptor, unsigned fpsr, std::uint8_t* result) {
    ++probe.counters->commit_fp_calls;
    jit::commit_fp(f, cpu, descriptor, fpsr, result);
}
Va counted_flags(Va old, unsigned tag, Va a, Va b, Va result) {
    ++probe.counters->flag_helper_calls;
    return probe.flags(old, tag, a, b, result);
}
Va counted_slow_load(jit::Frame* f, Va address, unsigned bytes, jit::ChainContext* ctx) noexcept {
    ++probe.counters->slow_mem_calls;
    return jit::slow_load_fill(f, address, bytes, ctx);
}
void counted_slow_store(jit::Frame* f, Va address, Va value, unsigned bytes, jit::ChainContext* ctx) noexcept {
    ++probe.counters->slow_mem_calls;
    jit::slow_store_fill(f, address, value, bytes, ctx);
}

// A table of zeros. The kernel provides its pages as they are used.
struct Free { void operator()(void* at) const { std::free(at); } };
template<class T> using Zeroed = std::unique_ptr<T[],Free>;
template<class T> Zeroed<T> zeroed(std::size_t count) {
    Zeroed<T> table(static_cast<T*>(std::calloc(count,sizeof(T))));
    if (!table) throw std::bad_alloc();
    return table;
}

// Memory in chunks that all go away together. Nothing in it has a destructor.
class Chunks {
    std::size_t chunk_bytes_ = 64*1024;
    std::vector<std::unique_ptr<std::byte[]>> chunks_;
    std::span<std::byte> spare_, last_;

public:
    Chunks() = default;
    explicit Chunks(std::size_t chunk_bytes) : chunk_bytes_(chunk_bytes) {}
    void reserve(std::size_t bytes) {
        if (spare_.size() >= bytes) return;
        const auto size = std::max(bytes,chunk_bytes_);
        spare_ = {chunks_.emplace_back(std::make_unique_for_overwrite<std::byte[]>(size)).get(),size};
        last_ = spare_;
    }
    std::span<std::byte> spare() const { return spare_; }
    // Take back all pieces. The last chunk serves the next ones.
    void restart() {
        if (chunks_.empty()) return;
        chunks_.erase(chunks_.begin(),chunks_.end()-1);
        spare_ = last_;
    }
    // A multiple of 16 bytes keeps the next piece aligned.
    template<class T> T* take(std::size_t count) {
        static_assert(std::is_trivially_destructible_v<T> && alignof(T) <= 16);
        const auto bytes = (count*sizeof(T) + 15) & ~std::size_t{15};
        reserve(bytes);
        auto* at = reinterpret_cast<T*>(spare_.data());
        spare_ = spare_.subspan(bytes);
        return at;
    }
};

// Image code that the engines of one Memory have lowered for ordered
// accesses, which is the mode of a process with threads. Each thread has its
// own arena and links, but many run the same library code. A record neither
// changes nor leaves while an engine holds the store. As with the cache on
// disk, compare its guest bytes before using it.
class SharedCode {
    // Past this every thread has to lower the rest for itself.
    static constexpr std::size_t max_bytes = 64*1024*1024;
    mutable std::shared_mutex mutex_;
    std::unordered_map<Va,jit::CachedBlockView> blocks_;
    Chunks memory_; // the guest bytes of each block, then its words
    std::atomic<std::size_t> bytes_{};

public:
    jit::CachedBlockView lookup(Va pc) const {
        if (!bytes_.load(std::memory_order_relaxed)) return {};
        std::shared_lock lock(mutex_);
        const auto found = blocks_.find(pc);
        return found == blocks_.end() ? jit::CachedBlockView{} : found->second;
    }
    void remember(Va pc, unsigned length, std::span<const std::uint8_t> source, std::span<const std::uint32_t> words) {
        const auto size = sizeof(jit::CachedBlockView) + source.size() + words.size_bytes();
        if (bytes_.load(std::memory_order_relaxed) + size > max_bytes) return;
        std::lock_guard lock(mutex_);
        const auto [found,added] = blocks_.try_emplace(pc);
        if (!added) return;
        auto* at = memory_.take<std::uint8_t>(source.size() + words.size_bytes());
        std::ranges::copy(source,at);
        std::memcpy(at + source.size(),words.data(),words.size_bytes());
        found->second = {length,{at,source.size()},std::as_bytes(std::span(at + source.size(),words.size_bytes()))};
        bytes_.fetch_add(size,std::memory_order_relaxed);
    }
};

// Where the words of a PageCodeCache are. Windows allocates in units of 64 KiB,
// so bits 12..15 of an address are the same in each run, and here. All that a
// block can contain is within 2 GiB, and bits 32..47 tell it from other
// constants. These and bits 16..31 are neither 0 nor 0xffff, but for a few that
// lower_for_pages() refuses, so an address takes the same instructions wherever
// the block goes. Above the guarded alias and below the end of flat memory no
// access depends on where its operand is, as long as movable() holds.
constexpr Va page_home = 0x2d17'6b3c'0000, page_unit = 65536, near_code = Va{1} << 31;
constexpr Va home_of(Va page) { return page_home + page % page_unit; }
constexpr bool movable(Va page) { return page > near_code && page < flat_span - near_code - page_size; }

// Make words for home_of(page) ones for the page. Addresses are in literals, in
// pairs of a MOVZ or MOVK with a MOVK, and in the exits. An unpatched exit also
// has the link slot of its target. It only tells an exit that the dispatcher
// may have something for it, and no exit stays unpatched once its target has a
// block.
void move_block(std::span<std::uint32_t> words, Va delta) {
    // Either is one of three values that end in bits 32..47 of an address. All
    // that are below 65536 are undefined instructions, so the first is a
    // literal. The second is MOVK Xn,#bits,LSL #32.
    constexpr auto lowest = static_cast<std::uint32_t>(page_home >> 32) - 1, movk = 0xf2c00000 | (lowest << 5);
    const auto literal = [](std::uint32_t word) { return word - lowest < 3; };
    const auto move = [](std::uint32_t word) { return word - movk < 3*32; };
    const auto exits = std::size_t{(words[0] >> jit::chain_meta_exit_shift) & 255} * 4;
    const auto add = [&](std::uint32_t& low, std::uint32_t& high) {
        const auto value = (low | (Va{high} << 32)) + delta;
        low = static_cast<std::uint32_t>(value);
        high = static_cast<std::uint32_t>(value >> 32);
    };
    const auto code = words.first(words.size()-exits);
    for (std::size_t i = 2; i < code.size(); ++i) {
        for (; i + 8 <= code.size(); i += 8) { // most have none
            bool any = false;
            for (std::size_t k = 0; k < 8; ++k) any |= literal(code[i+k]), any |= move(code[i+k]);
            if (any) break;
        }
        if (i == code.size()) break;
        const auto word = code[i];
        if (literal(word)) {
            add(code[i-1],code[i]);
        } else if (move(word)) {
            auto& middle = code[i-1]; // MOVK or MOVZ LSL #16
            if ((middle & 0xdfe0001f) != (0xd2a00000 | (word & 31))) continue;
            constexpr std::uint32_t half = 0xffff << 5;
            const auto value = (((middle & half) >> 5) | ((word & half) << 11)) + static_cast<std::uint32_t>(delta / page_unit);
            middle = (middle & ~half) | ((value & 0xffff) << 5);
            code[i] = (word & ~half) | ((value >> 16) << 5);
        }
    }
    for (std::size_t i = code.size(); i < words.size(); i += 4) add(words[i],words[i+1]);
}

// Lower a block of guest memory for the home of its page. Moving is right if
// what it makes of these words for another address is what lowering makes
// there. That one has the same link slots.
std::vector<std::uint32_t> lower_for_pages(std::vector<Decoded>& block, bool ordered, jit::Guard guard) {
    constexpr Va distance = Va{43} << 26;
    static_assert(jit::link_index(page_home) == jit::link_index(page_home + distance));
    const auto lower_at = [&](Va page) {
        const auto delta = page - (block.front().rip & ~(page_unit-1));
        for (auto& d : block) {
            d.rip += delta;
            d.next += delta;
            switch (d.op) {
            case Op::Call: case Op::Jmp: case Op::Jcc: case Op::Loop: case Op::Jcxz:
                if (d.dst.kind == Kind::Imm) d.dst.imm += delta;
                break;
            default: break;
            }
        }
        return jit::lower(block,true,ordered,true,guard);
    };
    auto words = lower_at(page_home);
    if (!jit::has_chain_meta(words)) return {};
    auto moved = words;
    move_block(moved,distance);
    if (moved != lower_at(page_home + distance)) words.clear();
    return words;
}

PageCodeCache::Page name_page(Va page, std::span<const std::uint8_t,page_size> bytes) {
    PageCodeCache::Page name{0x9e3779b97f4a7c15ull + page % page_unit,0xc2b2ae3d27d4eb4full};
    for (std::size_t i = 0; i < bytes.size(); i += sizeof name) {
        PageCodeCache::Page words;
        std::memcpy(words.data(),bytes.data()+i,sizeof words);
        name[0] = (name[0] ^ words[0]) * 0xff51afd7ed558ccdull;
        name[1] = (name[1] ^ words[1]) * 0xc4ceb9fe1a85ec53ull;
        name[0] ^= name[1] >> 29;
        name[1] ^= name[0] >> 32;
    }
    return name;
}
} // namespace

class Engine::Translator {
    struct Block;
    // While `linked` is set, the word at `site` branches straight to `target`
    // of the current translation. All exits to one PC form a list, in which
    // `from` is what points to this one.
    struct Exit : jit::DirectExit {
        Block* source{};
        std::uint32_t* site{};
        std::uint32_t original{}; // at `site` before any patch
        bool linked{};
        Exit* next{};
        Exit** from{};
    };
    // Blocks of private guest-generated code on one page. They share a slot of
    // direct_revisions and are validated together, see page_current().
    struct GuestPage {
        Va base{}, generation{};
        unsigned rights{};
        std::uint16_t index{};
        std::vector<std::pair<Va,Block*>> blocks;
    };
    struct Block {
        jit::Entry entry{};
        std::uint32_t* code{};         // of a linked block, which has no `entry`
        const std::uint32_t* target{}; // where other blocks enter it, null if they may not
        Va generation{}, last_generation{}, revision{};
        Va last{};
        unsigned length{}, fast_offset{}, call_cost{}, rights{};
        unsigned short_runs{}; // in a row, see leave_special_loop()
        jit::LoopRead read{};
        bool budget_prefix{}, guest_allocation{}, shared{}, image_tail{};
        bool ordered{}; // emitted for Memory::ordered() direct accesses
        std::uint8_t slab{};
        std::uint16_t direct_index{}; // into direct_revisions, zero if `target` is not the guard
        GuestPage* page{};            // owns direct_index, if set
        std::span<Exit> exits;        // in the slab
        const std::byte* lowered{};   // the stored words for `code`, if a helper copies them
        // The x64 bytes of private guest-generated code, see unchanged(). In
        // the slab once the block is published.
        std::span<const std::uint8_t> source;

        // A straddling instruction can depend on a non-image tail page.
        bool image_rx() const {
            return !guest_allocation && (!last || image_tail) && (rights & (Execute|Write|Guard)) == Execute;
        }
    };

    // A guest PC that has a block or that direct exits of cached blocks lead
    // to, linked or not.
    struct Place {
        Va key{}; // zero if it is free
        Block* block{};
        Exit* callers{};
    };
    // All places, with open addressing: restoring an image then takes one
    // probe for each block and each exit, and prefetch() lets them wait for
    // memory together. A place that lost its block and callers stays until the
    // table grows.
    class Places {
        static constexpr std::size_t smallest = 1024;
        Zeroed<Place> at_;
        std::size_t size_{}, taken_{};
        unsigned shift_{};

        // No exit can lead to the one PC that this maps to zero.
        static Va key(Va pc) { return pc ^ jit::empty_link; }
        std::size_t slot(Va key) const { return static_cast<std::size_t>(key*0x9e3779b97f4a7c15ull >> shift_); }
        Place& probe(Va key) const {
            auto i = slot(key);
            while (at_[i].key && at_[i].key != key) i = (i+1) & (size_-1);
            return at_[i];
        }
        void resize(std::size_t size) {
            const auto old = std::exchange(at_,zeroed<Place>(size));
            const auto count = std::exchange(size_,size);
            shift_ = static_cast<unsigned>(64 - std::countr_zero(size));
            taken_ = 0;
            for (const auto& place : std::span(old.get(),count)) {
                if (!place.block && !place.callers) continue;
                auto& moved = probe(place.key) = place;
                if (moved.callers) moved.callers->from = &moved.callers;
                ++taken_;
            }
        }

    public:
        static Va pc(const Place& place) { return key(place.key); }
        std::span<Place> all() const { return {at_.get(),size_}; }
        Place* find(Va pc) const {
            if (!size_) return nullptr;
            auto& place = probe(key(pc));
            return place.key ? &place : nullptr;
        }
        // Valid until the next one.
        Place& add(Va pc) {
            if (3*(taken_+1) > 2*size_) {
                const auto live = static_cast<std::size_t>(std::ranges::count_if(all(),
                    [](const Place& place) { return place.block || place.callers; }));
                resize(std::bit_ceil(std::max(smallest,3*live)));
            }
            auto& place = probe(key(pc));
            if (!place.key) {
                place.key = key(pc);
                ++taken_;
            }
            return place;
        }
        void prefetch(Va pc) const { if (size_) __builtin_prefetch(&at_[slot(key(pc))],1); }
        void reserve(std::size_t size) { if (size_ < size) resize(size); }
        void clear() { *this = {}; }
    };

    Memory& memory;
    const std::atomic<Va>& revision{memory.code_revision()};
    const std::atomic<Va>& images{*memory.image_revision()};
    // Each translator starts empty. Short-lived workers use a small
    // slice of the process mapping, while hot threads keep more code.
    // Grow on demand up to 96 MiB. Untouched pages remain uncommitted.
    static constexpr unsigned slab_bytes=8*1024*1024, max_slabs=12, preload_slabs=8;
    struct Slab {
        std::unique_ptr<JitArena> code;
        std::vector<Va> sites;
        Chunks notes; // exits and x64 bytes of its blocks, until it is recycled

        void recycle() { // after the last of its blocks
            sites.clear();
            notes = {};
            code->reset();
        }
    };
    std::vector<Slab> slabs;
    unsigned current_slab{};
    bool staged{}; // a slab has code to seal() before anything runs
    std::optional<Helpers> helpers; // who compare and copy stored blocks during preload()
    Places places;
    std::size_t block_count{};
    Chunks block_memory;
    struct Gone { Gone* next; };
    Gone* gone{}; // retired blocks, to be used again
    // Blocks do not move. Each exact PC has just one possible slot and
    // retirement always clears it first.
    struct Link { Va pc{}; Block* target{}; };
    // Keep the smaller dispatcher cache independent of the native
    // indirect-branch table.
    static constexpr std::size_t link_count = 8192;
    Zeroed<Link> links{zeroed<Link>(link_count)};
    Link& dispatch_link(Va pc) { return links[jit::link_index(pc) & (link_count-1)]; }
    // Ten ways of fast_sets each, see spill_ways. Most threads use little of
    // it. A zero key only matches PC zero, and so only set zero needs an
    // explicit empty_link.
    static constexpr std::size_t link_ways = 2 + jit::spill_ways;
    Zeroed<jit::FastLink> fast_links{zeroed<jit::FastLink>(link_ways * jit::fast_sets)};
    jit::FastLink& link_way(std::size_t set, std::size_t way) {
        return fast_links[way < 2 ? set + way * jit::fast_sets
                                  : jit::fast_table_size + set * jit::spill_ways + way - 2];
    }
    // By page, rights and access mode, see page_key().
    std::unordered_map<Va, GuestPage> guest_pages;
    // Those last validated, for active_revision. page_current() brings them
    // along to the next revision while they do not change.
    static constexpr std::size_t max_active = 16;
    std::vector<GuestPage*> active_pages;
    Va active_revision{};
    // The code revision each guard was last validated for. A direct branch
    // survives a change of the revision, but it does not get past the guard
    // until C++ has validated the target again. Slot zero is never valid, and
    // a slot is reused only after nothing branches to it.
    // Checked memory and explicit hop limits give even RX images a guard.
    // They share one slot, since sweep_images validates them as a group.
    static constexpr std::uint16_t image_slot = 1;
    std::vector<Va> direct_revisions{0,0};
    std::vector<std::uint16_t> free_direct;
    std::vector<JitArena::Patch> patches;
    // Direct branches skip the dispatcher's test, so none leads to or past
    // the lowest service token.
    Va direct_limit{};
    std::array<jit::TlbEntry, jit::read_tlb_size> read_tlb{};
    std::array<jit::TlbEntry, jit::write_tlb_size> write_tlb{};
    Va tlb_gen{1};
    std::exception_ptr failure;
    jit::NativeFrame native{jit::frame(memory,failure,0),{}};
    jit::Frame& frame{native.frame};
    jit::ChainContext& chain{native.chain};
    const ChainBounds& bounds{chain_bounds()};
    Service service;
    std::exception_ptr service_error;
    bool yield_service{};
    // All linkable RX image blocks have been validated for this state.
    Va image_revision{};
    bool image_ordered{};
    // PCs of blocks with an access that the guarded alias refused, and those
    // of them that the store still has with this access.
    std::unordered_set<Va> unguarded;
    std::vector<Va> refused;
    // PCs of special loops that are ordinary linked code from now on.
    std::unordered_set<Va> short_loops;
    bool guard_proven{};
    jit::CodeCache* persistent{};
    PageCodeCache* page_store{}; // the same one, if it can keep guest code
    bool eager{}, preload_full{};
    // Private executable pages of the program that a miss has led to, for
    // page_store. Code that changes all the time is not worth a name.
    struct NamedPage {
        static constexpr unsigned most_changes = 2;
        Va generation{};
        PageCodeCache::Page name{};
        unsigned changes{};
    };
    std::unordered_map<Va,NamedPage> named_pages;
    std::size_t restores{}; // that found a block
    // What translate() works in and returns views of.
    std::array<Decoded,64> decoded;
    std::vector<std::uint32_t> lowered;
    std::array<std::uint8_t,64*15> lowered_source;
    Block uncached; // a budget prefix next to a longer block, for one dispatch
    const bool profile{profiler.enabled};
    const jit::FlagFn plain_flags{frame.flags};

    // Private operand pointers expire before the next batch or reentry.
    // The guest uses 35 VPN bits. Clear both tables before reusing a tag.
    Va next_tlb_tag_hi() {
        if (++tlb_gen >= (Va{1} << 28)) {
            tlb_gen = 1;
            read_tlb.fill({});
            write_tlb.fill({});
        }
        return tlb_gen << 36;
    }

    // How linked code with plain accesses at this PC may use the alias. What
    // is claimed stays reserved, and faults once the alias is off.
    jit::Guard guard(Va pc) {
        if (!frame.flat_base || !memory.guard_window_enabled()) return jit::Guard::Off;
        if (!guard_proven) guard_proven = memory.guard_contains(0,(Va{1} << jit::guard_bits) + page_size);
        return !guard_proven ? jit::Guard::Off : unguarded.contains(pc) ? jit::Guard::Avoid : jit::Guard::On;
    }

    static Va link_key(Va pc, const Block& b) { return b.guest_allocation ? pc | jit::link_guest : pc; }

    // The dispatcher does not test for service calls, so the table has none.
    // The block goes to the front of its set, and the last one leaves a full
    // set. A speculative block only takes an empty way.
    void update_fast_link(Va pc, const Block& b, bool speculative = false) {
        if (!b.target || pc >= direct_limit) return;
        if (b.direct_index > image_slot && !b.page) direct_revisions[b.direct_index] = b.revision;
        const auto set = jit::link_index(pc);
        const jit::FastLink link{link_key(pc,b),b.target};
        std::size_t way = 0;
        while (way < link_ways && link_way(set,way).entry && link_way(set,way).key != link.key) ++way;
        if (speculative) {
            if (way < link_ways) link_way(set,way) = link;
            return;
        }
        for (way = std::min(way,link_ways-1); way; --way) link_way(set,way) = link_way(set,way-1);
        link_way(set,0) = link;
    }

    void clear_fast_link(Va pc, const Block& b) {
        const auto set = jit::link_index(pc);
        const auto key = link_key(pc,b);
        for (std::size_t way = 0; way < link_ways && link_way(set,way).entry; ++way) {
            if (link_way(set,way).key != key) continue;
            for (; way+1 < link_ways; ++way) link_way(set,way) = link_way(set,way+1);
            link_way(set,way) = {};
        }
    }

    Block* find_block(Va pc) const {
        const auto* place = places.find(pc);
        return place ? place->block : nullptr;
    }
    // The block of a place that has none.
    Block& add_block(Place& place, const Block& b) {
        void* at = gone ? std::exchange(gone,gone->next) : static_cast<void*>(block_memory.take<Block>(1));
        place.block = ::new(at) Block{b};
        ++block_count;
        return *place.block;
    }

    // All links lead to blocks in the cache.
    void clear_fast_links() {
        for (const auto& place : places.all()) {
            if (!place.block) continue;
            const auto set = jit::link_index(Places::pc(place));
            for (std::size_t way = 0; way < link_ways; ++way) link_way(set,way) = {};
        }
    }

    // Blocks may only enter each other without a test if the code cannot
    // change while they run. This thread cannot write to such a page, and
    // C++ sees what a service call did to it, see sweep_images().
    bool needs_guard(const Block& b) const {
        return bounds.hops_set || !frame.flat_base || !b.image_rx();
    }

    bool image_only() const {
        return direct_revisions.size() == image_slot + 1 + free_direct.size();
    }

    // Image code or the mode of its accesses changed. Separate the stale
    // blocks from the others. run() retires each when it is next reached.
    void sweep_images() {
        const auto now = images.load(std::memory_order_acquire);
        const bool ordered = memory.ordered();
        if (now == image_revision && ordered == image_ordered) return;
        image_revision = now;
        direct_revisions[image_slot] = now;
        if (image_ordered != ordered) {
            image_ordered = ordered;
            // The one-way switch to ordered accesses makes the entire
            // plain cache unusable. Leaving its PCs in the map would hide
            // the ordered image from preload and consume its slab budget.
            if (block_count) {
                counters.invalidations += block_count;
                std::fill_n(links.get(),link_count,Link{});
                clear_fast_links();
                chain.returns.fill({});
                guest_pages.clear();
                active_pages.clear();
                named_pages.clear();
                patches.clear();
                places.clear();
                block_count = 0;
                block_memory = {};
                gone = nullptr;
                direct_revisions.resize(image_slot+1);
                free_direct.clear();
                // The pages of one slab are ready for the ordered code.
                slabs.erase(slabs.begin()+1,slabs.end());
                slabs[0].recycle();
                current_slab = 0;
                preload_full = false;
            }
            return;
        }
        // Ask for the tag of a page once, not for each of its blocks.
        struct Tag { Va page{UINT64_MAX}, generation{}; };
        std::vector<Tag> tags(1024);
        const auto generation = [&](Va at) {
            const auto page = at / page_size;
            auto& tag = tags[page % tags.size()];
            if (tag.page != page) tag = {page,memory.generation(at)};
            return tag.generation;
        };
        for (const auto& place : places.all()) {
            if (!place.block) continue;
            auto& b = *place.block;
            const auto pc = Places::pc(place);
            if (!b.target || b.direct_index > image_slot) continue;
            if (b.generation == generation(pc) && (!b.last || b.last_generation == generation(b.last))) b.revision = now;
            else disconnect(pc,b);
        }
        apply_patches();
    }

    // Nothing enters a stale block any more. It stays in the cache until
    // run() reaches and retires it. The caller applies the patches.
    void disconnect(Va pc, Block& b) {
        b.target = nullptr;
        b.generation = b.revision = 0;
        b.source = {}; // not even if the old bytes come back
        for (auto* exit = places.find(pc)->callers; exit; exit = exit->next) if (exit->linked) unlink_exit(*exit);
        clear_fast_link(pc,b);
    }

    std::uint16_t take_direct_index() {
        if (!free_direct.empty()) {
            const auto index = free_direct.back();
            free_direct.pop_back();
            return index;
        }
        if (direct_revisions.size() > UINT16_MAX) return 0;
        direct_revisions.push_back(0);
        return static_cast<std::uint16_t>(direct_revisions.size() - 1);
    }

    void free_direct_index(std::uint16_t index) {
        if (index <= image_slot) return;
        direct_revisions[index] = 0;
        free_direct.push_back(index);
    }

    static Va page_key(const Block& b, Va base) { return base | b.rights | (b.ordered ? page_size/2 : 0); }

    // Give a new guest block the slot of its page, after all other blocks
    // there are validated too. It gets one of its own if page_current() could
    // not do that after a write: it is on two pages, its bytes are not known
    // (as on a writable image page), or a PageCopy cannot read them. Leaves
    // direct_index zero if all slots are in use.
    void join_page(Va pc, Block& b) {
        if (b.last || b.source.empty() || (b.rights & (Read|WriteWatch)) != Read) {
            b.direct_index = take_direct_index();
            return;
        }
        const Va base = pc & ~(page_size - 1), key = page_key(b,base);
        // This drops the page if none of its blocks is still valid.
        if (const auto known = guest_pages.find(key); known != guest_pages.end()) page_current(known->second);
        auto& page = guest_pages[key];
        if (page.blocks.empty()) {
            const auto index = take_direct_index();
            if (!index) {
                guest_pages.erase(key);
                return;
            }
            page = {base,b.generation,b.rights,index,{}};
            direct_revisions[index] = b.revision;
        }
        // Written since this block was decoded. Compare all of them again.
        if (page.generation != b.generation) page.generation = direct_revisions[page.index] = 0;
        page.blocks.emplace_back(pc,&b);
        b.page = &page;
        b.direct_index = page.index;
    }

    void leave_page(Block& b) {
        auto& page = *std::exchange(b.page,nullptr);
        b.direct_index = 0;
        const auto at = std::ranges::find(page.blocks,&b,&std::pair<Va,Block*>::second);
        *at = page.blocks.back();
        page.blocks.pop_back();
        if (!page.blocks.empty()) return;
        std::erase(active_pages,&page);
        free_direct_index(page.index);
        guest_pages.erase(page_key(b,page.base));
    }

    // Bring the slot of a guest page up to date. A program that generates
    // code keeps writing to pages with other live functions, and each change
    // anywhere bumps the revision. An untouched page needs one look at its
    // tag. On a changed one compare the bytes of every block at once, and
    // disconnect those that differ. False if the page cannot be validated now.
    // The caller applies the patches.
    //
    // The program will soon enter the other pages it has used of late, each
    // with an exit to get here. Do the untouched ones now.
    bool page_current(GuestPage& page) {
        const auto now = revision.load(std::memory_order_acquire);
        if (direct_revisions[page.index] == now) return true;
        if (active_revision != now) {
            active_revision = now;
            std::erase_if(active_pages,[&](const GuestPage* other) {
                if (memory.generation(other->base) != other->generation) return true;
                direct_revisions[other->index] = now;
                return false;
            });
            if (direct_revisions[page.index] == now) return true;
        }
        if (memory.generation(page.base) != page.generation) {
            PageCopy copy;
            if (!copy.read(memory,page.base) || copy.page.origin != MappingOrigin::GuestAllocation ||
                copy.rights != page.rights) return false;
            page.generation = copy.page.generation;
            for (std::size_t i = 0; i < page.blocks.size();) {
                const auto [pc,b] = page.blocks[i];
                if (copy.holds(pc,b->source)) {
                    b->generation = page.generation;
                    ++i;
                    continue;
                }
                disconnect(pc,*b);
                const bool last = page.blocks.size() == 1;
                leave_page(*b);
                if (last) return false; // and `page` is gone
            }
        }
        direct_revisions[page.index] = now;
        if (std::ranges::find(active_pages,&page) == active_pages.end()) {
            if (active_pages.size() == max_active) active_pages.erase(active_pages.begin());
            active_pages.push_back(&page);
        }
        return true;
    }

    // The bytes of a guest page under one tag.
    struct PageCopy {
        Va base{UINT64_MAX};
        CodePage page;
        unsigned rights{};
        std::array<std::uint8_t,page_size> bytes;

        // One bounded VM transaction. Never carry the lock across cache
        // callbacks, I/O, publication, or another Memory operation. The
        // first tag marks the dependency before the copy. A racing writer
        // changes the second one or invalidates the caller's stamp.
        bool read(const Memory& memory, Va at) {
            base = at;
            page = memory.code_page(base);
            rights = memory.rights(base);
            bool copied = false;
            if (page.generation && (rights & (Execute|Guard)) == Execute) {
                const auto window = memory.try_read_window(base,page_size);
                copied = window.bytes.size() == page_size;
                if (copied) std::memcpy(bytes.data(),window.bytes.data(),page_size);
            }
            // A page that was not executable at the first probe was not yet
            // tracked. Bracket the rights and byte probes.
            if (!copied || page.generation != memory.generation(base)) page.generation = 0;
            return page.generation != 0;
        }
        bool holds(Va at, std::span<const std::uint8_t> source) const {
            return !source.empty() && source.size() <= page_size - (at - base) &&
                !std::memcmp(bytes.data()+(at-base),source.data(),source.size());
        }
    };

    static std::uint32_t word_at(const std::byte* bytes, std::size_t offset) {
        std::uint32_t word;
        std::memcpy(&word,bytes+offset,sizeof word);
        return word;
    }
    static std::uint32_t word_at(std::span<const std::byte> bytes, std::size_t offset) { return word_at(bytes.data(),offset); }

    // Queue the branch from an exit to its target, if both blocks may link.
    // They count toward the same totals and order their accesses alike. Until
    // the source is in the arena, `original` has its lowered words.
    void link_exit(Exit& exit, const Block& target, const std::byte* original = nullptr) {
        const auto& source = *exit.source;
        if (exit.linked || !target.target || exit.target >= direct_limit ||
            source.ordered != target.ordered || source.guest_allocation != target.guest_allocation) return;
        // The blocks may be in different slabs of the one process mapping.
        const auto distance = [&](const std::uint32_t* site) {
            return (std::bit_cast<std::intptr_t>(target.target) - std::bit_cast<std::intptr_t>(site)) /
                static_cast<std::intptr_t>(sizeof(std::uint32_t));
        };
        auto offset = exit.offset;
        auto* site = source.code + offset / sizeof(std::uint32_t);
        // A patch of the same site may still be queued. Do not read it back.
        const auto read = [&] {
            return site == exit.site ? exit.original : original ? word_at(original,offset) : *site;
        };
        auto branch = exit.conditional ? a64::branch_to(read() & 15,distance(site)) : a64::branch_to(distance(site));
        if (!branch && exit.conditional) {
            offset = exit.fallback_offset;
            site = source.code + offset / sizeof(std::uint32_t);
            branch = a64::branch_to(distance(site));
        }
        if (!branch) return;
        exit.original = read();
        exit.site = site;
        exit.linked = true;
        patches.push_back({site,exit.call ? a64::with_link(*branch) : *branch});
    }

    void unlink_exit(Exit& exit) {
        exit.linked = false;
        patches.push_back({exit.site,exit.original});
    }

    void apply_patches() {
        JitArena::patch_words(patches);
        patches.clear();
    }

    static void insert_exit(Exit*& list, Exit& exit) {
        exit.next = list;
        exit.from = &list;
        if (list) list->from = &exit.next;
        list = &exit;
    }
    static void remove_exit(Exit& exit) {
        if (exit.next) exit.next->from = exit.from;
        *exit.from = exit.next;
    }

    // Queue links to translated successors and predecessors. The caller
    // applies all pending patches once the entire batch is connected.
    void connect_inbound(const Place& place) {
        for (auto* exit = place.callers; exit; exit = exit->next)
            link_exit(*exit,*place.block,helpers ? exit->source->lowered : nullptr);
    }

    void connect(Block& b, const std::byte* original) {
        for (auto& exit : b.exits) {
            auto& place = places.add(exit.target);
            insert_exit(place.callers,exit);
            if (place.block) link_exit(exit,*place.block,original);
        }
    }

    // The only way out of the cache. Restores every branch into the block, so
    // that its predecessors return to the dispatcher until connect_inbound()
    // finds a new translation. A recycled slab loses all its blocks and needs
    // no patches of its own. The caller applies the patches.
    void retire(Va pc, bool recycled = false) {
        auto& place = *places.find(pc);
        auto& b = *place.block;
        for (auto* exit = place.callers; exit; exit = exit->next) {
            if (!exit->linked) continue;
            if (recycled && exit->source->slab == b.slab) exit->linked = false;
            else unlink_exit(*exit);
        }
        for (auto& exit : b.exits) remove_exit(exit);
        if (b.page) leave_page(b);
        else free_direct_index(b.direct_index);
        auto& link = dispatch_link(pc);
        if (link.pc == pc) link = {};
        clear_fast_link(pc,b);
        // Nobody unlinks this block's exits from now on, and a CALL here may
        // have left the address of one for its RET.
        chain.returns.fill({});
        place.block = nullptr;
        gone = ::new(&b) Gone{gone};
        --block_count;
    }

    void limit_direct_targets(Va limit) {
        direct_limit = limit;
        if (!block_count) return;
        clear_fast_links();
        for (const auto& place : places.all()) {
            if (!place.block) continue;
            const auto pc = Places::pc(place);
            auto& b = *place.block;
            update_fast_link(pc,b);
            for (auto* exit = place.callers; exit; exit = exit->next) {
                if (!exit->linked) link_exit(*exit,b);
                else if (pc >= limit) unlink_exit(*exit);
            }
        }
        apply_patches();
    }

    bool valid(const Block& b, Va pc) const {
        return b.generation && b.generation == memory.generation(pc) &&
            (!b.last || b.last_generation == memory.generation(b.last));
    }

    // Generated code shares its pages with other functions and with inline
    // caches, and a protection round trip retags all of them. A new tag alone
    // does not make this block stale. Compare its own bytes, between two reads
    // of the tags, and adopt the new tags if nothing changed.
    bool unchanged(Block& b, Va pc) const {
        if (b.source.empty()) return false;
        const auto page = memory.code_page(pc);
        const auto tail = b.last ? memory.code_page(b.last) : CodePage{};
        // The rights decide where a block ends. An inaccessible or guarded
        // page has to fault in the decoder, which knows the exact address.
        if (page.origin != MappingOrigin::GuestAllocation || memory.rights(pc) != b.rights ||
            tail.origin == MappingOrigin::MappedView ||
            (b.last && (memory.rights(b.last) & (Execute|Guard)) != Execute)) return false;
        std::array<std::uint8_t,64*15> bytes;
        memory.fetch(pc,bytes.data(),b.source.size());
        if (!std::equal(b.source.begin(),b.source.end(),bytes.begin())) return false;
        b.generation = page.generation;
        b.last_generation = tail.generation;
        return valid(b,pc);
    }

    // The caller applies the patches, see page_current().
    bool current(Block& b,Va pc) {
        // Snapshot before checking the page. A writer racing validation
        // either changes the observed generation or invalidates this stamp
        // for the next entry. A shared alias can change in another process.
        // The switch to ordered memory bumps the revision. Translations with
        // plain loads and stores are never reused after it.
        if (b.ordered != memory.ordered()) return false;
        if (auto* page = b.page) return page_current(*page) && b.page;
        if (b.shared) return valid(b,pc);
        const auto now=(b.image_rx() ? images : revision).load(std::memory_order_acquire);
        if (b.revision==now) return true;
        if (!valid(b,pc) && !unchanged(b,pc)) return false;
        b.revision=now;
        return true;
    }

    bool grow_slab() {
        while (slabs.size()<max_slabs) {
            try {
                slabs.push_back({std::make_unique<JitArena>(slab_bytes),{},{}});
                current_slab=static_cast<unsigned>(slabs.size()-1);
                return true;
            } catch (const JitArena::Exhausted&) {
                if (group->drop_idle()) continue;
                if (slabs.empty()) throw;
                break; // Another worker needs the mapping.
            }
        }
        return false;
    }

    void next_slab() {
        if (grow_slab()) return;
        // No generated entry is active when the dispatcher calls publish.
        // A PC can have been retranslated since it entered this slab.
        if (profile) ++counters.slab_recycles;
        current_slab=(current_slab+1)%slabs.size();
        auto& old=slabs[current_slab];
        // retire clears exactly the slots that point into the recycled slab.
        for (auto pc : old.sites) {
            const auto* b=find_block(pc);
            if (b && b->slab==current_slab) retire(pc,true);
        }
        apply_patches();
        old.recycle();
    }

    // The disk representation is packed. Read just the metadata with
    // unaligned-safe loads and keep the code as a view until the arena copy.
    // Use this same layout for freshly lowered and restored code.
    struct Code {
        std::span<const std::byte> body, exits, faults;
        bool linked{};

        static bool matches(std::span<const std::byte> words, jit::Guard guard) {
            if (words.size() < 8) return words.size() == 4;
            std::uint32_t header[2];
            std::memcpy(header,words.data(),sizeof header);
            return jit::matches_link_options(header,guard);
        }

        explicit Code(std::span<const std::byte> words) : body(words) {
            if (words.size() < 8) return;
            const auto meta = word_at(words,0);
            linked = (meta & 0xffff0000u) == jit::chain_meta_magic;
            if (!linked) return;
            const auto count = (meta >> jit::chain_meta_exit_shift) & 255;
            exits = words.last(count*16);
            body = words.subspan(4,words.size()-4-exits.size());
            if (((meta >> jit::chain_meta_guard_shift) & 3) == static_cast<unsigned>(jit::Guard::On)) {
                const auto n = word_at(body,body.size()-4);
                faults = body.last((n+1)*4).first(n*4);
                body = body.first(body.size()-4-faults.size());
            }
        }

        void append_faults(std::vector<host::GuardFaultSite>& sites, std::uint32_t start = 0) const {
            for (std::size_t i = 0; i < faults.size(); i += 4) {
                const auto w = word_at(faults,i);
                sites.push_back({start + (w >> 16 << 2),start + ((w & 0xffff) << 2)});
            }
        }
    };

    // Destinations are assigned but not yet writable. The only modified
    // copies of the guard index and direct exits live in the arena.
    void prepare_entry(Va pc, Block& block, Slab& slab, const Code& code, const void* entry) {
        if (!code.linked) {
            block.entry = std::bit_cast<jit::Entry>(entry);
            return;
        }
        block.code = static_cast<std::uint32_t*>(const_cast<void*>(entry));
        if (block.budget_prefix) return;
        if (!needs_guard(block)) {
            block.target = block.code + jit::guard_words;
        } else {
            if (block.image_rx()) block.direct_index = image_slot;
            else join_page(pc,block);
            if (block.direct_index) {
                block.target = block.code;
                const auto word = word_at(code.body,4*jit::guard_index_word);
                patches.push_back({block.code+jit::guard_index_word,word | (std::uint32_t{block.direct_index} << 5)});
            }
        }
        const auto count = code.exits.size()/16;
        auto* exits = slab.notes.take<Exit>(count);
        for (std::size_t i = 0; i < count; ++i) {
            std::uint32_t w[4];
            std::memcpy(w,code.exits.data()+i*sizeof w,sizeof w);
            const Va target = w[0] | (Va{w[1]} << 32);
            places.prefetch(target);
            __builtin_prefetch(code.body.data()+(w[2] & ~3u)); // for link_exit()
            ::new(exits+i) Exit{{target,w[2] & ~3u,w[3],(w[2] & 1) != 0,(w[2] & 2) != 0},&block};
        }
        block.exits = {exits,count};
    }

    // Put a translation into the arena and the cache and link it, in one
    // write window. A budget prefix leaves a longer block in place. It is
    // then valid until the next call.
    Block& publish(Va pc, Block&& fresh, std::span<const std::byte> words) {
        const auto start = profile ? Profiler::now() : 0;
        const Code code(words);
        if (!fresh.budget_prefix && find_block(pc)) retire(pc);
        if (slabs.empty() || slabs[current_slab].code->used()+16+code.body.size()>slab_bytes)
            next_slab();
        fresh.slab=static_cast<std::uint8_t>(current_slab);
        auto& slab = slabs[current_slab];
        redirects.clear();
        code.append_faults(redirects);
        JitArena::Publication item{code.body,redirects};
        auto* block = &uncached;
        const auto plan = [&]() -> std::span<const JitArena::Patch> {
            // Record the site before inserting a live entry. An allocation
            // failure must not leave an untracked pointer into the arena.
            slab.sites.push_back(pc);
            auto* source = slab.notes.take<std::uint8_t>(fresh.source.size());
            std::ranges::copy(fresh.source,source);
            fresh.source = {source,fresh.source.size()};
            auto& place = places.add(pc);
            const bool inserted = !place.block;
            if (inserted) block = &add_block(place,fresh);
            else uncached = fresh;
            prepare_entry(pc,*block,slab,code,item.entry);
            if (inserted) {
                update_fast_link(pc,*block);
                connect_inbound(place);
                connect(*block,code.body.data());
            }
            return patches;
        };
        slab.code->publish_batch({&item,1},std::cref(plan));
        patches.clear();
        counters.code_bytes += code.body.size();
        if (profile) {
            ++counters.arena_publishes;
            counters.publish_ns += Profiler::now() - start;
        }
        return *block;
    }

    // Stored image blocks on their way into the cache.
    struct Pending {
        Va pc;
        unsigned length;
        bool from_disk;
        std::span<const std::uint8_t> source;
        Code code;
        Va generation{}; // this and the rights are from check_pending()
        unsigned rights{};
        bool guest{};    // or from restore_pages(), with the revision
        Va revision{};
        Block* cached{};
    };
    std::vector<Pending> pending;
    std::vector<JitArena::Publication> batch;
    std::vector<JitArena::Patch> distant; // in earlier pieces than the block that they lead to
    std::atomic<bool> changed{};          // some block has no generation
    // The fault sites of each piece that helpers copy, in the order of its code.
    struct Faults {
        JitArena& code;
        std::vector<host::GuardFaultSite> sites;
    };
    std::deque<Faults> piece_faults;
    std::vector<host::GuardFaultSite> redirects;

    bool usable(Va at, const jit::CachedBlockView& hit, Va remaining) {
        return hit.length && hit.length <= remaining && at < direct_limit && hit.words.size() <= slab_bytes &&
            hit.source.size() <= page_size - at % page_size &&
            Code::matches(hit.words,image_ordered ? jit::Guard::Off : guard(at));
    }
    // `unseen` if it cannot have a block yet.
    bool queue_stored(Va at, const jit::CachedBlockView& hit, Va remaining, bool unseen = false) {
        if ((!unseen && find_block(at)) || !usable(at,hit,remaining)) return false;
        pending.push_back({at,hit.length,hit.from_disk,hit.source,Code(hit.words)});
        places.prefetch(at);
        __builtin_prefetch(&link_way(jit::link_index(at),0),1);
        __builtin_prefetch(pending.back().code.exits.data());
        return true;
    }

    // Keep the pending blocks that are still what the guest has in memory.
    // Neighbors on one page share its tags and one look at its bytes. As in
    // PageCopy, a racing writer changes the second tag, and the lock is only
    // held for the comparison.
    void check_pending() {
        keep_current(pending);
        if (profile) for (const auto& item : pending) counters.guest_code_bytes += item.source.size();
    }
    void keep_current(std::vector<Pending>& pending) const {
        auto kept = pending.begin();
        for (auto first = pending.begin(); first != pending.end();) {
            const auto base = first->pc & ~(page_size - 1);
            const auto end = std::find_if(first+1,pending.end(),[&](const Pending& item) { return item.pc - base >= page_size; });
            const auto page = memory.code_page(base);
            const auto rights = memory.rights(base);
            auto same = first;
            if (page.generation && page.origin == MappingOrigin::Internal && (rights & (Execute|Write|Guard)) == Execute) {
                const auto window = memory.try_read_window(base,page_size);
                if (window.bytes.size() == page_size) for (auto item = first; item != end; ++item) {
                    if (std::memcmp(window.bytes.data() + (item->pc - base),item->source.data(),item->source.size())) continue;
                    item->generation = page.generation;
                    item->rights = rights;
                    if (same != item) *same = *item;
                    ++same;
                }
            }
            if (page.generation != memory.generation(base)) same = first;
            kept = kept == first ? same : std::move(first,same,kept);
            first = end;
        }
        pending.erase(kept,pending.end());
    }

    // The same for blocks that preload() has linked already, on any core. One
    // that is not current gets no generation, and finish_helpers() retires it.
    void confirm(std::vector<Pending> piece) noexcept {
        const auto count = piece.size();
        keep_current(piece);
        for (const auto& item : piece) {
            item.cached->generation = item.generation;
            item.cached->rights = item.rights;
        }
        if (piece.size() != count) changed = true;
    }
    void finish_helpers() {
        if (!helpers) return;
        helpers->finish();
        for (const auto& [code,sites] : piece_faults) code.add_faults(sites);
        piece_faults.clear();
        // Each of these is on its own, so the time goes into waiting for all
        // cores to drop the old instruction.
        for (std::span<const JitArena::Patch> rest = distant; !rest.empty();) {
            const auto some = rest.first(std::min<std::size_t>(rest.size(),256));
            rest = rest.subspan(some.size());
            helpers->add([some] { JitArena::patch_words(some); });
        }
        helpers.reset();
        JitArena::adopt();
        distant.clear();
        if (!changed.exchange(false)) return;
        for (const auto& place : places.all())
            if (place.block && !place.block->generation) retire(Places::pc(place));
        apply_patches();
    }

    // Returns the block at pc, if it is one of them. They may not run before
    // seal(), which dispatch() calls.
    Block* publish_pending(Va pc) {
        const auto start = profile ? Profiler::now() : 0;
        Block* first = nullptr;
        auto& slab = slabs[current_slab];
        std::size_t faults = 0;
        for (const auto& item : pending) faults += item.code.faults.size()/4;
        batch.clear();
        redirects.clear();
        redirects.reserve(faults);
        for (const auto& item : pending) {
            const auto start = redirects.size();
            if (!helpers) item.code.append_faults(redirects);
            batch.push_back({item.code.body,std::span(redirects).subspan(start)});
        }
        const auto plan = [&]() -> std::span<const JitArena::Patch> {
            // Install all targets first. Each new edge then needs just one
            // target lookup, regardless of PC order (including a conditional
            // self edge).
            for (std::size_t i = 0; i < pending.size(); ++i) {
                auto& item = pending[i];
                Block fresh;
                fresh.length = item.length;
                fresh.rights = helpers ? Read|Execute : item.rights; // see confirm()
                fresh.generation = helpers ? 0 : item.generation;
                fresh.revision = image_revision;
                fresh.ordered = image_ordered;
                if (item.guest) {
                    fresh.guest_allocation = true;
                    fresh.revision = item.revision;
                    auto* source = slab.notes.take<std::uint8_t>(item.source.size());
                    std::ranges::copy(item.source,source);
                    fresh.source = {source,item.source.size()};
                }
                fresh.slab = static_cast<std::uint8_t>(current_slab);
                if (helpers) fresh.lowered = item.code.body.data();
                slab.sites.push_back(item.pc);
                auto& place = places.add(item.pc);
                auto& b = add_block(place,fresh);
                prepare_entry(item.pc,b,slab,item.code,batch[i].entry);
                connect_inbound(place);
                update_fast_link(item.pc,b,true);
                item.cached = &b;
                if (item.pc == pc) first = &b;
                counters.code_bytes += item.code.body.size();
                ++(item.from_disk ? counters.persistent_hits : counters.cache_hits);
            }
            for (auto& item : pending) connect(*item.cached,item.code.body.data());
            return patches;
        };
        if (helpers) {
            auto copy = slab.code->stage_apart(batch,std::cref(plan),distant);
            auto& to = piece_faults.emplace_back(Faults{*slab.code,{}});
            helpers->add([this,faults,&to,piece = std::exchange(pending,{}),copy = std::move(copy)] {
                confirm(piece);
                copy();
                to.sites.reserve(faults);
                for (const auto& item : piece) item.code.append_faults(to.sites,to.code.offset(item.cached->code));
            });
            pending.reserve(preload_blocks);
        } else {
            staged = true;
            slab.code->stage(batch,std::cref(plan));
        }
        patches.clear();
        pending.clear();
        if (profile) {
            ++counters.arena_publishes;
            counters.publish_ns += Profiler::now() - start;
        }
        return first;
    }

    void seal() {
        if (!staged) return;
        const auto start = profile ? Profiler::now() : 0;
        for (auto& slab : slabs) slab.code->seal();
        staged = false;
        if (profile) counters.publish_ns += Profiler::now() - start;
    }

    // A racing writer changes the revision that the pending blocks get.
    bool pending_current() const {
        return image_revision == images.load(std::memory_order_acquire) && image_ordered == memory.ordered();
    }

    // A view offers its image once. Take it in pieces small enough that their
    // records, blocks and links stay in a near cache, and keep earlier pieces
    // linked. Leave four slabs for translation on demand. Speculation may grow
    // the cache, never recycle it.
    static constexpr std::size_t preload_blocks = 256, preload_places = 16384;
    struct Filling {
        Va pc;
        std::size_t end;
        Block* first{}; // the one at pc
    };
    Filling fill(Va pc) const { return {pc,slabs.empty() ? std::size_t{} : slabs[current_slab].code->used()}; }
    bool flush(Filling& to) {
        if (pending.empty()) return true;
        const bool guest = pending[0].guest;
        // More will follow a full piece. Do not grow step by step then. Half
        // of the work is to fill and compare guest pages and to copy code. The
        // links do not depend on it, so let other cores do that for an image.
        if (pending.size() == preload_blocks) {
            places.reserve(preload_places);
            if (!guest && !helpers) helpers.emplace();
        }
        if (!guest && !helpers) check_pending();
        else if (!guest && profile) for (const auto& item : pending) counters.guest_code_bytes += item.source.size();
        if (pending.empty()) return true;
        if (!pending_current()) return false;
        if (slabs.empty()) grow_slab();
        if (auto* block = publish_pending(to.pc)) to.first = block;
        return true;
    }
    // Make room for the last pending block. False if there is no more.
    bool admit(Filling& to) {
        const auto bytes = pending.back().code.body.size();
        to.end = (to.end + 15) & ~std::size_t{15};
        if (to.end + bytes > slab_bytes) {
            const auto next = pending.back();
            pending.pop_back();
            if (!flush(to)) return false;
            if (slabs.size() >= preload_slabs || !grow_slab()) {
                preload_full = true;
                return false;
            }
            pending.push_back(next);
            to.end = 0;
        }
        to.end += bytes;
        return pending.size() < preload_blocks || flush(to);
    }

    // The program still has to be loaded before it can ask for a preload().
    // Until then other cores can fault in the memory that this will fill.
    std::optional<Helpers> early; // run() waits for it
    void expect(std::size_t blocks) {
        if (slabs.empty()) grow_slab();
        auto& notes = slabs[current_slab].notes;
        // With the targets that have no block there are about 1.6 places for
        // each one, and a table grows when it is two thirds full.
        places.reserve(std::bit_ceil(std::max(preload_places,blocks*5/2)));
        block_memory.reserve(blocks*sizeof(Block));
        notes.reserve(2*blocks*sizeof(Exit));
        early.emplace();
        // Warm the two primary ways. Leave the 4 MiB spill area demand-paged
        // so only sets with a third colliding PC need to populate it.
        for (const auto bytes : {std::as_writable_bytes(places.all()), block_memory.spare(), notes.spare(),
                                 std::as_writable_bytes(std::span(fast_links.get(),jit::fast_table_size))})
            early->add([bytes] {
                for (std::size_t i = 0; i < bytes.size(); i += page_size) {
                    volatile auto& byte = bytes[i];
                    byte = byte;
                }
            });
    }

    Block* preload(Va pc, Va remaining) {
        const auto start = profile ? Profiler::now() : 0, published = counters.publish_ns;
        const auto ordered = image_ordered, empty = !block_count;
        auto filling = fill(pc);
        const auto candidate = [&](Va at, jit::CachedBlockView hit) {
            // The engine's own translations come back on demand.
            if (!hit.from_disk || !queue_stored(at,hit,remaining,empty)) return at != pc;
            if (at == pc) { // no scan for a block that has changed
                check_pending();
                if (pending.empty()) return false;
            }
            return admit(filling);
        };
        pending.clear();
        try {
            persistent->preload(pc,ordered,std::cref(candidate));
            flush(filling);
        } catch (...) { // what is linked already has to be complete
            finish_helpers();
            throw;
        }
        finish_helpers();
        if (profile) count_restore(start,published);
        sweep_images();
        return find_block(pc); // unless another thread has changed it since
    }

    void count_restore(std::uint64_t start, std::uint64_t published) {
        const auto ns = Profiler::now() - start - (counters.publish_ns - published);
        counters.decode_lower_ns += ns;
        profiler.restore_ns.fetch_add(ns,std::memory_order_relaxed);
    }

    // The name of a page of private guest code, by its current content. False
    // if it has none, or if it has not changed since the last time.
    bool name_guest_page(Va base, PageCopy& copy) {
        if (!movable(base) || (memory.rights(base) & (Read|Write|Execute|Guard|WriteWatch)) != (Read|Execute)) return false;
        const auto page = memory.code_page(base);
        if (page.origin != MappingOrigin::GuestAllocation) return false;
        auto& known = named_pages[base];
        if (known.generation == page.generation || known.changes > NamedPage::most_changes) return false;
        known.changes += known.generation != 0;
        known.generation = 0;
        if (known.changes > NamedPage::most_changes || !copy.read(memory,base)) return false;
        known.generation = copy.page.generation;
        known.name = name_page(base,copy.bytes);
        return true;
    }

    // A miss in private guest code. Bring in what the store has for a page with
    // these bytes. The first engine also looks at the pages around it. All of
    // them are new to it just once, and then cost about a microsecond each.
    static constexpr Va page_reach = Va{8} << 20;
    Block* restore_pages(Va pc, Va remaining) {
        const auto start = profile ? Profiler::now() : 0, published = counters.publish_ns;
        const auto ordered = image_ordered;
        const auto home = pc & ~(page_size-1);
        PageCopy copy;
        if (!name_guest_page(home,copy)) return nullptr;
        std::vector<Va> bases{home};
        if (eager && !preload_full && slabs.size() <= preload_slabs) {
            for (Va at = home; at - home < page_reach && name_guest_page(at + page_size,copy);) bases.push_back(at += page_size);
            for (Va at = home; home - at < page_reach && name_guest_page(at - page_size,copy);) bases.push_back(at -= page_size);
        }
        std::vector<PageCodeCache::Page> names;
        names.reserve(bases.size());
        for (const auto base : bases) names.push_back(named_pages[base].name);

        auto filling = fill(pc);
        Chunks moved(256*1024); // the words of pending blocks
        Va stamp{};
        copy.base = UINT64_MAX;
        const auto candidate = [&](std::size_t page, std::uint32_t offset, const jit::CachedBlockView& hit) {
            const auto base = bases[page], at = base + offset;
            if (copy.base != base) {
                stamp = revision.load(std::memory_order_acquire);
                if (!copy.read(memory,base) || copy.page.generation != named_pages[base].generation) copy.page.generation = 0;
            }
            if (!copy.page.generation || !copy.holds(at,hit.source) || !queue_stored(at,hit,remaining)) return true;
            auto* words = moved.take<std::uint32_t>(hit.words.size()/sizeof(std::uint32_t));
            std::memcpy(words,hit.words.data(),hit.words.size());
            const std::span block(words,hit.words.size()/sizeof(std::uint32_t));
            move_block(block,base - home_of(base));
            auto& item = pending.back();
            item.code = Code(std::as_bytes(block));
            item.guest = true;
            item.generation = copy.page.generation;
            item.rights = copy.rights;
            item.revision = stamp;
            if (profile) counters.guest_code_bytes += hit.source.size();
            if (!admit(filling)) return false;
            if (pending.empty()) moved.restart();
            return true;
        };
        pending.clear();
        page_store->preload(names,ordered,std::cref(candidate));
        flush(filling);
        if (profile) count_restore(start,published);
        sweep_images();
        return ordered == image_ordered ? filling.first : nullptr;
    }

    // Where a block can come from without its guest code being lowered. A
    // `stable` hit outlives further lookups.
    struct Stored {
        jit::CachedBlockView block;
        bool stable{};
    };
    Stored stored(Va pc) const {
        if (persistent) if (const auto hit = persistent->lookup(pc,image_ordered)) return {hit,hit.from_disk};
        if (image_ordered) return {group->code.lookup(pc),true};
        return {};
    }

    // Any engine but the first gets its image code on demand, as does the
    // first after preload(). Coming back to C++ for a single block costs more
    // than the block, so follow its direct exits through the stores and
    // publish them together. In a walk through the code of node.exe eight
    // blocks save two misses of three. More of them mostly add code that
    // never runs, which a short-lived thread has to pay for. One that keeps
    // coming back will see more of the program, so give it twice as many
    // after each `restore_patience` misses. In such walks of 1000 to 10000
    // blocks that saves another sixth of the misses, for about three more
    // blocks each. Past 32 it would be ten. Like preload(), never recycle a
    // slab for a block that nobody asked for.
    static constexpr std::size_t restore_blocks = 8, most_restore_blocks = 32, restore_patience = 32;
    Block* restore(Va pc, Va remaining) {
        const auto start = profile ? Profiler::now() : 0, published = counters.publish_ns;
        const auto ordered = image_ordered;
        const auto blocks = std::min(restore_blocks << std::min<std::size_t>(restores/restore_patience,8),most_restore_blocks);
        struct Found { Va pc; jit::CachedBlockView block; };
        std::array<Found,most_restore_blocks> found;
        std::array<Va,2*most_restore_blocks> queue;
        queue[0] = pc;
        std::size_t count = 0, queued = 1;
        for (std::size_t i = 0; i < queued && count < blocks; ++i) {
            const auto [block,stable] = stored(queue[i]);
            if (!block || (i && !stable) || !Code::matches(block.words,ordered ? jit::Guard::Off : guard(queue[i]))) {
                if (!i) return nullptr;
                continue;
            }
            found[count++] = {queue[i],block};
            if (!stable) break;
            const auto exits = Code(block.words).exits;
            for (std::size_t at = 0; at < exits.size() && queued < 2*blocks; at += 16) {
                const auto target = word_at(exits,at) | (Va{word_at(exits,at+4)} << 32);
                const auto seen = queue.begin() + static_cast<std::ptrdiff_t>(queued);
                if (target < direct_limit && std::find(queue.begin(),seen,target) == seen && !find_block(target))
                    queue[queued++] = target;
            }
        }
        // Check the blocks of each page together.
        std::sort(found.begin()+1,found.begin()+static_cast<std::ptrdiff_t>(count),
                  [](const Found& a, const Found& b) { return a.pc < b.pc; });
        pending.clear();
        Block* first = nullptr;
        if (queue_stored(pc,found[0].block,remaining)) {
            for (std::size_t i = 1; i < count; ++i) queue_stored(found[i].pc,found[i].block,remaining);
            check_pending();
        }
        if (!pending.empty() && pending[0].pc == pc) {
            auto end = slabs.empty() ? slab_bytes : slabs[current_slab].code->used();
            const auto fits = [&](const Pending& item) {
                end = ((end + 15) & ~std::size_t{15}) + item.code.body.size();
                return end <= slab_bytes;
            };
            if (!fits(pending[0])) {
                next_slab();
                end = 0;
                fits(pending[0]);
            }
            pending.erase(std::find_if_not(pending.begin()+1,pending.end(),fits),pending.end());
            if (pending_current()) first = publish_pending(pc);
        }
        if (profile) count_restore(start,published);
        if (!first) return nullptr;
        ++restores;
        sweep_images();
        return ordered == image_ordered ? first : nullptr;
    }

    // Jcc in the middle of a trace. The persistent cache has room for eight
    // exits, and the last instruction can have two.
    static constexpr unsigned trace_exits = 6;

    // A block for publish(). The words are valid until the next translation
    // or cache operation.
    struct Translation {
        Block block;
        std::span<const std::byte> words;
    };

    // nullopt means that a writer invalidated our snapshot. A stable,
    // unsupported opcode is the only normal empty block. A caller without a
    // service limit gets one basic block. `search` the cache on disk first
    // unless restore() has.
    std::optional<Translation> translate(Va pc, Va remaining, Va service_limit, bool search) {
        // Never speculate across a page boundary. An individual instruction
        // may straddle two pages, so both generations become dependencies.
        Block block;
        block.ordered = memory.ordered();
        const auto page = memory.code_page(pc);
        block.generation = page.generation;
        block.guest_allocation = page.origin != MappingOrigin::Internal;
        block.shared = page.origin == MappingOrigin::MappedView;
        block.rights = memory.rights(pc);
        const auto limit = (pc & ~(page_size - 1)) + page_size;
        const auto tail = limit - pc < 15 ? memory.code_page(limit) : CodePage{};
        block.last_generation = tail.generation;
        auto& source = lowered_source;
        const bool private_rx = !block.shared && (block.rights & (Execute|Write|Guard)) == Execute;
        const bool image = !block.guest_allocation && private_rx;
        const auto alias = block.ordered ? jit::Guard::Off : guard(pc);
        // run() found a current block, longer than the budget, that stays.
        const auto* known = find_block(pc);
        block.budget_prefix = known && !known->budget_prefix;
        if (search && persistent && image) {
            const auto hit=persistent->lookup(pc,block.ordered);
            // Never fetch beyond the current executable page or skip a
            // prefix-only budget. A changed instruction forces translation.
            if (hit && hit.length<=remaining && hit.source.size()<=source.size() &&
                hit.source.size()<=limit-pc && Code::matches(hit.words,alias)) {
                memory.fetch(pc,source.data(),hit.source.size());
                if (std::equal(hit.source.begin(),hit.source.end(),source.begin()) && valid(block,pc)) {
                    block.length=hit.length;
                    // A long cold launch can recycle its JIT arena and
                    // republish a block saved earlier in this same run.
                    if (hit.from_disk) ++counters.persistent_hits;
                    else ++counters.cache_hits;
                    if (profile) counters.guest_code_bytes += hit.source.size();
                    return Translation{block,hit.words};
                }
            }
        }
        auto at = pc;
        // Decode to the end of a basic block. False if a writer interfered.
        const auto extend = [&] {
            while (block.length < std::min<Va>(decoded.size(), remaining)) {
                if (block.length && (at >= limit || limit - at < 15)) break;
                auto& d = decoded[block.length];
                try {
                    d = decode(memory, at);
                } catch (const MemoryFault&) {
                    // In particular, never retry a consumed one-shot guard.
                    if (!block.length) throw;
                    break;
                } catch (const std::runtime_error&) {
                    if (!block.length && !valid(block,pc)) return false;
                    if (!block.length) throw;
                    break; // retire the valid prefix before reporting a decode fault
                }
                if (!jit::supported(d)) break;
                ++block.length;
                at = d.next;
                if (at > limit) {
                    block.last = limit;
                    block.shared |= tail.origin == MappingOrigin::MappedView;
                    block.image_tail = tail.origin == MappingOrigin::Internal &&
                        (memory.rights(limit) & (Execute|Write|Guard)) == Execute;
                }
                if (jit::ends_block(d,private_rx)) break;
            }
            return true;
        };
        if (!extend()) return std::nullopt;
        if (block.guest_allocation && !block.shared) {
            memory.fetch(pc,source.data(),at-pc);
            block.source = std::span(source).first(at-pc);
        }
        if (!valid(block, pc)) return std::nullopt;
        if (!block.length) return Translation{};
        auto instructions = std::span(decoded.data(),block.length);
        // Keep a checked general path in the same arena allocation. It
        // handles unaligned ranges, guards and inaccessible pages exactly at
        // the responsible instruction. Neither entry embeds a host pointer.
        // Loop fast paths read guest memory with plain host loads.
        std::vector<std::uint32_t> fast;
        const bool special = !block.ordered && !short_loops.contains(pc);
        if (special) fast = jit::lower_indexed_loop(instructions,block.read);
        if (special && fast.empty() && !block.last)
            fast = jit::lower_call_loop(memory,instructions,block.call_cost);
        // A call loop also contains its callees, outside the block's own bytes.
        if (block.call_cost) block.source = {};
        // Special loop exits fall back to a normal AAPCS64 entry. Give
        // ordinary private blocks just the compact native chain body.
        const bool linked = fast.empty() && !block.shared;
        if (linked && private_rx && !block.guest_allocation && !block.last &&
            remaining >= decoded.size() && jit::link_options().traces) {
            // Go on along the likely path: forward only, as a taken backward
            // Jcc is a loop, and neither into code that has its own block nor
            // to a service call. The cache keeps all bytes up to the last
            // instruction, and at most 15 for each.
            for (unsigned exits = 0; block.length < decoded.size();) {
                const auto& d = decoded[block.length-1];
                const bool side = d.op == Op::Jcc;
                if (!jit::continues(d) || (side && (exits == trace_exits || d.dst.imm <= d.rip))) break;
                const auto next = side ? d.next : d.dst.imm, length = Va{block.length};
                if (next < d.next || next >= std::min(limit,service_limit) || next - pc > 15 * length ||
                    find_block(next)) break;
                at = next;
                extend();
                if (block.length == length) break;
                // The head of a call loop needs its own block. Both ways into
                // it, from before the loop and from the latch, lead through a
                // trace that would take it along.
                if (!block.ordered && jit::analyze_calls(memory,std::span(decoded).first(block.length).subspan(length))) {
                    block.length = static_cast<unsigned>(length);
                    break;
                }
                exits += side;
            }
            if (!valid(block,pc)) return std::nullopt;
            instructions = std::span(decoded.data(),block.length);
            at = instructions.back().next;
        }
        block.budget_prefix |= block.length == remaining && !jit::ends_block(instructions.back(),private_rx);
        auto& words = lowered;
        jit::lower_into(instructions,words,linked,block.ordered,block.guest_allocation,linked ? alias : jit::Guard::Off);
        if (!fast.empty()) {
            if (!valid(block,pc)) return std::nullopt;
            while (words.size() % 4) words.push_back(0xd503201f);
            block.fast_offset = static_cast<unsigned>(words.size()*sizeof(words[0]));
            words.insert(words.end(),fast.begin(),fast.end());
        }
        // Do not store what short_loops led to. Loops can be long in another run.
        if (image && (block.ordered || (persistent && special)) && !block.budget_prefix && !block.fast_offset && !block.last &&
            at>pc && at-pc<=source.size()) {
            memory.fetch(pc,source.data(),at-pc);
            if (!valid(block,pc)) return std::nullopt;
            const auto bytes = std::span<const std::uint8_t>(source.data(),at-pc);
            if (persistent && persistent->remember(pc,block.length,bytes,words,block.ordered))
                ++counters.persistent_stores;
            if (block.ordered) group->code.remember(pc,block.length,bytes,words);
        }
        if (page_store && block.guest_allocation && linked && private_rx && !block.last && !block.budget_prefix) {
            const auto base = pc & ~(page_size-1);
            const auto known = named_pages.find(base);
            if (known != named_pages.end() && known->second.generation == block.generation) {
                page_store->remember({known->second.name,static_cast<std::uint32_t>(pc-base),block.length,block.ordered,
                    {block.source.begin(),block.source.end()},
                    [code = std::vector<Decoded>(instructions.begin(),instructions.end()),ordered = block.ordered,alias]() mutable {
                        return lower_for_pages(code,ordered,alias);
                    }});
                ++counters.persistent_stores;
            }
        }
        ++counters.translations;
        if (block.guest_allocation) ++counters.guest_jit_blocks;
        if (profile) counters.guest_code_bytes += at-pc;
        return Translation{block,std::as_bytes(std::span(words))};
    }

    // Most blocks with a refused access do not run again. Without this the
    // store would have them as they were, for the same fault in each run.
    void store_refused(Va service_limit) {
        const auto start = profile ? Profiler::now() : 0;
        for (const auto pc : std::exchange(refused,{})) {
            if (find_block(pc)) continue;
            try {
                translate(pc,decoded.size(),service_limit,false);
            } catch (const std::runtime_error&) {} // not an error of the code that runs now
        }
        if (profile) counters.decode_lower_ns += Profiler::now() - start;
    }

    Va instructions_left() const { return chain.budget >> jit::regs::budget_shift; }
    Va blocks_entered() const { return chain.budget & jit::regs::max_chain_blocks; }

    // What kept the native chain from the target. A single step has no hops
    // left, see dispatch().
    std::uint64_t& exit_reason(const Cpu& cpu) {
        const auto pc = cpu.rip;
        if (frame.failed || chain.guard_fault || (cpu.rflags & 0x100)) return counters.exit_trap_or_fault;
        if (chain.hop_limit == 1) return counters.exit_hops;
        if (yield_service || pc >= direct_limit) return counters.exit_service;
        if (!instructions_left()) return counters.exit_budget;
        const auto* found = find_block(pc);
        if (!found) return counters.exit_untranslated;
        const auto& target = *found;
        if (!target.generation) return counters.exit_stale_rev; // see disconnect()
        if (target.shared) return target.last ? counters.exit_straddling : counters.exit_guest_code;
        // lower_loop can produce just an AAPCS64 entry. Only indexed and
        // call loops also have a fast_offset. None has a native chain target.
        if (target.entry) return counters.exit_loop;
        if (target.budget_prefix || target.length > instructions_left()) return counters.exit_budget;
        if (!target.target && target.code && !target.image_rx() && !target.direct_index)
            return counters.exit_unlinked; // exhausted the guard indices
        if (target.direct_index && blocks_entered() >= chain.hop_limit) return counters.exit_hops;
        if (!target.target || (target.direct_index &&
            direct_revisions[target.direct_index] != chain.rev->load(std::memory_order_acquire)))
            return counters.exit_stale_rev;
        const auto set = jit::link_index(pc);
        const auto key = link_key(pc,target);
        // A self loop can exhaust the hop allowance even when its entry
        // skips the guard. A matching key alone says nothing about revisions.
        for (std::size_t way = 0; way < link_ways; ++way)
            if (link_way(set,way).key == key)
                return blocks_entered() >= chain.hop_limit ? counters.exit_hops : counters.exit_unlinked;
        return link_way(set,0).entry ? counters.exit_slot_conflict : counters.exit_unlinked;
    }

    // What the engines of one Memory share: lowered code, and the translators
    // of threads that have ended. Those keep their blocks, links and arenas
    // for the next thread, and neither thread waits while they are torn down
    // or built. The last engine of a Memory takes them along.
    class Group {
        static constexpr std::size_t max_idle = 32, max_idle_bytes = 64*1024*1024;
        std::mutex mutex_;
        std::vector<std::unique_ptr<Translator>> idle_;
        std::size_t idle_bytes_{};

    public:
        SharedCode code;

        Group() { idle_.reserve(max_idle); }
        static std::shared_ptr<Group> of(const Memory& memory) {
            static std::mutex mutex;
            static std::unordered_map<const Memory*,std::weak_ptr<Group>> groups;
            std::lock_guard lock(mutex);
            std::erase_if(groups,[](const auto& item) { return item.second.expired(); });
            auto& known = groups[&memory];
            auto group = known.lock();
            if (!group) known = group = std::make_shared<Group>();
            return group;
        }
        void park(std::unique_ptr<Translator> done) {
            std::lock_guard lock(mutex_);
            const auto bytes = done->used();
            if (idle_.size() == max_idle || idle_bytes_ + bytes > max_idle_bytes) return;
            idle_bytes_ += bytes;
            idle_.push_back(std::move(done));
        }
        std::unique_ptr<Translator> take() {
            std::lock_guard lock(mutex_);
            if (idle_.empty()) return {};
            auto idle = std::move(idle_.back());
            idle_.pop_back();
            idle_bytes_ -= idle->used();
            return idle;
        }
        bool drop_idle() {
            std::vector<std::unique_ptr<Translator>> dropped; // after the lock
            std::lock_guard lock(mutex_);
            dropped.swap(idle_);
            idle_.reserve(max_idle);
            idle_bytes_ = 0;
            return !dropped.empty();
        }
    };
    std::shared_ptr<Group> group; // not while idle

    std::size_t used() const {
        std::size_t bytes = 0;
        for (const auto& slab : slabs) bytes += slab.code->used();
        return bytes;
    }

public:
    static std::unique_ptr<Translator> take(Memory& memory) {
        auto group = Group::of(memory);
        auto translator = group->take();
        if (translator) {
            JitArena::adopt();
            translator->counters = {};
        } else translator = std::make_unique<Translator>(memory);
        translator->group = std::move(group);
        return translator;
    }

    // At the end of a thread. Nothing that belongs to it stays behind.
    static void leave(std::unique_ptr<Translator> done) {
        if (std::exchange(done->persistent,nullptr)) attached_translators.fetch_sub(1,std::memory_order_relaxed);
        done->page_store = nullptr;
        done->early.reset();
        done->refused.clear();
        done->named_pages.clear();
        done->service = nullptr;
        done->service_error = done->failure = nullptr;
        const auto group = std::move(done->group);
        group->park(std::move(done));
    }

    Counters counters;

    explicit Translator(Memory& memory) : memory(memory) {
        for (std::size_t way = 0; way < link_ways; ++way) link_way(0,way) = {};
        chain.table = fast_links.get();
        chain.rev = &revision;
        chain.read_tlb = read_tlb.data();
        chain.write_tlb = write_tlb.data();
        chain.slow_load = profile ? counted_slow_load : jit::slow_load_fill;
        chain.slow_store = profile ? counted_slow_store : jit::slow_store_fill;
        if (!profile) return;
        frame.vector_io = counted_vector_io;
        frame.fp_status = counted_commit_fp;
        frame.flags = counted_flags;
    }

    void attach(jit::CodeCache& store) {
        if (!persistent) eager = attached_translators.fetch_add(1,std::memory_order_relaxed) == 0;
        persistent = &store;
    }
    void attach(PageCodeCache& store) {
        attach(static_cast<jit::CodeCache&>(store));
        page_store = &store;
        const auto blocks = std::min(store.expected(),preload_places/2);
        if (eager && !block_count && blocks > preload_blocks) expect(blocks);
    }

    void bind_services(Service handler) {
        service = std::move(handler);
        chain.service_ctx = this;
    }

    bool run(Cpu& cpu, Va remaining, Va service_limit) {
        if (profile) probe = {&counters,plain_flags};
        early.reset();
        // A caller without a limit runs one block and never links.
        if (service_limit && service_limit != direct_limit) limit_direct_targets(service_limit);
        sweep_images();
        if (service_limit && !refused.empty()) store_refused(service_limit);
        const auto pc = cpu.rip;
        auto& link=dispatch_link(pc);
        auto* target = link.pc == pc ? link.target : nullptr;
        if (!target) {
            target = find_block(pc);
            if (target) link = {pc,target};
        }
        const auto drop_stale = [&] {
            if (!target || current(*target,pc)) return;
            retire(pc);
            ++counters.invalidations;
            target = nullptr;
        };
        const bool known = target;
        drop_stale();
        const bool search = !target && pc < service_limit && remaining > 1;
        if (search) {
            if (!known && eager && !preload_full && slabs.size() <= preload_slabs) target = preload(pc,remaining);
            if (!target) target = restore(pc,remaining);
            if (!target && page_store) target = restore_pages(pc,remaining);
            drop_stale();
            if (target) link = {pc,target};
        }
        if (target && target->length <= remaining && (!target->budget_prefix || target->length == remaining)) {
            if (!search) ++counters.cache_hits;
            update_fast_link(pc,*target);
            return dispatch(cpu,remaining,*target,service_limit);
        }
        // V8 can finish writing neighboring code on this page as we
        // decode. A stale snapshot neither retires a guest instruction
        // nor implies that lowering is unavailable. Check it again before
        // publication. The block keeps the revision from that check, so a
        // later writer invalidates it like any other.
        std::optional<Translation> result;
        for (unsigned attempt=0;;++attempt) {
            const auto start = profile ? Profiler::now() : 0;
            result = translate(pc,attempt < 8 ? remaining : 1,service_limit,!search);
            if (profile) counters.decode_lower_ns += Profiler::now() - start;
            if (result && !result->block.length) return false;
            if (result && current(result->block,pc)) break;
            ++counters.translation_retries;
            // Bound host work under continuous code churn. A real
            // single-step fallback here is still counted by Engine.
            if (attempt==63) return false;
            if (attempt>=3) std::this_thread::yield();
        }
        // Single stepping should reuse its own prefixes without
        // replacing a longer cached block at the same guest PC.
        auto& block = publish(pc,std::move(result->block),result->words);
        if (&block != &uncached) link = {pc,&block};
        return dispatch(cpu,remaining,block,service_limit);
    }

private:
    static Va dispatch_service(void* context, Cpu* cpu, Va pc) noexcept {
        auto& self = *static_cast<Translator*>(context);
        auto& chain = self.chain;
        if (self.frame.failed || chain.guard_fault ||
            ((self.bounds.hops_set || !self.frame.flat_base || chain.guest) &&
             self.blocks_entered() >= chain.hop_limit)) return 0;
        // A service may touch arbitrary guest memory. Drop any retained
        // operand lock and retire all TLB pointers protected by that lock.
        if (self.frame.batch->held()) {
            self.frame.batch->release();
            chain.tlb_tag_hi = self.next_tlb_tag_hi();
        }
        try {
            if (self.service(*cpu,pc) &&
                self.image_revision == self.images.load(std::memory_order_acquire) &&
                self.image_ordered == self.memory.ordered()) return 1;
        } catch (...) {
            self.service_error = std::current_exception();
        }
        // Even a completed call can require a poll or an image sweep.
        // Do not let dispatch() reenter the chain on its return PC.
        self.yield_service = true;
        return 0;
    }

    void run_native_chain(Cpu& cpu, const Block& first) {
        const auto& stubs=jit::chain_stubs();
        if (bounds.hops_set || !frame.flat_base) {
            // All native guards in a chain read the same counter. Only a
            // mixed chain needs the broad one. Sample it before checking
            // that the image sweep still covers every image target.
            if (image_only()) {
                chain.rev = &images;
                direct_revisions[image_slot] = image_ordered == memory.ordered() ? image_revision : 0;
            } else {
                chain.rev = &revision;
                const auto stamp = revision.load(std::memory_order_acquire);
                direct_revisions[image_slot] = image_revision == images.load(std::memory_order_acquire) &&
                    image_ordered == memory.ordered() ? stamp : 0;
            }
        }
        chain.direct_revisions = direct_revisions.data();
        chain.guest_insns = 0;
        // C++ has just validated this block, so it needs no guard.
        chain.first_entry = first.code + jit::guard_words;
        chain.first_guest = first.guest_allocation;
        if (frame.failed) frame.failed = 0;
        const auto insns_before = instructions_left(), blocks_before = blocks_entered();
        frame.load = stubs.fast_load;
        frame.store = stubs.fast_store;
        chain.guard_fault = chain.withheld = 0;
        stubs.chain_runner(&cpu, &native);
        chain.budget += chain.withheld << jit::regs::budget_shift;
        const bool lock_was_released = frame.load != stubs.fast_load;
        frame.reset_fast_io();
        if (lock_was_released) chain.tlb_tag_hi = next_tlb_tag_hi();
        const auto insns = insns_before - instructions_left(), blocks = blocks_entered() - blocks_before;
        counters.jit_blocks += blocks;
        counters.jit_instructions += insns;
        counters.guest_jit_instructions += chain.guest_insns;
        counters.cache_hits += blocks - 1;
        counters.native_links += blocks - 1;
        if (profile) ++exit_reason(cpu);
        if (chain.guard_fault) { // `first` may be gone from here on
            unguarded.insert(chain.guard_fault);
            if (persistent) refused.push_back(chain.guard_fault);
            if (find_block(chain.guard_fault)) retire(chain.guard_fault);
            apply_patches();
        }
        if (service_error) throw ServiceFailure{std::exchange(service_error,{})};
        if (failure) {
            frame.failed = 0;
            std::rethrow_exception(std::exchange(failure, {}));
        }
        if (!insns || insns > insns_before)
            throw std::logic_error("invalid JIT progress");
    }

    // Each run of a special loop costs a way out of the native chain and back
    // into it. That pays off for a long one only. After enough short runs in a
    // row translate it again as linked code, which has a native branch back to
    // its start and which other blocks enter directly.
    static constexpr Va short_run = 256; // instructions
    static constexpr unsigned short_run_limit = 16;
    void leave_special_loop(Va pc, Block& loop, Va instructions) {
        if (instructions >= short_run) loop.short_runs = 0;
        else if (++loop.short_runs == short_run_limit) {
            short_loops.insert(pc);
            retire(pc);
            apply_patches();
        }
    }

    bool dispatch(Cpu& cpu, Va remaining, const Block& first, Va service_limit) {
        // No generated code may run with a branch to a retired block. An
        // exception since the last call can have left such a patch.
        apply_patches();
        seal();
        Memory::Batch access(memory);
        frame.batch = &access;
        struct Reset {
            jit::Frame& frame;
            ~Reset() {
                frame.reset_fast_io();
                frame.batch = nullptr;
            }
        } reset{frame};

        // Bound time under the VM lock so concurrent guests can make
        // progress even through a chain of permanently hot branches. With
        // flat memory the chain normally runs without the lock, and any
        // checked access that took it releases it before the next hop.
        // The first block fits `remaining`, but not always a measurement's
        // smaller limit. The native chain needs room for all of it.
        const bool flat = frame.flat_base != nullptr;
        const auto limit = std::max<Va>(first.length, std::min<Va>(remaining, flat ? bounds.instructions : 256));
        // Blocks do not test TF. Only POPF sets it in generated code, and that
        // returns to the dispatcher.
        const bool single = !service_limit || (cpu.rflags & 0x100);
        yield_service = false;
        chain.direct_limit = service_limit;
        chain.service_dispatch = !single && service ? dispatch_service : nullptr;
        const auto grant = [&](Va instructions, Va blocks) {
            chain.budget = (instructions << jit::regs::budget_shift) | blocks;
        };
        chain.hop_limit = single ? 1 : flat ? bounds.hops : 32;
        chain.tlb_tag_hi = next_tlb_tag_hi();

        if (first.code) {
            grant(single ? first.length : limit, 0);
            run_native_chain(cpu, first);
        } else {
            const auto used = execute(cpu, remaining, first);
            if (used >= limit) return true;
            grant(limit - used, 1);
        }

        while (!yield_service && instructions_left() && cpu.rip < service_limit && !(cpu.rflags & 0x100)) {
            // An explicit hop limit is for each native chain. With flat memory
            // the instructions alone bound the time in here, so go on with new
            // hops instead of through all callers.
            if (blocks_entered() >= chain.hop_limit) {
                if (single || !flat) break;
                grant(instructions_left(),0);
            }
            if (flat && access.held()) {
                access.release();
                chain.tlb_tag_hi = next_tlb_tag_hi();
            }
            const auto pc = cpu.rip;
            auto& link = dispatch_link(pc);
            Block* next = link.pc == pc ? link.target : nullptr;
            if (!next) {
                next = find_block(pc);
                if (!next) break;
                link = {pc, next};
            }
            if (next->length > instructions_left()) break;
            if (!next->target) {
                // A register loop or a special one has its own calling
                // convention but can share this grant. Unlike linked entries
                // it is not swept, so require its own image stamp and access
                // mode to match.
                if (!next->entry || next->budget_prefix || !next->image_rx() ||
                    next->revision != images.load(std::memory_order_acquire) || next->ordered != memory.ordered())
                    break;
                // A special loop takes the VM lock to pin what it accesses.
                if (access.held()) {
                    access.release();
                    chain.tlb_tag_hi = next_tlb_tag_hi();
                }
                ++counters.cache_hits;
                const auto used = execute(cpu,instructions_left(),*next);
                grant(instructions_left()-used,blocks_entered()+1);
                if (next->fast_offset) leave_special_loop(pc,*next,used);
                continue;
            }
            const bool stale = next->direct_index > image_slot
                ? direct_revisions[next->direct_index] != revision.load(std::memory_order_acquire)
                : image_revision != images.load(std::memory_order_acquire) ||
                      image_ordered != memory.ordered();
            if (stale) break;
            if (chain.hop_limit > 1) update_fast_link(pc, *next); // or none could use it
            ++counters.cache_hits;
            run_native_chain(cpu, *next);
        }
        return true;
    }

    Va execute(Cpu& cpu,Va remaining,const Block& block) {
        // Region polling also bounds time to observe code invalidation by
        // another thread. Never round a partial instruction budget up.
        frame.failed = 0;
        frame.call_slot = nullptr;
        frame.read_window = nullptr;
        std::fill_n(frame.vector_scratch,sizeof(frame.vector_scratch),0);
        frame.budget = std::min<Va>(4096,remaining / block.length);
        Va executed{};
        if (block.call_cost && remaining >= block.call_cost) {
            auto slot = memory.try_call_slot(cpu.gpr[Rsp]-8,cpu.rip,block.generation);
            if (slot.ptr) {
                frame.call_slot = slot.ptr;
                frame.budget = std::min<Va>(4096,remaining / block.call_cost);
                const auto ptr = std::bit_cast<std::uintptr_t>(block.entry) + block.fast_offset;
                executed = std::bit_cast<jit::Entry>(ptr)(&cpu,&frame);
                ++counters.call_regions;
            } else {
                ++counters.call_misses;
                executed = block.entry(&cpu,&frame);
            }
        } else if (block.fast_offset && !block.call_cost) {
            const auto ptr = std::bit_cast<std::uintptr_t>(block.entry) + block.fast_offset;
            const auto fast = std::bit_cast<jit::Entry>(ptr);
            // Fast FP loops require round-to-nearest and masked precision.
            // Other exceptions and NaN results request a precise restart.
            if (!block.read.floating || (cpu.mxcsr & 0x7000) == 0x1000) {
                if (block.read.bytes) {
                    const auto base = cpu.gpr[block.read.base] + block.read.displacement;
                    auto window = memory.try_read_window(base,block.read.bytes);
                    if (!window.bytes.empty()) {
                        frame.read_window = window.bytes.data();
                        executed = fast(&cpu,&frame);
                        frame.read_window = nullptr;
                    }
                } else executed = fast(&cpu,&frame);
            }
            if (block.read.bytes) ++(executed ? counters.indexed_blocks : counters.indexed_misses);
            if (block.read.floating) ++(executed ? counters.fp_loops : counters.fp_misses);
            // Release the read pin before accessing memory via the normal
            // JIT. Only instructions it actually retires are counted.
            if (!executed) executed = block.entry(&cpu,&frame);
        } else executed = block.entry(&cpu,&frame);
        ++counters.jit_blocks;
        counters.jit_instructions += executed;
        if (block.guest_allocation) counters.guest_jit_instructions += executed;
        if (failure) std::rethrow_exception(std::exchange(failure,{}));
        if (!executed || executed > remaining) throw std::logic_error("invalid JIT progress");
        return executed;
    }
};

Engine::Engine(Memory& memory, Mode mode)
    : memory_(memory), jit_(mode == Mode::Jit ? Translator::take(memory) : nullptr),
      counters_(jit_ ? jit_->counters : interpreter_) {}
Engine::~Engine() {
    if (jit_) Translator::leave(std::move(jit_));
}

void Engine::attach(jit::CodeCache& cache) {
    if (!jit_) throw std::logic_error("a persistent code cache requires the JIT");
    jit_->attach(cache);
}

void Engine::attach(PageCodeCache& cache) {
    if (!jit_) throw std::logic_error("a persistent code cache requires the JIT");
    jit_->attach(cache);
}

void Engine::bind_services(Service service) {
    if (jit_) jit_->bind_services(std::move(service));
}

void Engine::step(Cpu& cpu, Va remaining, Va service_limit) try {
    if (!remaining) throw std::runtime_error("guest instruction limit reached");
    if (jit_ && jit_->run(cpu, remaining,service_limit)) return;
    auto d = decode(memory_, cpu.rip);
    interpret(cpu, memory_, d);
    ++counters_.interpreted;
    if (jit_) ++counters_.fallback;
} catch (const MemoryFault& fault) {
    // The VM identifies the first inaccessible byte of the actual
    // access, including split or masked operands. In the noncanonical
    // hole this is an address-generation fault, not a page fault.
    if (!canonical_address(fault.address))
        throw CpuFault(0xc0000005,cpu.rip,"x64 #GP noncanonical address");
    throw;
}

} // namespace transmute::win64
