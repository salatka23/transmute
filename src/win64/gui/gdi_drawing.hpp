#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

namespace transmute::win64::gdi {

struct Point { int x{}, y{}; };
struct Pen {
    std::uint32_t style{};
    int width{}, reserved{};
    offscreen::Color color{};
};
static_assert(sizeof(Point) == 8 && sizeof(Pen) == 16);

// MM_TEXT has unit extents. Keep both origins, even when they cancel.
// Region objects and the system/application clip stay in device coordinates.
struct Mapping {
    Point window{}, viewport{};
    // The device origin inside the surface: a GetWindowDC context starts at
    // the corner of the window, left of and above its client-sized surface.
    Point origin{};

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

    bool device(Point& p) const { return translate(p, window, viewport) && translate(p, {}, origin) && valid(p); }
    bool logical(Point& p) const { return valid(p) && translate(p, origin, {}) && translate(p, viewport, window); }

    bool rectangle(offscreen::Rect& r, bool inverse = false) const {
        Point a{r.left, r.top}, b{r.right, r.bottom};
        if (inverse ? !(logical(a) && logical(b)) : !(device(a) && device(b))) return false;
        r = {a.x, a.y, b.x, b.y};
        return true;
    }
};

// All values are copied with a DC save level. Selecting an ordinary pen or
// brush leaves the two DC stock-object colors available for later selection.
struct DrawingState {
    Point current{};
    Mapping mapping{};
    offscreen::Color pen_color{}, brush_color{0xffffff};
    int fill_mode{1}, mode{2}, rop2{13}, arc_direction{1}; // AD_COUNTERCLOCKWISE
    static constexpr unsigned max_points = 1u << 20;

    static bool shape(std::string_view name) {
        return name == "LineTo" || name == "Polyline" || name == "PolylineTo" ||
               name == "Polygon" || name == "Rectangle" || name == "RoundRect" || name == "Ellipse" ||
               name == "PolyPolygon" || name == "PolyPolyline";
    }

    static bool supports(std::string_view name) {
        constexpr std::string_view entries[]{
            "MoveToEx", "GetCurrentPositionEx", "SetROP2", "GetROP2",
            "SetWindowOrgEx", "OffsetWindowOrgEx", "GetWindowOrgEx",
            "SetViewportOrgEx", "OffsetViewportOrgEx", "GetViewportOrgEx", "DPtoLP", "LPtoDP",
            "SetPolyFillMode", "GetPolyFillMode", "SetDCPenColor", "GetDCPenColor",
            "SetDCBrushColor", "GetDCBrushColor", "SetArcDirection", "GetArcDirection"
        };
        return shape(name) || std::ranges::find(entries, name) != std::end(entries);
    }

    Va change(std::string_view name, Call& c) {
        auto fail = [&](unsigned code) -> Va { c.error(code); return 0; };
        if (name == "GetROP2") return rop2;
        if (name == "GetPolyFillMode") return fill_mode;
        if (name == "GetArcDirection") return arc_direction;
        if (name == "SetArcDirection") {
            const int value = int(c.arg(1));
            if (value != 1 && value != 2) return fail(87);
            return std::exchange(arc_direction, value);
        }
        if (name == "SetROP2" || name == "SetPolyFillMode") {
            const int value = int(c.arg(1));
            const bool mix = name == "SetROP2";
            if (value < 1 || value > (mix ? 16 : 2)) return fail(87);
            return std::exchange(mix ? rop2 : fill_mode, value);
        }
        if (name.ends_with("Color")) {
            auto& color = name.ends_with("PenColor") ? pen_color : brush_color;
            if (name.starts_with("Get")) return color;
            return std::exchange(color, offscreen::Color(c.arg(1)) & 0xffffff);
        }
        try {
            if (name == "DPtoLP" || name == "LPtoDP") {
                const auto address = c.arg(1);
                const auto count = std::uint32_t(c.arg(2));
                if (!address || !count || count > max_points) return fail(87);
                std::vector<Point> points(count);
                // Transform a snapshot, publishing the complete array only
                // after the last point and the entire destination validated.
                const auto bytes = points.size() * sizeof(Point);
                c.memory.read_for_update(address, points.data(), bytes);
                for (auto& point : points)
                    if (name == "DPtoLP" ? !mapping.logical(point) : !mapping.device(point)) return fail(534);
                c.memory.write(address, points.data(), bytes);
                return 1;
            }
            auto& point = name.ends_with("WindowOrgEx") ? mapping.window :
                          name.ends_with("ViewportOrgEx") ? mapping.viewport : current;
            if (name.starts_with("Get")) {
                if (!c.arg(1)) return fail(87);
                c.memory.write(c.arg(1), point);
            } else {
                Point next{int(c.arg(1)), int(c.arg(2))};
                if (name.starts_with("Offset") && !Mapping::translate(next, {}, point)) return fail(534);
                if (c.arg(3)) c.memory.write(c.arg(3), point);
                point = next;
            }
            return 1;
        } catch (const MemoryFault&) { return fail(998); }
    }
};

} // namespace transmute::win64::gdi
