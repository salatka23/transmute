#pragma once

#include "win64/jit/block.hpp"
#include <array>
#include <optional>

namespace transmute::win64::jit {

// One condition, two straight paths and a common loop latch. Only local
// direct calls to register-only leaves can use the implicit stack slot.
struct CallRegion {
    std::vector<Decoded> code;
    std::size_t fall{}, taken{}, join{};
    unsigned condition{};
    std::array<unsigned,2> cost{};
    std::array<Va,2> return_pc{};
};

std::optional<CallRegion> analyze_calls(const Memory& memory, std::span<const Decoded> head);

} // namespace transmute::win64::jit
