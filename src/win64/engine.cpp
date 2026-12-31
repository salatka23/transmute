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
#include <optional>
#include <thread>
#include <utility>
#include <unordered_map>
#include <vector>

namespace transmute::win64 {

namespace {
// Chain bounds with flat memory. Paired ripgrep, SQLite and Node runs
// improved monotonically from 256/32 up to 16384/1024 on an M1. The
// environment overrides exist only for measurement. A dispatch always runs
// its first block, so zero means one hop, and so does TRANSMUTE_CHAIN_HOPS=1.
const Va chain_flat_limit = [] {
    const char* v = std::getenv("TRANSMUTE_CHAIN_LIMIT");
    return v ? static_cast<Va>(std::strtoull(v, nullptr, 0)) : Va{16384};
}();
const Va chain_flat_hops = [] {
    const char* v = std::getenv("TRANSMUTE_CHAIN_HOPS");
    return v ? std::max<Va>(1, std::strtoull(v, nullptr, 0)) : Va{1024};
}();

// Under --profile the frame's helper pointers lead here first. Each guest
// thread runs one engine, whose counters `probe` names while it runs.
struct Probe {
    Counters* counters{};
    jit::FlagFn flags{};
};
thread_local Probe probe;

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
    // the direct entry of the target's current translation.
    struct Exit : jit::DirectExit {
        std::uint32_t* patched{};
        std::uint32_t original{};
    };
    struct Block {
        jit::Entry entry{};
        const void* chain_entry{};
        Va generation{}, last_generation{}, revision{};
        Va last{};
        unsigned length{}, fast_offset{}, call_cost{}, rights{};
        jit::LoopRead read{};
        bool budget_prefix{}, guest_allocation{}, shared{};
        bool ordered{}; // emitted for Memory::ordered() direct accesses
        std::uint8_t slab{};
        bool needs_rflags{true};
        std::uint16_t direct_index{}; // into direct_revisions, zero without a live direct entry
        std::uint8_t exit_count{};
        std::array<Exit,2> exits{};
        std::uint32_t* code{}; // of a linked block
        // The x64 bytes of private guest-generated code, see unchanged().
        std::vector<std::uint8_t> source;
    };

    Memory& memory;
    Counters& counters;
    const std::atomic<Va>& revision{memory.code_revision()};
    // Each translator starts empty. Short-lived workers use a small
    // slice of the process mapping, while hot threads keep more code.
    // Keep the 16 MiB per-engine maximum without reserving it up front.
    static constexpr unsigned slab_bytes=2*1024*1024, max_slabs=8;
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
    std::array<Link, jit::fast_table_size> links{};
    std::array<jit::FastLink, jit::fast_table_size> fast_links{};
    // Every direct exit of a cached block, patched or not, by its target PC.
    // The sources are nodes of the cache and leave this map with it.
    struct Inbound { Block* source; unsigned exit; };
    std::unordered_map<Va, std::vector<Inbound>> inbound;
    // The code revision each direct entry was last validated for. A direct
    // branch survives a change of the revision, but it does not get past the
    // target's entry until C++ has validated the target again. Slot zero is
    // never valid, and a slot is reused only after nothing branches to it.
    std::vector<Va> direct_revisions{0};
    std::vector<std::uint16_t> free_direct;
    std::vector<JitArena::Patch> patches;
    std::vector<std::uint32_t> indexed_words;
    // Direct branches skip the dispatcher's test, so none leads to or past
    // the lowest service token.
    Va direct_limit{};
    std::array<jit::TlbEntry, jit::read_tlb_size> read_tlb{};
    std::array<jit::TlbEntry, jit::write_tlb_size> write_tlb{};
    Va tlb_gen{1};
    std::exception_ptr failure;
    jit::Frame frame{jit::frame(memory,failure,0)};
    jit::CodeCache* persistent{};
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

    void update_fast_link(Va pc, const Block& b) {
        if (!b.revision || !linkable(b)) return;
        fast_links[jit::link_index(pc)] = {pc, b.chain_entry, b.revision, b.length, link_flags(b)};
        if (b.direct_index) direct_revisions[b.direct_index] = b.revision;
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
        if (!b.direct_index) return;
        direct_revisions[b.direct_index] = 0;
        free_direct.push_back(std::exchange(b.direct_index,0));
    }

    // Queue the branch from an exit to its target, if both blocks may link.
    // They count toward the same totals and order their accesses alike.
    void link_exit(const Block& source, Exit& exit, const Block& target) {
        if (exit.patched || !target.direct_index || exit.target >= direct_limit ||
            source.ordered != target.ordered || source.guest_allocation != target.guest_allocation) return;
        const auto* entry = target.code + (target.needs_rflags ? 0 : jit::direct_entry_padding);
        // The blocks may be in different slabs of the one process mapping.
        const auto distance = [&](const std::uint32_t* site) {
            return (std::bit_cast<std::intptr_t>(entry) - std::bit_cast<std::intptr_t>(site)) /
                static_cast<std::intptr_t>(sizeof(std::uint32_t));
        };
        auto* site = source.code + exit.offset / sizeof(std::uint32_t);
        auto branch = exit.conditional ? a64::branch_to(*site & 15,distance(site)) : a64::branch_to(distance(site));
        if (!branch && exit.conditional) {
            site = source.code + exit.fallback_offset / sizeof(std::uint32_t);
            branch = a64::branch_to(distance(site));
        }
        if (!branch) return;
        exit.original = *site;
        exit.patched = site;
        patches.push_back({site,*branch});
    }

    void unlink_exit(Exit& exit) {
        patches.push_back({std::exchange(exit.patched,nullptr),exit.original});
    }

    void apply_patches() {
        JitArena::patch_words(patches);
        patches.clear();
    }

    // Join a block that just entered the cache to its translated successors
    // and predecessors.
    void connect(Va pc, Block& b) {
        for (unsigned i = 0; i < b.exit_count; ++i) {
            inbound[b.exits[i].target].push_back({&b,i});
            if (const auto target = cache.find(b.exits[i].target); target != cache.end())
                link_exit(b,b.exits[i],target->second);
        }
        if (const auto found = inbound.find(pc); found != inbound.end())
            for (const auto [source,i] : found->second) link_exit(*source,source->exits[i],b);
        apply_patches();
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
        for (unsigned i = 0; i < b.exit_count; ++i) {
            const auto found = inbound.find(b.exits[i].target);
            std::erase_if(found->second,[&](const Inbound& in) { return in.source == &b && in.exit == i; });
            if (found->second.empty()) inbound.erase(found);
        }
        drop_direct_index(b);
        const auto slot = jit::link_index(pc);
        if (links[slot].pc == pc) links[slot] = {};
        if (fast_links[slot].pc == pc) fast_links[slot] = {};
        cache.erase(it);
    }

    void limit_direct_targets(Va limit) {
        direct_limit = limit;
        for (auto& [pc,b] : cache) {
            for (unsigned i = 0; i < b.exit_count; ++i) {
                auto& exit = b.exits[i];
                if (exit.patched) {
                    if (exit.target >= limit) unlink_exit(exit);
                } else if (const auto target = cache.find(exit.target); target != cache.end()) {
                    link_exit(b,exit,target->second);
                }
            }
        }
        apply_patches();
    }

    // A shared view can change without a new revision, so its code never
    // follows a link. Private code can, even when it spans two pages.
    static bool linkable(const Block& b) {
        return b.chain_entry && !b.shared && !b.fast_offset && !b.budget_prefix;
    }

    static std::uint32_t link_flags(const Block& b) {
        return (b.needs_rflags ? jit::link_needs_rflags : 0u) | (b.guest_allocation ? jit::link_guest_code : 0u);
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
        const auto now=revision.load(std::memory_order_acquire);
        if (b.revision==now) return true;
        if (!valid(b,pc) && !unchanged(b,pc)) return false;
        b.revision=now;
        return true;
    }

    void next_slab() {
        if (slabs.size()<max_slabs) {
            try {
                slabs.push_back({std::make_unique<JitArena>(slab_bytes),{}});
                current_slab=static_cast<unsigned>(slabs.size()-1);
                return;
            } catch (const JitArena::Exhausted&) {
                if (slabs.empty()) throw;
                // Another worker needs the mapping. Reuse our own code.
            }
        }
        // No generated entry is active when the dispatcher calls publish.
        // A PC can have been retranslated since it entered this slab.
        if (profile) ++counters.slab_recycles;
        current_slab=(current_slab+1)%slabs.size();
        auto& old=slabs[current_slab];
        links.fill({});
        fast_links.fill({});
        for (auto pc : old.sites) {
            auto it=cache.find(pc);
            if (it!=cache.end() && it->second.slab==current_slab) retire(it,true);
        }
        apply_patches();
        old.sites.clear();
        old.code->reset();
    }

    Block publish(Block block,std::span<const std::uint32_t> words) {
        const auto start = profile ? Profiler::now() : 0;
        if (slabs.empty() || slabs[current_slab].code->used()+16+words.size_bytes()>slab_bytes)
            next_slab();
        block.slab=static_cast<std::uint8_t>(current_slab);
        auto& arena = *slabs[current_slab].code;
        if (jit::has_chain_meta(words)) {
            const auto linked = jit::linked_block(words);
            block.needs_rflags = linked.needs_rflags;
            words = linked.code;
            // Persistent words are shared between engines. Name this
            // engine's revision slot in a copy.
            if (linked.direct_entry && !block.budget_prefix && (block.direct_index = take_direct_index())) {
                indexed_words.assign(words.begin(),words.end());
                indexed_words[jit::direct_index_word] |= std::uint32_t{block.direct_index} << 5;
                words = indexed_words;
            }
            block.code = static_cast<std::uint32_t*>(const_cast<void*>(arena.publish(words)));
            block.chain_entry = block.code + (linked.direct_entry ? jit::direct_entry_words : 0);
            block.exit_count = static_cast<std::uint8_t>(linked.exit_count);
            for (unsigned i = 0; i < linked.exit_count; ++i) block.exits[i] = {linked.exits[i]};
        } else {
            block.entry = std::bit_cast<jit::Entry>(arena.publish(words));
        }
        counters.code_bytes += words.size_bytes();
        if (profile) {
            ++counters.arena_publishes;
            counters.publish_ns += Profiler::now() - start;
        }
        return block;
    }

    // nullopt means that a writer invalidated our snapshot. A stable,
    // unsupported opcode is the only normal empty block.
    std::optional<Block> translate(Va pc, Va remaining) {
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
        if (cacheable) {
            const auto* hit=persistent->lookup(pc,block.ordered);
            // Never fetch beyond the current executable page or skip a
            // prefix-only budget. A changed instruction forces translation.
            if (hit && hit->length<=remaining && hit->source.size()<=source.size() &&
                hit->source.size()<=limit-pc && jit::matches_link_options(hit->words)) {
                memory.fetch(pc,source.data(),hit->source.size());
                if (std::equal(hit->source.begin(),hit->source.end(),source.begin()) && valid(block,pc)) {
                    block.length=hit->length;
                    // A long cold launch can recycle its JIT arena and
                    // republish a block saved earlier in this same run.
                    if (hit->from_disk) ++counters.persistent_hits;
                    else ++counters.cache_hits;
                    if (profile) counters.guest_code_bytes += hit->source.size();
                    return publish(block,hit->words);
                }
            }
        }
        auto at = pc;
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
                if (!block.length && !valid(block,pc)) return std::nullopt;
                if (!block.length) throw;
                break; // retire the valid prefix before reporting a decode fault
            }
            if (!jit::supported(d)) break;
            ++block.length;
            at = d.next;
            if (at > limit) {
                block.last = limit;
                block.shared |= tail.origin == MappingOrigin::MappedView;
            }
            if (jit::ends_block(d,private_rx)) break;
        }
        if (block.guest_allocation && !block.shared) {
            block.source.resize(at-pc);
            memory.fetch(pc,block.source.data(),at-pc);
        }
        if (!valid(block, pc)) return std::nullopt;
        if (!block.length) return Block{};
        const auto instructions = std::span(decoded.data(),block.length);
        block.budget_prefix = block.length == remaining && !jit::ends_block(instructions.back(),private_rx);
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
        auto words = jit::lower(instructions,linked,block.ordered,block.guest_allocation);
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
        return publish(std::move(block),words);
    }

    // The checks of the native chain in its own order (jit/chain.cpp), and
    // then what kept the target out of the link table. A single step also has
    // no hops left, see dispatch().
    std::uint64_t& exit_reason(const Cpu& cpu, const jit::ChainContext& ctx) {
        const auto pc = cpu.rip;
        if (frame.failed || (cpu.rflags & 0x100)) return counters.exit_trap_or_fault;
        if (!ctx.hops) return counters.exit_hops;
        if (pc >= ctx.service_limit) return counters.exit_service;
        if (!ctx.remaining) return counters.exit_budget;
        const auto& link = fast_links[jit::link_index(pc)];
        if (link.pc == pc) return link.length > ctx.remaining ? counters.exit_budget : counters.exit_stale_rev;
        const auto found = cache.find(pc);
        if (found == cache.end()) return counters.exit_untranslated;
        const auto& target = found->second;
        if (target.shared) return target.last ? counters.exit_straddling : counters.exit_guest_code;
        if (target.fast_offset) return counters.exit_loop;
        if (target.budget_prefix) return counters.exit_budget;
        if (target.revision != revision.load(std::memory_order_acquire)) return counters.exit_stale_rev;
        return link.pc != jit::empty_link ? counters.exit_slot_conflict : counters.exit_unlinked;
    }

public:
    Translator(Memory& memory, Counters& counters) : memory(memory), counters(counters) {
        if (!profile) return;
        frame.vector_io = counted_vector_io;
        frame.fp_status = counted_commit_fp;
        frame.flags = counted_flags;
    }

    void attach(jit::CodeCache& store) { persistent=&store; }

    bool run(Cpu& cpu, Va remaining, Va service_limit) {
        if (profile) probe = {&counters,plain_flags};
        // A caller without a limit runs one block and never links.
        if (service_limit && service_limit != direct_limit) limit_direct_targets(service_limit);
        const auto pc = cpu.rip;
        const auto slot=jit::link_index(pc);
        auto& link=links[slot];
        auto* target = link.pc == pc ? link.target : nullptr;
        if (!target) {
            if (const auto found = cache.find(pc); found != cache.end()) {
                target = &found->second;
                link = {pc,target};
            }
        }
        if (target) {
            if (!current(*target,pc)) {
                retire(cache.find(pc));
                apply_patches();
                ++counters.invalidations;
            } else if (target->length <= remaining &&
                       (!target->budget_prefix || target->length == remaining)) {
                ++counters.cache_hits;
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
                auto result = translate(cpu.rip,attempt < 8 ? remaining : 1);
                if (profile) counters.decode_lower_ns += Profiler::now() - start - (counters.publish_ns - published);
                if (result && !result->entry && !result->chain_entry) return false;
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
            const auto cached = cache.try_emplace(pc,block);
            link = {pc,&cached.first->second};
            update_fast_link(pc,cached.first->second);
            if (!block.budget_prefix) connect(pc,cached.first->second);
        }
        return dispatch(cpu,remaining,block,service_limit);
    }

private:
    void run_native_chain(Cpu& cpu, jit::ChainContext& ctx) {
        const auto& stubs=jit::chain_stubs();
        ctx.direct_revisions = direct_revisions.data();
        ctx.guest_insns = 0;
        ctx.state.flag_tag = 0;
        if (frame.failed) frame.failed = 0;
        const auto budget_before = ctx.remaining, hops_before = ctx.hops;
        frame.load = stubs.fast_load;
        frame.store = stubs.fast_store;
        stubs.chain_runner(&cpu, &frame, &ctx);
        const bool lock_was_released = frame.load != stubs.fast_load;
        frame.reset_fast_io();
        if (lock_was_released) ctx.tlb_tag_hi = next_tlb_tag_hi();
        const auto insns = budget_before - ctx.remaining, blocks = hops_before - ctx.hops;
        counters.jit_blocks += blocks;
        counters.jit_instructions += insns;
        counters.guest_jit_instructions += ctx.guest_insns;
        counters.cache_hits += blocks - 1;
        counters.native_links += blocks - 1;
        if (profile) ++exit_reason(cpu,ctx);
        if (failure) {
            frame.failed = 0;
            std::rethrow_exception(std::exchange(failure, {}));
        }
        if (!insns || insns > budget_before)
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
        const bool flat = memory.flat().base != nullptr;
        const auto limit = std::max<Va>(first.length, std::min<Va>(remaining, flat ? chain_flat_limit : 256));
        jit::ChainContext ctx;
        ctx.table = fast_links.data();
        ctx.rev = &revision;
        ctx.service_limit = service_limit;
        ctx.read_tlb = read_tlb.data();
        ctx.write_tlb = write_tlb.data();
        ctx.tlb_tag_hi = next_tlb_tag_hi();
        ctx.slow_load = profile ? counted_slow_load : jit::slow_load_fill;
        ctx.slow_store = profile ? counted_slow_store : jit::slow_store_fill;

        if (first.chain_entry) {
            ctx.remaining = service_limit ? limit : remaining;
            // Direct branches do not test TF. Only POPF sets it in generated
            // code, and that returns to the dispatcher.
            const bool single = !service_limit || (cpu.rflags & 0x100);
            ctx.hops = single ? 1 : flat ? chain_flat_hops : 32;
            ctx.first_entry = first.chain_entry;
            ctx.first_flags = link_flags(first);
            run_native_chain(cpu, ctx);
        } else {
            const auto used = execute(cpu, remaining, first);
            if (!service_limit || used >= limit || cpu.rip >= service_limit || (cpu.rflags & 0x100))
                return true;
            ctx.remaining = limit - used;
            ctx.hops = flat ? chain_flat_hops - 1 : 31;
        }

        while (ctx.hops > 0 && ctx.remaining > 0 && cpu.rip < service_limit && !(cpu.rflags & 0x100)) {
            if (flat && access.held()) {
                access.release();
                ctx.tlb_tag_hi = next_tlb_tag_hi();
            }
            const auto pc = cpu.rip;
            const auto slot = jit::link_index(pc);
            Block* next = links[slot].pc == pc ? links[slot].target : nullptr;
            if (!next) {
                const auto found = cache.find(pc);
                if (found == cache.end()) break;
                next = &found->second;
                links[slot] = {pc, next};
            }
            if (!linkable(*next) || next->length > ctx.remaining) break;
            const auto now = revision.load(std::memory_order_acquire);
            if (!next->revision || next->revision != now) break;
            update_fast_link(pc, *next);
            ++counters.cache_hits;
            ctx.first_entry = next->chain_entry;
            ctx.first_flags = link_flags(*next);
            run_native_chain(cpu, ctx);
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
