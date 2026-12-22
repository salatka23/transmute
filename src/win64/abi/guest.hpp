#pragma once

#include "win64/engine.hpp"

#include <array>
#include <atomic>
#include <vector>
#include <functional>
#include <span>

namespace transmute::win64 {
namespace cxx { struct ActiveCatch; }

// The top of the guest user range is reserved for explicit dispatch tokens.
inline constexpr Va service_base = 0x7fff00000000ull;
inline constexpr Va return_pc = 0x7fffffffffe0ull;
inline constexpr std::array argument_registers{Rcx, Rdx, R8, R9};

// Prototyped Win64 calls select a register by argument position. A zero
// width keeps that integer register (or RAX for the return). Widths 4/8
// select scalar float/double in XMM0..3, including XMM0 for the return.
struct CallbackFp {
    std::array<std::uint8_t,4> slot_bytes{};
    std::uint8_t result_bytes{};
};

// A native service can transfer control to a caller above an active guest
// callback. Propagate only through C++ dispatcher frames, never emitted code.
struct GuestTransfer : std::runtime_error {
    Cpu context;
    explicit GuestTransfer(const Cpu& state)
        : std::runtime_error("continuation outside guest stack"), context(state) {}
};

// A fast-fail is a noncontinuable second-chance failure. Unwind native
// dispatchers straight to the process boundary, bypassing guest handlers.
struct GuestFastFail {
    static constexpr std::uint32_t code = 0xc0000409;
    Va address;
    Va reason;
};

struct GuestThread {
    Memory& memory;
    Engine engine;
    Cpu cpu;
    // The guest stack is a separate address range even inside reentrant
    // callbacks. Do not derive trusted VM bounds from a guest-writable TEB.
    struct Stack {
        Va bottom{},top{},guard{};
        unsigned guarantee{};
        bool exhausted{};
    } stack;
    Va instruction_limit;
    std::function<void(GuestThread&)> service;
    // Whether a service's address holds code that the program has written
    // there, to be run like any other. Asked only once `patched` is set.
    std::function<bool(Va)> code_at;
    const std::atomic<bool>* patched{};
    std::function<bool(GuestThread&, unsigned, Va, std::span<const Va>)> exception;
    std::atomic<bool>* stop{};
    // Raised by thread control while another thread asks this one to suspend
    // or has edited its context. The hook runs only at an instruction boundary
    // or after a service completes, never inside emitted code.
    const std::atomic<bool>* attention{};
    std::function<void(GuestThread&)> attend;
    // Exceptions and unwinds in progress. A catch that throws again nests two
    // levels in the one before, so recursion with `throw;` goes deep.
    static constexpr unsigned exception_limit = 64;
    unsigned exception_depth{};
    // A page of the thread for the records of the next level.
    Va exception_page();
    const Cpu* exception_origin{};
    const cxx::ActiveCatch* active_catch{};
    // Guest int counting C++ exceptions thrown but not yet caught on this
    // thread (vcruntime's __processing_throw), or 0 before the first throw.
    Va uncaught_cell{};
    // The thread's CRT errno cell once a program has asked for it, or 0.
    Va errno_cell{};
    // _set_se_translator: the guest translator and a per-thread area for
    // the EXCEPTION_POINTERS passed to it (16 bytes per nesting level).
    struct {
        Va handler{}, pointers{};
    } se_translator;

    // Nested Win64 callbacks have no guest return address for the intervening
    // native service. Retain the suspended invocation only while it is live.
    struct CallbackFrame {
        Va sp;
        const Cpu& caller;
        const CallbackFrame* previous;
        bool guarded; // an exception ends the callback instead of passing it
    };
    const CallbackFrame* bridge{};
    bool unwind_bridge(Cpu& cursor) const;
    bool guarded_bridge(const Cpu& cursor) const;
    // True when the guest has moved RSP above the innermost callback frame
    // on the same stack without returning through it, for example a
    // context restore performed entirely in guest code.
    bool abandoned_bridge() const;
    Va service_count{}, callbacks{};
    bool exited{};
    std::uint32_t exit_code{};

    GuestThread(Memory& memory, Mode mode, Va limit)
        : memory(memory), engine(memory, mode), instruction_limit(limit) {}

    Va argument(unsigned index) const;
    void complete(Va result);
    void run_until_return();
    Va call(Va address, std::span<const Va> arguments, bool nested = true, const Cpu* unwind_caller = nullptr);
    // As if the callback ran inside __try/__except(EXCEPTION_EXECUTE_HANDLER):
    // an exception it does not handle ends it with the result zero.
    Va call_guarded(Va address, std::span<const Va> arguments);
    Va call_fp(Va address, std::span<const Va> arguments, const CallbackFp& layout);

    // Entry state of a thread procedure (at most four register arguments)
    // without touching guest memory, and its execution from an arbitrary
    // context. The caller stores the return token at [RSP] before entering.
    Cpu entry_context(Va address, std::span<const Va> arguments) const;
    Va enter(const Cpu& context);

private:
    Va invoke(Va address, std::span<const Va> arguments, bool nested, const Cpu* unwind_caller,
              const CallbackFp* layout, bool guarded = false);
};

} // namespace transmute::win64
