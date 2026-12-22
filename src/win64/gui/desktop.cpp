#include "win64/gui/desktop.hpp"
#include "win64/gui/display.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

namespace transmute::win64::desktop {
namespace {

using offscreen::Rect;
using Word = std::uint32_t;
struct Point { int x, y; };

constexpr std::string_view names[]{
    "DwmGetColorizationColor", "DwmIsCompositionEnabled", "DwmFlush", "DwmEnableMMCSS", "DwmGetCompositionTimingInfo",
    "IsThemeActive", "IsAppThemed",
    "GetSystemMetrics", "GetSystemMetricsForDpi", "GetDpiForSystem", "GetCaretBlinkTime",
    "GetSysColor", "GetSysColorBrush", "SystemParametersInfoW", "SystemParametersInfoA",
    "SystemParametersInfoForDpi", "GetAutoRotationState",
    "MonitorFromPoint", "MonitorFromRect", "GetMonitorInfoW", "GetMonitorInfoA",
    "SetRect", "SetRectEmpty", "IsRectEmpty", "CopyRect", "EqualRect", "PtInRect",
    "OffsetRect", "InflateRect", "IntersectRect", "UnionRect", "SubtractRect", "AdjustWindowRectEx",
    "AdjustWindowRect", "AdjustWindowRectExForDpi", "GetThemeSysFont", "GetThemeSysColor",
    "GetThemeSysSize", "GetThemeSysBool", "GetThemeSysColorBrush", "GetThemeSysInt"
};

unsigned scale(unsigned pixels, unsigned resolution) {
    return (pixels * resolution + dpi / 2) / dpi;
}

unsigned metric(int i, Rect bounds = screen, unsigned resolution = dpi) {
    const auto area = work_area(bounds);
    auto scaled = [=](unsigned pixels) { return scale(pixels, resolution); };
    switch (i) {
    case 0: case 78: return bounds.right;
    case 1: case 79: return bounds.bottom;
    case 2: case 3: case 9: case 10: case 20: case 21: return scaled(17);
    case 4: return scaled(22) + 1;
    case 5: case 6: return std::max(1u, scaled(1));
    case 19: case 75: case 80: case 81: return 1;
    case 7: case 8: return 3;
    case 11: case 12: case 13: case 14: return scaled(32);
    case 15: return scaled(19) + 1;
    case 16: return area.right;
    case 17: return area.bottom - std::min(unsigned(area.bottom), scaled(23));
    case 28: case 34: return scaled(136);
    case 29: case 35: return scaled(39);
    case 30: return scaled(36);
    case 31: return scaled(22);
    case 32: case 33: return 3 + std::max(1u, scaled(1));
    case 36: case 37: case 68: case 69: case 92: return scaled(4);
    case 38: case 39: return scaled(75);
    case 43: return 3;
    case 45: case 46: return 2;
    case 47: case 57: return scaled(154) + 6;
    case 48: case 58: return scaled(22) + 6;
    case 49: case 50: return scaled(16);
    case 51: return scaled(22) + 1;
    case 52: case 53: return scaled(22);
    case 54: case 55: return scaled(19);
    case 59: return bounds.right + 4 + 2 * (metric(32, bounds, resolution) + metric(92, bounds, resolution));
    case 60: return bounds.bottom + 4 + 2 * (metric(33, bounds, resolution) + metric(92, bounds, resolution));
    case 61: return area.right + 2 * (metric(32, bounds, resolution) + metric(92, bounds, resolution));
    case 62: return area.bottom + 2 * (metric(33, bounds, resolution) + metric(92, bounds, resolution));
    case 71: case 72: return scaled(15);
    default: return 0;
    }
}

template<class Char>
struct LogFont {
    int height{-12}, width{}, escapement{}, orientation{}, weight{400};
    std::uint8_t italic{}, underline{}, strike{}, charset{1}, precision{}, clip{}, quality{}, pitch{};
    Char family[32]{'S','y','s','t','e','m'};
};

template<class Char>
struct Metrics {
    Word size{};
    int border{1}, scroll_width{17}, scroll_height{17}, caption_width{36}, caption_height{22};
    LogFont<Char> caption{};
    int small_width{22}, small_height{22};
    LogFont<Char> small{};
    int menu_width{19}, menu_height{19};
    LogFont<Char> menu{}, status{}, message{};
    int padding{4};
};
static_assert(sizeof(Metrics<char16_t>) == 504 && sizeof(Metrics<char>) == 344);

template<class Char>
struct IconMetrics {
    Word size{};
    int horizontal{75}, vertical{75}, wrap{1};
    LogFont<Char> font{};
};
static_assert(sizeof(IconMetrics<char16_t>) == 108 && sizeof(IconMetrics<char>) == 76);

template<class Char>
bool parameters(Call& c, Rect bounds, unsigned resolution = dpi) {
    const auto fit = [&](LogFont<Char>& font) { font.height = -int(scale(unsigned(-font.height), resolution)); };
    auto action = Word(c.arg(0)), size = Word(c.arg(1));
    auto dest = c.arg(2);
    auto& m = c.memory;
    if (!dest) return false;
    switch (action) {
    case 0x30: m.write(dest, work_area(bounds)); return true; // SPI_GETWORKAREA
    case 0x29: { // SPI_GETNONCLIENTMETRICS, including the pre-Vista size
        Metrics<Char> data;
        size = m.read<Word>(dest); // cbSize counts, not uiParam
        if (size != sizeof(data) && size != sizeof(data) - 4) return false;
        data.size = size;
        for (auto value : {&data.border, &data.scroll_width, &data.scroll_height, &data.caption_width, &data.caption_height,
                           &data.small_width, &data.small_height, &data.menu_width, &data.menu_height, &data.padding})
            *value = int(scale(unsigned(*value), resolution));
        for (auto font : {&data.caption, &data.small, &data.menu, &data.status, &data.message}) fit(*font);
        if (size != sizeof(data)) data.border += data.padding; // callers that do not know the padding
        m.write(dest, &data, size);
        return true;
    }
    case 0x2d: { // SPI_GETICONMETRICS
        IconMetrics<Char> data;
        if (m.read<Word>(dest) != sizeof(data)) return false;
        data.size = sizeof(data);
        data.horizontal = int(scale(unsigned(data.horizontal), resolution));
        data.vertical = int(scale(unsigned(data.vertical), resolution));
        fit(data.font);
        m.write(dest, data);
        return true;
    }
    case 0x1f: { // SPI_GETICONTITLELOGFONT
        LogFont<Char> font;
        fit(font);
        if (size && size < sizeof(font)) return false;
        m.write(dest, font);
        return true;
    }
    case 0x42: { // SPI_GETHIGHCONTRAST, disabled on the virtual display
        if (size != 16 || m.read<Word>(dest) != 16) return false;
        m.write(dest, std::array<Word, 4>{16, 0, 0, 0});
        return true;
    }
    case 0x05: case 0x4a: // border, grayscale font smoothing
        m.write(dest, 1u); return true;
    case 0x103e: case 0x1048: // UI effects and ClearType are disabled.
        m.write(dest, 0u); return true;
    case 0x200a: m.write(dest, 1u); return true;    // standard font smoothing
    case 0x200c: m.write(dest, 1400u); return true; // its contrast
    case 0x2012: m.write(dest, 1u); return true;    // and RGB pixels
    case 0x68: case 0x6c: m.write(dest, 3u); return true; // wheel lines and characters
    case 0x6a: m.write(dest, 400u); return true; // menu show delay
    case 0x2006: m.write(dest, 1u); return true; // caret width
    default: return false; // no setters, persistence or system broadcasts
    }
}

template<class Char>
bool monitor_info(Call& c, Rect bounds) {
    struct Info {
        Word size;
        Rect bounds, area;
        Word flags{1};
        Char name[32]{};
    };
    static_assert(sizeof(Info) == 40 + sizeof(Char) * 32);
    if (c.arg(0) != monitor || !c.arg(1)) return false;
    auto size = c.memory.read<Word>(c.arg(1));
    if (size != 40 && size != sizeof(Info)) return false;
    auto info = Info{size, bounds, work_area(bounds)};
    label(info.name, adapter);
    c.memory.write(c.arg(1), &info, size);
    return true;
}

// Guest LONG arithmetic wraps modulo 2^32, including at the screen edges.
int add(int a, int b) { return int(Word(a) + Word(b)); }
int sub(int a, int b) { return int(Word(a) - Word(b)); }

Va rectangle(std::string_view name, Call& c) {
    auto& m = c.memory;
    auto dest = c.arg(0);
    if (!dest) return name == "IsRectEmpty";
    if (name == "SetRect") {
        m.write(dest, Rect{int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4))});
        return 1;
    }
    if (name == "SetRectEmpty") { m.write(dest, Rect{}); return 1; }
    if (name == "CopyRect") { m.write(dest, m.read<Rect>(c.arg(1))); return 1; }
    if (name == "IntersectRect" || name == "UnionRect") {
        auto a = m.read<Rect>(c.arg(1)), b = m.read<Rect>(c.arg(2));
        if (name == "IntersectRect") {
            a = {std::max(a.left, b.left), std::max(a.top, b.top),
                 std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
        } else if (a.empty()) a = b;
        else if (!b.empty()) {
            a = {std::min(a.left, b.left), std::min(a.top, b.top),
                 std::max(a.right, b.right), std::max(a.bottom, b.bottom)};
        }
        m.write(dest, a.empty() ? Rect{} : a);
        return !a.empty();
    }
    // SubtractRect removes the second rectangle only where it spans the
    // first completely along one axis; otherwise the first is unchanged.
    if (name == "SubtractRect") {
        if (!c.arg(1) || !c.arg(2)) return 0;
        auto a = m.read<Rect>(c.arg(1));
        const auto b = m.read<Rect>(c.arg(2));
        if (a.empty()) { m.write(dest, Rect{}); return 0; }
        const Rect i{std::max(a.left, b.left), std::max(a.top, b.top),
                     std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
        if (!i.empty()) {
            if (i.left == a.left && i.right == a.right) {
                if (i.top == a.top) a.top = i.bottom;
                else if (i.bottom == a.bottom) a.bottom = i.top;
            }
            if (i.top == a.top && i.bottom == a.bottom) {
                if (i.left == a.left) a.left = i.right;
                else if (i.right == a.right) a.right = i.left;
            }
        }
        if (a.empty()) { m.write(dest, Rect{}); return 0; }
        m.write(dest, a);
        return 1;
    }
    auto r = m.read<Rect>(dest);
    if (name == "IsRectEmpty") return r.empty();
    if (name == "PtInRect") return r.contains(int(c.arg(1)), int(c.arg(1) >> 32));
    if (name == "EqualRect") {
        auto other = m.read<Rect>(c.arg(1));
        return std::memcmp(&r, &other, sizeof(r)) == 0;
    }
    if (name.starts_with("AdjustWindowRect")) {
        auto style = Word(c.arg(1));
        auto ex = name.starts_with("AdjustWindowRectEx") ? Word(c.arg(3)) : 0u;
        const auto resolution = name.ends_with("ForDpi") ? Word(c.arg(4)) : dpi;
        if (!resolution || resolution > 65535) { c.error(87); return 0; }
        const auto edge = frame(style, ex, Word(c.arg(2)) != 0, resolution);
        r = {sub(r.left, edge.left), sub(r.top, edge.top), add(r.right, edge.right), add(r.bottom, edge.bottom)};
    } else {
        const int x = int(c.arg(1)), y = int(c.arg(2));
        auto change = name == "InflateRect" ? sub : add;
        r = {change(r.left, x), change(r.top, y), add(r.right, x), add(r.bottom, y)};
    }
    m.write(dest, r);
    return 1;
}

} // namespace

Rect frame(unsigned style, unsigned extended, bool menu, unsigned resolution) {
    // From the outside in: a raised edge for WS_THICKFRAME, WS_DLGFRAME and
    // WS_EX_DLGMODALFRAME or else a thin WS_EX_STATICEDGE, the sizing border
    // with its padding, a line for any kind of border, and the client edge.
    int inset = (extended & 0x20001) == 0x20000 ? 1 : (extended & 1) || (style & 0x440000) ? 2 : 0;
    if (style & 0x40000) inset += int(metric(5, screen, resolution) + metric(92, screen, resolution));
    if ((style & 0xc00000) || (extended & 1)) inset += 1;
    if (extended & 0x200) inset += 2;
    Rect edge{inset, inset, inset, inset};
    // WS_EX_TOOLWINDOW has the small caption.
    if ((style & 0xc00000) == 0xc00000) edge.top += int(metric(extended & 0x80 ? 51 : 4, screen, resolution));
    if (menu) edge.top += int(metric(15, screen, resolution));
    return edge;
}

unsigned system_metric(int index, Rect bounds) { return metric(index, bounds); }

std::array<std::atomic<unsigned>, color_count> overrides{};  // value + 1, 0 = default
std::atomic<unsigned> caret_blink{530};

unsigned color(unsigned index) {
    if (index < color_count)
        if (auto value = overrides[index].load()) return value - 1;
    // COLORREF palette used by both GetSysColor and virtual system brushes.
    constexpr unsigned colors[color_count]{
        0xc8c8c8, 0x000000, 0xd1b499, 0xdbcdbf, 0xf0f0f0, 0xffffff, 0x646464, 0, 0, 0,
        0xb4b4b4, 0xfcf7f4, 0xababab, 0xd77800, 0xffffff, 0xf0f0f0, 0xa0a0a0, 0x6d6d6d,
        0, 0, 0xffffff, 0x696969, 0xe3e3e3, 0, 0xe1ffff, 0, 0xcc6600, 0xead1b9, 0xf2e4d7,
        0xd77800, 0xf0f0f0
    };
    return index < color_count ? colors[index] : 0;
}

void set_color(unsigned index, unsigned value) {
    if (index < color_count) overrides[index] = value + 1;
}

void set_caret_blink(unsigned milliseconds) { caret_blink = milliseconds; }

unsigned device_caps(int index, Rect bounds) {
    switch (index) {
    case 0: return 0x400;
    case 2: return 1; // DT_RASDISPLAY
    case 4: return 508; // physical millimetres at 96 dpi
    case 6: return 286;
    case 8: case 118: return bounds.right;
    case 10: case 117: return bounds.bottom;
    case 12: return depth;
    case 14: case 36: return 1;                // PLANES, CLIPCAPS
    case 28: return 0x1ff;                     // CURVECAPS
    case 30: return 0xfe;                      // LINECAPS
    case 32: return 0xff;                      // POLYGONALCAPS
    case 34: return 0x7807;                    // TEXTCAPS
    // BITBLT, BITMAP64, GDI20, DI_BITMAP, DIBTODEV, BIGFONT, STRETCHBLT,
    // FLOODFILL, STRETCHDIB and OP_DX_OUTPUT: RASTERCAPS without a palette.
    case 38: return 0x7e99;
    case 40: case 42: return 36;               // ASPECTX, ASPECTY
    case 44: return 51;                        // ASPECTXY
    case 106: return 20;                       // NUMRESERVED
    case 108: return 24;                       // COLORRES
    case 120: return 0x37;                     // SHADEBLENDCAPS: AlphaBlend, GradientFill
    case 16: case 18: case 24: return Word(-1);
    case 88: case 90: return dpi;
    case 116: return frequency;
    default: return 0;
    }
}

bool supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> dispatch(std::string_view name, Call& c, Rect bounds) {
    if (!supports(name)) return std::nullopt;
    if (name == "DwmGetColorizationColor") {
        if (!c.arg(0) || !c.arg(1)) return 0x80070057u;
        // The fixed offscreen highlight is a COLORREF. DWM reports ARGB.
        const auto rgb = color(13);
        c.memory.write<unsigned>(c.arg(0),0xff000000u | ((rgb & 255)<<16) | (rgb & 0xff00) | (rgb>>16));
        c.memory.write<unsigned>(c.arg(1),1);
        return 0;
    }
    if (name == "DwmIsCompositionEnabled") {
        if (!c.arg(0)) return 0x80070057u;
        c.memory.write<unsigned>(c.arg(0),0);
        return 0;
    }
    // Desktop composition is reported as disabled, so these calls fail
    // with DWM_E_COMPOSITIONDISABLED.
    if (name == "DwmEnableMMCSS") return 0; // how the compositor is scheduled, of which there is none
    if (name == "DwmFlush" || name == "DwmGetCompositionTimingInfo") return 0x80263001u;
    if (name == "IsThemeActive" || name == "IsAppThemed") return 0;
    // With no theme handle these report the classic system values.
    if (name == "GetThemeSysColor") return color(Word(c.arg(1)));
    // Without a theme handle the system metric, flag or brush is reported.
    if (name == "GetThemeSysSize") return metric(int(c.arg(1)), bounds);
    if (name == "GetThemeSysBool") return 0; // TMT_FLATMENUS and the others are off
    if (name == "GetThemeSysColorBrush") return Word(c.arg(1)) < color_count ? brush_base + c.arg(1) : 0;
    if (name == "GetThemeSysInt") {
        if (c.arg(0)) return 0x80070006u;
        if (Word(c.arg(1)) != 1301 || !c.arg(2)) return 0x80070057u; // TMT_MINCOLORDEPTH
        c.memory.write<int>(c.arg(2), 32);
        return 0;
    }
    if (name == "GetThemeSysFont") {
        if (c.arg(0)) return 0x80070006u; // no HTHEME is ever issued
        const auto id = Word(c.arg(1));   // TMT_CAPTIONFONT 801 .. TMT_ICONTITLEFONT 806
        if (id < 801 || id > 806 || !c.arg(2)) return 0x80070057u;
        c.memory.write(c.arg(2), LogFont<char16_t>{});
        return 0;
    }
    if (name == "GetSystemMetrics") return metric(int(c.arg(0)), bounds);
    if (name == "GetSystemMetricsForDpi") {
        const auto resolution = Word(c.arg(1));
        if (!resolution || resolution > 65535) { c.error(87); return 0; }
        return metric(int(c.arg(0)), bounds, resolution);
    }
    if (name == "GetDpiForSystem") return dpi;
    if (name == "GetCaretBlinkTime") return caret_blink.load();
    if (name == "GetSysColor") return color(Word(c.arg(0)));
    if (name == "GetSysColorBrush") return Word(c.arg(0)) < color_count ? brush_base + c.arg(0) : 0;
    if (name == "MonitorFromPoint") {
        auto point = c.arg(0);
        return bounds.contains(int(point), int(point >> 32)) || Word(c.arg(1)) ? monitor : 0;
    }
    if (name == "MonitorFromRect") {
        auto r = c.memory.read<Rect>(c.arg(0));
        bool inside = !r.empty() && r.left < bounds.right && r.top < bounds.bottom && r.right > 0 && r.bottom > 0;
        return inside || Word(c.arg(1)) ? monitor : 0;
    }
    if (name.starts_with("GetMonitorInfo")) {
        if (name.ends_with('W') ? monitor_info<char16_t>(c, bounds) : monitor_info<char>(c, bounds)) return 1;
        c.error(c.arg(0) == monitor ? 87 : 1461);
        return 0;
    }
    if (name == "SystemParametersInfoForDpi") { // the three with metrics or fonts
        const Word action = Word(c.arg(0)), resolution = Word(c.arg(4));
        if ((action == 0x29 || action == 0x2d || action == 0x1f) && resolution && resolution <= 65535 &&
            parameters<char16_t>(c, bounds, resolution)) return 1;
        c.error(87);
        return 0;
    }
    if (name == "GetAutoRotationState") { // AR_NOSENSOR | AR_NOT_SUPPORTED
        if (!c.arg(0)) { c.error(87); return 0; }
        c.memory.write(c.arg(0), Word(0x30));
        return 1;
    }
    if (name.starts_with("SystemParametersInfo")) {
        if (name.ends_with('W') ? parameters<char16_t>(c, bounds) : parameters<char>(c, bounds)) return 1;
        c.error(87);
        return 0;
    }
    return rectangle(name, c);
}

} // namespace transmute::win64::desktop
