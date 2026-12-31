#pragma once

#include "win64/memory.hpp"

namespace transmute::win64::guard_layout {

// Only placement preferences for the opt-in guarded window. Keep the
// usual image bases below these ranges. Fixed requests still win and
// large or crowded allocations can use the full, ordinary VA ranges.
constexpr Va gib = Va{1} << 30;
constexpr Va heap = 32 * gib, allocations = 40 * gib, stacks = 56 * gib, end = 64 * gib;

} // namespace transmute::win64::guard_layout
