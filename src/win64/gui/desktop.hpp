#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <optional>

namespace transmute::win64::desktop {

// Native virtual mode shared with DXGI. USER32 can select a smaller mode
// per guest without querying a host display, pointer or user preferences.
inline constexpr offscreen::Rect screen{0, 0, 1920, 1080};
inline constexpr offscreen::Rect work{0, 0, 1920, 1040};
inline constexpr unsigned dpi = 96, depth = 32, frequency = 60;
inline constexpr char adapter[] = "\\\\.\\DISPLAY1";
inline constexpr Va monitor = 0x5fffe;
inline constexpr Va window = 0x5fffd;
inline constexpr Va brush_base = 0x5ff00;
inline constexpr unsigned color_count = 31;

inline constexpr offscreen::Rect work_area(offscreen::Rect bounds) {
    bounds.bottom -= screen.bottom - work.bottom;
    return bounds;
}

// The width of each edge that the borders, caption and a menu bar add around
// the client area of a window, as used by AdjustWindowRectEx.
offscreen::Rect frame(unsigned style, unsigned extended, bool menu, unsigned resolution = dpi);
unsigned system_metric(int index, offscreen::Rect bounds);

unsigned color(unsigned index);
// SetSysColors and SetCaretBlinkTime change the session-wide values.
void set_color(unsigned index, unsigned value);
void set_caret_blink(unsigned milliseconds);
unsigned device_caps(int index, offscreen::Rect bounds = screen);
bool supports(std::string_view name);
std::optional<Va> dispatch(std::string_view name, Call& call, offscreen::Rect bounds = screen);

} // namespace transmute::win64::desktop
