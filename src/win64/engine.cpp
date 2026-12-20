#include "win64/engine.hpp"

#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/cache.hpp"
#include "win64/jit/loop.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <thread>
#include <utility>
#include <unordered_map>
#include <vector>

namespace transmute::win64 {

class Engine::Translator {
    struct Block {
        jit::Entry entry{};
        Va generation{}, last_generation{}, revision{};
        Va last{};
        unsigned length{}, fast_offset{}, call_cost{};
        jit::LoopRead read{};
        bool budget_prefix{}, guest_allocation{}, shared{};
        std::uint8_t slab{};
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
    std::array<Link,512> links{};
    std::exception_ptr failure;
    jit::Frame frame{jit::frame(memory,failure,0)};
    jit::CodeCache* persistent{};

    bool valid(const Block& b, Va pc) const {
        return b.generation && b.generation == memory.generation(pc) &&
            (!b.last || b.last_generation == memory.generation(b.last));
    }

    bool current(Block& b,Va pc) const {
        // Snapshot before checking the page. A writer racing validation
        // either changes the observed generation or invalidates this stamp
        // for the next entry. A shared alias can change in another process.
        if (b.shared || b.last) return valid(b,pc);
        const auto now=revision.load(std::memory_order_acquire);
        if (b.revision==now) return true;
        if (!valid(b,pc)) return false;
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
        current_slab=(current_slab+1)%slabs.size();
        auto& old=slabs[current_slab];
        links.fill({});
        for (auto pc : old.sites) {
            auto it=cache.find(pc);
            if (it!=cache.end() && it->second.slab==current_slab) cache.erase(it);
        }
        old.sites.clear();
        old.code->reset();
    }

    Block publish(Block block,std::span<const std::uint32_t> words) {
        if (slabs.empty() || slabs[current_slab].code->used()+16+words.size_bytes()>slab_bytes)
            next_slab();
        block.slab=static_cast<std::uint8_t>(current_slab);
        block.entry = std::bit_cast<jit::Entry>(slabs[current_slab].code->publish(words));
        counters.code_bytes += words.size_bytes();
        return block;
    }

    // nullopt means that a writer invalidated our snapshot. A stable,
    // unsupported opcode is the only normal empty block.
    std::optional<Block> translate(Va pc, Va remaining) {
        // Never speculate across a page boundary. An individual instruction
        // may straddle two pages, so both generations become dependencies.
        std::array<Decoded, 64> decoded;
        Block block;
        const auto page = memory.code_page(pc);
        block.generation = page.generation;
        block.guest_allocation = page.origin != MappingOrigin::Internal;
        block.shared = page.origin == MappingOrigin::MappedView;
        const auto limit = (pc & ~(page_size - 1)) + page_size;
        if (limit - pc < 15) block.last_generation = memory.generation(limit);
        std::array<std::uint8_t,64*15> source;
        const bool private_rx = !block.shared && (memory.rights(pc) & (Execute|Write|Guard)) == Execute;
        const bool cacheable = persistent && !block.guest_allocation && private_rx;
        if (cacheable) {
            const auto* hit=persistent->lookup(pc);
            // Never fetch beyond the current executable page or skip a
            // prefix-only budget. A changed instruction forces translation.
            if (hit && hit->length<=remaining && hit->source.size()<=source.size() &&
                hit->source.size()<=limit-pc) {
                memory.fetch(pc,source.data(),hit->source.size());
                if (std::equal(hit->source.begin(),hit->source.end(),source.begin()) && valid(block,pc)) {
                    block.length=hit->length;
                    // A long cold launch can recycle its JIT arena and
                    // republish a block saved earlier in this same run.
                    if (hit->from_disk) ++counters.persistent_hits;
                    else ++counters.cache_hits;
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
            if (at > limit) block.last = limit;
            if (jit::ends_block(d,private_rx)) break;
        }
        if (!valid(block, pc)) return std::nullopt;
        if (!block.length) return Block{};
        const auto instructions = std::span(decoded.data(),block.length);
        block.budget_prefix = block.length == remaining && !jit::ends_block(instructions.back(),private_rx);
        auto words = jit::lower(instructions);
        // Keep a checked general path in the same arena allocation. It
        // handles unaligned ranges, guards and inaccessible pages exactly at
        // the responsible instruction. Neither entry embeds a host pointer.
        auto fast = jit::lower_indexed_loop(instructions,block.read);
        if (fast.empty() && !block.last)
            fast = jit::lower_call_loop(memory,instructions,block.call_cost);
        if (!fast.empty()) {
            if (!valid(block,pc)) return std::nullopt;
            while (words.size() % 4) words.push_back(0xd503201f);
            block.fast_offset = static_cast<unsigned>(words.size()*sizeof(words[0]));
            words.insert(words.end(),fast.begin(),fast.end());
        }
        if (cacheable && !block.budget_prefix && !block.fast_offset && !block.last && at>pc && at-pc<=source.size()) {
            memory.fetch(pc,source.data(),at-pc);
            if (!valid(block,pc)) return std::nullopt;
            if (persistent->remember(pc,block.length,std::span(source.data(),at-pc),words))
                ++counters.persistent_stores;
        }
        ++counters.translations;
        if (block.guest_allocation) ++counters.guest_jit_blocks;
        return publish(block,words);
    }

public:
    Translator(Memory& memory, Counters& counters) : memory(memory), counters(counters) {}

    void attach(jit::CodeCache& store) { persistent=&store; }

    bool run(Cpu& cpu, Va remaining, Va service_limit) {
        const auto pc = cpu.rip;
        auto& link = links[(pc ^ (pc >> 9)) % links.size()];
        auto* target = link.pc == pc ? link.target : nullptr;
        if (!target) {
            if (const auto found = cache.find(pc); found != cache.end()) {
                target = &found->second;
                link = {pc,target};
            }
        }
        if (target) {
            if (!current(*target,pc)) {
                link = {};
                cache.erase(pc);
                ++counters.invalidations;
            } else if (target->length <= remaining &&
                       (!target->budget_prefix || target->length == remaining)) {
                ++counters.cache_hits;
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
                auto result = translate(cpu.rip,attempt < 8 ? remaining : 1);
                if (result && !result->entry) return false;
                if (result && current(*result,cpu.rip)) {
                    block=*result;
                    break;
                }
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
            const auto cached = block.budget_prefix ? cache.try_emplace(pc,block)
                                                    : cache.insert_or_assign(pc,block);
            link = {pc,&cached.first->second};
        }
        return dispatch(cpu,remaining,block,service_limit);
    }

private:
    bool dispatch(Cpu& cpu,Va remaining,const Block& first,Va service_limit) {
        // No cache insertion or arena retirement is possible here. Stop
        // before any callback, service, trap flag, generation change, or
        // block that would require decoding a shorter budget prefix.
        Memory::Batch access(memory);
        frame.batch=&access;
        struct Reset {
            jit::Frame& frame;
            ~Reset() { frame.batch=nullptr; }
        } reset{frame};
        auto used = execute(cpu,remaining,first);
        const auto limit = std::min<Va>(remaining,256);
        for (unsigned hop=1;hop<32 && used<limit && cpu.rip<service_limit && !(cpu.rflags&0x100);++hop) {
            const auto pc=cpu.rip;
            const auto& link=links[(pc ^ (pc >> 9)) % links.size()];
            const auto* next=link.target;
            if (link.pc!=pc || !next || !next->revision || next->fast_offset || next->budget_prefix ||
                next->length>limit-used || next->revision!=revision.load(std::memory_order_acquire)) break;
            ++counters.cache_hits;
            used += execute(cpu,limit-used,*next);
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
