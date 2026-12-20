#pragma once

#include "win64/cpu.hpp"
#include "win64/loader/pe.hpp"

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
void read_context(const Memory& memory, Va address, Cpu& cpu);
void write_exception_record(Memory& memory, Va address, const SehException& record);
SehException read_exception_record(const Memory& memory, Va address);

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
