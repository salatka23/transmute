#pragma once

// The figures of the GDI line, curve and closed-shape functions, in device
// coordinates. A drawing call renders them at once and an open path bracket
// collects them, so both see the same geometry under every mapping.

#include "win64/abi/call.hpp"
#include "win64/gui/gdi_drawing.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <string_view>
#include <vector>

namespace transmute::win64::gdi::figures {

using Vertex = Path::Vertex;

struct Invalid { unsigned error{87}; };

using std::numbers::pi;

// The frame of an ellipse or box. A compatible device context excludes the
// right and bottom edges of the device rectangle; an advanced one includes
// them, and its world transform may turn the figure.
struct Frame {
    double left{}, top{}, right{}, bottom{};
    Affine map{};
    bool empty{};

    double cx() const { return (left + right) / 2; }
    double cy() const { return (top + bottom) / 2; }
    double rx() const { return (right - left) / 2; }
    double ry() const { return (bottom - top) / 2; }
    Vertex at(double x, double y) const {
        const auto [u, v] = map(x, y);
        return {u, v};
    }
    // A point on the ellipse; angles grow counterclockwise on the screen.
    Vertex on(double angle) const { return at(cx() + rx() * std::cos(angle), cy() - ry() * std::sin(angle)); }

    Frame(Call& c, const Mapping& mapping) {
        offscreen::Rect r{int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4))};
        if (mapping.graphics == 2) map = mapping.matrix();
        else {
            if (!mapping.rectangle(r)) throw Invalid{534};
        }
        if (r.left > r.right) std::swap(r.left, r.right);
        if (r.top > r.bottom) std::swap(r.top, r.bottom);
        if (mapping.graphics != 2) { --r.right; --r.bottom; }
        left = r.left; top = r.top; right = r.right; bottom = r.bottom;
        empty = left > right || top > bottom;
    }
};

inline Vertex device(const Mapping& mapping, Point p) {
    Point q = p;
    if (!mapping.device(q)) throw Invalid{534};
    if (mapping.plain()) return {double(q.x), double(q.y)};
    const auto [x, y] = mapping.matrix()(p.x, p.y);
    return {x, y};
}

// Cubic curves for an elliptical arc, one for each quadrant it touches.
// `whole` keeps the empty curve of an arc that ends on a quadrant.
inline void arc(Path& path, const Frame& f, double from, double to, bool whole = false) {
    const double quarter = pi / 2, sign = to < from ? -1 : 1;
    double at = from;
    for (int guard = 0; guard < 8; ++guard) {
        double next = sign > 0 ? (std::floor(at / quarter + 1e-9) + 1) * quarter
                               : (std::ceil(at / quarter - 1e-9) - 1) * quarter;
        const bool last = sign > 0 ? next >= to - 1e-9 : next <= to + 1e-9;
        if (last) next = to;
        const double k = 4.0 / 3.0 * std::tan((next - at) / 4);
        const double c0 = std::cos(at), s0 = std::sin(at), c1 = std::cos(next), s1 = std::sin(next);
        auto point = [&](double x, double y) { return f.at(f.cx() + f.rx() * x, f.cy() - f.ry() * y); };
        path.add(point(c0 - k * s0, s0 + k * c0), bezier_to);
        path.add(point(c1 + k * s1, s1 - k * c1), bezier_to);
        path.add(point(c1, s1), bezier_to);
        at = next;
        if (last) break;
    }
    if (whole && std::abs(to / quarter - std::round(to / quarter)) < 1e-6)
        for (int i = 0; i < 3; ++i) path.add(f.on(to), bezier_to);
}

inline std::vector<Point> read_points(Call& c, Va address, std::size_t count) {
    if (!address || !count || count > DrawingState::max_points) throw Invalid{};
    std::vector<Point> points(count);
    c.memory.read(address, points.data(), count * sizeof(Point));
    return points;
}

// Add the figures of one call to a path and move the current position. The
// whole input is read and checked before either changes, except by PolyDraw,
// which keeps the figures that precede an invalid point type.
inline void record(std::string_view name, Call& c, DrawingState& state, Path& path) {
    const auto& mapping = state.mapping;
    const bool clockwise = state.arc_direction == 2;
    // Figures of their own leave the current position alone.
    const auto before = path.pen;
    auto alone = [&] { path.end(); path.pen = before; };
    auto to_device = [&](const std::vector<Point>& points) {
        std::vector<Vertex> out;
        out.reserve(points.size());
        for (auto p : points) out.push_back(device(mapping, p));
        return out;
    };
    if (name == "LineTo") {
        const Point p{int(c.arg(1)), int(c.arg(2))};
        const auto v = device(mapping, p);
        path.begin();
        path.add(v, line_to);
        state.current = p;
        return;
    }
    if (name == "Polyline" || name == "Polygon" || name == "PolyBezier") {
        const auto count = std::uint32_t(c.arg(2));
        const bool bezier = name == "PolyBezier";
        if (count < 2 || (bezier && count % 3 != 1)) throw Invalid{};
        const auto points = to_device(read_points(c, c.arg(1), count));
        path.move(points[0]);
        for (std::size_t i = 1; i < points.size(); ++i) path.add(points[i], bezier ? bezier_to : line_to);
        if (name == "Polygon") path.close();
        return alone();
    }
    if (name == "PolylineTo" || name == "PolyBezierTo") {
        const auto count = std::uint32_t(c.arg(2));
        const bool bezier = name == "PolyBezierTo";
        if (!count || (bezier && count % 3)) throw Invalid{};
        const auto points = read_points(c, c.arg(1), count);
        const auto placed = to_device(points);
        path.begin();
        for (auto p : placed) path.add(p, bezier ? bezier_to : line_to);
        state.current = points.back();
        return;
    }
    if (name == "PolyPolygon" || name == "PolyPolyline") {
        const auto contours = std::uint32_t(c.arg(3));
        if (!c.arg(1) || !c.arg(2) || !contours || contours > DrawingState::max_points) throw Invalid{};
        std::vector<std::uint32_t> counts(contours);
        c.memory.read(c.arg(2), counts.data(), contours * sizeof(std::uint32_t));
        std::uint64_t total = 0;
        for (auto n : counts) {
            if (n < 2) throw Invalid{};
            total += n;
        }
        if (total > DrawingState::max_points) throw Invalid{};
        const auto points = to_device(read_points(c, c.arg(1), std::size_t(total)));
        std::size_t at = 0;
        for (auto n : counts) {
            path.move(points[at]);
            for (std::size_t i = 1; i < n; ++i) path.add(points[at + i], line_to);
            if (name == "PolyPolygon") path.close();
            at += n;
        }
        return alone();
    }
    if (name == "Rectangle" || (name == "RoundRect" && (!int(c.arg(5)) || !int(c.arg(6))))) {
        const Frame f(c, mapping);
        if (f.empty) return;
        const Vertex corners[]{f.at(f.right, f.top), f.at(f.left, f.top), f.at(f.left, f.bottom), f.at(f.right, f.bottom)};
        path.move(corners[clockwise ? 3 : 0]);
        for (int i = 1; i < 4; ++i) path.add(corners[clockwise ? 3 - i : i], line_to);
        path.close();
        return alone();
    }
    if (name == "Ellipse") {
        const Frame f(c, mapping);
        if (f.empty) return;
        path.move(f.on(0));
        arc(path, f, 0, clockwise ? -2 * pi : 2 * pi);
        path.close();
        return alone();
    }
    if (name == "RoundRect") {
        const Frame f(c, mapping);
        if (f.empty) return;
        double ex = std::abs(int(c.arg(5))), ey = std::abs(int(c.arg(6)));
        if (mapping.graphics != 2) { ex *= mapping.scale_x(); ey *= mapping.scale_y(); }
        ex = std::min(ex, f.right - f.left) / 2;
        ey = std::min(ey, f.bottom - f.top) / 2;
        // Corners counterclockwise from the top right.
        std::vector<Frame> corners(4, f);
        auto place = [&](Frame& k, double x, double y) { k.left = x; k.right = x + 2 * ex; k.top = y; k.bottom = y + 2 * ey; };
        place(corners[0], f.right - 2 * ex, f.top);
        place(corners[1], f.left, f.top);
        place(corners[2], f.left, f.bottom - 2 * ey);
        place(corners[3], f.right - 2 * ex, f.bottom - 2 * ey);
        const double quarter = pi / 2;
        for (int i = 0; i < 4; ++i) {
            const int k = clockwise ? 3 - i : i;
            const double from = quarter * (clockwise ? k + 1 : k), to = quarter * (clockwise ? k : k + 1);
            if (i) path.add(corners[std::size_t(k)].on(from), line_to);
            else path.move(corners[std::size_t(k)].on(from));
            arc(path, corners[std::size_t(k)], from, to);
        }
        path.close();
        return alone();
    }
    if (name == "Arc" || name == "ArcTo" || name == "Chord" || name == "Pie") {
        const Frame f(c, mapping);
        if (f.empty || (name != "ArcTo" && f.left == f.right && f.top == f.bottom)) return;
        auto angle = [&](Point p) {
            if (mapping.graphics != 2 && !mapping.device(p)) throw Invalid{534};
            return std::atan2(-(p.y - f.cy()) / std::max(f.ry(), .5), (p.x - f.cx()) / std::max(f.rx(), .5));
        };
        const double from = angle({int(c.arg(5)), int(c.arg(6))});
        double to = angle({int(c.arg(7)), int(c.arg(8))});
        if (!clockwise) { if (to <= from) to += 2 * pi; }
        else if (to >= from) to -= 2 * pi;
        if (name == "ArcTo") {
            path.begin();
            path.add(f.on(from), line_to);
        } else path.move(f.on(from));
        arc(path, f, from, to);
        if (name == "ArcTo") {
            Point p;
            const auto back = mapping.matrix().inverse();
            if (back && Mapping::round((*back)(path.pen.x, path.pen.y), p)) state.current = p;
            return;
        }
        if (name == "Pie") path.add(f.at(f.cx(), f.cy()), line_to);
        if (name != "Arc") path.close();
        return alone();
    }
    if (name == "AngleArc") {
        // (dc, x, y, radius, start degrees, sweep degrees): a line from the
        // current position to the start of the arc, then the arc.
        const int x = int(c.arg(1)), y = int(c.arg(2));
        const double radius = std::uint32_t(c.arg(3));
        const double from = double(c.fp<float>(4)) * pi / 180, sweep = double(c.fp<float>(5)) * pi / 180;
        if (!std::isfinite(from) || !std::isfinite(sweep) || radius > (1 << 26)) throw Invalid{};
        const Va box[]{0, Va(x), Va(y), Va(x), Va(y)};
        Call centre(c.memory, box);
        Mapping turned = mapping;
        turned.graphics = 2;
        Frame f(centre, turned);
        f.left -= radius; f.top -= radius; f.right += radius; f.bottom += radius;
        path.begin();
        path.add(f.on(from), line_to);
        // More than one turn draws the circle over itself once.
        const double end = from + std::clamp(sweep, -4 * pi, 4 * pi);
        for (double at = from; at != end;) {
            const double next = std::abs(end - at) > 2 * pi ? at + std::copysign(2 * pi, sweep) : end;
            arc(path, f, at, next, sweep > 0 && next == end);
            at = next;
        }
        Point p;
        const auto back = mapping.matrix().inverse();
        if (back && Mapping::round((*back)(path.pen.x, path.pen.y), p)) state.current = p;
        return;
    }
    if (name == "PolyDraw") {
        const auto count = std::uint32_t(c.arg(3));
        if (!count) return;
        const auto points = read_points(c, c.arg(1), count);
        const auto placed = to_device(points);
        if (!c.arg(2)) throw Invalid{};
        std::vector<std::uint8_t> types(count);
        c.memory.read(c.arg(2), types.data(), count);
        const auto start = path.pen;
        auto stop = [&] { path.pen = start; path.end(); throw Invalid{}; };
        for (std::size_t i = 0; i < count; ++i) {
            const auto type = types[i];
            if (type == move_to) {
                // A move alone leaves no figure behind.
                path.pen = placed[i];
                path.end();
                continue;
            }
            const auto kind = type & ~close_figure;
            if (kind == line_to) {
                path.begin();
                path.add(placed[i], line_to);
            } else if (kind == bezier_to && type == kind && i + 2 < count && types[i+1] == bezier_to &&
                       (types[i+2] & ~close_figure) == bezier_to) {
                path.begin();
                for (int k = 0; k < 3; ++k) path.add(placed[i + std::size_t(k)], bezier_to);
                i += 2;
            } else stop();
            if (types[i] & close_figure) path.close();
        }
        state.current = points.back();
        return;
    }
    throw Invalid{};
}

inline void flatten_bezier(std::vector<Vertex>& out, Vertex p0, Vertex p1, Vertex p2, Vertex p3) {
    const double length = std::hypot(p1.x - p0.x, p1.y - p0.y) + std::hypot(p2.x - p1.x, p2.y - p1.y) +
                          std::hypot(p3.x - p2.x, p3.y - p2.y);
    const int steps = std::clamp(int(length / 2), 1, 256);
    for (int k = 1; k <= steps; ++k) {
        const double t = double(k) / steps, u = 1 - t;
        out.push_back({u*u*u*p0.x + 3*u*u*t*p1.x + 3*u*t*t*p2.x + t*t*t*p3.x,
                       u*u*u*p0.y + 3*u*u*t*p1.y + 3*u*t*t*p2.y + t*t*t*p3.y});
    }
}

// Figures with only line segments. Each keeps whether it was closed.
struct Figure {
    std::vector<Vertex> points;
    bool closed{};
};

inline std::vector<Figure> flatten(const Path& path) {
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

} // namespace transmute::win64::gdi::figures
