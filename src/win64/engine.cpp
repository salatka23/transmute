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
#include <optional>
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
} // namespace

class Engine::Translator {
    // While `patched` is set, that word of the source branches straight to
    // `target` of the current translation.
    struct Exit : jit::DirectExit {
        std::uint32_t* patched{};
        std::uint32_t original{};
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
        std::vector<Exit> exits;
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
    };
    std::vector<Slab> slabs;
    unsigned current_slab{};
    std::unordered_map<Va, Block> cache;
    // References into the node-based cache survive rehash. Each exact PC
    // has just one possible slot and erasure always clears it first.
    struct Link { Va pc{}; Block* target{}; };
    // Both tables live in the heap-allocated Translator. Keep the smaller
    // dispatcher cache independent of the native indirect-branch table.
    std::array<Link, 8192> links{};
    std::array<jit::FastLink, jit::fast_table_size> fast_links{};
    Link& dispatch_link(Va pc) { return links[jit::link_index(pc) & (links.size()-1)]; }
    // Every direct exit of a cached block, patched or not, by its target PC.
    // The sources are nodes of the cache and leave this map with it.
    struct Inbound { Block* source; unsigned exit; };
    std::unordered_map<Va, std::vector<Inbound>> inbound;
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
    bool eager{}, preload_full{};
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
    void update_fast_link(Va pc, const Block& b) {
        if (!b.target || pc >= direct_limit) return;
        const auto i = jit::link_index(pc);
        const auto key = link_key(pc,b);
        auto& first = fast_links[i];
        if (first.key != key) fast_links[i + jit::fast_sets] = first;
        first = {key,b.target};
        if (b.direct_index > image_slot) direct_revisions[b.direct_index] = b.revision;
    }

    void clear_fast_link(Va pc, const Block& b) {
        const auto i = jit::link_index(pc);
        const auto key = link_key(pc,b);
        auto& first = fast_links[i];
        auto& second = fast_links[i + jit::fast_sets];
        if (first.key == key) first = std::exchange(second,{});
        else if (second.key == key) second = {};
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
                fast_links.fill({});
                chain.returns.fill({});
                inbound.clear();
                cache.clear();
                direct_revisions.resize(image_slot+1);
                free_direct.clear();
                slabs.clear();
                current_slab = 0;
                preload_full = false;
            }
            return;
        }
        for (auto& [pc,b] : cache) {
            if (!b.target || b.direct_index > image_slot || current(b,pc)) continue;
            b.target = nullptr;
            if (const auto found = inbound.find(pc); found != inbound.end())
                for (const auto [source,i] : found->second)
                    if (source->exits[i].patched) unlink_exit(source->exits[i]);
            clear_fast_link(pc,b);
        }
        apply_patches();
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

    void drop_direct_index(Block& b) {
        if (b.direct_index <= image_slot) return;
        direct_revisions[b.direct_index] = 0;
        free_direct.push_back(std::exchange(b.direct_index,0));
    }

    static std::uint32_t word_at(std::span<const std::byte> bytes, std::size_t offset) {
        std::uint32_t word;
        std::memcpy(&word,bytes.data()+offset,sizeof word);
        return word;
    }

    // Queue the branch from an exit to its target, if both blocks may link.
    // They count toward the same totals and order their accesses alike.
    void link_exit(const Block& source, Exit& exit, const Block& target,
                   std::span<const std::byte> original = {}) {
        if (exit.patched || !target.target || exit.target >= direct_limit ||
            source.ordered != target.ordered || source.guest_allocation != target.guest_allocation) return;
        // The blocks may be in different slabs of the one process mapping.
        const auto distance = [&](const std::uint32_t* site) {
            return (std::bit_cast<std::intptr_t>(target.target) - std::bit_cast<std::intptr_t>(site)) /
                static_cast<std::intptr_t>(sizeof(std::uint32_t));
        };
        auto offset = exit.offset;
        auto* site = source.code + offset / sizeof(std::uint32_t);
        const auto read = [&] { return original.empty() ? *site : word_at(original,offset); };
        auto branch = exit.conditional ? a64::branch_to(read() & 15,distance(site)) : a64::branch_to(distance(site));
        if (!branch && exit.conditional) {
            offset = exit.fallback_offset;
            site = source.code + offset / sizeof(std::uint32_t);
            branch = a64::branch_to(distance(site));
        }
        if (!branch) return;
        exit.original = read();
        exit.patched = site;
        patches.push_back({site,exit.call ? a64::with_link(*branch) : *branch});
    }

    void unlink_exit(Exit& exit) {
        patches.push_back({std::exchange(exit.patched,nullptr),exit.original});
    }

    void apply_patches() {
        JitArena::patch_words(patches);
        patches.clear();
    }

    // Queue links to translated successors and predecessors. The caller
    // applies all pending patches once the entire batch is connected.
    void connect_inbound(Va pc, Block& b) {
        if (const auto found = inbound.find(pc); found != inbound.end())
            for (const auto [source,i] : found->second) link_exit(*source,source->exits[i],b);
    }

    void connect(Block& b, std::span<const std::byte> original = {}) {
        for (unsigned i = 0; i < b.exits.size(); ++i) {
            inbound[b.exits[i].target].push_back({&b,i});
            if (const auto target = cache.find(b.exits[i].target); target != cache.end())
                link_exit(b,b.exits[i],target->second,original);
        }
    }

    // The only way out of the cache. Restores every branch into the block, so
    // that its predecessors return to the dispatcher until connect() finds a
    // new translation. A recycled slab loses all its blocks and needs no
    // patches of its own. The caller applies the patches.
    void retire(std::unordered_map<Va,Block>::iterator it, bool recycled = false) {
        const auto pc = it->first;
        auto& b = it->second;
        if (const auto found = inbound.find(pc); found != inbound.end()) {
            for (const auto [source,i] : found->second) {
                auto& exit = source->exits[i];
                if (!exit.patched) continue;
                if (recycled && source->slab == b.slab) exit.patched = nullptr;
                else unlink_exit(exit);
            }
        }
        for (unsigned i = 0; i < b.exits.size(); ++i) {
            const auto found = inbound.find(b.exits[i].target);
            std::erase_if(found->second,[&](const Inbound& in) { return in.source == &b && in.exit == i; });
            if (found->second.empty()) inbound.erase(found);
        }
        drop_direct_index(b);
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
        fast_links.fill({});
        for (auto& [pc,b] : cache) {
            update_fast_link(pc,b);
            for (auto& exit : b.exits) {
                if (exit.patched) {
                    if (exit.target >= limit) unlink_exit(exit);
                } else if (const auto target = cache.find(exit.target); target != cache.end()) {
                    link_exit(b,exit,target->second);
                }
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

    bool current(Block& b,Va pc) const {
        // Snapshot before checking the page. A writer racing validation
        // either changes the observed generation or invalidates this stamp
        // for the next entry. A shared alias can change in another process.
        // The switch to ordered memory bumps the revision. Translations with
        // plain loads and stores are never reused after it.
        if (b.ordered != memory.ordered()) return false;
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
                slabs.push_back({std::make_unique<JitArena>(slab_bytes),{}});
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
    void prepare_entry(Block& block, const Code& code, const void* entry) {
        if (!code.linked) {
            block.entry = std::bit_cast<jit::Entry>(entry);
            return;
        }
        block.code = static_cast<std::uint32_t*>(const_cast<void*>(entry));
        if (block.budget_prefix) return;
        if (!needs_guard(block)) {
            block.target = block.code + jit::guard_words;
        } else if ((block.direct_index = block.image_rx() ? image_slot : take_direct_index())) {
            block.target = block.code;
            const auto word = word_at(code.body,4*jit::guard_index_word);
            patches.push_back({block.code+jit::guard_index_word,word | (std::uint32_t{block.direct_index} << 5)});
        }
        block.exits.reserve(code.exits.size()/16);
        for (std::size_t at = 0; at < code.exits.size(); at += 16) {
            std::uint32_t w[4];
            std::memcpy(w,code.exits.data()+at,sizeof w);
            block.exits.push_back({{w[0] | (Va{w[1]} << 32),w[2] & ~3u,w[3],
                                    (w[2] & 1) != 0,(w[2] & 2) != 0}});
        }
    }

    Block publish(Block block,std::span<const std::byte> words) {
        const auto start = profile ? Profiler::now() : 0;
        const Code code(words);
        if (slabs.empty() || slabs[current_slab].code->used()+16+code.body.size()>slab_bytes)
            next_slab();
        block.slab=static_cast<std::uint8_t>(current_slab);
        auto& arena = *slabs[current_slab].code;
        std::vector<host::GuardFaultSite> faults;
        code.append_faults(faults);
        JitArena::Publication item{code.body,faults};
        const auto plan = [&]() -> std::span<const JitArena::Patch> {
            prepare_entry(block,code,item.entry);
            return patches;
        };
        arena.publish_batch({&item,1},std::cref(plan));
        patches.clear();
        counters.code_bytes += code.body.size();
        if (profile) {
            ++counters.arena_publishes;
            counters.publish_ns += Profiler::now() - start;
        }
        return block;
    }

    struct Pending {
        Va pc, generation;
        unsigned length, rights;
        Code code;
        Block* cached{};
    };

    void publish_batch(std::vector<Pending>& pending, Va pc, Block*& first) {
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
        reserve(inbound,exits);
        patches.reserve(exits + (chain_hops_set || !frame.flat_base ? pending.size() : 0));
        const auto sites = slab.sites.size()+pending.size();
        if (sites > slab.sites.capacity()) slab.sites.reserve(std::max(sites,2*slab.sites.size()));
        std::vector<JitArena::Publication> batch;
        std::vector<host::GuardFaultSite> redirects;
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
            const bool older = !inbound.empty();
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
                prepare_entry(b,item.code,batch[i].entry);
                slab.sites.push_back(item.pc);
                if (item.pc == pc) first = &b;
                update_fast_link(item.pc,b);
                if (older) connect_inbound(item.pc,b);
                counters.code_bytes += item.code.body.size();
                ++counters.persistent_hits;
            }
            for (auto& item : pending) connect(*item.cached,item.code.body);
            return patches;
        };
        slab.code->publish_batch(batch,std::cref(plan));
        patches.clear();
    }

    // A view offers its image once. Publish one slab at a time and keep
    // earlier batches linked. Leave four slabs for translation on demand.
    // Speculation may grow the cache, never recycle it.
    Block* preload(Va pc, Va remaining) {
        const auto start = profile ? Profiler::now() : 0;
        const auto ordered = image_ordered;
        std::vector<Pending> pending;
        auto end = slabs.empty() ? std::size_t{} : slabs[current_slab].code->used();
        Block* first = nullptr;
        Va publish_ns = 0;
        const auto flush = [&] {
            if (pending.empty()) return true;
            if (image_revision != images.load(std::memory_order_acquire) || ordered != memory.ordered()) {
                pending.clear();
                return false;
            }
            const auto publishing = profile ? Profiler::now() : 0;
            if (slabs.empty()) grow_slab();
            publish_batch(pending,pc,first);
            pending.clear();
            if (profile) {
                ++counters.arena_publishes;
                publish_ns += Profiler::now() - publishing;
            }
            return true;
        };
        // One bounded VM transaction per page. Never carry the lock across
        // cache callbacks, I/O, publication, or another Memory operation.
        // code_page marks the dependency before the copy. A racing writer
        // invalidates the batch stamp at flush or in sweep_images below.
        Va page_base = UINT64_MAX;
        std::array<std::byte,page_size> snapshot;
        CodePage page;
        unsigned rights = 0;
        const auto candidate = [&](Va at, jit::CachedBlockView hit) {
            const bool sibling = at != pc;
            if (!hit.from_disk || !hit.length || hit.length > remaining || at >= direct_limit ||
                hit.source.empty() || hit.source.size() > page_size - at % page_size ||
                (!cache.empty() && cache.contains(at)) ||
                !Code::matches(hit.words,ordered ? jit::Guard::Off : guard(at))) return sibling;
            const auto base = at & ~(page_size - 1);
            if (base != page_base) {
                page_base = base;
                page = memory.code_page(base);
                rights = memory.rights(base);
                if (page.origin != MappingOrigin::Internal || (rights & (Execute|Write|Guard)) != Execute)
                    page.generation = 0;
                if (page.generation) {
                    const auto window = memory.try_read_window(base,page_size);
                    if (window.bytes.size() != page_size) page.generation = 0;
                    else std::memcpy(snapshot.data(),window.bytes.data(),page_size);
                }
                // A page that was not executable at the first probe was
                // not yet tracked. Bracket the rights and byte probes.
                if (page.generation && page.generation != memory.generation(base)) page.generation = 0;
            }
            if (!page.generation || std::memcmp(snapshot.data()+(at-base),hit.source.data(),hit.source.size()))
                return sibling;
            const Code code(hit.words);
            const auto bytes = code.body.size();
            if (bytes > slab_bytes) return sibling;
            end = (end + 15) & ~std::size_t{15};
            if (end + bytes > slab_bytes) {
                if (!flush()) return false;
                if (slabs.size() >= preload_slabs || !grow_slab()) {
                    preload_full = true;
                    return false;
                }
                end = 0;
            }
            end += bytes;
            if (profile) counters.guest_code_bytes += hit.source.size();
            pending.push_back({at,page.generation,hit.length,rights,code});
            return true;
        };
        persistent->preload(pc,ordered,std::cref(candidate));
        flush();
        if (profile) {
            counters.decode_lower_ns += Profiler::now() - start - publish_ns;
            counters.publish_ns += publish_ns;
        }
        sweep_images();
        return ordered == image_ordered ? first : nullptr;
    }

    // Jcc in the middle of a trace. The persistent cache has room for eight
    // exits, and the last instruction can have two.
    static constexpr unsigned trace_exits = 6;

    // nullopt means that a writer invalidated our snapshot. A stable,
    // unsupported opcode is the only normal empty block. A caller without a
    // service limit gets one basic block.
    std::optional<Block> translate(Va pc, Va remaining, Va service_limit) {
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
        const bool cacheable = persistent && !block.guest_allocation && private_rx;
        const auto alias = block.ordered ? jit::Guard::Off : guard(pc);
        // run() found a current block, longer than the budget, that stays.
        const auto known = cache.find(pc);
        block.budget_prefix = known != cache.end() && !known->second.budget_prefix;
        if (cacheable) {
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
                    return publish(std::move(block),hit.words);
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
        if (!block.length) return Block{};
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
        auto words = jit::lower(instructions,linked,block.ordered,block.guest_allocation,linked ? alias : jit::Guard::Off);
        if (!fast.empty()) {
            if (!valid(block,pc)) return std::nullopt;
            while (words.size() % 4) words.push_back(0xd503201f);
            block.fast_offset = static_cast<unsigned>(words.size()*sizeof(words[0]));
            words.insert(words.end(),fast.begin(),fast.end());
        }
        if (cacheable && !block.budget_prefix && !block.fast_offset && !block.last && at>pc && at-pc<=source.size()) {
            memory.fetch(pc,source.data(),at-pc);
            if (!valid(block,pc)) return std::nullopt;
            if (persistent->remember(pc,block.length,std::span(source.data(),at-pc),words,block.ordered))
                ++counters.persistent_stores;
        }
        ++counters.translations;
        if (block.guest_allocation) ++counters.guest_jit_blocks;
        if (profile) counters.guest_code_bytes += at-pc;
        return publish(std::move(block),std::as_bytes(std::span(words)));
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
        const auto i = jit::link_index(pc);
        const auto key = link_key(pc,target);
        // A self loop can exhaust the hop allowance even when its entry
        // skips the guard. A matching key alone says nothing about revisions.
        if (fast_links[i].key == key || fast_links[i + jit::fast_sets].key == key)
            return blocks_entered() >= chain.hop_limit ? counters.exit_hops : counters.exit_unlinked;
        return fast_links[i].key != jit::empty_link ? counters.exit_slot_conflict : counters.exit_unlinked;
    }

public:
    Translator(Memory& memory, Counters& counters) : memory(memory), counters(counters) {
        chain.table = fast_links.data();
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
        bool restored = false;
        if (!target) {
            if (const auto found = cache.find(pc); found != cache.end()) {
                target = &found->second;
                link = {pc,target};
            } else if (eager && !preload_full && slabs.size() <= preload_slabs && pc < service_limit && remaining > 1) {
                target = preload(pc,remaining);
                if (target) {
                    link = {pc,target};
                    restored = true;
                }
            }
        }
        if (target) {
            if (!current(*target,pc)) {
                retire(cache.find(pc));
                apply_patches();
                ++counters.invalidations;
            } else if (target->length <= remaining &&
                       (!target->budget_prefix || target->length == remaining)) {
                if (!restored) ++counters.cache_hits;
                update_fast_link(pc,*target);
                return dispatch(cpu,remaining,*target,service_limit);
            }
        }
        Block block;
        {
            // V8 can finish writing neighboring code on this page as we
            // decode. A stale snapshot neither retires a guest instruction
            // nor implies that lowering is unavailable. Recheck even after
            // publication, before the entry can be cached or executed.
            for (unsigned attempt=0;;++attempt) {
                const auto start = profile ? Profiler::now() : 0, published = counters.publish_ns;
                auto result = translate(cpu.rip,attempt < 8 ? remaining : 1,service_limit);
                if (profile) counters.decode_lower_ns += Profiler::now() - start - (counters.publish_ns - published);
                if (result && !result->entry && !result->code) return false;
                if (result && current(*result,cpu.rip)) {
                    block=std::move(*result);
                    break;
                }
                if (result) drop_direct_index(*result);
                ++counters.translation_retries;
                // Bound host work under continuous code churn. A real
                // single-step fallback here is still counted by Engine.
                if (attempt==63) return false;
                if (attempt>=3) std::this_thread::yield();
            }
            // Single stepping should reuse its own prefixes without
            // replacing a longer cached block at the same guest PC.
            // Record the site before inserting a live entry. An allocation
            // failure must not leave an untracked pointer into the arena.
            slabs[block.slab].sites.push_back(pc);
            if (!block.budget_prefix) {
                if (const auto old = cache.find(pc); old != cache.end()) retire(old);
            }
            const auto [it,inserted] = cache.try_emplace(pc,std::move(block));
            auto& cached = it->second;
            link = {pc,&cached};
            update_fast_link(pc,cached);
            if (inserted && !cached.budget_prefix) {
                connect_inbound(pc,cached);
                connect(cached);
            }
            apply_patches();
            // A shorter budget prefix can leave a longer translation in
            // place. In that case try_emplace did not move the prefix.
            return dispatch(cpu,remaining,inserted ? cached : block,service_limit);
        }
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
                ? next->revision != revision.load(std::memory_order_acquire)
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
