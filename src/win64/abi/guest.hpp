#pragma once

#include "win64/engine.hpp"

#include <array>
#include <atomic>
#include <vector>
#include <functional>
#include <span>

namespace transmute::win64 {

// The top of the guest user range is reserved for explicit dispatch tokens.
inline constexpr Va service_base = 0x7fff00000000ull;
inline constexpr Va return_pc = 0x7fffffffffe0ull;
inline constexpr std::array argument_registers{Rcx, Rdx, R8, R9};

struct GuestThread {
    Memory& memory;
    Engine engine;
    Cpu cpu;
    Va instruction_limit;
    std::function<void(GuestThread&)> service;
    std::function<bool(GuestThread&, unsigned, Va, std::span<const Va>)> exception;
    std::atomic<bool>* stop{};
    unsigned exception_depth{};
    std::vector<Va> tls_allocations;
    Va service_count{}, callbacks{};
    bool exited{};
    std::uint32_t exit_code{};

    GuestThread(Memory& memory, Mode mode, Va limit)
        : memory(memory), engine(memory, mode), instruction_limit(limit) {}

    Va argument(unsigned index) const;
    void complete(Va result);
    Va call(Va address, std::span<const Va> arguments, bool nested = true);
};

} // namespace transmute::win64
