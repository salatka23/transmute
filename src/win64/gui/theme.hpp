#pragma once

#include "win64/abi/call.hpp"

#include <algorithm>
#include <optional>
#include <string_view>

namespace transmute::win64::theme {

constexpr unsigned invalid_arg = 0x80070057u, invalid_handle = 0x80070006u;
constexpr unsigned composition_disabled = 0x80263001u;

// The offscreen display advertises classic rendering: no composition, theme
// resources or active transitions. A window may still set its associations
// and receive WM_THEMECHANGED, as it would when disabling styles at runtime.
struct State {
    std::u16string app, classes;
    unsigned texture{}, color_key{}, alpha{255}, layer_flags{};
};

inline bool supports(std::string_view name) {
    constexpr std::string_view entries[]{
        "DwmSetWindowAttribute", "SetWindowTheme", "SetLayeredWindowAttributes",
        "OpenThemeData", "CloseThemeData", "EnableThemeDialogTexture", "DrawThemeParentBackground",
        "BeginBufferedAnimation", "EndBufferedAnimation", "BufferedPaintRenderAnimation",
        "BufferedPaintStopAllAnimations", "GetThemeBackgroundContentRect", "GetThemeColor",
        "GetThemeFont", "GetThemePartSize", "GetThemeTransitionDuration",
        "DrawThemeBackground", "DrawThemeTextEx"
    };
    return std::ranges::find(entries, name) != std::end(entries);
}

inline std::optional<Va> classic(std::string_view name, Call& c) {
    if (name == "OpenThemeData" || name == "BufferedPaintRenderAnimation") return 0;
    if (name == "BeginBufferedAnimation") {
        if (c.arg(6)) c.memory.write(c.arg(6), Va{});
        if (c.arg(7)) c.memory.write(c.arg(7), Va{});
        return 0;
    }
    // No HTHEME or HANIMATIONBUFFER can have been issued on this display.
    if (name == "EndBufferedAnimation" || name == "CloseThemeData" ||
        name == "DrawThemeBackground" || name == "DrawThemeTextEx" ||
        name.starts_with("GetTheme")) return invalid_handle;
    return {};
}

} // namespace transmute::win64::theme
