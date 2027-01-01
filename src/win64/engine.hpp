#pragma once

#include "win64/cpu.hpp"
#include "win64/jit/cache.hpp"
#include "win64/memory.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>

namespace transmute::win64 {

// A store that also keeps code from private memory of the program. Such code
// is at another address in each run (V8 copies its 2 MiB of builtins next to
// its heap), so the bytes of a page name it. The words are for one address
// that no program uses, from where the engine moves them to the real one.
class PageCodeCache : public jit::CodeCache {
public:
    // Made from the bytes of a page. Two pages may share one, since the engine
    // compares the guest bytes of every block that it gets.
    using Page = std::array<std::uint64_t,2>;
    struct Block {
        Page page{};
        std::uint32_t offset{}; // in the page
        unsigned length{};
        bool ordered{};
        std::vector<std::uint8_t> source;
        // The words to store, or none if they cannot be moved. Costs as much
        // as two translations. Any thread may do it, at any time.
        std::function<std::vector<std::uint32_t>()> lower;
    };
    using PageVisitor = std::function<bool(std::size_t page, std::uint32_t offset, const jit::CachedBlockView&)>;

    using jit::CodeCache::preload;
    using jit::CodeCache::remember;
    // How many blocks the first preload will probably offer, or zero if the
    // store cannot tell before the program is loaded.
    virtual std::size_t expected() const { return 0; }
    virtual void remember(Block&& block) = 0;
    // Offer the stored blocks of these pages, one page after the other, and
    // those of a page just once each. A false result ends it.
    virtual void preload(std::span<const Page> pages, bool ordered, const PageVisitor& visit) = 0;
};

// `--profile`: where the time of one run goes. main() turns it on before the
// first Runtime exists. While it is off, each C++ site costs one untaken
// branch. The emitted code is the same either way.
struct Profiler {
    // One stretch of the main thread's work. A phase that starts again
    // inside itself counts once.
    struct Phase {
        std::uint64_t ns{};
        bool open{};
    };
    bool enabled{};
    Phase runtime_ctor, load, dll_init, cache_load, run, cache_save, teardown; // load contains dll_init
    // Any guest thread may draw.
    std::atomic<std::uint64_t> metal_pipelines{}, metal_pipeline_ns{}, metal_wait_ns{};
    // The part of Counters::decode_lower_ns, over all threads, that went into
    // finding, checking and linking stored blocks. The rest is for new ones.
    std::atomic<std::uint64_t> restore_ns{};

    static std::uint64_t now() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // The start of a measurement, zero when nothing is measured.
    std::uint64_t clock() const { return enabled ? now() : 0; }

    class Span {
        Phase* phase_{};
        std::uint64_t start_{};
    public:
        explicit Span(Phase& phase);
        ~Span() {
            if (!phase_) return;
            phase_->ns += now() - start_;
            phase_->open = false;
        }
        Span(const Span&) = delete;
        Span& operator=(const Span&) = delete;
    };
};
inline Profiler profiler;
inline Profiler::Span::Span(Phase& phase) {
    if (!profiler.enabled || phase.open) return;
    phase.open = true;
    phase_ = &phase;
    start_ = now();
}

enum class Mode { Interpreter, Jit };
struct Counters {
    std::uint64_t interpreted{}, jit_blocks{}, jit_instructions{}, fallback{};
    // Subtotals for code fetched from private guest allocations. A new
    // translation after patching the same PC is a new guest JIT block.
    std::uint64_t guest_jit_blocks{}, guest_jit_instructions{};
    std::uint64_t translations{}, cache_hits{}, invalidations{}, code_bytes{};
    std::uint64_t persistent_hits{}, persistent_stores{}, translation_retries{};
    std::uint64_t indexed_blocks{}, indexed_misses{};
    std::uint64_t fp_loops{}, fp_misses{};
    std::uint64_t call_regions{}, call_misses{};
    std::uint64_t native_links{}; // guest block transitions without C++ dispatch

    // The rest is counted under --profile only and stays zero otherwise.
    // Host code bytes are code_bytes above; both include restored blocks.
    std::uint64_t decode_lower_ns{}; // translation, or the check of a restored block, without publication
    std::uint64_t publish_ns{}, arena_publishes{}, slab_recycles{}, guest_code_bytes{};
    // Why each run of the native chain came back to C++: one reason per run.
    std::uint64_t exit_untranslated{};  // no translation of the target yet
    std::uint64_t exit_slot_conflict{}; // the target's link slot holds another block
    std::uint64_t exit_unlinked{};      // the target's link slot is still empty
    std::uint64_t exit_guest_code{};    // target in memory the program allocated or mapped
    std::uint64_t exit_straddling{};    // target decoded from two pages
    std::uint64_t exit_loop{};          // target has a special loop entry
    std::uint64_t exit_stale_rev{};     // code changed since the target was validated
    std::uint64_t exit_budget{};        // the target exceeds the instructions left
    std::uint64_t exit_hops{};          // hop limit, including single-block callers
    std::uint64_t exit_service{};       // service call or callback return
    std::uint64_t exit_trap_or_fault{}; // fault, trap or single step
    // Calls from emitted code. slow_mem_calls are the accesses of a chain that
    // miss its page table and TLB. Not included: accesses after a helper has
    // released the VM lock in the same chain, and those of standalone blocks.
    std::uint64_t vector_io_calls{}, commit_fp_calls{}, flag_helper_calls{}, slow_mem_calls{};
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
    void attach(PageCodeCache& cache);
    // Optional, non-reentrant. Return true only after completing a service
    // and when execution may continue immediately at the new PC. False
    // yields the current CPU to the outer dispatch loop.
    using Service = std::function<bool(Cpu&, Va)>;
    void bind_services(Service service);
    // Deliver a throwing service outside the JIT and outside the instruction
    // fault handlers. Never unwind through native code or replay the call.
    struct ServiceFailure { std::exception_ptr error; };
    // A nonzero limit permits following cached direct edges strictly
    // below the first service token. Single-block callers keep the default.
    void step(Cpu& cpu, std::uint64_t remaining, Va service_limit = 0);
    const Counters& counters() const { return counters_; }

private:
    class Translator;
    Memory& memory_;
    std::unique_ptr<Translator> jit_; // may have served an earlier thread of this Memory
    Counters interpreter_;
    Counters& counters_; // of jit_, if any
};

} // namespace transmute::win64
