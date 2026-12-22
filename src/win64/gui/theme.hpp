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
    unsigned texture{}, color_key{}, alpha{}, layer_flags{}, nonclient{};
    bool layered{}; // SetLayeredWindowAttributes was called
};

inline bool supports(std::string_view name) {
    constexpr std::string_view entries[]{
        "DwmSetWindowAttribute", "SetWindowTheme", "SetLayeredWindowAttributes",
        "OpenThemeData", "CloseThemeData", "EnableThemeDialogTexture", "DrawThemeParentBackground",
        "BeginBufferedAnimation", "EndBufferedAnimation", "BufferedPaintRenderAnimation",
        "BufferedPaintStopAllAnimations", "GetThemeBackgroundContentRect", "GetThemeColor",
        "GetThemeFont", "GetThemePartSize", "GetThemeTransitionDuration",
        "DrawThemeBackground", "DrawThemeBackgroundEx", "DrawThemeTextEx", "DrawThemeText", "GetThemeInt", "GetThemeMargins",
        "IsThemeBackgroundPartiallyTransparent", "GetCurrentThemeName", "GetThemeSysFont", "GetThemeBool",
        "GetThemeEnumValue", "GetThemeSysColor", "GetThemeBackgroundExtent", "GetThemeBackgroundRegion",
        "GetThemePropertyOrigin", "IsThemePartDefined", "SetWindowThemeAttribute",
        "GetThemeSysSize", "GetThemeSysBool", "GetThemeSysColorBrush", "GetThemeSysInt", "GetThemeSysString",
        "DrawThemeEdge", "DrawThemeIcon", "GetThemeRect", "GetThemePosition", "GetThemeString",
        "GetThemeFilename", "GetThemeMetric", "HitTestThemeBackground", "GetThemeTextExtent",
        "GetThemeTextMetrics", "GetThemeAppProperties", "SetThemeAppProperties", "GetWindowTheme",
        "IsThemeDialogTextureEnabled", "OpenThemeDataEx", "OpenThemeDataForDpi", "BufferedPaintInit",
        "BufferedPaintUnInit", "BeginBufferedPaint", "EndBufferedPaint", "GetBufferedPaintBits",
        "GetBufferedPaintDC", "GetBufferedPaintTargetDC", "GetBufferedPaintTargetRect", "BufferedPaintClear",
        "BufferedPaintSetAlpha",
        "DwmGetWindowAttribute", "DwmDefWindowProc", "DwmEnableBlurBehindWindow", "DwmExtendFrameIntoClientArea"
    };
    return std::ranges::find(entries, name) != std::end(entries);
}

inline std::optional<Va> classic(std::string_view name, Call& c) {
    if (name == "OpenThemeData" || name == "OpenThemeDataEx" || name == "OpenThemeDataForDpi" ||
        name == "BufferedPaintRenderAnimation" || name == "GetWindowTheme" ||
        name == "IsThemeDialogTextureEnabled" || name == "GetThemeAppProperties" ||
        name == "SetThemeAppProperties") return 0;
    // Buffered painting is unavailable; callers paint the target directly.
    if (name == "BufferedPaintInit" || name == "BufferedPaintUnInit") return 0;
    if (name == "BeginBufferedPaint") {
        if (c.arg(4)) c.memory.write(c.arg(4), Va{});
        return 0;
    }
    if (name == "GetBufferedPaintDC" || name == "GetBufferedPaintTargetDC") return 0;
    if (name == "EndBufferedPaint" || name == "GetBufferedPaintBits" || name == "GetBufferedPaintTargetRect" ||
        name == "BufferedPaintClear" || name == "BufferedPaintSetAlpha") return invalid_handle;
    if (name == "BeginBufferedAnimation") {
        if (c.arg(6)) c.memory.write(c.arg(6), Va{});
        if (c.arg(7)) c.memory.write(c.arg(7), Va{});
        return 0;
    }
    // No theme parts exist, so none is defined or partially transparent.
    if (name == "IsThemeBackgroundPartiallyTransparent" || name == "IsThemePartDefined") return 0;
    if (name == "GetCurrentThemeName") {
        // (name, chars, colour, chars, size, chars): no visual style is loaded.
        for (int i = 0; i < 6; i += 2)
            if (c.arg(i) && c.arg(i + 1)) c.memory.write<char16_t>(c.arg(i), 0);
        return 0x80070490u; // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
    }
    if (name == "DwmDefWindowProc") {
        // Without composition DWM handles no caption hit-testing for anyone.
        if (c.arg(4)) c.memory.write<Va>(c.arg(4), 0);
        return 0;
    }
    // No HTHEME or HANIMATIONBUFFER can have been issued on this display.
    if (name == "EndBufferedAnimation" || name == "CloseThemeData" ||
        name == "DrawThemeBackground" || name == "DrawThemeBackgroundEx" || name == "DrawThemeTextEx" || name == "DrawThemeText" ||
        name == "DrawThemeEdge" || name == "DrawThemeIcon" || name == "HitTestThemeBackground" ||
        name.starts_with("GetTheme")) return invalid_handle;
    return {};
}

} // namespace transmute::win64::theme
