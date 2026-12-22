#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/gdi_mapping.hpp"
#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace transmute::win64::gdi {

struct Pen {
    std::uint32_t style{};
    int width{}, reserved{};
    offscreen::Color color{};
};
static_assert(sizeof(Pen) == 16);

struct Pattern;

// A pen as the rasterizer needs it. Pens of CreatePen have round caps and
// joins; ExtCreatePen describes the rest.
struct Stroke {
    Pen pen;
    bool geometric{};           // the width is in logical units
    std::uint32_t cap{}, join{};  // PS_ENDCAP_* and PS_JOIN_* bits, round is 0
    std::vector<std::uint32_t> dashes{};  // PS_USERSTYLE
    const Pattern* pattern{};
};

enum : std::uint8_t { close_figure = 1, line_to = 2, bezier_to = 4, move_to = 6 };

// A path in device coordinates. It belongs to the DC state, so SaveDC and
// RestoreDC carry it along.
struct Path {
    struct Vertex { double x{}, y{}; };
    std::vector<Vertex> points;
    std::vector<std::uint8_t> types;
    Vertex pen{};        // where the next figure starts
    bool open{};         // inside BeginPath/EndPath
    bool figure{};       // the last point can be continued

    void add(Vertex p, std::uint8_t type) {
        points.push_back(p);
        types.push_back(type);
        pen = p;
    }
    void move(Vertex p) {
        add(p, move_to);
        figure = true;
    }
    // Lines and curves continue the current figure, or start one.
    void begin() { if (!figure) move(pen); }
    // The next figure starts where the closed one did.
    void close() {
        if (types.empty()) return;
        types.back() |= close_figure;
        for (auto i = types.size(); i-- > 0;)
            if ((types[i] & ~close_figure) == move_to) { pen = points[i]; break; }
        figure = false;
    }
    void end() { figure = false; }
};

// All values are copied with a DC save level. Selecting an ordinary pen or
// brush leaves the two DC stock-object colors available for later selection.
struct DrawingState {
    Point current{};
    Mapping mapping{};
    offscreen::Color pen_color{}, brush_color{0xffffff};
    int fill_mode{1}, mode{2}, rop2{13}, arc_direction{1}; // AD_COUNTERCLOCKWISE
    std::optional<Path> path{};
    float miter{10};
    int extra{}, justify{}, breaks{};  // SetTextCharacterExtra, SetTextJustification
    static constexpr unsigned max_points = 1u << 20;

    static bool shape(std::string_view name) {
        constexpr std::string_view entries[]{
            "LineTo", "Polyline", "PolylineTo", "Polygon", "Rectangle", "RoundRect", "Ellipse",
            "PolyPolygon", "PolyPolyline", "Arc", "ArcTo", "Chord", "Pie", "PolyBezier", "PolyBezierTo",
            "PolyDraw", "AngleArc"};
        return std::ranges::find(entries, name) != std::end(entries);
    }

    static bool supports(std::string_view name) {
        constexpr std::string_view entries[]{
            "MoveToEx", "GetCurrentPositionEx", "SetROP2", "GetROP2",
            "SetWindowOrgEx", "OffsetWindowOrgEx", "GetWindowOrgEx",
            "SetViewportOrgEx", "OffsetViewportOrgEx", "GetViewportOrgEx", "DPtoLP", "LPtoDP",
            "SetPolyFillMode", "GetPolyFillMode", "SetDCPenColor", "GetDCPenColor",
            "SetDCBrushColor", "GetDCBrushColor", "SetArcDirection", "GetArcDirection",
            "SetMiterLimit", "GetMiterLimit"
        };
        return shape(name) || std::ranges::find(entries, name) != std::end(entries);
    }

    Va change(std::string_view name, Call& c) {
        auto fail = [&](unsigned code) -> Va { c.error(code); return 0; };
        if (name == "GetROP2") return rop2;
        if (name == "GetPolyFillMode") return fill_mode;
        if (name == "GetArcDirection") return arc_direction;
        if (name.ends_with("MiterLimit")) {
            const bool set = name.starts_with("Set");
            // The float limit is the second argument, passed in XMM1.
            const float limit = set ? c.fp<float>(1) : miter;
            const Va out = c.arg(set ? 2 : 1);
            if (!(limit >= 1) || (!set && !out)) return fail(87);
            if (out) c.memory.write(out, miter);
            miter = limit;
            return 1;
        }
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
                auto map = mapping;
                map.origin = {}; // the program's device coordinates
                for (auto& point : points)
                    if (name == "DPtoLP" ? !map.logical(point) : !map.device(point)) return fail(534);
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
                if (path && path->open && name == "MoveToEx") {
                    const auto [x, y] = mapping.matrix()(next.x, next.y);
                    path->pen = {x, y};
                    path->end();
                }
            }
            return 1;
        } catch (const MemoryFault&) { return fail(998); }
    }
};

} // namespace transmute::win64::gdi
