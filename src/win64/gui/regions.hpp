#pragma once

#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace transmute::win64::regions {

using offscreen::Rect;
using Region = std::vector<Rect>;

inline Rect intersection(Rect a, Rect b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top),
            std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

inline Rect bounds(const Region& region) {
    if (region.empty()) return {};
    auto area = region.front();
    for (auto r : region) {
        area.left = std::min(area.left, r.left);
        area.top = std::min(area.top, r.top);
        area.right = std::max(area.right, r.right);
        area.bottom = std::max(area.bottom, r.bottom);
    }
    return area;
}

// Existing paint regions are already disjoint. Subtract one invalidation
// without rebuilding every unchanged band in the damage list.
inline void subtract(Region& region, Rect remove) {
    Region next;
    auto add = [&](Rect part) { if (!part.empty()) next.push_back(part); };
    for (auto r : region) {
        auto cut = intersection(r, remove);
        if (cut.empty()) { add(r); continue; }
        add({r.left, r.top, r.right, cut.top});
        add({r.left, cut.bottom, r.right, r.bottom});
        add({r.left, cut.top, cut.left, cut.bottom});
        add({cut.right, cut.top, r.right, cut.bottom});
    }
    region = std::move(next);
}

inline Region rectangle(Rect r) { return r.empty() ? Region{} : Region{r}; }

inline bool valid(Rect r) {
    constexpr int limit = 1 << 26; // signed 27-bit GDI region coordinates
    for (int n : {r.left, r.top, r.right, r.bottom}) if (n < -limit || n >= limit) return false;
    return true;
}

inline unsigned kind(const Region& shape) {
    if (shape.empty()) return 1; // NULLREGION
    auto area = [](Rect r) {
        return (std::int64_t(r.right) - r.left) * (std::int64_t(r.bottom) - r.top);
    };
    auto remaining = area(bounds(shape));
    for (auto r : shape) remaining -= area(r);
    return remaining ? 3 : 2; // COMPLEXREGION or SIMPLEREGION
}

struct Limit {};
constexpr std::size_t max_rects = 65536;

// Whether the rectangles are what combine makes: bands from top to bottom,
// each with parts of one height that do not touch, from left to right.
inline bool banded(const Region& shape) {
    for (std::size_t i = 0; i < shape.size(); ++i) {
        const auto r = shape[i];
        if (r.empty()) return false;
        if (!i) continue;
        const auto before = shape[i - 1];
        if (r.top == before.top ? r.bottom != before.bottom || r.left <= before.right : r.top < before.bottom) return false;
    }
    return true;
}

// Sweep horizontal bands between all vertical endpoints. At each x, toggle
// membership in the left and/or right operand. Input rectangles within a
// shape never overlap. Coalesce identical bands so adjacent tiles form a
// single rectangle, including after aliasing CombineRgn(dst, dst, ...).
inline Region combine(const Region& a, const Region& b, unsigned mode) {
    if (a.size() > max_rects || b.size() > max_rects) throw Limit{};
    if (mode == 5) return a;
    if (mode == 1 && (a.empty() || b.empty())) return {};
    std::vector<int> ys;
    for (const auto* shape : {&a, &b}) {
        for (auto r : *shape) {
            if (r.empty()) continue;
            ys.push_back(r.top);
            ys.push_back(r.bottom);
        }
    }
    std::ranges::sort(ys);
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    // Bands in order need one pass, other shapes a look at every rectangle.
    const bool ordered[2]{banded(a), banded(b)};
    std::size_t next_band[2]{};
    if (ys.size() * ((ordered[0] ? 0 : a.size()) + (ordered[1] ? 0 : b.size())) > (8u << 20)) throw Limit{};
    // Masks index the four cases neither, left, right, and both.
    constexpr unsigned masks[]{0, 8, 14, 6, 2};
    const auto mask = masks[mode];
    Region result, row;
    std::vector<std::pair<int, unsigned>> events;
    std::size_t previous{};
    for (std::size_t i = 1; i < ys.size(); ++i) {
        const auto top = ys[i-1], bottom = ys[i];
        events.clear();
        row.clear();
        auto add = [&](const Region& shape, unsigned bit) {
            auto& at = next_band[bit - 1];
            if (ordered[bit - 1]) {
                while (at < shape.size() && shape[at].bottom <= top) ++at;
                for (auto i = at; i < shape.size() && shape[i].top <= top; ++i) {
                    events.emplace_back(shape[i].left, bit);
                    events.emplace_back(shape[i].right, bit);
                }
                return;
            }
            for (auto r : shape) if (r.top <= top && top < r.bottom && !r.empty()) {
                events.emplace_back(r.left, bit);
                events.emplace_back(r.right, bit);
            }
        };
        add(a, 1);
        add(b, 2);
        std::ranges::sort(events);
        int start{};
        unsigned state{};
        for (std::size_t next = 0; next < events.size();) {
            const auto x = events[next].first;
            const bool inside = mask & (1u << state);
            do { state ^= events[next++].second; }
            while (next < events.size() && events[next].first == x);
            const bool selected = mask & (1u << state);
            if (inside && !selected) row.push_back({start, top, x, bottom});
            if (!inside && selected) start = x;
        }
        bool extend = result.size() - previous == row.size();
        for (std::size_t j = 0; extend && j < row.size(); ++j) {
            auto prior = result[previous+j];
            extend = prior.left == row[j].left && prior.right == row[j].right && prior.bottom == top;
        }
        if (extend) {
            for (std::size_t j = previous; j < result.size(); ++j) result[j].bottom = bottom;
        } else {
            if (result.size() + row.size() > max_rects) throw Limit{};
            previous = result.size();
            result.insert(result.end(), row.begin(), row.end());
        }
    }
    return result;
}

// Shapes are sampled at pixel centres: pixel (x, y) belongs to a shape
// when (x + 0.5, y + 0.5) lies inside it. Rows are normalized into the
// same coalesced band form that combine produces.
// `rows` are one pixel high, ordered by row and then by left edge.
inline Region normalized(const Region& rows) {
    Region result, row;
    std::size_t previous = 0;
    for (std::size_t i = 0; i < rows.size();) {
        const int top = rows[i].top;
        row.clear();
        for (; i < rows.size() && rows[i].top == top; ++i) {
            if (!row.empty() && rows[i].left <= row.back().right) row.back().right = std::max(row.back().right, rows[i].right);
            else row.push_back(rows[i]);
        }
        bool extend = !result.empty() && result.size() - previous == row.size() && result.back().bottom == top;
        for (std::size_t j = 0; extend && j < row.size(); ++j)
            extend = result[previous + j].left == row[j].left && result[previous + j].right == row[j].right;
        if (extend) {
            for (std::size_t j = previous; j < result.size(); ++j) result[j].bottom = top + 1;
        } else {
            if (result.size() + row.size() > max_rects) throw Limit{};
            previous = result.size();
            result.insert(result.end(), row.begin(), row.end());
        }
    }
    return result;
}

inline Region ellipse(Rect r) {
    Region rows;
    if (r.right - r.left < 1 || r.bottom - r.top < 1) return rows;
    const double cx = (double(r.left) + r.right) / 2, cy = (double(r.top) + r.bottom) / 2;
    const double rx = (double(r.right) - r.left) / 2, ry = (double(r.bottom) - r.top) / 2;
    for (int y = r.top; y < r.bottom; ++y) {
        const double dy = (y + .5 - cy) / ry;
        if (dy * dy > 1) continue;
        const double half = rx * std::sqrt(1 - dy * dy);
        const int left = int(std::ceil(cx - half - .5)), right = int(std::floor(cx + half - .5)) + 1;
        if (left < right) rows.push_back({left, y, right, y + 1});
    }
    return normalized(rows);
}

inline Region round_rect(Rect r, int corner_width, int corner_height) {
    Region rows;
    if (r.right - r.left < 1 || r.bottom - r.top < 1) return rows;
    const double rx = std::min(std::abs(corner_width) / 2., (double(r.right) - r.left) / 2);
    const double ry = std::min(std::abs(corner_height) / 2., (double(r.bottom) - r.top) / 2);
    if (rx < 1 || ry < 1) return rectangle(r);
    for (int y = r.top; y < r.bottom; ++y) {
        const double yc = y + .5;
        double inset = 0;
        double dy = 0;
        if (yc < r.top + ry) dy = (r.top + ry - yc) / ry;
        else if (yc > r.bottom - ry) dy = (yc - (r.bottom - ry)) / ry;
        if (dy > 1) continue;
        if (dy > 0) inset = rx - rx * std::sqrt(1 - dy * dy);
        const int left = int(std::ceil(r.left + inset - .5)), right = int(std::floor(r.right - inset - .5)) + 1;
        if (left < right) rows.push_back({left, y, right, y + 1});
    }
    return normalized(rows);
}

// Polygons with ALTERNATE (even-odd) or WINDING fill. Each element of
// `counts` is the number of vertices of one closed polygon.
inline Region polygon(std::span<const std::pair<double, double>> points, std::span<const int> counts, bool winding) {
    struct Edge { double x0, y0, x1, y1; int direction; };
    std::vector<Edge> edges;
    double top = 1e300, bottom = -1e300;
    std::size_t start = 0;
    for (int count : counts) {
        if (count < 2 || start + count > points.size()) throw Limit{};
        for (int i = 0; i < count; ++i) {
            auto a = points[start + i], b = points[start + (i + 1) % count];
            top = std::min(top, a.second);
            bottom = std::max(bottom, a.second);
            if (a.second == b.second) continue;
            edges.push_back(a.second < b.second ? Edge{a.first, a.second, b.first, b.second, 1}
                                                : Edge{b.first, b.second, a.first, a.second, -1});
        }
        start += count;
    }
    Region rows;
    if (edges.empty()) return rows;
    const int first = int(std::floor(top)), last = int(std::ceil(bottom));
    if (std::int64_t(last) - first > (1 << 16)) throw Limit{};
    std::vector<std::pair<double, int>> crossings;
    for (int y = first; y < last; ++y) {
        const double yc = y + .5;
        crossings.clear();
        for (const auto& e : edges)
            if (e.y0 <= yc && yc < e.y1)
                crossings.emplace_back(e.x0 + (yc - e.y0) * (e.x1 - e.x0) / (e.y1 - e.y0), e.direction);
        std::ranges::sort(crossings);
        int inside = 0;
        for (std::size_t i = 0; i + 1 < crossings.size(); ++i) {
            inside += winding ? crossings[i].second : 1;
            if (winding ? inside == 0 : !(inside & 1)) continue;
            const int left = int(std::ceil(crossings[i].first - .5)), right = int(std::ceil(crossings[i + 1].first - .5));
            if (left < right) rows.push_back({left, y, right, y + 1});
            if (rows.size() > (1u << 20)) throw Limit{};
        }
    }
    return normalized(rows);
}

} // namespace transmute::win64::regions
