#include "win64/engine.hpp"

#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/a64.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/cache.hpp"
#include "win64/jit/chain.hpp"
#include "win64/jit/loop.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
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
// Unguarded image loops may enter one block per guest instruction.
// The dispatcher polls for attention and stop between bounded grants.
// A dispatch always runs its first block, even with a zero limit.
const Va chain_flat_limit = [] {
    const char* v = std::getenv("TRANSMUTE_CHAIN_LIMIT");
    return v ? std::min(static_cast<Va>(std::strtoull(v, nullptr, 0)), jit::regs::max_chain_blocks)
             : jit::regs::default_chain_limit;
}();
// Only guards count hops, so setting this gives every block one.
const bool chain_hops_set = std::getenv("TRANSMUTE_CHAIN_HOPS") != nullptr;
const Va chain_flat_hops = [] {
    const char* v = std::getenv("TRANSMUTE_CHAIN_HOPS");
    return v ? std::clamp<Va>(std::strtoull(v, nullptr, 0),1,jit::regs::max_chain_blocks) : Va{16384};
}();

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

// Nodes of a hash map from chunks that live as long as the map. Restoring an
// image then does not take a heap allocation for each of its blocks.
class NodePool {
    static constexpr std::size_t chunk = 256;
    struct Node { Node* next; };
    std::vector<std::unique_ptr<std::byte[]>> chunks_;
    Node* free_{};

public:
    void* take(std::size_t size) {
        if (!free_) {
            auto* at = chunks_.emplace_back(std::make_unique_for_overwrite<std::byte[]>(chunk*size)).get();
            for (std::size_t i = chunk; i; --i) give(at+(i-1)*size);
        }
        return std::exchange(free_,free_->next);
    }
    void give(void* node) { free_ = ::new(node) Node{free_}; }
};
template<class T> struct NodeAllocator {
    using value_type = T;
    static constexpr bool pooled = sizeof(T) > 2*sizeof(void*); // and not an array of buckets
    static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    NodePool* pool;
    explicit NodeAllocator(NodePool& nodes) : pool(&nodes) {}
    template<class U> NodeAllocator(const NodeAllocator<U>& other) : pool(other.pool) {}
    T* allocate(std::size_t count) {
        return static_cast<T*>(pooled && count == 1 ? pool->take(sizeof(T)) : ::operator new(count*sizeof(T)));
    }
    void deallocate(T* at, std::size_t count) {
        if (pooled && count == 1) pool->give(at);
        else ::operator delete(at);
    }
    template<class U> bool operator==(const NodeAllocator<U>& other) const { return pool == other.pool; }
};
template<class T> using PcMap = std::unordered_map<Va,T,std::hash<Va>,std::equal_to<Va>,
                                                   NodeAllocator<std::pair<const Va,T>>>;

// Image code that the engines of one Memory have lowered for ordered
// accesses, which is the mode of a process with threads. Each thread has its
// own arena and links, but many run the same library code. A record neither
// changes nor leaves while an engine holds the store. As with the cache on
// disk, compare its guest bytes before using it.
class SharedCode {
    static constexpr std::size_t max_bytes = 16*1024*1024;
    mutable std::shared_mutex mutex_;
    std::unordered_map<Va,jit::CachedBlock> blocks_;
    std::atomic<std::size_t> bytes_{};

public:
    static std::shared_ptr<SharedCode> of(const Memory& memory) {
        static std::mutex mutex;
        static std::unordered_map<const Memory*,std::weak_ptr<SharedCode>> stores;
        std::lock_guard lock(mutex);
        std::erase_if(stores,[](const auto& item) { return item.second.expired(); });
        auto& known = stores[&memory];
        auto store = known.lock();
        if (!store) known = store = std::make_shared<SharedCode>();
        return store;
    }
    jit::CachedBlockView lookup(Va pc) const {
        if (!bytes_.load(std::memory_order_relaxed)) return {};
        std::shared_lock lock(mutex_);
        const auto found = blocks_.find(pc);
        return found == blocks_.end() ? jit::CachedBlockView{} : jit::CachedBlockView::of(found->second);
    }
    void remember(Va pc, unsigned length, std::span<const std::uint8_t> source, std::span<const std::uint32_t> words) {
        const auto size = sizeof(jit::CachedBlock) + source.size() + words.size_bytes();
        if (bytes_.load(std::memory_order_relaxed) + size > max_bytes) return;
        jit::CachedBlock block{length,{source.begin(),source.end()},{words.begin(),words.end()}};
        std::lock_guard lock(mutex_);
        if (blocks_.try_emplace(pc,std::move(block)).second) bytes_.fetch_add(size,std::memory_order_relaxed);
    }
};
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
        jit::LoopRead read{};
        bool budget_prefix{}, guest_allocation{}, shared{}, image_tail{};
        bool ordered{}; // emitted for Memory::ordered() direct accesses
        std::uint8_t slab{};
        std::uint16_t direct_index{}; // into direct_revisions, zero if `target` is not the guard
        GuestPage* page{};            // owns direct_index, if set
        std::span<Exit> exits;        // in the slab
        Exit* callers{};              // direct exits of cached blocks to this one, linked or not
        // The x64 bytes of private guest-generated code, see unchanged().
        std::vector<std::uint8_t> source;

        // A straddling instruction can depend on a non-image tail page.
        bool image_rx() const {
            return !guest_allocation && (!last || image_tail) && (rights & (Execute|Write|Guard)) == Execute;
        }
    };

    Memory& memory;
    Counters& counters;
    const std::atomic<Va>& revision{memory.code_revision()};
    const std::atomic<Va>& images{*memory.image_revision()};
    // Each translator starts empty. Short-lived workers use a small
    // slice of the process mapping, while hot threads keep more code.
    // Grow on demand up to 96 MiB. Untouched pages remain uncommitted.
    static constexpr unsigned slab_bytes=8*1024*1024, max_slabs=12, preload_slabs=8;
    struct Slab {
        std::unique_ptr<JitArena> code;
        std::vector<Va> sites;
        // Exits of its blocks. They stay until the slab is recycled.
        std::vector<std::unique_ptr<Exit[]>> exits;
        std::span<Exit> spare;

        void reserve_exits(std::size_t count) {
            if (spare.size() >= count) return;
            const auto size = std::max<std::size_t>(count,256);
            spare = {exits.emplace_back(std::make_unique<Exit[]>(size)).get(),size};
        }
        std::span<Exit> take_exits(std::size_t count) {
            reserve_exits(count);
            const auto taken = spare.first(count);
            spare = spare.subspan(count);
            return taken;
        }
    };
    std::vector<Slab> slabs;
    unsigned current_slab{};
    NodePool block_nodes, waiting_nodes; // before the maps that use them
    PcMap<Block> cache{NodeAllocator<std::pair<const Va,Block>>(block_nodes)};
    // References into the node-based cache survive rehash. Each exact PC
    // has just one possible slot and erasure always clears it first.
    struct Link { Va pc{}; Block* target{}; };
    // Keep the smaller dispatcher cache independent of the native
    // indirect-branch table.
    std::array<Link, 8192> links{};
    Link& dispatch_link(Va pc) { return links[jit::link_index(pc) & (links.size()-1)]; }
    // Ten ways of fast_sets each, see spill_ways. Most threads use little of
    // it, so let the kernel zero its pages on demand. A zero key only
    // matches PC zero, and so only set zero needs an explicit empty_link.
    static constexpr std::size_t link_ways = 2 + jit::spill_ways;
    struct Free { void operator()(void* at) const { std::free(at); } };
    std::unique_ptr<jit::FastLink[],Free> fast_links{
        static_cast<jit::FastLink*>(std::calloc(link_ways * jit::fast_sets,sizeof(jit::FastLink)))};
    jit::FastLink& link_way(std::size_t set, std::size_t way) {
        return fast_links[way < 2 ? set + way * jit::fast_sets
                                  : jit::fast_table_size + set * jit::spill_ways + way - 2];
    }
    // Direct exits of cached blocks to PCs without a block, by that PC.
    // Those to a block are in its list of callers.
    PcMap<Exit*> waiting{NodeAllocator<std::pair<const Va,Exit*>>(waiting_nodes)};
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
    Service service;
    std::exception_ptr service_error;
    bool yield_service{};
    // All linkable RX image blocks have been validated for this state.
    Va image_revision{};
    bool image_ordered{};
    // PCs of blocks with an access that the guarded alias refused.
    std::unordered_set<Va> unguarded;
    bool guard_proven{};
    jit::CodeCache* persistent{};
    std::shared_ptr<SharedCode> shared{SharedCode::of(memory)};
    bool eager{}, preload_full{};
    std::vector<std::uint32_t> lowered; // the words of translate()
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

    // All links lead to blocks in the cache.
    void clear_fast_links() {
        for (const auto& [pc,b] : cache)
            for (std::size_t way = 0; way < link_ways; ++way) link_way(jit::link_index(pc),way) = {};
    }

    // Blocks may only enter each other without a test if the code cannot
    // change while they run. This thread cannot write to such a page, and
    // C++ sees what a service call did to it, see sweep_images().
    bool needs_guard(const Block& b) const {
        return chain_hops_set || !frame.flat_base || !b.image_rx();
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
            if (!cache.empty()) {
                counters.invalidations += cache.size();
                links.fill({});
                clear_fast_links();
                chain.returns.fill({});
                waiting.clear();
                guest_pages.clear();
                active_pages.clear();
                patches.clear();
                cache.clear();
                direct_revisions.resize(image_slot+1);
                free_direct.clear();
                slabs.clear();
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
        for (auto& [pc,b] : cache) {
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
        b.source.clear(); // not even if the old bytes come back
        for (auto* exit = b.callers; exit; exit = exit->next) if (exit->linked) unlink_exit(*exit);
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

    static std::uint32_t word_at(std::span<const std::byte> bytes, std::size_t offset) {
        std::uint32_t word;
        std::memcpy(&word,bytes.data()+offset,sizeof word);
        return word;
    }

    // Queue the branch from an exit to its target, if both blocks may link.
    // They count toward the same totals and order their accesses alike. Until
    // the source is in the arena, `original` has its lowered words.
    void link_exit(Exit& exit, const Block& target, std::span<const std::byte> original = {}) {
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
            return site == exit.site ? exit.original : original.empty() ? *site : word_at(original,offset);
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
    static void move_exits(Exit*& to, Exit*& list) {
        to = std::exchange(list,nullptr);
        if (to) to->from = &to;
    }

    // Queue links to translated successors and predecessors. The caller
    // applies all pending patches once the entire batch is connected.
    void connect_inbound(Va pc, Block& b) {
        const auto found = waiting.find(pc);
        if (found == waiting.end()) return;
        move_exits(b.callers,found->second);
        waiting.erase(found);
        for (auto* exit = b.callers; exit; exit = exit->next) link_exit(*exit,b);
    }

    void connect(Block& b, std::span<const std::byte> original) {
        for (auto& exit : b.exits) {
            exit.source = &b;
            if (const auto target = cache.find(exit.target); target != cache.end()) {
                insert_exit(target->second.callers,exit);
                link_exit(exit,target->second,original);
            } else insert_exit(waiting[exit.target],exit);
        }
    }

    // The only way out of the cache. Restores every branch into the block, so
    // that its predecessors return to the dispatcher until connect() finds a
    // new translation. A recycled slab loses all its blocks and needs no
    // patches of its own. The caller applies the patches.
    void retire(PcMap<Block>::iterator it, bool recycled = false) {
        const auto pc = it->first;
        auto& b = it->second;
        for (auto* exit = b.callers; exit; exit = exit->next) {
            if (!exit->linked) continue;
            if (recycled && exit->source->slab == b.slab) exit->linked = false;
            else unlink_exit(*exit);
        }
        if (b.callers) move_exits(waiting[pc],b.callers);
        for (auto& exit : b.exits) {
            remove_exit(exit);
            if (const auto found = waiting.find(exit.target); found != waiting.end() && !found->second)
                waiting.erase(found);
        }
        if (b.page) leave_page(b);
        else free_direct_index(b.direct_index);
        auto& link = dispatch_link(pc);
        if (link.pc == pc) link = {};
        clear_fast_link(pc,b);
        // Nobody unlinks this block's exits from now on, and a CALL here may
        // have left the address of one for its RET.
        chain.returns.fill({});
        cache.erase(it);
    }

    void limit_direct_targets(Va limit) {
        direct_limit = limit;
        if (cache.empty()) return;
        clear_fast_links();
        for (auto& [pc,b] : cache) {
            update_fast_link(pc,b);
            for (auto* exit = b.callers; exit; exit = exit->next) {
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
        if (slabs.size()<max_slabs) {
            try {
                slabs.push_back({std::make_unique<JitArena>(slab_bytes),{},{},{}});
                current_slab=static_cast<unsigned>(slabs.size()-1);
                return true;
            } catch (const JitArena::Exhausted&) {
                if (slabs.empty()) throw;
                // Another worker needs the mapping.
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
            auto it=cache.find(pc);
            if (it!=cache.end() && it->second.slab==current_slab) retire(it,true);
        }
        apply_patches();
        old.sites.clear();
        old.code->reset();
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

        void append_faults(std::vector<host::GuardFaultSite>& sites) const {
            for (std::size_t i = 0; i < faults.size(); i += 4) {
                const auto w = word_at(faults,i);
                sites.push_back({w >> 16 << 2,(w & 0xffff) << 2});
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
        block.exits = slab.take_exits(code.exits.size()/16);
        for (std::size_t i = 0; i < block.exits.size(); ++i) {
            std::uint32_t w[4];
            std::memcpy(w,code.exits.data()+i*sizeof w,sizeof w);
            static_cast<jit::DirectExit&>(block.exits[i]) =
                {w[0] | (Va{w[1]} << 32),w[2] & ~3u,w[3],(w[2] & 1) != 0,(w[2] & 2) != 0};
        }
    }

    // Put a translation into the arena and the cache and link it, in one
    // write window. A budget prefix leaves a longer block in place. It is
    // then valid until the next call.
    Block& publish(Va pc, Block&& fresh, std::span<const std::byte> words) {
        const auto start = profile ? Profiler::now() : 0;
        const Code code(words);
        if (!fresh.budget_prefix) {
            if (const auto old = cache.find(pc); old != cache.end()) retire(old);
        }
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
            const auto [it,inserted] = cache.try_emplace(pc,std::move(fresh));
            if (inserted) block = &it->second;
            else uncached = std::move(fresh);
            prepare_entry(pc,*block,slab,code,item.entry);
            if (inserted) {
                update_fast_link(pc,*block);
                connect_inbound(pc,*block);
                connect(*block,code.body);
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

    // Stored image blocks that are still what the guest has in memory.
    struct Pending {
        Va pc, generation;
        unsigned length, rights;
        bool from_disk;
        Code code;
        Block* cached{};
    };
    std::vector<Pending> pending;
    std::vector<JitArena::Publication> batch;
    std::vector<host::GuardFaultSite> redirects;

    bool queue_stored(PageCopy& copy, Va at, const jit::CachedBlockView& hit, Va remaining) {
        if (!hit.length || hit.length > remaining || at >= direct_limit || hit.words.size() > slab_bytes ||
            hit.source.size() > page_size - at % page_size || cache.contains(at) ||
            !Code::matches(hit.words,image_ordered ? jit::Guard::Off : guard(at))) return false;
        const auto base = at & ~(page_size - 1);
        if (base != copy.base && copy.read(memory,base) &&
            (copy.page.origin != MappingOrigin::Internal || (copy.rights & Write))) copy.page.generation = 0;
        if (!copy.page.generation || !copy.holds(at,hit.source)) return false;
        if (profile) counters.guest_code_bytes += hit.source.size();
        pending.push_back({at,copy.page.generation,hit.length,copy.rights,hit.from_disk,Code(hit.words)});
        return true;
    }

    // Returns the block at pc, if it is one of them.
    Block* publish_pending(Va pc) {
        const auto start = profile ? Profiler::now() : 0;
        Block* first = nullptr;
        auto& slab = slabs[current_slab];
        const auto reserve = [](auto& table, std::size_t extra) {
            const auto need = table.size() + extra;
            if (need > table.bucket_count()) table.reserve(std::max(need,2*table.size()));
        };
        std::size_t exits = 0, faults = 0;
        for (const auto& item : pending) {
            exits += item.code.exits.size()/16;
            faults += item.code.faults.size()/4;
        }
        reserve(cache,pending.size());
        slab.reserve_exits(exits);
        patches.reserve(exits + (chain_hops_set || !frame.flat_base ? pending.size() : 0));
        const auto sites = slab.sites.size()+pending.size();
        if (sites > slab.sites.capacity()) slab.sites.reserve(std::max(sites,2*slab.sites.size()));
        batch.clear();
        redirects.clear();
        batch.reserve(pending.size());
        redirects.reserve(faults);
        for (const auto& item : pending) {
            const auto start = redirects.size();
            item.code.append_faults(redirects);
            batch.push_back({item.code.body,std::span(redirects).subspan(start)});
        }
        const auto plan = [&]() -> std::span<const JitArena::Patch> {
            // Install all targets first. Only older batches can have inbound
            // links yet. Each new edge then needs just one target lookup,
            // regardless of PC order (including a conditional self edge).
            const bool older = !waiting.empty();
            for (std::size_t i = 0; i < pending.size(); ++i) {
                auto& item = pending[i];
                auto& b = cache.try_emplace(item.pc).first->second;
                item.cached = &b;
                b.length = item.length;
                b.rights = item.rights;
                b.generation = item.generation;
                b.revision = image_revision;
                b.ordered = image_ordered;
                b.slab = static_cast<std::uint8_t>(current_slab);
                prepare_entry(item.pc,b,slab,item.code,batch[i].entry);
                slab.sites.push_back(item.pc);
                if (item.pc == pc) first = &b;
                update_fast_link(item.pc,b,true);
                if (older) connect_inbound(item.pc,b);
                counters.code_bytes += item.code.body.size();
                ++(item.from_disk ? counters.persistent_hits : counters.cache_hits);
            }
            for (auto& item : pending) connect(*item.cached,item.code.body);
            return patches;
        };
        slab.code->publish_batch(batch,std::cref(plan));
        patches.clear();
        pending.clear();
        if (profile) {
            ++counters.arena_publishes;
            counters.publish_ns += Profiler::now() - start;
        }
        return first;
    }

    // A racing writer changes the revision that the pending blocks get.
    bool pending_current() const {
        return image_revision == images.load(std::memory_order_acquire) && image_ordered == memory.ordered();
    }

    // A view offers its image once. Publish one slab at a time and keep
    // earlier batches linked. Leave four slabs for translation on demand.
    // Speculation may grow the cache, never recycle it.
    Block* preload(Va pc, Va remaining) {
        const auto start = profile ? Profiler::now() : 0, published = counters.publish_ns;
        const auto ordered = image_ordered;
        auto end = slabs.empty() ? std::size_t{} : slabs[current_slab].code->used();
        Block* first = nullptr;
        const auto flush = [&] {
            if (pending.empty()) return true;
            if (!pending_current()) return false;
            if (slabs.empty()) grow_slab();
            if (auto* block = publish_pending(pc)) first = block;
            return true;
        };
        PageCopy copy;
        const auto candidate = [&](Va at, jit::CachedBlockView hit) {
            // The engine's own translations come back on demand.
            if (!hit.from_disk || !queue_stored(copy,at,hit,remaining)) return at != pc;
            const auto bytes = pending.back().code.body.size();
            end = (end + 15) & ~std::size_t{15};
            if (end + bytes > slab_bytes) {
                const auto next = pending.back();
                pending.pop_back();
                if (!flush()) return false;
                if (slabs.size() >= preload_slabs || !grow_slab()) {
                    preload_full = true;
                    return false;
                }
                pending.push_back(next);
                end = 0;
            }
            end += bytes;
            return true;
        };
        pending.clear();
        persistent->preload(pc,ordered,std::cref(candidate));
        flush();
        pending.clear();
        batch.clear();
        pending.shrink_to_fit(); // from the size of the image
        batch.shrink_to_fit();
        patches.shrink_to_fit();
        if (profile) counters.decode_lower_ns += Profiler::now() - start - (counters.publish_ns - published);
        sweep_images();
        return ordered == image_ordered ? first : nullptr;
    }

    // Where a block can come from without its guest code being lowered. A
    // `stable` hit outlives further lookups.
    struct Stored {
        jit::CachedBlockView block;
        bool stable{};
    };
    Stored stored(Va pc) const {
        if (persistent) if (const auto hit = persistent->lookup(pc,image_ordered)) return {hit,hit.from_disk};
        if (image_ordered) return {shared->lookup(pc),true};
        return {};
    }

    // Any engine but the first gets its image code on demand, as does the
    // first after preload(). Coming back to C++ for a single block costs more
    // than the block, so follow its direct exits through the stores and
    // publish them together. In a walk through the code of node.exe eight
    // blocks save two misses of three. More of them mostly add code that
    // never runs, which a short-lived thread has to pay for. Like preload(),
    // never recycle a slab for a block that nobody asked for.
    static constexpr std::size_t restore_blocks = 8, restore_lookups = 16;
    Block* restore(Va pc, Va remaining) {
        const auto start = profile ? Profiler::now() : 0, published = counters.publish_ns;
        const auto ordered = image_ordered;
        struct Found { Va pc; jit::CachedBlockView block; };
        std::array<Found,restore_blocks> found;
        std::array<Va,restore_lookups> queue;
        queue[0] = pc;
        std::size_t count = 0, queued = 1;
        for (std::size_t i = 0; i < queued && count < found.size(); ++i) {
            const auto [block,stable] = stored(queue[i]);
            if (!block || (i && !stable) || !Code::matches(block.words,ordered ? jit::Guard::Off : guard(queue[i]))) {
                if (!i) return nullptr;
                continue;
            }
            found[count++] = {queue[i],block};
            if (!stable) break;
            const auto exits = Code(block.words).exits;
            for (std::size_t at = 0; at < exits.size() && queued < queue.size(); at += 16) {
                const auto target = word_at(exits,at) | (Va{word_at(exits,at+4)} << 32);
                const auto seen = queue.begin() + static_cast<std::ptrdiff_t>(queued);
                if (target < direct_limit && std::find(queue.begin(),seen,target) == seen && !cache.contains(target))
                    queue[queued++] = target;
            }
        }
        // Check the blocks of each page together.
        std::sort(found.begin()+1,found.begin()+static_cast<std::ptrdiff_t>(count),
                  [](const Found& a, const Found& b) { return a.pc < b.pc; });
        PageCopy copy;
        pending.clear();
        Block* first = nullptr;
        if (queue_stored(copy,pc,found[0].block,remaining)) {
            for (std::size_t i = 1; i < count; ++i) queue_stored(copy,found[i].pc,found[i].block,remaining);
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
        if (profile) counters.decode_lower_ns += Profiler::now() - start - (counters.publish_ns - published);
        if (!first) return nullptr;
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
        std::array<Decoded, 64> decoded;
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
        std::array<std::uint8_t,64*15> source;
        const bool private_rx = !block.shared && (block.rights & (Execute|Write|Guard)) == Execute;
        const bool image = !block.guest_allocation && private_rx;
        const auto alias = block.ordered ? jit::Guard::Off : guard(pc);
        // run() found a current block, longer than the budget, that stays.
        const auto known = cache.find(pc);
        block.budget_prefix = known != cache.end() && !known->second.budget_prefix;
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
                    return Translation{std::move(block),hit.words};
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
            block.source.resize(at-pc);
            memory.fetch(pc,block.source.data(),at-pc);
        }
        if (!valid(block, pc)) return std::nullopt;
        if (!block.length) return Translation{};
        auto instructions = std::span(decoded.data(),block.length);
        // Keep a checked general path in the same arena allocation. It
        // handles unaligned ranges, guards and inaccessible pages exactly at
        // the responsible instruction. Neither entry embeds a host pointer.
        // Loop fast paths read guest memory with plain host loads.
        std::vector<std::uint32_t> fast;
        if (!block.ordered) fast = jit::lower_indexed_loop(instructions,block.read);
        if (fast.empty() && !block.last && !block.ordered)
            fast = jit::lower_call_loop(memory,instructions,block.call_cost);
        // A call loop also contains its callees, outside the block's own bytes.
        if (block.call_cost) block.source.clear();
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
                    cache.contains(next)) break;
                at = next;
                extend();
                if (block.length == length) break;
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
        if (image && (persistent || block.ordered) && !block.budget_prefix && !block.fast_offset && !block.last &&
            at>pc && at-pc<=source.size()) {
            memory.fetch(pc,source.data(),at-pc);
            if (!valid(block,pc)) return std::nullopt;
            const auto bytes = std::span<const std::uint8_t>(source.data(),at-pc);
            if (persistent && persistent->remember(pc,block.length,bytes,words,block.ordered))
                ++counters.persistent_stores;
            if (block.ordered) shared->remember(pc,block.length,bytes,words);
        }
        ++counters.translations;
        if (block.guest_allocation) ++counters.guest_jit_blocks;
        if (profile) counters.guest_code_bytes += at-pc;
        return Translation{std::move(block),std::as_bytes(std::span(words))};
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
        const auto found = cache.find(pc);
        if (found == cache.end()) return counters.exit_untranslated;
        const auto& target = found->second;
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

public:
    Translator(Memory& memory, Counters& counters) : memory(memory), counters(counters) {
        if (!fast_links) throw std::bad_alloc();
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

    ~Translator() {
        if (persistent) attached_translators.fetch_sub(1,std::memory_order_relaxed);
    }

    void attach(jit::CodeCache& store) {
        if (!persistent) eager = attached_translators.fetch_add(1,std::memory_order_relaxed) == 0;
        persistent = &store;
    }

    void bind_services(Service handler) {
        service = std::move(handler);
        chain.service_ctx = this;
    }

    bool run(Cpu& cpu, Va remaining, Va service_limit) {
        if (profile) probe = {&counters,plain_flags};
        // A caller without a limit runs one block and never links.
        if (service_limit && service_limit != direct_limit) limit_direct_targets(service_limit);
        sweep_images();
        const auto pc = cpu.rip;
        auto& link=dispatch_link(pc);
        auto* target = link.pc == pc ? link.target : nullptr;
        if (!target) {
            if (const auto found = cache.find(pc); found != cache.end()) {
                target = &found->second;
                link = {pc,target};
            }
        }
        const auto drop_stale = [&] {
            if (!target || current(*target,pc)) return;
            retire(cache.find(pc));
            ++counters.invalidations;
            target = nullptr;
        };
        const bool known = target;
        drop_stale();
        const bool search = !target && pc < service_limit && remaining > 1;
        if (search) {
            if (!known && eager && !preload_full && slabs.size() <= preload_slabs) target = preload(pc,remaining);
            if (!target) target = restore(pc,remaining);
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
            ((chain_hops_set || !self.frame.flat_base || chain.guest) &&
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
        if (chain_hops_set || !frame.flat_base) {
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
            if (const auto found = cache.find(chain.guard_fault); found != cache.end()) retire(found);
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

    bool dispatch(Cpu& cpu, Va remaining, const Block& first, Va service_limit) {
        // No generated code may run with a branch to a retired block. An
        // exception since the last call can have left such a patch.
        apply_patches();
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
        const auto limit = std::max<Va>(first.length, std::min<Va>(remaining, flat ? chain_flat_limit : 256));
        // Blocks do not test TF. Only POPF sets it in generated code, and that
        // returns to the dispatcher.
        const bool single = !service_limit || (cpu.rflags & 0x100);
        yield_service = false;
        chain.direct_limit = service_limit;
        chain.service_dispatch = !single && service ? dispatch_service : nullptr;
        const auto grant = [&](Va instructions, Va blocks) {
            chain.budget = (instructions << jit::regs::budget_shift) | blocks;
        };
        chain.hop_limit = single ? 1 : flat ? chain_flat_hops : 32;
        // A local image loop also consults hop_limit. With no mutable
        // targets in the arena the instruction grant already bounds it,
        // just like an ordinary patched image back edge.
        if (!single && flat && !chain_hops_set && image_only())
            chain.hop_limit = jit::regs::max_chain_blocks;
        chain.tlb_tag_hi = next_tlb_tag_hi();

        if (first.code) {
            grant(single ? first.length : limit, 0);
            run_native_chain(cpu, first);
        } else {
            const auto used = execute(cpu, remaining, first);
            if (used >= limit) return true;
            grant(limit - used, 1);
        }

        while (!yield_service && blocks_entered() < chain.hop_limit && instructions_left() && cpu.rip < service_limit &&
               !(cpu.rflags & 0x100)) {
            if (flat && access.held()) {
                access.release();
                chain.tlb_tag_hi = next_tlb_tag_hi();
            }
            const auto pc = cpu.rip;
            auto& link = dispatch_link(pc);
            Block* next = link.pc == pc ? link.target : nullptr;
            if (!next) {
                const auto found = cache.find(pc);
                if (found == cache.end()) break;
                next = &found->second;
                link = {pc, next};
            }
            if (next->length > instructions_left()) break;
            if (!next->target) {
                // A register loop has its own calling convention but can
                // share this grant. Unlike linked entries it is not swept,
                // so require its own image stamp and access mode to match.
                if (!next->entry || next->fast_offset || next->budget_prefix || !next->image_rx() ||
                    next->revision != images.load(std::memory_order_acquire) || next->ordered != memory.ordered())
                    break;
                ++counters.cache_hits;
                const auto used = execute(cpu,instructions_left(),*next);
                grant(instructions_left()-used,blocks_entered()+1);
                continue;
            }
            const bool stale = next->direct_index > image_slot
                ? direct_revisions[next->direct_index] != revision.load(std::memory_order_acquire)
                : image_revision != images.load(std::memory_order_acquire) ||
                      image_ordered != memory.ordered();
            if (stale) break;
            update_fast_link(pc, *next);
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

Engine::Engine(Memory& memory, Mode mode) : memory_(memory) {
    if (mode == Mode::Jit) jit_ = std::make_unique<Translator>(memory_, counters_);
}
Engine::~Engine() = default;

void Engine::attach(jit::CodeCache& cache) {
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
