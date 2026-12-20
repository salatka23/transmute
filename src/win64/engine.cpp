#include "win64/engine.hpp"

#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/block.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <unordered_map>

namespace transmute::win64 {

class Engine::Translator {
    struct Block {
        jit::Entry entry{};
        Va generation{}, last_generation{};
        Va last{};
        unsigned length{};
    };

    Memory& memory;
    Counters& counters;
    std::unique_ptr<JitArena> arena = std::make_unique<JitArena>();
    std::unordered_map<Va, Block> cache;

    bool valid(const Block& b, Va pc) const {
        return b.generation && b.generation == memory.generation(pc) &&
            (!b.last || b.last_generation == memory.generation(b.last));
    }

    Block translate(Va pc, Va remaining) {
        // Never speculate across a page boundary. An individual instruction
        // may straddle two pages, so both generations become dependencies.
        std::array<Decoded, 64> decoded;
        Block block;
        block.generation = memory.generation(pc);
        const auto limit = (pc & ~(page_size - 1)) + page_size;
        if (limit - pc < 15) block.last_generation = memory.generation(limit);
        auto at = pc;
        while (block.length < std::min<Va>(decoded.size(), remaining)) {
            if (block.length && (at >= limit || limit - at < 15)) break;
            auto& d = decoded[block.length];
            try {
                d = decode(memory, at);
            } catch (const std::runtime_error&) {
                if (!block.length) throw;
                break; // retire the valid prefix before reporting a decode fault
            }
            if (!jit::supported(d)) break;
            ++block.length;
            at = d.next;
            if (at > limit) block.last = limit;
            if (jit::ends_block(d)) break;
        }
        if (!block.length || !valid(block, pc)) return {};
        const auto words = jit::lower(std::span(decoded.data(), block.length));
        if (arena->used() + 16 + words.size() * sizeof(words[0]) > arena->capacity()) {
            // Generated code never recurses into this translator. There are
            // no live entries on the host stack when a slab is retired.
            cache.clear();
            arena.reset();
            arena = std::make_unique<JitArena>();
        }
        block.entry = std::bit_cast<jit::Entry>(arena->publish(words));
        counters.code_bytes += words.size() * sizeof(words[0]);
        ++counters.translations;
        return block;
    }

public:
    Translator(Memory& memory, Counters& counters) : memory(memory), counters(counters) {}

    bool run(Cpu& cpu, Va remaining) {
        Block block;
        if (const auto found = cache.find(cpu.rip); found != cache.end()) {
            if (!valid(found->second, cpu.rip)) {
                cache.erase(found);
                ++counters.invalidations;
            } else if (found->second.length <= remaining) {
                block = found->second;
                ++counters.cache_hits;
            }
        }
        if (!block.entry) {
            block = translate(cpu.rip, remaining);
            if (!block.entry) return false;
            cache.insert_or_assign(cpu.rip, block);
        }
        std::exception_ptr failure;
        // Region polling also bounds time to observe code invalidation by
        // another thread. Never round a partial instruction budget up.
        auto frame = jit::frame(memory, failure, std::min<Va>(4096, remaining / block.length));
        const auto executed = block.entry(&cpu, &frame);
        ++counters.jit_blocks;
        counters.jit_instructions += executed;
        if (failure) std::rethrow_exception(failure);
        if (!executed || executed > remaining) throw std::logic_error("invalid JIT progress");
        return true;
    }
};

Engine::Engine(Memory& memory, Mode mode) : memory_(memory) {
    if (mode == Mode::Jit) jit_ = std::make_unique<Translator>(memory_, counters_);
}
Engine::~Engine() = default;

void Engine::step(Cpu& cpu, Va remaining) {
    if (!remaining) throw std::runtime_error("guest instruction limit reached");
    if (jit_ && jit_->run(cpu, remaining)) return;
    auto d = decode(memory_, cpu.rip);
    interpret(cpu, memory_, d);
    ++counters_.interpreted;
    if (jit_) ++counters_.fallback;
}

} // namespace transmute::win64
