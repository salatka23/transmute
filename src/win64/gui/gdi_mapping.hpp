#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string_view>
#include <utility>

namespace transmute::win64::gdi {

struct Point { int x{}, y{}; };
static_assert(sizeof(Point) == 8);

// An affine map in XFORM order: x' = m11 x + m21 y + dx.
struct Affine {
    double m11{1}, m12{}, m21{}, m22{1}, dx{}, dy{};

    std::pair<double, double> operator()(double x, double y) const {
        return {m11 * x + m21 * y + dx, m12 * x + m22 * y + dy};
    }
    // First this map, then the next.
    Affine then(const Affine& n) const {
        return {m11 * n.m11 + m12 * n.m21, m11 * n.m12 + m12 * n.m22,
                m21 * n.m11 + m22 * n.m21, m21 * n.m12 + m22 * n.m22,
                dx * n.m11 + dy * n.m21 + n.dx, dx * n.m12 + dy * n.m22 + n.dy};
    }
    double determinant() const { return m11 * m22 - m12 * m21; }
    std::optional<Affine> inverse() const {
        const double d = determinant();
        if (!std::isfinite(d) || d == 0) return std::nullopt;
        return Affine{m22 / d, -m12 / d, -m21 / d, m11 / d,
                      (m21 * dy - m22 * dx) / d, (m12 * dx - m11 * dy) / d};
    }
    std::array<float, 6> xform() const {
        return {float(m11), float(m12), float(m21), float(m22), float(dx), float(dy)};
    }
    static Affine from(const std::array<float, 6>& f) { return {f[0], f[1], f[2], f[3], f[4], f[5]}; }
};

// World coordinates pass through the world transform into page space, and
// through the window and viewport into device space. Region objects and the
// system and application clip stay in device coordinates.
struct Mapping {
    Point window{}, viewport{};
    Point window_extent{1, 1}, viewport_extent{1, 1};
    int mode{1};                    // MM_TEXT
    int graphics{1};                // GM_COMPATIBLE
    unsigned layout{};              // LAYOUT_RTL mirrors the device
    int width{};                    // of the device, for LAYOUT_RTL
    // Device coordinates count from here on the surface. A GetWindowDC
    // context starts at the corner of the window, left of and above its
    // client-sized surface. Programs never see this offset.
    Point origin{};
    std::array<float, 6> world{1, 0, 0, 1, 0, 0};
    std::optional<std::array<int, 4>> resolution;  // SetVirtualResolution

    static bool translate(Point& p, Point from, Point to) {
        const auto x = std::int64_t(p.x) - from.x + to.x;
        const auto y = std::int64_t(p.y) - from.y + to.y;
        if (!std::in_range<int>(x) || !std::in_range<int>(y)) return false;
        p = {int(x), int(y)};
        return true;
    }

    static bool valid(Point device) {
        constexpr int limit = 1 << 26; // signed 27-bit device coordinates
        return device.x >= -limit && device.x < limit && device.y >= -limit && device.y < limit;
    }

    bool mirrored() const { return layout & 1; }
    // Only the origins are in effect: exact integer translation.
    bool plain() const {
        return window_extent.x == viewport_extent.x && window_extent.y == viewport_extent.y && !mirrored() &&
               world == std::array<float, 6>{1, 0, 0, 1, 0, 0};
    }

    Affine page() const {
        const double sx = double(viewport_extent.x) / window_extent.x, sy = double(viewport_extent.y) / window_extent.y;
        Affine m{sx, 0, 0, sy, viewport.x - window.x * sx, viewport.y - window.y * sy};
        if (mirrored()) { m.m11 = -m.m11; m.dx = width - 1 - m.dx; }
        return m;
    }
    // To the surface; transform() stops at the device coordinates of the DC.
    Affine transform() const { return Affine::from(world).then(page()); }
    Affine matrix() const {
        auto m = transform();
        m.dx += origin.x;
        m.dy += origin.y;
        return m;
    }
    // Neither axis turns, so rows of a picture stay rows.
    bool straight() const {
        if (plain()) return true;
        const auto m = matrix();
        return m.m12 == 0 && m.m21 == 0;
    }
    // Rectangles stay rectangles, perhaps after a quarter turn.
    bool upright() const {
        if (plain()) return true;
        const auto m = matrix();
        return (m.m12 == 0 && m.m21 == 0) || (m.m11 == 0 && m.m22 == 0);
    }
    // Lengths along each axis, for pens and text.
    double scale_x() const { if (plain()) return 1; const auto m = matrix(); return std::hypot(m.m11, m.m12); }
    double scale_y() const { if (plain()) return 1; const auto m = matrix(); return std::hypot(m.m21, m.m22); }

    static bool round(std::pair<double, double> from, Point& to) {
        const double x = std::floor(from.first + 0.5), y = std::floor(from.second + 0.5);
        if (!(std::abs(x) < 2147483647.0) || !(std::abs(y) < 2147483647.0)) return false;
        to = {int(x), int(y)};
        return true;
    }

    bool device(Point& p) const {
        if (plain()) return translate(p, window, viewport) && translate(p, {}, origin) && valid(p);
        return round(matrix()(p.x, p.y), p) && valid(p);
    }
    bool logical(Point& p) const {
        if (plain()) return valid(p) && translate(p, origin, {}) && translate(p, viewport, window);
        const auto back = matrix().inverse();
        return back && round((*back)(p.x, p.y), p);
    }

    // Rectangle edges lie between pixels, so a mirrored device puts them
    // one unit further than the pixel with the same number. The signs of a
    // reversed rectangle are kept. A turned map gives the bounding box.
    bool rectangle(offscreen::Rect& r, bool inverse = false) const {
        if (plain()) {
            Point a{r.left, r.top}, b{r.right, r.bottom};
            if (inverse ? !(logical(a) && logical(b)) : !(device(a) && device(b))) return false;
            r = {a.x, a.y, b.x, b.y};
            return true;
        }
        auto m = matrix();
        if (mirrored()) m.dx += 1;
        if (inverse) {
            const auto back = m.inverse();
            if (!back) return false;
            m = *back;
        }
        if (m.m12 == 0 && m.m21 == 0) {
            Point a, b;
            if (!round(m(r.left, r.top), a) || !round(m(r.right, r.bottom), b)) return false;
            if (!inverse && !(valid(a) && valid(b))) return false;
            r = {a.x, a.y, b.x, b.y};
            return true;
        }
        Point low{2147483647, 2147483647}, high{-2147483647, -2147483647};
        for (int x : {r.left, r.right})
            for (int y : {r.top, r.bottom}) {
                Point p;
                if (!round(m(x, y), p) || (!inverse && !valid(p))) return false;
                low = {std::min(low.x, p.x), std::min(low.y, p.y)};
                high = {std::max(high.x, p.x), std::max(high.y, p.y)};
            }
        r = {low.x, low.y, high.x, high.y};
        return true;
    }

    // The physical device: size in millimetres and pixels.
    struct Device { int width_mm, height_mm, width, height; };

    void select_mode(int value, const Device& caps) {
        std::array<int, 4> size{caps.width_mm, caps.height_mm, caps.width, caps.height};
        if (resolution) size = *resolution;
        auto metric = [&](double tenths) {  // units of a tenth of a millimetre
            window_extent = {int(std::lround(size[0] * 10 / tenths)), int(std::lround(size[1] * 10 / tenths))};
            viewport_extent = {size[2], -size[3]};
        };
        switch (value) {
        case 1: window_extent = viewport_extent = {1, 1}; break;
        case 2: case 7: metric(1); break;           // MM_LOMETRIC, MM_ISOTROPIC
        case 3: metric(0.1); break;                 // MM_HIMETRIC
        case 4: metric(2.54); break;                // MM_LOENGLISH
        case 5: metric(0.254); break;               // MM_HIENGLISH
        case 6: metric(254.0 / 1440); break;        // MM_TWIPS
        default: break;                             // MM_ANISOTROPIC keeps the extents
        }
        if (!mirrored()) mode = value;
    }

    // MM_ISOTROPIC shrinks one viewport extent so that units are square.
    void equalize(const Device& caps) {
        std::array<int, 4> size{caps.width_mm, caps.height_mm, caps.width, caps.height};
        if (resolution) size = *resolution;
        const double xd = std::abs(double(viewport_extent.x) * size[0] / (double(size[2]) * window_extent.x));
        const double yd = std::abs(double(viewport_extent.y) * size[1] / (double(size[3]) * window_extent.y));
        if (xd > yd) {
            const int low = viewport_extent.x >= 0 ? 1 : -1;
            viewport_extent.x = int(std::floor(viewport_extent.x * yd / xd + 0.5));
            if (!viewport_extent.x) viewport_extent.x = low;
        } else if (yd > xd) {
            const int low = viewport_extent.y >= 0 ? 1 : -1;
            viewport_extent.y = int(std::floor(viewport_extent.y * xd / yd + 0.5));
            if (!viewport_extent.y) viewport_extent.y = low;
        }
    }

    static bool supports(std::string_view name) {
        constexpr std::string_view entries[]{
            "SetMapMode", "GetMapMode", "SetGraphicsMode", "GetGraphicsMode", "SetLayout", "GetLayout",
            "SetWindowExtEx", "GetWindowExtEx", "SetViewportExtEx", "GetViewportExtEx",
            "ScaleWindowExtEx", "ScaleViewportExtEx", "GetWorldTransform", "SetWorldTransform",
            "ModifyWorldTransform", "GetTransform", "SetVirtualResolution"};
        return std::ranges::find(entries, name) != std::end(entries);
    }

    Va change(std::string_view name, Call& c, const Device& caps) {
        auto fail = [&](unsigned code, Va value = 0) -> Va { c.error(code); return value; };
        if (name == "GetMapMode") return Va(mode);
        if (name == "GetGraphicsMode") return Va(graphics);
        if (name == "GetLayout") return layout;
        if (name == "SetMapMode") {
            const int value = int(c.arg(1)), old = mode;
            if (value < 1 || value > 8) return fail(87);
            if (value != mode || mode != 7) select_mode(value, caps);
            return Va(old);
        }
        if (name == "SetGraphicsMode") {
            const int value = int(c.arg(1));
            if (value < 1 || value > 2) return fail(87);
            return Va(std::exchange(graphics, value));
        }
        if (name == "SetLayout") {
            const auto old = std::exchange(layout, unsigned(c.arg(1)));
            if (mirrored()) mode = 8;
            return old;
        }
        if (name == "SetVirtualResolution") {
            const std::array<int, 4> next{int(c.arg(3)), int(c.arg(4)), int(c.arg(1)), int(c.arg(2))};
            if (next == std::array<int, 4>{}) { resolution.reset(); return 1; }
            if (std::ranges::any_of(next, [](int v) { return !v; })) return 0;
            resolution = next;
            return 1;
        }
        if (name.ends_with("ExtEx")) {
            const bool get = name.starts_with("Get"), scale = name.starts_with("Scale");
            const bool window_side = name.find("Window") != name.npos;
            auto& extent = window_side ? window_extent : viewport_extent;
            if (get) {
                if (!c.arg(1)) return 0;
                c.memory.write(c.arg(1), extent);
                return 1;
            }
            const Va old = c.arg(scale ? 5 : 3);
            if (old) c.memory.write(old, extent);
            if (mode != 7 && mode != 8) return 1; // the other modes fix both extents
            Point next{int(c.arg(1)), int(c.arg(2))};
            if (scale) {
                const int xd = int(c.arg(2)), yn = int(c.arg(3)), yd = int(c.arg(4));
                if (!next.x || !xd || !yn || !yd) return fail(87);
                next = {int(std::int64_t(extent.x) * next.x / xd), int(std::int64_t(extent.y) * yn / yd)};
                if (!next.x) next.x = 1;
                if (!next.y) next.y = 1;
            }
            if (!next.x || !next.y) return fail(87);
            extent = next;
            if (mode == 7) equalize(caps);
            return 1;
        }
        if (name == "GetWorldTransform") {
            if (!c.arg(1)) return fail(87);
            c.memory.write(c.arg(1), world);
            return 1;
        }
        if (name == "GetTransform") {
            // (dc, 0xFT, XFORM*): from and to are 2 world, 3 page, 4 device.
            Affine m;
            switch (unsigned(c.arg(1))) {
            case 0x203: m = Affine::from(world); break;
            case 0x304: m = page(); break;
            case 0x204: m = transform(); break;
            case 0x402:
                if (const auto back = transform().inverse()) m = *back;
                else return 0;
                break;
            default: return 0;
            }
            c.memory.write(c.arg(2), m.xform());
            return 1;
        }
        // SetWorldTransform(dc, XFORM*) and ModifyWorldTransform(dc, XFORM*, mode)
        const unsigned how = name == "SetWorldTransform" ? 4 : unsigned(c.arg(2));
        if (graphics != 2) return fail(87);
        if (how == 1) { world = {1, 0, 0, 1, 0, 0}; return 1; }
        if (!c.arg(1) || how > 4 || !how) return fail(87);
        const auto given = c.memory.read<std::array<float, 6>>(c.arg(1));
        auto next = Affine::from(given);
        if (how == 2) next = next.then(Affine::from(world));
        else if (how == 3) next = Affine::from(world).then(next);
        const auto result = next.xform();
        if (!std::ranges::all_of(result, [](float v) { return std::isfinite(v); }) ||
            result[0] * result[3] == result[1] * result[2]) return fail(87);
        world = result;
        return 1;
    }
};

} // namespace transmute::win64::gdi
