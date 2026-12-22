#pragma once

#include "win64/gui/bitmaps.hpp"
#include "win64/gui/gdi_figures.hpp"
#include "win64/gui/regions.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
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

    // Fills with the brush and strokes with the pen. `path` supplies the
    // figures of StrokePath, FillPath and StrokeAndFillPath.
    Mask(std::string_view name, Call& c, const Target& dst, DrawingState& state, const Stroke& stroke,
         const Path* path = nullptr)
        : stroke_(stroke), style_(stroke.pen.style), opaque_(state.mode == 2), fill_(!dst.hollow) {
        const auto& mapping = dst.mapping;
        // A line is at least one pixel wide. Only pens of the exact width
        // of one pixel keep the cosmetic dash styles.
        const double scale = stroke.pen.width > 1 || stroke.geometric ? mapping.scale_x() : 1;
        const double width = std::max(1.0, std::floor(std::max(1, stroke.pen.width) * scale + 0.5));
        if (width > (1 << 26)) throw Invalid{};
        width_ = style_ == 5 ? 0 : int(width);
        miter_ = state.miter;
        if (width_ > 1 && !stroke.geometric && style_ >= 1 && style_ <= 4) style_ = 0;
        const bool boxed = !path && (name == "Ellipse" || name == "RoundRect" || name == "Rectangle");
        // Dashes start where the figure starts, so a dashed rectangle is
        // drawn as one.
        if (boxed && mapping.straight() && !(dashed() && ((stroke.geometric && width_ > 1) || name == "Rectangle"))) {
            Rect box{int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4))};
            if (!mapping.rectangle(box)) throw Invalid{534};
            if (box.left > box.right) std::swap(box.left, box.right);
            if (box.top > box.bottom) std::swap(box.top, box.bottom);
            if (mapping.graphics == 2) { ++box.right; ++box.bottom; } // the edges are inside
            if (box.empty() || (!width_ && !fill_)) return;
            int dx{}, dy{};
            if (name == "Ellipse") {
                dx = box.right - box.left;
                dy = box.bottom - box.top;
            } else if (name == "RoundRect") {
                auto diameter = [](int arg, double scaled, int side) {
                    return int(std::min(std::round(std::abs(double(arg)) * scaled), double(side)));
                };
                dx = diameter(int(c.arg(5)), mapping.scale_x(), box.right - box.left);
                dy = diameter(int(c.arg(6)), mapping.scale_y(), box.bottom - box.top);
            } else if (!width_) {
                // The null pen excludes the right and bottom pen edge.
                --box.right;
                --box.bottom;
            }
            frame(dst, box, dx, dy);
            return;
        }
        Path figures;
        const auto before = state.current;
        if (!path) {
            // Keep the new current position logical, and commit it only after
            // the clip and the destination pages have been checked.
            figures.pen = figures::device(mapping, state.current);
            try { figures::record(name, c, state, figures); }
            catch (const figures::Invalid& e) { state.current = before; throw Invalid{e.error}; }
            catch (...) { state.current = before; throw; }
            end = std::exchange(state.current, before);
            path = &figures;
        }
        const bool filled = name == "Polygon" || name == "PolyPolygon" || name == "Chord" || name == "Pie" || boxed ||
                            name == "FillPath" || name == "StrokeAndFillPath";
        if (name == "FillPath") width_ = 0;
        std::vector<Contour> contours;
        for (const auto& figure : figures::flatten(*path)) {
            Contour part{{}, figure.closed};
            for (const auto& p : figure.points) {
                Point q;
                if (!Mapping::round({p.x, p.y}, q) || !Mapping::valid(q)) throw Invalid{534};
                // A curve can round to the same pixel twice.
                if (part.points.empty() || part.points.back().x != q.x || part.points.back().y != q.y) part.points.push_back(q);
            }
            contours.push_back(std::move(part));
        }
        if (contours.empty() || (!width_ && !(filled && fill_))) return;
        std::vector<Point> all;
        for (const auto& part : contours) all.insert(all.end(), part.points.begin(), part.points.end());
        if (!allocate(dst, extent_of(all))) return;
        if (filled && fill_) {
            std::vector<std::span<const Point>> parts;
            for (const auto& part : contours) if (part.points.size() > 2) parts.emplace_back(part.points);
            polygon(parts, state.fill_mode == 2);
        }
        if (!width_) return;
        for (const auto& part : contours) outline(part);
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
    struct Contour { std::vector<Point> points; bool closed{}; };

    const Stroke& stroke_;
    unsigned style_;
    int width_{};
    bool opaque_, fill_;
    double miter_{10};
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
        // Cosmetic style units are three pixels long, continuous through
        // joins: a dash is 18 pixels alone and 9 in the mixed styles.
        const auto unit = distance / 3;
        bool on = true;
        if (style_ == 8) on = distance % 2 == 0; // PS_ALTERNATE
        else if (style_ == 7) on = user_dash(unit);
        else switch (style_) {
        case 1: on = unit % 8 < 6; break;
        case 2: on = unit % 2 == 0; break;
        case 3: on = unit % 8 < 3 || unit % 8 == 5; break;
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

    bool dashed() const { return (style_ >= 1 && style_ <= 4) || style_ == 7; }

    bool user_dash(std::uint64_t unit) const {
        std::uint64_t period = 0;
        for (auto n : stroke_.dashes) period += n;
        if (stroke_.dashes.size() % 2) period *= 2; // dashes and gaps swap
        if (!period) return true;
        unit %= period;
        bool on = true;
        for (std::size_t i = 0;; ++i, on = !on) {
            const auto n = stroke_.dashes[i % stroke_.dashes.size()];
            if (unit < n) return on;
            unit -= n;
        }
    }

    void outline(const Contour& part) {
        const auto& p = part.points;
        if (width_ > 1) return wide(p, part.closed);
        for (std::size_t i = 1; i < p.size(); ++i) line(p[i-1], p[i]);
        if (part.closed) line(p.back(), p.front());
    }

    // Mark the pixels of a rectangle whose centres satisfy a test.
    template<class Test>
    void mark(double left, double top, double right, double bottom, Test test) {
        const double center = width_ % 2 ? 0 : .5;
        Rect r{int(std::floor(std::max(left, -1e8))), int(std::floor(std::max(top, -1e8))),
               int(std::ceil(std::min(right, 1e8))) + 1, int(std::ceil(std::min(bottom, 1e8))) + 1};
        r = regions::intersection(r, area_);
        if (r.empty()) return;
        charge(std::uint64_t(r.right-r.left) * std::uint64_t(r.bottom-r.top));
        for (int y = r.top; y < r.bottom; ++y)
            for (int x = r.left; x < r.right; ++x)
                if (test(x + center, y + center)) pixels_[std::size_t(offset(x, y))] = Pixel::stroke;
    }

    void disc(double cx, double cy) {
        const double radius = width_ * .5;
        mark(cx - radius, cy - radius, cx + radius, cy + radius, [&](double x, double y) {
            return (x-cx)*(x-cx) + (y-cy)*(y-cy) <= radius*radius;
        });
    }

    struct Spot { double x, y; };

    // A segment without its ends, lengthened on either side.
    void bar(Spot a, Spot b, double before, double after) {
        const double dx = b.x-a.x, dy = b.y-a.y, length = std::hypot(dx, dy), radius = width_ * .5;
        const double reach = radius + std::max(before, after);
        mark(std::min(a.x,b.x) - reach, std::min(a.y,b.y) - reach, std::max(a.x,b.x) + reach, std::max(a.y,b.y) + reach,
             [&](double x, double y) {
            const double u = x-a.x, v = y-a.y;
            const double along = (u*dx + v*dy) / length, across = (u*dy - v*dx) / length;
            return along >= -before && along <= length + after && std::abs(across) <= radius;
        });
    }

    void join(Spot a, Spot at, Spot b) {
        if (!stroke_.join) return disc(at.x, at.y);
        const double l0 = std::hypot(at.x-a.x, at.y-a.y), l1 = std::hypot(b.x-at.x, b.y-at.y), radius = width_ * .5;
        const double ux = (at.x-a.x)/l0, uy = (at.y-a.y)/l0, vx = (b.x-at.x)/l1, vy = (b.y-at.y)/l1;
        const double turn = ux*vy - uy*vx;
        if (std::abs(turn) < 1e-9) return;
        const double side = turn > 0 ? -1 : 1; // the outer side of the turn
        const Spot p{at.x - uy*side*radius, at.y + ux*side*radius}, q{at.x - vy*side*radius, at.y + vx*side*radius};
        std::vector<Spot> shape{at, p, q};
        const double half = std::sqrt(std::max(0., (1 - (ux*vx + uy*vy)) / 2)); // cosine of half the angle between the outer edges
        const double sine = std::sqrt(std::max(0., 1 - half*half));             // sine of half the join angle
        if (stroke_.join == 0x2000 && sine > 0 && 1 / sine <= miter_) {
            const double length = radius / sine;
            const double mx = p.x + q.x - 2*at.x, my = p.y + q.y - 2*at.y, m = std::hypot(mx, my);
            if (m > 0) shape = {at, p, {at.x + mx/m*length, at.y + my/m*length}, q};
        }
        double left = 1e9, top = 1e9, right = -1e9, bottom = -1e9;
        for (auto s : shape) {
            left = std::min(left, s.x); right = std::max(right, s.x);
            top = std::min(top, s.y); bottom = std::max(bottom, s.y);
        }
        mark(left, top, right, bottom, [&](double x, double y) {
            bool negative = false, positive = false;
            for (std::size_t i = 0; i < shape.size(); ++i) {
                const auto s = shape[i], t = shape[(i+1) % shape.size()];
                const double cross = (t.x-s.x)*(y-s.y) - (t.y-s.y)*(x-s.x);
                negative |= cross < -1e-9;
                positive |= cross > 1e-9;
            }
            return !(negative && positive);
        });
    }

    // A connected run of a wide line with its caps and joins.
    void ribbon(const std::vector<Spot>& p, bool closed) {
        if (p.size() < 2) return;
        const double cap = stroke_.cap == 0x100 ? width_ * .5 : 0; // PS_ENDCAP_SQUARE
        const std::size_t last = p.size() - 1;
        for (std::size_t i = 0; i < last; ++i)
            bar(p[i], p[i+1], !closed && i == 0 ? cap : 0, !closed && i + 1 == last ? cap : 0);
        for (std::size_t i = 1; i < last; ++i) join(p[i-1], p[i], p[i+1]);
        if (closed) join(p[last-1], p[0], p[1]);
        else if (!stroke_.cap) {
            disc(p.front().x, p.front().y);
            disc(p.back().x, p.back().y);
        }
    }

    void wide(const std::vector<Point>& points, bool closed) {
        std::vector<Spot> p;
        for (auto q : points) if (p.empty() || p.back().x != q.x || p.back().y != q.y) p.push_back({double(q.x), double(q.y)});
        if (closed && p.size() > 1 && (p.front().x != p.back().x || p.front().y != p.back().y)) p.push_back(p.front());
        if (p.size() < 2) return;
        if (!dashed()) return ribbon(p, closed && p.size() > 2);
        // Dash lengths are multiples of the pen width. Styles of the
        // caller are lengths in logical units.
        std::vector<double> lengths;
        const double w = width_;
        switch (style_) {
        case 1: lengths = {3*w, w}; break;
        case 2: lengths = {w, w}; break;
        case 3: lengths = {3*w, w, w, w}; break;
        case 4: lengths = {3*w, w, w, w, w, w}; break;
        default: {
            const double unit = stroke_.pen.width ? double(width_) / stroke_.pen.width : 1;
            for (auto n : stroke_.dashes) lengths.push_back(n * unit);
        }
        }
        double total = 0;
        for (double n : lengths) total += n;
        if (total <= 0) return ribbon(p, closed);
        std::size_t index = 0;
        double left = lengths[0];
        bool on = true;
        std::vector<Spot> run{p[0]};
        for (std::size_t i = 1; i < p.size(); ++i) {
            const auto a = p[i-1], b = p[i];
            const double length = std::hypot(b.x-a.x, b.y-a.y);
            double at = 0;
            charge(std::uint64_t(length / total * double(lengths.size())) + 1);
            while (length - at > left) {
                at += left;
                const Spot cut{a.x + (b.x-a.x) * at / length, a.y + (b.y-a.y) * at / length};
                run.push_back(cut);
                if (on) ribbon(run, false);
                run = {cut};
                on = !on;
                index = (index + 1) % lengths.size();
                left = lengths[index];
            }
            left -= length - at;
            run.push_back(b);
        }
        if (on) ribbon(run, false);
    }

    Rect extent_of(std::span<const Point> points) const {
        // Miter joins and square caps reach further than half the width.
        const int width_ = this->width_ > 1 && (stroke_.cap || stroke_.join)
            ? int(std::min(1e7, this->width_ * (stroke_.join == 0x2000 ? miter_ + 1 : 2.))) : this->width_;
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
