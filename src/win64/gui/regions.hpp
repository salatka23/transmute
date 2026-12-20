#pragma once

#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <cstdint>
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

// Sweep horizontal bands between all vertical endpoints. At each x, toggle
// membership in the left and/or right operand. Input rectangles within a
// shape never overlap. Coalesce identical bands so adjacent tiles form a
// single rectangle, including after aliasing CombineRgn(dst, dst, ...).
inline Region combine(const Region& a, const Region& b, unsigned mode) {
    constexpr std::size_t max_rects = 8192;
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
    if (ys.size() * (a.size() + b.size()) > (8u << 20)) throw Limit{};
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

} // namespace transmute::win64::regions
