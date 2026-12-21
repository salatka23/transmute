#pragma once

// GDI paths (BeginPath ... EndPath brackets), written from the Microsoft
// Learn descriptions of the path functions. Inside an open bracket the
// documented drawing calls add figures instead of drawing. Rendering a path
// replays its flattened figures through the DC's ordinary polyline and
// polygon rasterizer, so pens, brushes, clip and ROP2 behave as for shapes.

#include "win64/abi/call.hpp"
#include "win64/gui/gdi_drawing.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64::gdi::paths {

enum : std::uint8_t { close_figure = 1, line_to = 2, bezier_to = 4, move_to = 6 };

// A guest array placed in scratch memory for a nested GDI call. The host
// stores the bytes and replaces argument `index` with their address.
struct Buffer {
    unsigned index{};
    std::vector<std::byte> bytes;
};

struct Host {
    // Null when the handle is not a DC.
    std::function<DrawingState*(Va dc)> state;
    // Runs another GDI export with staged arrays and returns its result.
    std::function<Va(std::string_view, Call&, std::vector<Va>, std::vector<Buffer>)> call;
    // Width in device units of the pen selected into the DC.
    std::function<int(Va dc)> pen_width;
};

template<class T>
Buffer buffer(unsigned index, const std::vector<T>& values) {
    Buffer b{index, std::vector<std::byte>(values.size() * sizeof(T))};
    if (!values.empty()) std::memcpy(b.bytes.data(), values.data(), b.bytes.size());
    return b;
}

struct Path {
    std::vector<Point> points;
    std::vector<std::uint8_t> types;
    bool open{};         // inside BeginPath/EndPath
    bool figure{};       // a figure is in progress (the last point can be continued)

    void move(Point p) {
        points.push_back(p);
        types.push_back(move_to);
        figure = true;
    }
    // Lines and curves continue the current figure, starting one at the
    // current position after MoveToEx, CloseFigure or a closed shape.
    void begin(Point current) {
        if (!figure) move(current);
    }
    void add(Point p, std::uint8_t type) {
        points.push_back(p);
        types.push_back(type);
    }
    bool close() {
        if (types.empty() || !figure) return false;
        types.back() |= close_figure;
        figure = false;
        return true;
    }
};

// One cubic Bezier per quarter turn at most. Angles are in radians in the
// mathematical sense (counterclockwise with y up); screen y grows downward.
inline void arc_beziers(std::vector<Point>& out, double cx, double cy, double rx, double ry,
                        double from, double sweep) {
    const int parts = std::max(1, int(std::ceil(std::abs(sweep) / (std::acos(-1.0) / 2) - 1e-9)));
    const double step = sweep / parts;
    const double k = 4.0 / 3.0 * std::tan(step / 4);
    for (int i = 0; i < parts; ++i) {
        const double a0 = from + step * i, a1 = a0 + step;
        const double c0 = std::cos(a0), s0 = std::sin(a0), c1 = std::cos(a1), s1 = std::sin(a1);
        auto point = [&](double x, double y) {
            return Point{int(std::lround(cx + rx * x)), int(std::lround(cy - ry * y))};
        };
        out.push_back(point(c0 - k * s0, s0 + k * c0));
        out.push_back(point(c1 + k * s1, s1 - k * c1));
        out.push_back(point(c1, s1));
    }
}

inline void flatten_bezier(std::vector<Point>& out, Point p0, Point p1, Point p2, Point p3) {
    const double length = std::hypot(p1.x - p0.x, p1.y - p0.y) + std::hypot(p2.x - p1.x, p2.y - p1.y) +
                          std::hypot(p3.x - p2.x, p3.y - p2.y);
    const int steps = std::clamp(int(length / 3), 1, 256);
    for (int k = 1; k <= steps; ++k) {
        const double t = double(k) / steps, u = 1 - t;
        const double x = u*u*u*p0.x + 3*u*u*t*p1.x + 3*u*t*t*p2.x + t*t*t*p3.x;
        const double y = u*u*u*p0.y + 3*u*u*t*p1.y + 3*u*t*t*p2.y + t*t*t*p3.y;
        const Point p{int(std::lround(x)), int(std::lround(y))};
        if (out.empty() || out.back().x != p.x || out.back().y != p.y || k == steps) out.push_back(p);
    }
}

// Figures with only line segments. Each keeps whether it was closed.
struct Figure {
    std::vector<Point> points;
    bool closed{};
};

inline std::vector<Figure> figures(const Path& path) {
    std::vector<Figure> result;
    for (std::size_t i = 0; i < path.points.size(); ++i) {
        const auto type = path.types[i] & ~close_figure;
        if (type == move_to || result.empty()) result.push_back({{path.points[i]}, false});
        else if (type == line_to) result.back().points.push_back(path.points[i]);
        else if (type == bezier_to && i + 2 < path.points.size()) {
            auto& f = result.back().points;
            flatten_bezier(f, f.back(), path.points[i], path.points[i + 1], path.points[i + 2]);
            i += 2;
        }
        if (path.types[i] & close_figure) result.back().closed = true;
    }
    return result;
}

class Paths {
public:
    static bool supports(std::string_view name) {
        constexpr std::string_view names[]{
            "BeginPath", "EndPath", "AbortPath", "CloseFigure", "StrokePath", "FillPath",
            "StrokeAndFillPath", "PathToRegion", "GetPath", "FlattenPath", "WidenPath",
            "SelectClipPath", "PolyDraw", "SetMiterLimit", "GetMiterLimit", "AngleArc"};
        return std::ranges::find(names, name) != std::end(names);
    }

    // Drawing calls that become figures inside an open bracket.
    static bool recorded(std::string_view name) {
        constexpr std::string_view names[]{
            "MoveToEx", "LineTo", "Polyline", "PolylineTo", "Polygon", "PolyPolygon", "PolyPolyline",
            "Rectangle", "RoundRect", "Ellipse", "Arc", "ArcTo", "Chord", "Pie", "PolyBezier",
            "PolyBezierTo"};
        return std::ranges::find(names, name) != std::end(names);
    }

    bool intercepts(std::string_view name, Call& c) const {
        if (supports(name)) return true;
        if (!recorded(name)) return false;
        auto it = paths_.find(c.arg(0));
        return it != paths_.end() && it->second.open;
    }

    void forget(Va dc) { paths_.erase(dc); miters_.erase(dc); }

    Va dispatch(std::string_view name, Call& c, Host& host) {
        // GetPath reports failure as -1; the rest return FALSE or NULL.
        auto fail = [&](unsigned code) -> Va { c.error(code); return name == "GetPath" ? Va(-1) : 0; };
        const Va dc = c.arg(0);
        auto* state = host.state(dc);
        if (!state) return fail(6);
        try {
            if (name == "SetMiterLimit") {
                // The float limit is the second argument, passed in XMM1.
                const float limit = c.fp<float>(1);
                if (!(limit >= 1)) return fail(87);
                auto& current = miters_.try_emplace(dc, 10.f).first->second;
                if (c.arg(2)) c.memory.write(c.arg(2), current);
                current = limit;
                return 1;
            }
            if (name == "GetMiterLimit") {
                if (!c.arg(1)) return fail(87);
                auto it = miters_.find(dc);
                c.memory.write(c.arg(1), it == miters_.end() ? 10.f : it->second);
                return 1;
            }
            if (name == "BeginPath") {
                auto& path = paths_[dc];
                path = {};
                path.open = true;
                return 1;
            }
            if (name == "AbortPath") {
                paths_.erase(dc);
                return 1;
            }
            auto it = paths_.find(dc);
            if (name == "EndPath") {
                if (it == paths_.end() || !it->second.open) return fail(1003); // ERROR_CAN_NOT_COMPLETE
                it->second.open = false;
                return 1;
            }
            if (name == "CloseFigure") {
                if (it == paths_.end() || !it->second.open) return fail(1003);
                if (!it->second.close()) return fail(1003);
                return 1;
            }
            if (recorded(name) || name == "PolyDraw" || name == "AngleArc") {
                if (it == paths_.end() || !it->second.open) {
                    if (name == "PolyDraw") return poly_draw_direct(c, host, *state);
                    if (name == "AngleArc") return angle_arc_direct(c, host, *state);
                    return fail(1003);
                }
                return record(name, c, *state, it->second);
            }
            // The remaining functions need a closed path.
            if (it == paths_.end() || it->second.open) return fail(1003);
            Path& path = it->second;
            if (name == "GetPath") {
                const auto count = int(c.arg(3));
                const auto size = int(path.points.size());
                if (!count) return size;
                if (count < size) return fail(87);
                if (!c.arg(1) || !c.arg(2)) return fail(87);
                if (size) {
                    c.memory.write(c.arg(1), path.points.data(), path.points.size() * sizeof(Point));
                    c.memory.write(c.arg(2), path.types.data(), path.types.size());
                }
                return size;
            }
            if (name == "FlattenPath") {
                flatten(path);
                return 1;
            }
            if (name == "WidenPath") return widen(c, host, dc, path);
            if (name == "PathToRegion") {
                auto region = to_region(c, host, *state, path);
                if (region) paths_.erase(it);
                return region;
            }
            if (name == "SelectClipPath") {
                const auto mode = Va(std::uint32_t(c.arg(1)));
                if (mode < 1 || mode > 5) return fail(87);
                auto region = to_region(c, host, *state, path);
                if (!region) return 0;
                const auto result = host.call("ExtSelectClipRgn", c, {dc, region, mode}, {});
                host.call("DeleteObject", c, {region}, {});
                if (!result) return 0;
                paths_.erase(it);
                return 1;
            }
            if (name == "FillPath" || name == "StrokePath" || name == "StrokeAndFillPath") {
                const auto list = figures(path);
                paths_.erase(it);
                bool ok = true;
                if (name != "StrokePath") ok = fill(c, host, dc, list) && ok;
                if (name != "FillPath") ok = stroke(c, host, dc, list, name == "StrokeAndFillPath") && ok;
                return ok ? 1 : 0;
            }
        } catch (const MemoryFault&) { return fail(998); }
        return fail(87);
    }

private:
    std::map<Va, Path> paths_;
    std::map<Va, float> miters_;

    static std::vector<Point> read_points(Call& c, Va address, std::size_t count) {
        if (!address || !count || count > DrawingState::max_points) throw MemoryFault(address, 1);
        std::vector<Point> points(count);
        c.memory.read(address, points.data(), count * sizeof(Point));
        return points;
    }

    // Rectangle-based shapes in GM_COMPATIBLE exclude the right and bottom edges.
    static void box(Call& c, int& left, int& top, int& right, int& bottom) {
        left = int(c.arg(1)); top = int(c.arg(2)); right = int(c.arg(3)); bottom = int(c.arg(4));
        if (left > right) std::swap(left, right);
        if (top > bottom) std::swap(top, bottom);
        --right;
        --bottom;
    }

    Va record(std::string_view name, Call& c, DrawingState& state, Path& path) {
        auto fail = [&](unsigned code) -> Va { c.error(code); return 0; };
        const bool clockwise = state.arc_direction == 2;
        if (name == "MoveToEx") {
            if (c.arg(3)) c.memory.write(c.arg(3), state.current);
            state.current = {int(c.arg(1)), int(c.arg(2))};
            path.figure = false;
            return 1;
        }
        if (name == "LineTo") {
            path.begin(state.current);
            state.current = {int(c.arg(1)), int(c.arg(2))};
            path.add(state.current, line_to);
            return 1;
        }
        if (name == "Polyline" || name == "Polygon" || name == "PolyBezier") {
            const auto count = std::uint32_t(c.arg(2));
            const bool bezier = name == "PolyBezier";
            if (count < 2 || (bezier && count % 3 != 1)) return fail(87);
            auto points = read_points(c, c.arg(1), count);
            path.move(points[0]);
            for (std::size_t i = 1; i < points.size(); ++i) path.add(points[i], bezier ? bezier_to : line_to);
            if (name == "Polygon") path.close();
            path.figure = false;
            return 1;
        }
        if (name == "PolylineTo" || name == "PolyBezierTo") {
            const auto count = std::uint32_t(c.arg(2));
            const bool bezier = name == "PolyBezierTo";
            if (!count || (bezier && count % 3)) return fail(87);
            auto points = read_points(c, c.arg(1), count);
            path.begin(state.current);
            for (auto p : points) path.add(p, bezier ? bezier_to : line_to);
            state.current = points.back();
            return 1;
        }
        if (name == "PolyPolygon" || name == "PolyPolyline") {
            const auto contours = std::uint32_t(c.arg(3));
            if (!contours || contours > DrawingState::max_points || !c.arg(2)) return fail(87);
            std::vector<std::uint32_t> counts(contours);
            c.memory.read(c.arg(2), counts.data(), contours * sizeof(std::uint32_t));
            std::uint64_t total = 0;
            for (auto n : counts) {
                if (n < 2) return fail(87);
                total += n;
            }
            if (total > DrawingState::max_points) return fail(87);
            auto points = read_points(c, c.arg(1), std::size_t(total));
            std::size_t at = 0;
            for (auto n : counts) {
                path.move(points[at]);
                for (std::size_t i = 1; i < n; ++i) path.add(points[at + i], line_to);
                if (name == "PolyPolygon") path.close();
                at += n;
            }
            path.figure = false;
            return 1;
        }
        if (name == "Rectangle") {
            int l, t, r, b;
            box(c, l, t, r, b);
            if (clockwise) {
                path.move({l, t});
                path.add({r, t}, line_to);
                path.add({r, b}, line_to);
                path.add({l, b}, line_to);
            } else {
                path.move({r, t});
                path.add({l, t}, line_to);
                path.add({l, b}, line_to);
                path.add({r, b}, line_to);
            }
            path.close();
            return 1;
        }
        if (name == "Ellipse") {
            int l, t, r, b;
            box(c, l, t, r, b);
            const double cx = (l + r) / 2.0, cy = (t + b) / 2.0, rx = (r - l) / 2.0, ry = (b - t) / 2.0;
            std::vector<Point> curve;
            const double turn = 2 * std::acos(-1.0);
            arc_beziers(curve, cx, cy, rx, ry, 0, clockwise ? -turn : turn);
            path.move({int(std::lround(cx + rx)), int(std::lround(cy))});
            for (auto p : curve) path.add(p, bezier_to);
            path.close();
            return 1;
        }
        if (name == "RoundRect") {
            int l, t, r, b;
            box(c, l, t, r, b);
            const double ex = std::min<double>(std::abs(int(c.arg(5))), r - l) / 2.0;
            const double ey = std::min<double>(std::abs(int(c.arg(6))), b - t) / 2.0;
            const double quarter = std::acos(-1.0) / 2;
            // Corners counterclockwise from the top right; clockwise reverses.
            struct Corner { double cx, cy, from; };
            std::vector<Corner> corners{{r - ex, t + ey, 0}, {l + ex, t + ey, quarter},
                                        {l + ex, b - ey, 2 * quarter}, {r - ex, b - ey, 3 * quarter}};
            std::vector<Point> out;
            auto start = [&](const Corner& k, double angle) {
                return Point{int(std::lround(k.cx + ex * std::cos(angle))), int(std::lround(k.cy - ey * std::sin(angle)))};
            };
            if (!clockwise) {
                path.move(start(corners[0], 0));
                for (std::size_t i = 0; i < 4; ++i) {
                    if (i) path.add(start(corners[i], corners[i].from), line_to);
                    std::vector<Point> curve;
                    arc_beziers(curve, corners[i].cx, corners[i].cy, ex, ey, corners[i].from, quarter);
                    for (auto p : curve) path.add(p, bezier_to);
                }
            } else {
                path.move(start(corners[0], quarter));
                for (int i = 0; i < 4; ++i) {
                    const auto& k = corners[(4 - i) % 4];
                    const double from = (4 - i) % 4 == 0 ? quarter : k.from + quarter;
                    if (i) path.add(start(k, from), line_to);
                    std::vector<Point> curve;
                    arc_beziers(curve, k.cx, k.cy, ex, ey, from, -quarter);
                    for (auto p : curve) path.add(p, bezier_to);
                }
            }
            path.close();
            return 1;
        }
        if (name == "Arc" || name == "ArcTo" || name == "Chord" || name == "Pie") {
            int l, t, r, b;
            box(c, l, t, r, b);
            const double cx = (l + r) / 2.0, cy = (t + b) / 2.0, rx = (r - l) / 2.0, ry = (b - t) / 2.0;
            auto angle = [&](int x, int y) {
                return std::atan2(-(y - cy) / std::max(ry, .5), (x - cx) / std::max(rx, .5));
            };
            const double from = angle(int(c.arg(5)), int(c.arg(6)));
            double to = angle(int(c.arg(7)), int(c.arg(8)));
            const double turn = 2 * std::acos(-1.0);
            if (!clockwise) { if (to <= from) to += turn; }
            else if (to >= from) to -= turn;
            const Point first{int(std::lround(cx + rx * std::cos(from))), int(std::lround(cy - ry * std::sin(from)))};
            std::vector<Point> curve;
            arc_beziers(curve, cx, cy, rx, ry, from, to - from);
            if (name == "ArcTo") {
                path.begin(state.current);
                path.add(first, line_to);
            } else if (name == "Pie") {
                path.move({int(std::lround(cx)), int(std::lround(cy))});
                path.add(first, line_to);
            } else {
                path.move(first);
            }
            for (auto p : curve) path.add(p, bezier_to);
            if (name == "ArcTo") state.current = curve.empty() ? first : curve.back();
            if (name == "Chord" || name == "Pie") path.close();
            else if (name == "Arc") path.figure = false;
            return 1;
        }
        if (name == "AngleArc") {
            // (dc, x, y, radius, start degrees, sweep degrees): a line from
            // the current position to the arc start, then the arc.
            const int x = int(c.arg(1)), y = int(c.arg(2));
            const auto radius = std::uint32_t(c.arg(3));
            const double pi = std::acos(-1.0);
            const double from = double(c.fp<float>(4)) * pi / 180, sweep = double(c.fp<float>(5)) * pi / 180;
            const Point first{int(std::lround(x + radius * std::cos(from))), int(std::lround(y - radius * std::sin(from)))};
            path.begin(state.current);
            path.add(first, line_to);
            std::vector<Point> curve;
            if (sweep != 0) arc_beziers(curve, x, y, radius, radius, from, sweep);
            for (auto p : curve) path.add(p, bezier_to);
            state.current = curve.empty() ? first : curve.back();
            return 1;
        }
        if (name == "PolyDraw") {
            const auto count = std::uint32_t(c.arg(3));
            if (!count) return 1;
            auto points = read_points(c, c.arg(1), count);
            std::vector<std::uint8_t> types(count);
            c.memory.read(c.arg(2), types.data(), count);
            // Validate before changing the path.
            for (std::size_t i = 0; i < count; ++i) {
                const auto type = types[i] & ~close_figure;
                if (type != move_to && type != line_to && type != bezier_to) return fail(87);
                if (type == bezier_to) {
                    if (i + 2 >= count || (types[i + 1] & ~close_figure) != bezier_to ||
                        (types[i + 2] & ~close_figure) != bezier_to) return fail(87);
                    i += 2;
                }
            }
            for (std::size_t i = 0; i < count; ++i) {
                const auto type = types[i] & ~close_figure;
                if (type == move_to) path.move(points[i]);
                else {
                    path.begin(state.current);
                    path.add(points[i], std::uint8_t(type));
                }
                state.current = points[i];
                if (types[i] & close_figure) path.close();
            }
            return 1;
        }
        return fail(87);
    }

    static void flatten(Path& path) {
        Path flat;
        flat.open = path.open;
        flat.figure = path.figure;
        for (const auto& f : figures(path)) {
            flat.move(f.points.front());
            for (std::size_t i = 1; i < f.points.size(); ++i) flat.add(f.points[i], line_to);
            if (f.closed) flat.types.back() |= close_figure;
        }
        flat.figure = path.figure;
        path = std::move(flat);
    }

    static Va poly_draw_direct(Call& c, Host& host, DrawingState& state) {
        // Outside a path, PolyDraw draws its figures with the current pen.
        Path temporary;
        temporary.open = true;
        Paths self;
        const auto recorded = self.record("PolyDraw", c, state, temporary);
        if (!recorded) return 0;
        const Point after = state.current;
        auto list = figures(temporary);
        bool ok = self.stroke(c, host, c.arg(0), list, false);
        state.current = after;
        return ok ? 1 : 0;
    }

    static Va angle_arc_direct(Call& c, Host& host, DrawingState& state) {
        Path temporary;
        temporary.open = true;
        Paths self;
        if (!self.record("AngleArc", c, state, temporary)) return 0;
        const Point after = state.current;
        bool ok = self.stroke(c, host, c.arg(0), figures(temporary), false);
        state.current = after;
        return ok ? 1 : 0;
    }

    bool stroke(Call& c, Host& host, Va dc, const std::vector<Figure>& list, bool) {
        if (list.empty()) return true;
        std::vector<Point> all;
        std::vector<std::uint32_t> counts;
        for (const auto& f : list) {
            if (f.points.size() < 2) continue;
            all.insert(all.end(), f.points.begin(), f.points.end());
            std::uint32_t n = std::uint32_t(f.points.size());
            if (f.closed) {
                all.push_back(f.points.front());
                ++n;
            }
            counts.push_back(n);
        }
        if (counts.empty()) return true;
        return host.call("PolyPolyline", c, {dc, 0, 0, Va(counts.size())},
                         {buffer(1, all), buffer(2, counts)}) != 0;
    }

    bool fill(Call& c, Host& host, Va dc, const std::vector<Figure>& list) {
        std::vector<Point> all;
        std::vector<std::int32_t> counts;
        for (const auto& f : list) {
            if (f.points.size() < 3) continue;
            all.insert(all.end(), f.points.begin(), f.points.end());
            counts.push_back(std::int32_t(f.points.size()));
        }
        if (counts.empty()) return true;
        // The brush alone fills the interior. The current pen is restored.
        const auto null_pen = host.call("GetStockObject", c, {8}, {});
        const auto old = host.call("SelectObject", c, {dc, null_pen}, {});
        const auto drawn = host.call("PolyPolygon", c, {dc, 0, 0, Va(counts.size())},
                                     {buffer(1, all), buffer(2, counts)});
        if (old) host.call("SelectObject", c, {dc, old}, {});
        return drawn != 0;
    }

    Va to_region(Call& c, Host& host, DrawingState& state, const Path& path) {
        std::vector<Point> all;
        std::vector<std::int32_t> counts;
        for (const auto& f : figures(path)) {
            if (f.points.size() < 3) continue;
            for (auto p : f.points) {
                if (!state.mapping.device(p)) { c.error(534); return 0; }
                all.push_back(p);
            }
            counts.push_back(std::int32_t(f.points.size()));
        }
        if (counts.empty()) return host.call("CreateRectRgn", c, {0, 0, 0, 0}, {});
        return host.call("CreatePolyPolygonRgn", c, {0, 0, Va(counts.size()), Va(state.fill_mode)},
                         {buffer(0, all), buffer(1, counts)});
    }

    // Replaces each segment by the closed outline the current pen would
    // cover: a quadrilateral around the segment plus a square join cap.
    Va widen(Call&, Host& host, Va dc, Path& path) {
        const int width = std::max(1, host.pen_width(dc));
        const double half = width / 2.0;
        Path wide;
        for (const auto& f : figures(path)) {
            auto pts = f.points;
            if (f.closed) pts.push_back(pts.front());
            for (std::size_t i = 1; i < pts.size(); ++i) {
                const double dx = pts[i].x - pts[i-1].x, dy = pts[i].y - pts[i-1].y;
                const double length = std::hypot(dx, dy);
                if (length == 0) continue;
                const double nx = -dy / length * half, ny = dx / length * half;
                const double ex = dx / length * half, ey = dy / length * half;
                auto p = [&](double x, double y) { return Point{int(std::lround(x)), int(std::lround(y))}; };
                wide.move(p(pts[i-1].x + nx - ex, pts[i-1].y + ny - ey));
                wide.add(p(pts[i].x + nx + ex, pts[i].y + ny + ey), line_to);
                wide.add(p(pts[i].x - nx + ex, pts[i].y - ny + ey), line_to);
                wide.add(p(pts[i-1].x - nx - ex, pts[i-1].y - ny - ey), line_to);
                wide.close();
            }
        }
        path = std::move(wide);
        return 1;
    }
};

} // namespace transmute::win64::gdi::paths
