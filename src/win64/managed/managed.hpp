#pragma once

#include "win64/loader/pe.hpp"

namespace transmute::win64::managed {

// The CLI interpreter never holds host library or function pointers for
// guest imports. Runtime lookup and the Win64 call boundary remain shared
// with native PE modules.
struct Host {
    std::function<void(std::string_view)> write;
    std::function<Va(std::string_view dll, std::string_view symbol, std::span<const Va>)> invoke;
    std::function<void(Va)> progress{}; // cumulative IL count for cancellation and shared budgets
};

struct Result {
    std::uint32_t exit_code{};
    Va instructions{}, methods{}, native_calls{}, allocations{};
};

Result execute(const Memory& memory, Va image_base, std::uint32_t image_size, PeDirectory cli,
               std::span<const std::string> arguments, Va budget, const Host& host);

} // namespace transmute::win64::managed
