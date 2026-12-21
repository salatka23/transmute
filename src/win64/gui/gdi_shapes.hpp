#pragma once

#include "win64/gui/bitmaps.hpp"
#include "win64/gui/regions.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace transmute::win64::gdi::shapes {

using offscreen::Rect;

struct Invalid { unsigned error{87}; };

// Record coverage first. The pen owns a boundary pixel even when the brush
// also covers it, so an XOR operation is applied only once there. The mask
// is bounded by the visible surface, independent of the guest coordinates.
class Mask {
public:
    enum Pixel : std::uint8_t { skip, brush, stroke, background };
    Rect bounds{};
    std::optional<Point> end;

    Mask(std::string_view name, Call& c, const Target& dst, const DrawingState& state, Pen pen)
        : style_(pen.style), width_(pen.style == 5 ? 0 : std::max(1, pen.width)),
          opaque_(state.mode == 2), fill_(!dst.hollow) {
        if (width_ > (1 << 26)) throw Invalid{};
        if (name == "Ellipse" || name == "RoundRect" || name == "Rectangle") {
            Rect box{int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4))};
            if (!dst.mapping.rectangle(box)) throw Invalid{534};
            if (box.left > box.right) std::swap(box.left, box.right);
            if (box.top > box.bottom) std::swap(box.top, box.bottom);
            if (box.empty() || (!width_ && !fill_)) return;
            int dx{}, dy{};
            if (name == "Ellipse") {
                dx = box.right - box.left;
                dy = box.bottom - box.top;
            } else if (name == "RoundRect") {
                auto diameter = [](int arg, int side) {
                    return int(std::min<std::int64_t>(std::abs(std::int64_t(arg)), side));
                };
                dx = diameter(int(c.arg(5)), box.right - box.left);
                dy = diameter(int(c.arg(6)), box.bottom - box.top);
            } else if (!width_) {
                // Rectangle with PS_NULL loses one pixel in each dimension.
                --box.right;
                --box.bottom;
            }
            if (!box.empty()) frame(dst, box, dx, dy);
            return;
        }

        if (name == "PolyPolygon" || name == "PolyPolyline") {
            // (dc, points, counts, contours): each contour is separate for
            // the pen and all of them share one fill under the fill mode.
            const auto contours = std::uint32_t(c.arg(3));
            if (!c.arg(1) || !c.arg(2) || !contours || contours > DrawingState::max_points) throw Invalid{};
            std::vector<std::uint32_t> counts(contours);
            c.memory.read(c.arg(2), counts.data(), sizeof(std::uint32_t) * contours);
            std::uint64_t total = 0;
            for (auto n : counts) {
                if (n < 2) throw Invalid{};
                total += n;
            }
            if (total > DrawingState::max_points) throw Invalid{};
            std::vector<Point> all(total);
            c.memory.read(c.arg(1), all.data(), sizeof(Point) * total);
            for (auto& p : all) if (!dst.mapping.device(p)) throw Invalid{534};
            const bool filled = name == "PolyPolygon";
            if (!width_ && !(filled && fill_)) return;
            if (!allocate(dst, extent_of(all))) return;
            std::vector<std::span<const Point>> parts;
            std::size_t at = 0;
            for (auto n : counts) {
                parts.emplace_back(all.data() + at, n);
                at += n;
            }
            if (filled && fill_) polygon(parts, state.fill_mode == 2);
            if (!width_) return;
            for (auto part : parts) {
                for (std::size_t i = 1; i < part.size(); ++i) line(part[i-1], part[i]);
                if (filled) line(part.back(), part.front());
            }
            return;
        }

        const bool closed = name == "Polygon";
        const bool from_current = name == "LineTo" || name == "PolylineTo";
        std::vector<Point> points;
        if (name == "LineTo") {
            points = {state.current, {int(c.arg(1)), int(c.arg(2))}};
        } else {
            const auto count = std::uint32_t(c.arg(2));
            if (!c.arg(1) || count < (from_current ? 1u : 2u) || count > DrawingState::max_points)
                throw Invalid{};
            points.resize(count + from_current);
            if (from_current) points.front() = state.current;
            c.memory.read(c.arg(1), points.data() + from_current, sizeof(Point) * count);
        }
        // Keep the new current position logical, and commit only after the
        // full input, clip and destination pages have been checked.
        if (from_current) end = points.back();
        for (auto& p : points) if (!dst.mapping.device(p)) throw Invalid{534};
        if (!width_ && !(closed && fill_)) return;
        if (!allocate(dst, extent_of(points))) return;
        if (closed && fill_ && points.size() > 2) {
            const std::span<const Point> whole(points);
            polygon(std::span(&whole, 1), state.fill_mode == 2);
        }
        if (!width_) return;
        for (std::size_t i = 1; i < points.size(); ++i) line(points[i-1], points[i]);
        if (closed) line(points.back(), points.front());
    }

    // The DC clip consists of disjoint rectangles. Visit only drawn runs
    // within them so untouched DIB bytes (including alpha) remain intact.
    template<class Visit>
    void spans(std::span<const Rect> clip, Visit visit) const {
        if (pixels_.empty()) return;
        for (auto part : clip) {
            const auto r = regions::intersection(part, area_);
            for (int y = r.top; y < r.bottom; ++y) {
                int x = r.left;
                while (x < r.right) {
                    while (x < r.right && pixels_[offset(x, y)] == skip) ++x;
                    const int start = x;
                    while (x < r.right && pixels_[offset(x, y)] != skip) ++x;
                    if (x != start)
                        visit(Rect{start, y, x, y+1}, std::span(pixels_).subspan(offset(start, y), x-start));
                }
            }
        }
    }

private:
    unsigned style_;
    int width_;
    bool opaque_, fill_;
    Rect area_{};
    std::vector<Pixel> pixels_;
    std::uint64_t phase_{};
    // Bound repeated traversals of the same pixels by large point lists.
    std::uint64_t work_{64u << 20};

    void charge(std::uint64_t n) {
        if (n > work_) throw Invalid{8};
        work_ -= n;
    }

    bool allocate(const Target& dst, Rect extent) {
        bounds = extent;
        if (dst.clip.empty()) return false;
        Rect visible = dst.clip.front();
        for (auto r : dst.clip) {
            visible.left = std::min(visible.left, r.left);
            visible.top = std::min(visible.top, r.top);
            visible.right = std::max(visible.right, r.right);
            visible.bottom = std::max(visible.bottom, r.bottom);
        }
        area_ = regions::intersection(regions::intersection(visible, extent), dst.surface->area());
        if (area_.empty()) return false;
        pixels_.resize(std::size_t(area_.right - area_.left) * (area_.bottom - area_.top));
        return true;
    }

    int offset(int x, int y) const { return (y-area_.top) * (area_.right-area_.left) + (x-area_.left); }

    void run(int y, int left, int right, Pixel value) {
        left = std::max(left, area_.left);
        right = std::min(right, area_.right);
        if (left < right) std::fill_n(pixels_.begin() + offset(left, y), right-left, value);
    }

    Pixel ink(std::uint64_t distance) const {
        // Cosmetic style units are device dependent. Use three pixels per
        // dot or gap and three units per dash, continuous through joins.
        const auto unit = distance / 3;
        bool on = true;
        switch (style_) {
        case 1: on = unit % 4 < 3; break;
        case 2: on = unit % 2 == 0; break;
        case 3: on = unit % 6 < 3 || unit % 6 == 4; break;
        case 4: on = unit % 8 < 3 || unit % 8 == 4 || unit % 8 == 6; break;
        }
        return on ? stroke : opaque_ ? background : skip;
    }

    Rect footprint(Point a, Point b) const {
        const int half = width_/2;
        return {std::min(a.x,b.x)-half, std::min(a.y,b.y)-half,
                std::max(a.x,b.x)+half+1, std::max(a.y,b.y)+half+1};
    }

    void line(Point a, Point b) {
        const int dx = std::abs(b.x-a.x), dy = std::abs(b.y-a.y);
        if (!dx && !dy) return;
        if (width_ > 1) return wide(a, b);
        // Compute the first visible major-axis step in constant time. Each
        // sample is measured from the original start, preserving both the
        // error term and the dash phase when the clip cuts through a line.
        const bool steep = dy > dx;
        const int length = std::max(dx,dy), minor = std::min(dx,dy);
        const int origin = steep ? a.y : a.x, base = steep ? a.x : a.y;
        const int step = (steep ? b.y : b.x) > origin ? 1 : -1;
        const int side = (steep ? b.x : b.y) > base ? 1 : -1;
        const int lo = steep ? area_.top : area_.left, hi = steep ? area_.bottom : area_.right;
        const int first = std::max(0, step > 0 ? lo-origin : origin-hi+1);
        const int last = std::min(length, step > 0 ? hi-origin : origin-lo+1);
        charge(std::max(0, last-first));
        for (int k = first; k < last; ++k) {
            const int u = origin + step*k;
            const int v = base + side*int((std::int64_t(k)*minor + (length-(side>0))/2) / length);
            const int x = steep ? v : u, y = steep ? u : v;
            if (!area_.contains(x, y)) continue;
            const auto mark = ink(phase_ + k);
            if (mark != skip) pixels_[offset(x, y)] = mark;
        }
        phase_ += length; // The end point belongs to the next segment.
    }

    void wide(Point a, Point b) {
        auto r = regions::intersection(footprint(a,b), area_);
        if (r.empty()) return;
        charge(std::uint64_t(r.right-r.left) * (r.bottom-r.top));
        const double dx = b.x-a.x, dy = b.y-a.y, length2 = dx*dx + dy*dy;
        const double radius = width_ * .5, center = width_ % 2 ? 0 : .5;
        for (int y = r.top; y < r.bottom; ++y) {
            for (int x = r.left; x < r.right; ++x) {
                const double u = x + center - a.x, v = y + center - a.y;
                const double t = std::clamp((u*dx + v*dy)/length2, 0., 1.);
                const double ex = u - t*dx, ey = v - t*dy;
                if (ex*ex + ey*ey <= radius*radius) pixels_[offset(x, y)] = stroke;
            }
        }
    }

    Rect extent_of(std::span<const Point> points) const {
        auto extent = footprint(points.front(), points.front());
        for (auto p : points) {
            extent.left = std::min(extent.left, p.x - width_ / 2);
            extent.top = std::min(extent.top, p.y - width_ / 2);
            extent.right = std::max(extent.right, p.x + width_ / 2 + 1);
            extent.bottom = std::max(extent.bottom, p.y + width_ / 2 + 1);
        }
        return extent;
    }

    void polygon(std::span<const std::span<const Point>> contours, bool winding) {
        // Count directed edge crossings on integer scan lines. A shared
        // vertex belongs to the lower edge only. The first covered x is
        // ceil(intersection), computed exactly with signed integer products.
        std::size_t vertices = 0;
        for (auto points : contours) vertices += points.size();
        charge(vertices * (area_.bottom - area_.top));
        std::vector<std::pair<int,int>> crossings;
        for (int y = area_.top; y < area_.bottom; ++y) {
            crossings.clear();
            for (auto points : contours) {
            Point previous = points.back();
            for (auto vertex : points) {
                auto a = previous, b = vertex;
                previous = vertex;
                const int direction = b.y > a.y ? 1 : -1;
                if (a.y > b.y) std::swap(a,b);
                if (y < a.y || y >= b.y) continue;
                const auto n = std::int64_t(b.x-a.x) * (y-a.y);
                const int d = b.y-a.y;
                crossings.emplace_back(a.x + int((n > 0 ? n+d-1 : n)/d), direction);
            }
            }
            charge(crossings.size() * std::bit_width(crossings.size()));
            std::ranges::sort(crossings);
            int count = 0, left = 0;
            for (auto [x, direction] : crossings) {
                if (winding ? count != 0 : count % 2 != 0) run(y, left, x, brush);
                count += direction;
                left = x;
            }
        }
    }

    struct Band { int left, right; };

    static Band band(Rect r, int dx, int dy, int y) {
        if (r.empty() || y < r.top || y >= r.bottom) return {};
        // Intersect a pixel-center scan line with the corner ellipse.
        // Clipping is applied after evaluating the original, uncut arc.
        const int distance = 2 * std::min(y-r.top, r.bottom-1-y) + 1;
        int inset = 0;
        if (dx > 0 && distance < dy) {
            const double v = double(dy-distance)/dy;
            inset = int(std::ceil((dx * (1.-std::sqrt(1.-v*v)) - 1.) * .5));
        }
        return {r.left+inset, r.right-inset};
    }

    void frame(const Target& dst, Rect box, int dx, int dy) {
        // PS_INSIDEFRAME keeps the entire stroke within the supplied box.
        const int before = style_ == 6 ? 0 : width_/2;
        const int after = style_ == 6 ? 0 : std::max(0, width_-1)/2;
        Rect outer{box.left-before, box.top-before, box.right+after, box.bottom+after};
        Rect inner{outer.left+width_, outer.top+width_, outer.right-width_, outer.bottom-width_};
        if (!allocate(dst, outer)) return;
        if (dx && dy) { dx += before + after; dy += before + after; }
        else dx = dy = 0;
        for (int y = area_.top; y < area_.bottom; ++y) {
            const auto row = band(outer, dx, dy, y);
            if (row.left >= row.right) continue;
            const auto inside = band(inner, dx-2*width_, dy-2*width_, y);
            if (fill_ && inside.left < inside.right) run(y, inside.left, inside.right, brush);
            if (!width_) continue;
            auto edge = [&](int left, int right) {
                if (style_ == 0 || style_ == 6) return run(y, left, right, stroke);
                // Distance around the perimeter from the upper-left corner.
                const int w = outer.right-outer.left-1, h = outer.bottom-outer.top-1;
                for (int x = std::max(left,area_.left); x < std::min(right,area_.right); ++x) {
                    const int u = x-outer.left, v = y-outer.top;
                    const int distance = v <= u && v <= w-u ? u :
                                         h-v <= u && h-v <= w-u ? 2*w+h-u :
                                         u < w-u ? 2*(w+h)-v : w+v;
                    pixels_[offset(x, y)] = ink(distance);
                }
            };
            if (inside.left >= inside.right) edge(row.left, row.right);
            else {
                edge(row.left, inside.left);
                edge(inside.right, row.right);
            }
        }
    }
};

} // namespace transmute::win64::gdi::shapes
