#pragma once

// GDI path brackets (BeginPath ... EndPath), written from the Microsoft
// Learn descriptions of the path functions. gdi_figures.hpp collects the
// figures; the DC's rasterizer renders them, so pens, brushes, clip and ROP2
// behave as they do for shapes.

#include "win64/abi/call.hpp"
#include "win64/gui/gdi_figures.hpp"
#include "win64/gui/regions.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace transmute::win64::gdi::paths {

using figures::Figure;
using figures::Vertex;

struct Host {
    // Null when the handle is not a DC.
    std::function<DrawingState*(Va dc)> state;
    // StrokePath, FillPath or StrokeAndFillPath of a finished path.
    std::function<Va(std::string_view, Call&, const Path&)> render;
    std::function<Stroke(Va dc)> stroke;
    std::function<Va(regions::Region)> region;                          // a new region object
    std::function<Va(Call&, Va dc, regions::Region, unsigned mode)> clip;  // device coordinates
};

inline bool supports(std::string_view name) {
    constexpr std::string_view names[]{
        "BeginPath", "EndPath", "AbortPath", "CloseFigure", "StrokePath", "FillPath",
        "StrokeAndFillPath", "PathToRegion", "GetPath", "FlattenPath", "WidenPath", "SelectClipPath"};
    return std::ranges::find(names, name) != std::end(names);
}

// The interior of a path's figures, each closed by a straight line.
inline regions::Region interior(const Path& path, bool winding) {
    std::vector<std::pair<double, double>> points;
    std::vector<int> counts;
    for (const auto& f : figures::flatten(path)) {
        if (f.points.size() < 3) continue;
        for (auto p : f.points) points.emplace_back(std::floor(p.x + .5), std::floor(p.y + .5));
        counts.push_back(int(f.points.size()));
    }
    return counts.empty() ? regions::Region{} : regions::polygon(points, counts, winding);
}

inline Path flat(const Path& path) {
    Path out;
    for (const auto& f : figures::flatten(path)) {
        out.move(f.points.front());
        for (std::size_t i = 1; i < f.points.size(); ++i) out.add(f.points[i], line_to);
        if (f.closed) out.close();
    }
    out.pen = path.pen;
    out.end();
    return out;
}

// One side of a wide line: the points at `radius` to the left of the
// direction of travel, with the pen's join on the outside of each turn.
inline void side(std::vector<Vertex>& out, const std::vector<Vertex>& p, bool closed, double radius,
                 const Stroke& pen, double miter) {
    const std::size_t n = p.size();
    auto direction = [&](std::size_t from, std::size_t to) {
        const double dx = p[to].x - p[from].x, dy = p[to].y - p[from].y, length = std::hypot(dx, dy);
        return Vertex{dx / length, dy / length};
    };
    auto shifted = [&](Vertex at, Vertex along) { return Vertex{at.x + along.y * radius, at.y - along.x * radius}; };
    for (std::size_t i = 0; i < n; ++i) {
        if (!closed && i == 0) { out.push_back(shifted(p[0], direction(0, 1))); continue; }
        if (!closed && i == n - 1) { out.push_back(shifted(p[i], direction(i - 1, i))); continue; }
        const std::size_t before = (i + n - 1) % n, after = (i + 1) % n;
        const auto u = direction(before, i), v = direction(i, after);
        const auto a = shifted(p[i], u), b = shifted(p[i], v);
        const double turn = u.x * v.y - u.y * v.x, dot = u.x * v.x + u.y * v.y;
        const double sine = std::sqrt(std::max(0., (1 + dot) / 2)); // of half the angle at the join
        const Vertex tip{(a.x + b.x) / 2, (a.y + b.y) / 2};
        auto point = [&] { // where both offset lines meet
            const double mx = tip.x - p[i].x, my = tip.y - p[i].y, m = std::hypot(mx, my), reach = radius / sine;
            return Vertex{p[i].x + mx / m * reach, p[i].y + my / m * reach};
        };
        const double shortest = std::min(std::hypot(p[i].x - p[before].x, p[i].y - p[before].y),
                                         std::hypot(p[after].x - p[i].x, p[after].y - p[i].y));
        if (std::abs(turn) < 1e-9 && dot > 0) out.push_back(a);
        else if (turn < 0) { // the inside of the turn
            if (sine > 1e-6 && radius / sine <= shortest) out.push_back(point());
            else { out.push_back(a); out.push_back(p[i]); out.push_back(b); }
        } else if (pen.join == 0x2000 && sine > 1e-6 && 1 / sine <= miter) out.push_back(point());
        else {
            out.push_back(a);
            if (!pen.join) {
                const double from = std::atan2(a.y - p[i].y, a.x - p[i].x), sweep = std::acos(std::clamp(dot, -1., 1.));
                const int steps = std::max(1, int(std::ceil(sweep * radius / 3)));
                for (int k = 1; k < std::min(steps, 64); ++k) {
                    const double t = from + sweep * k / std::min(steps, 64);
                    out.push_back({p[i].x + radius * std::cos(t), p[i].y + radius * std::sin(t)});
                }
            }
            out.push_back(b);
        }
    }
}

// The outline of the area the pen would cover.
inline Path widened(const Path& path, const Stroke& pen, double width, double miter) {
    Path out;
    const double radius = std::max(1.0, width) / 2;
    auto contour = [&](const std::vector<Vertex>& points) {
        if (points.size() < 2) return;
        out.move(points.front());
        for (std::size_t i = 1; i < points.size(); ++i) out.add(points[i], line_to);
        out.close();
    };
    for (const auto& f : figures::flatten(path)) {
        std::vector<Vertex> p;
        for (auto v : f.points) if (p.empty() || std::hypot(p.back().x - v.x, p.back().y - v.y) > 1e-9) p.push_back(v);
        if (f.closed && p.size() > 1 && std::hypot(p.back().x - p.front().x, p.back().y - p.front().y) <= 1e-9) p.pop_back();
        if (p.size() < 2) continue;
        const bool closed = f.closed && p.size() > 2;
        std::vector<Vertex> left, right, back(p.rbegin(), p.rend());
        side(left, p, closed, radius, pen, miter);
        side(right, back, closed, radius, pen, miter);
        if (closed) { contour(left); contour(right); continue; }
        auto cap = [&](std::vector<Vertex>& points, Vertex at, Vertex from) {
            const double dx = at.x - from.x, dy = at.y - from.y, length = std::hypot(dx, dy);
            const double ux = dx / length * radius, uy = dy / length * radius;
            if (pen.cap == 0x100) {
                points.push_back({at.x + uy + ux, at.y - ux + uy});
                points.push_back({at.x - uy + ux, at.y + ux + uy});
            } else if (!pen.cap) {
                const int steps = std::clamp(int(radius), 2, 64);
                const double start = std::atan2(-ux, uy);
                for (int k = 1; k < steps; ++k) {
                    const double t = start + figures::pi * k / steps;
                    points.push_back({at.x + radius * std::cos(t), at.y + radius * std::sin(t)});
                }
            }
        };
        cap(left, p.back(), p[p.size() - 2]);
        left.insert(left.end(), right.begin(), right.end());
        cap(left, p.front(), p[1]);
        contour(left);
    }
    out.pen = path.pen;
    out.end();
    return out;
}

inline Va dispatch(std::string_view name, Call& c, Host& host) {
    // GetPath reports failure as -1; the rest return FALSE or NULL.
    auto fail = [&](unsigned code) -> Va { c.error(code); return name == "GetPath" ? Va(-1) : 0; };
    const Va dc = c.arg(0);
    auto* state = host.state(dc);
    if (!state) return fail(6);
    auto& path = state->path;
    constexpr unsigned incomplete = 1003; // ERROR_CAN_NOT_COMPLETE
    try {
        if (name == "BeginPath") {
            path.emplace();
            path->open = true;
            path->pen = figures::device(state->mapping, state->current);
            return 1;
        }
        if (name == "AbortPath") {
            path.reset();
            return 1;
        }
        if (name == "EndPath" || name == "CloseFigure") {
            if (!path || !path->open) return fail(incomplete);
            if (name == "EndPath") path->open = false;
            else if (path->figure) path->close();
            return 1;
        }
        // The remaining functions need a closed path.
        if (!path || path->open) return fail(incomplete);
        if (name == "GetPath") {
            const auto count = int(c.arg(3));
            const auto size = int(path->points.size());
            if (!count) return Va(size);
            if (count < size || !c.arg(1) || !c.arg(2)) return fail(87);
            std::vector<Point> points;
            const auto back = state->mapping.matrix().inverse();
            for (auto p : path->points) {
                Point q;
                if (!back || !Mapping::round((*back)(p.x, p.y), q)) return fail(534);
                points.push_back(q);
            }
            if (size) {
                c.memory.write(c.arg(1), points.data(), points.size() * sizeof(Point));
                c.memory.write(c.arg(2), path->types.data(), path->types.size());
            }
            return Va(size);
        }
        if (name == "FlattenPath") { *path = flat(*path); return 1; }
        if (name == "WidenPath") {
            const auto pen = host.stroke(dc);
            const double scale = pen.geometric || pen.pen.width > 1 ? state->mapping.scale_x() : 1;
            *path = widened(*path, pen, std::max(1, pen.pen.width) * scale, state->miter);
            return 1;
        }
        // These consume the path, even an empty one.
        if (name == "PathToRegion" || name == "SelectClipPath") {
            const auto mode = name == "SelectClipPath" ? unsigned(c.arg(1)) : 1;
            if (mode < 1 || mode > 5) return fail(87);
            const auto done = *std::exchange(path, std::nullopt);
            if (done.points.empty()) return 0;
            auto shape = interior(done, state->fill_mode == 2);
            return name == "PathToRegion" ? host.region(std::move(shape)) : host.clip(c, dc, std::move(shape), mode) != 0;
        }
        const auto done = *std::exchange(path, std::nullopt);
        return done.points.empty() ? 1 : host.render(name, c, done);
    } catch (const MemoryFault&) { return fail(998); }
    catch (const figures::Invalid& e) { return fail(e.error); }
}

} // namespace transmute::win64::gdi::paths
