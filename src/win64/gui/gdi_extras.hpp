#pragma once

// Small gdi32 entry points that reuse existing services: SetPixelV,
// LineDDA, ResetDC, the obsolete FixBrushOrgEx, and CreateScalableFontResource,
// which fails because the offscreen GDI installs no font resources.

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <functional>
#include <string_view>

namespace transmute::win64::gdi::extras {

inline bool supports(std::string_view name) {
    constexpr std::string_view names[]{"SetPixelV", "LineDDA", "ResetDCW", "ResetDCA", "FixBrushOrgEx",
                                     "CreateScalableFontResourceW", "CreateScalableFontResourceA"};
    return std::ranges::find(names, name) != std::end(names);
}

// `invoke` runs another gdi32 export with the same arguments; `known`
// reports whether a DC handle exists.
inline Va dispatch(std::string_view name, Call& c, const std::function<Va(std::string_view)>& invoke,
                   const std::function<bool(Va)>& known) {
    if (name == "SetPixelV") return invoke("SetPixel") != 0xffffffffu;
    if (name == "ResetDCW" || name == "ResetDCA") {
        // Display and memory DCs keep their attributes; there is no
        // printer driver to reinitialize.
        if (!known(c.arg(0))) { c.error(6); return 0; }
        return c.arg(0);
    }
    if (name == "FixBrushOrgEx") return 0; // documented as not implemented
    if (name.starts_with("CreateScalableFontResource")) { c.error(5); return 0; } // ERROR_ACCESS_DENIED
    // LineDDA: every point from the start up to, not including, the end.
    const int x0 = int(c.arg(0)), y0 = int(c.arg(1)), x1 = int(c.arg(2)), y1 = int(c.arg(3));
    const Va proc = c.arg(4), data = c.arg(5);
    if (!proc) return 1;
    const int dx = std::abs(x1 - x0), dy = std::abs(y1 - y0);
    const int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    const int steps = std::max(dx, dy);
    int x = x0, y = y0, error = (dx > dy ? dx : -dy) / 2;
    for (int i = 0; i < steps; ++i) {
        const std::array<Va, 3> args{Va(std::uint32_t(x)), Va(std::uint32_t(y)), data};
        c.callback(proc, args);
        const int e = error;
        if (e > -dx) { error -= dy; x += sx; }
        if (e < dy) { error += dx; y += sy; }
    }
    return 1;
}

} // namespace transmute::win64::gdi::extras
