#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <optional>

namespace transmute::win64::desktop {

// Process-local virtual display. These never query the host display, pointer,
// keyboard state, user preferences, or other applications' windows.
inline constexpr offscreen::Rect screen{0, 0, 1920, 1080};
inline constexpr offscreen::Rect work{0, 0, 1920, 1040};
inline constexpr unsigned dpi = 96;
inline constexpr Va monitor = 0x5fffe;
inline constexpr Va brush_base = 0x5ff00;
inline constexpr unsigned color_count = 31;

unsigned color(unsigned index);
unsigned device_caps(int index);
bool supports(std::string_view name);
std::optional<Va> dispatch(std::string_view name, Call& call);

} // namespace transmute::win64::desktop
