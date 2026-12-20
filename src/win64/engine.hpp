#pragma once

#include "win64/cpu.hpp"
#include "win64/memory.hpp"

#include <filesystem>
#include <memory>

namespace transmute::win64 {

namespace jit { class CodeCache; }

enum class Mode { Interpreter, Jit };
struct Counters {
    std::uint64_t interpreted{}, jit_blocks{}, jit_instructions{}, fallback{};
    std::uint64_t translations{}, cache_hits{}, invalidations{}, code_bytes{};
    std::uint64_t persistent_hits{}, persistent_stores{};
    std::uint64_t indexed_blocks{}, indexed_misses{};
    std::uint64_t call_regions{}, call_misses{};
    std::uint64_t instructions() const { return interpreted + jit_instructions; }
};

// Each guest thread owns an engine. The VM can be shared across engines.
// Service traps, callbacks, guest exception dispatch and exit are outside
// instruction execution and never use the host to execute a guest pointer.
class Engine {
public:
    Engine(Memory& memory, Mode mode);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void attach(jit::CodeCache& cache);
    void step(Cpu& cpu, std::uint64_t remaining);
    const Counters& counters() const { return counters_; }

private:
    class Translator;
    Memory& memory_;
    std::unique_ptr<Translator> jit_;
    Counters counters_;
};

} // namespace transmute::win64
