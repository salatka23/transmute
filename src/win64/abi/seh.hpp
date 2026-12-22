#pragma once

#include "win64/cpu.hpp"
#include "win64/loader/pe.hpp"

#include <span>

namespace transmute::win64 {

struct SehModule {
    Va base{};
    std::uint32_t size{};
    PeDirectory exceptions{};
    Va dynamic_table{}; // guest VA of an externally registered RUNTIME_FUNCTION array
};

struct SehException {
    std::uint32_t code{}, flags{};
    Va address{};
    std::vector<Va> arguments;
    Va nested{};
};

using SehLookup = std::function<std::optional<SehModule>(Va pc)>;
struct SehCallbacks {
    SehLookup lookup;
    // Receives a guest handler VA or its resolved import target. Only the
    // runtime can identify which service implements __C_specific_handler.
    std::function<bool(Va)> is_c_specific;
    std::function<Va(Va target, std::span<const Va> arguments)> invoke;
    std::function<bool(Cpu& cursor)> unwind_bridge{};
    // __C_specific_handler_noexcept: the same scope table, but an exception
    // that no scope of the function handles calls `terminate`.
    std::function<bool(Va)> is_noexcept{};
    std::function<void()> terminate{};
    // True at the host's return from a callback that handles every exception.
    std::function<bool(const Cpu& cursor)> guarded_bridge{};
};

struct SehFrame {
    Cpu caller;
    Va function_entry{}, establisher{}, handler{}, handler_data{};
    unsigned flags{};
    // Addresses of restored values for RtlVirtualUnwind's optional output.
    Va saved_xmm[16]{}, saved_gpr[16]{};
};

inline constexpr std::size_t context_size = 0x4d0;
inline constexpr std::size_t exception_record_size = 0x98;
inline constexpr std::size_t seh_scratch_size = 4096;

void write_context(Memory& memory, Va address, const Cpu& cpu);
// RtlVirtualUnwind and RtlRestoreContext consume every register of the
// record; `all` ignores ContextFlags as they do.
void read_context(const Memory& memory, Va address, Cpu& cpu, bool all = false);

// CONTEXT_AMD64 flag groups (public winnt.h values).
namespace context_flag {
inline constexpr unsigned amd64 = 0x100000, control = 1, integer = 2, segments = 4,
                          floating_point = 8, debug_registers = 0x10, xstate = 0x40;
inline constexpr unsigned groups = control | integer | segments | floating_point | debug_registers;
// CET and the exception-state bits carry no register groups here.
inline constexpr unsigned ignored = 0x80 | 0xf8000000u;
}

// Group-selective conversion between a thread's CPU and a CONTEXT image, used
// by GetThreadContext/SetThreadContext. Fields outside the requested groups
// are left untouched. Segment selectors are synthetic, debug registers read as
// zero and are ignored on write, and EFLAGS keeps only user-writable bits
// (IOPL stays zero, IF set).
void capture_context(const Cpu& cpu, unsigned flags, std::span<std::uint8_t, context_size> image);
void install_context(Cpu& cpu, unsigned flags, std::span<const std::uint8_t, context_size> image);
// CONTEXT_XSTATE: a CONTEXT_EX descriptor follows the CONTEXT record and
// names an XSAVE header plus feature areas. Only AVX (feature 2, the upper
// YMM halves in the standard 256-byte layout) is enabled.
inline constexpr std::uint64_t xstate_enabled = 7; // x87, SSE, AVX
inline constexpr Va xstate_avx_offset = 64, xstate_size = 64 + 256;
Va xstate_area(const Memory& memory, Va context); // 0 when absent or too small
// Copy the AVX state selected by the area's mask. A capture records which
// requested features it stored in the mask.
void capture_xstate(Memory& memory, Va context, const Cpu& cpu);
void install_xstate(const Memory& memory, Va context, Cpu& cpu);
void write_exception_record(Memory& memory, Va address, const SehException& record);
SehException read_exception_record(const Memory& memory, Va address);

// Whether the function at `pc` names an exception or termination handler.
bool has_handler(const Memory& memory, const SehModule& module, Va pc);
Va lookup_runtime_function(const Memory& memory, const SehModule& module, Va pc);
SehFrame virtual_unwind(const Memory& memory, const SehModule& module, const Cpu& cpu,
                        Va function_entry = 0);

// Reserve one distinct guest RW scratch page per nested dispatch. A handled
// exception resumes at an edited guest context or at the accepting scope's
// jump target. An unsuccessful search leaves the input CPU unchanged.
bool dispatch_seh(Cpu& cpu, Memory& memory, const SehException& exception,
                  const SehCallbacks& callbacks, Va scratch, std::size_t scratch_size);

// Second pass for RtlUnwindEx. Validate the entire target walk before
// invoking termination handlers, then install the target's register state.
void unwind_seh(Cpu& cpu, Memory& memory, const SehException& exception,
                const SehCallbacks& callbacks, Va scratch, Va frame, Va ip, Va result,
                Va record = 0, Va history = 0);

} // namespace transmute::win64
