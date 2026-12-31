#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_core.hpp"

#include <algorithm>
#include <cstring>
#include <numbers>

namespace transmute::win64::gdip {

using std::numbers::pi;

Word mix(Word a, Word b, double t, bool gamma) {
    if (t <= 0) return a;
    if (t >= 1) return b;
    Word out = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        double from = a >> shift & 255, to = b >> shift & 255;
        double v;
        if (gamma && shift < 24) v = 255 * std::pow((1 - t) * std::pow(from / 255, 2.2) + t * std::pow(to / 255, 2.2), 1 / 2.2);
        else v = from + (to - from) * t;
        out |= Word(std::clamp(std::lround(v), 0l, 255l)) << shift;
    }
    return out;
}

Word blend(Word under, Word source, unsigned coverage, bool copy) {
    if (!coverage) return under;
    if (copy && coverage == 255) return source;
    const unsigned sa = source >> 24;
    if (!copy && sa == 255 && coverage == 255) return source;
    const unsigned da = under >> 24;
    // All weights in units of 1/255 of 1/255.
    const unsigned ws = copy ? sa * coverage : sa * coverage;
    const unsigned wd = copy ? da * (255 - coverage) : da * 255 - (da * ws + 127) / 255;
    const unsigned total = ws + wd;
    if (!total) return 0;
    Word out = Word(std::min(255u, (total + 127) / 255)) << 24;
    for (unsigned shift = 0; shift < 24; shift += 8)
        out |= Word(std::min<std::uint64_t>(255, (std::uint64_t(source >> shift & 255) * ws + std::uint64_t(under >> shift & 255) * wd + total / 2) / total)) << shift;
    return out;
}

// -------------------------------------------------------------- figures

void Path::start(PointF p) {
    if (fresh || points.empty()) {
        points.push_back(p);
        types.push_back(type_start);
        fresh = false;
    } else if (points.back() != p) line(p);
}

void Path::bezier(PointF a, PointF b, PointF c) {
    for (const auto p : {a, b, c}) { points.push_back(p); types.push_back(type_bezier); }
}

void Path::close() {
    if (!types.empty()) types.back() |= type_close;
    fresh = true;
}

void Path::polygon(std::span<const PointF> list) {
    fresh = true;
    start(list[0]);
    for (const auto p : list.subspan(1)) line(p);
    close();
}

void Path::rectangle(RectF r) {
    const PointF corners[]{{r.x, r.y}, {r.x + r.w, r.y}, {r.x + r.w, r.y + r.h}, {r.x, r.y + r.h}};
    polygon(corners);
}

void Path::ellipse(RectF r) {
    fresh = true;
    arc(r, 0, 360);
    close();
}

void Path::arc(RectF r, float from, float sweep) {
    const double rx = r.w / 2., ry = r.h / 2., cx = r.x + rx, cy = r.y + ry;
    sweep = std::clamp(sweep, -360.f, 360.f);
    // An angle names the ray from the centre, not the ellipse's parameter.
    const auto parameter = [&](double degrees) {
        const double turns = std::floor(degrees / 360) * 360, a = (degrees - turns) * pi / 180;
        if (!rx || !ry || std::fmod(degrees, 90) == 0) return degrees * pi / 180;
        double t = std::atan2(std::sin(a) / ry, std::cos(a) / rx);
        if (t < 0) t += 2 * pi;
        return t + turns * pi / 180;
    };
    if (!sweep) return;
    const auto at = [&](double t) { return PointF{float(cx + rx * std::cos(t)), float(cy + ry * std::sin(t))}; };
    // Quarters follow one another from the start, and the rest comes last.
    double t0 = parameter(from);
    const double end = parameter(double(from) + sweep), step = sweep > 0 ? pi / 2 : -pi / 2;
    const int pieces = std::max(1, int(std::ceil((end - t0) / step - 1e-6)));
    start(at(t0));
    for (int i = 0; i < pieces; ++i) {
        const double t1 = i + 1 == pieces ? end : t0 + step, k = 4. / 3 * std::tan((t1 - t0) / 4);
        bezier({float(cx + rx * (std::cos(t0) - k * std::sin(t0))), float(cy + ry * (std::sin(t0) + k * std::cos(t0)))},
               {float(cx + rx * (std::cos(t1) + k * std::sin(t1))), float(cy + ry * (std::sin(t1) - k * std::cos(t1)))}, at(t1));
        t0 = t1;
    }
    if (std::abs(sweep) == 360) close();
}

void Path::pie(RectF r, float from, float sweep) {
    fresh = true;
    start({r.x + r.w / 2, r.y + r.h / 2});
    arc(r, from, sweep);
    close();
}

void Path::curve(std::span<const PointF> list, float tension, std::size_t first, std::size_t segments) {
    const auto n = list.size();
    const auto tangent = [&](std::size_t i) {
        const auto a = list[i ? i - 1 : 0], b = list[std::min(i + 1, n - 1)];
        return PointF{(b.x - a.x) * tension / 3, (b.y - a.y) * tension / 3};
    };
    start(list[first]);
    for (auto i = first; i < first + segments; ++i) {
        const auto a = tangent(i), b = tangent(i + 1);
        bezier({list[i].x + a.x, list[i].y + a.y}, {list[i + 1].x - b.x, list[i + 1].y - b.y}, list[i + 1]);
    }
}

void Path::closed_curve(std::span<const PointF> list, float tension) {
    const auto n = list.size();
    const auto tangent = [&](std::size_t i) {
        const auto a = list[(i + n - 1) % n], b = list[(i + 1) % n];
        return PointF{(b.x - a.x) * tension / 3, (b.y - a.y) * tension / 3};
    };
    fresh = true;
    start(list[0]);
    for (std::size_t i = 0; i < n; ++i) {
        const auto j = (i + 1) % n;
        const auto a = tangent(i), b = tangent(j);
        bezier({list[i].x + a.x, list[i].y + a.y}, {list[j].x - b.x, list[j].y - b.y}, list[j]);
    }
    close();
}

void Path::append(const Path& other, bool connect) {
    if (other.points.empty()) return;
    std::size_t from = 0;
    if (connect && !fresh && !points.empty()) {
        if (points.back() != other.points[0]) line(other.points[0]);
        types.back() |= other.types[0] & ~type_mask;
        from = 1;
    }
    points.insert(points.end(), other.points.begin() + long(from), other.points.end());
    types.insert(types.end(), other.types.begin() + long(from), other.types.end());
    fresh = other.fresh;
}

void Path::transform(const Transform& m) {
    for (auto& p : points) {
        const auto q = apply(p, m);
        p = {float(q.x), float(q.y)};
    }
}

namespace {

// Halving goes on until both controls are within the tolerance of the chord.
template<class Add> void split(Point a, Point b, Point c, Point d, double tolerance, int depth, const Add& add) {
    const double dx = d.x - a.x, dy = d.y - a.y, length = std::hypot(dx, dy);
    const auto away = [&](Point p) {
        return length > 0 ? std::abs((p.x - a.x) * dy - (p.y - a.y) * dx) / length : std::hypot(p.x - a.x, p.y - a.y);
    };
    if (!depth || std::max(away(b), away(c)) <= tolerance) return add(d);
    const auto middle = [](Point p, Point q) { return CGPointMake((p.x + q.x) / 2, (p.y + q.y) / 2); };
    const auto ab = middle(a, b), bc = middle(b, c), cd = middle(c, d), abc = middle(ab, bc), bcd = middle(bc, cd), m = middle(abc, bcd);
    split(a, ab, abc, m, tolerance, depth - 1, add);
    split(m, bcd, cd, d, tolerance, depth - 1, add);
}

// Halving goes on until the controls bend the line no more than the flatness.
template<class Add> void halve(Point a, Point b, Point c, Point d, double flatness, int depth, const Add& add) {
    const double bend = std::max({std::abs(a.x - 2 * b.x + c.x), std::abs(a.y - 2 * b.y + c.y),
                                  std::abs(b.x - 2 * c.x + d.x), std::abs(b.y - 2 * c.y + d.y)});
    if (!depth || bend <= flatness) return add(d);
    const auto middle = [](Point p, Point q) { return CGPointMake((p.x + q.x) / 2, (p.y + q.y) / 2); };
    const auto ab = middle(a, b), bc = middle(b, c), cd = middle(c, d), abc = middle(ab, bc), bcd = middle(bc, cd), m = middle(abc, bcd);
    halve(a, ab, abc, m, flatness, depth - 1, add);
    halve(m, bcd, cd, d, flatness, depth - 1, add);
}

} // namespace

void Path::flatten(const Transform& m, float flatness) {
    transform(m);
    Path flat;
    for (std::size_t i = 0; i < points.size(); ++i) {
        if ((types[i] & type_mask) != type_bezier || i + 2 >= points.size() || flat.points.empty()) {
            flat.points.push_back(points[i]);
            flat.types.push_back(types[i]);
            continue;
        }
        const auto p = [&](PointF q) { return CGPointMake(q.x, q.y); };
        halve(p(flat.points.back()), p(points[i]), p(points[i + 1]), p(points[i + 2]), flatness, 10,
              [&](Point q) { flat.line({float(q.x), float(q.y)}); });
        flat.types.back() |= types[i + 2] & ~type_mask;
        i += 2;
    }
    points = std::move(flat.points);
    types = std::move(flat.types);
}

std::vector<std::pair<std::size_t, std::size_t>> figures(const Path& path) {
    std::vector<std::pair<std::size_t, std::size_t>> out;
    for (std::size_t i = 0; i < path.types.size(); ++i) {
        if ((path.types[i] & type_mask) == type_start || out.empty()) out.push_back({i, i});
        else out.back().second = i;
    }
    return out;
}

void Path::reverse() {
    std::vector<PointF> turned(points.rbegin(), points.rend());
    std::vector<Byte> kinds;
    const auto list = figures(*this);
    for (auto it = list.rbegin(); it != list.rend(); ++it) {
        const auto [first, last] = *it;
        const bool closed = types[last] & type_close;
        for (auto i = last;; --i) {
            // A segment's kind sits at its end, which is its other point now.
            Byte t = i == last ? Byte(type_start) : Byte(types[i + 1] & type_mask);
            t |= Byte(types[i] & (type_dash | type_marker));
            if (i == first && closed) t |= type_close;
            kinds.push_back(t);
            if (i == first) break;
        }
    }
    points = std::move(turned);
    types = std::move(kinds);
}

RectF Path::bounds(const Transform& m) const {
    if (points.empty()) return {};
    double left = 1e30, top = 1e30, right = -1e30, bottom = -1e30;
    for (const auto p : points) {
        const auto q = apply(p, m);
        left = std::min(left, q.x); right = std::max(right, q.x);
        top = std::min(top, q.y); bottom = std::max(bottom, q.y);
    }
    return {float(left), float(top), float(right - left), float(bottom - top)};
}

// ------------------------------------------------------------- polylines

std::vector<Polyline> polylines(const Path& path, const Transform& m, double tolerance) {
    std::vector<Polyline> out;
    for (std::size_t i = 0; i < path.points.size(); ++i) {
        const auto type = path.types[i] & type_mask;
        if (type == type_start || out.empty()) out.push_back({{apply(path.points[i], m)}, false});
        else if (type == type_bezier && i + 2 < path.points.size()) {
            auto& to = out.back().points;
            split(to.back(), apply(path.points[i], m), apply(path.points[i + 1], m), apply(path.points[i + 2], m), tolerance, 10,
                  [&](Point q) { to.push_back(q); });
            i += 2;
        } else out.back().points.push_back(apply(path.points[i], m));
        if (path.types[i] & type_close) out.back().closed = true;
    }
    return out;
}

std::vector<Polyline> polylines(CGPathRef path, double tolerance) {
    return polylines(to_path(path, 0), CGAffineTransformIdentity, tolerance);
}

Ref<CGPathRef> outline(std::span<const Polyline> lines) {
    auto path = CGPathCreateMutable();
    for (const auto& line : lines) {
        if (line.points.empty()) continue;
        CGPathAddLines(path, nullptr, line.points.data(), line.points.size());
        if (line.closed) CGPathCloseSubpath(path);
    }
    return Ref<CGPathRef>(path);
}

Path to_path(CGPathRef path, int fill) {
    Path out;
    out.fill = fill;
    CGPathApply(path, &out, [](void* info, const CGPathElement* e) {
        auto& to = *static_cast<Path*>(info);
        const auto p = [&](int i) { return PointF{float(e->points[i].x), float(e->points[i].y)}; };
        switch (e->type) {
        case kCGPathElementMoveToPoint: to.fresh = true; to.start(p(0)); break;
        case kCGPathElementAddLineToPoint: to.line(p(0)); break;
        case kCGPathElementAddQuadCurveToPoint: {
            const auto a = to.points.back(), b = p(0), c = p(1);
            to.bezier({a.x + (b.x - a.x) * 2 / 3, a.y + (b.y - a.y) * 2 / 3}, {c.x + (b.x - c.x) * 2 / 3, c.y + (b.y - c.y) * 2 / 3}, c);
            break;
        }
        case kCGPathElementAddCurveToPoint: to.bezier(p(0), p(1), p(2)); break;
        case kCGPathElementCloseSubpath: to.close(); break;
        }
    });
    return out;
}

// ----------------------------------------------------------------- pens

std::vector<double> dashes(const Pen& pen) {
    switch (pen.dash) {
    case 1: return {3, 1};
    case 2: return {1, 1};
    case 3: return {3, 1, 1, 1};
    case 4: return {3, 1, 1, 1, 1, 1};
    case 5: return {pen.pattern.begin(), pen.pattern.end()};
    default: return {};
    }
}

void Cap::shape() {
    fill = stroke = {};
    const PointF left{-width / 2, -height}, right{width / 2, -height}, tip{0, 0}, inner{0, middle - height};
    inset = width ? height / width : 0;
    if (filled) {
        const PointF outline[]{left, tip, right, inner};
        fill.polygon(std::span(outline).first(middle ? 4 : 3));
    } else {
        stroke.start(left);
        stroke.line(tip);
        stroke.line(right);
    }
}

namespace {

CGLineCap line_cap(int cap) { return cap == 1 ? kCGLineCapSquare : cap == 2 ? kCGLineCapRound : kCGLineCapButt; }

// The unit vector out of the line at one of its ends.
std::optional<Point> outward(const Polyline& line, bool at_start) {
    const auto& p = line.points;
    const auto end = at_start ? p.front() : p.back();
    for (std::size_t i = 1; i < p.size(); ++i) {
        const auto q = at_start ? p[i] : p[p.size() - 1 - i];
        const double length = std::hypot(end.x - q.x, end.y - q.y);
        if (length > 1e-6) return CGPointMake((end.x - q.x) / length, (end.y - q.y) / length);
    }
    return {};
}

void shorten(Polyline& line, double distance, bool at_start) {
    auto& p = line.points;
    if (at_start) std::ranges::reverse(p);
    while (p.size() > 1 && distance > 0) {
        const auto a = p[p.size() - 2], b = p.back();
        const double length = std::hypot(b.x - a.x, b.y - a.y);
        if (length > distance) {
            p.back() = CGPointMake(b.x - (b.x - a.x) * distance / length, b.y - (b.y - a.y) * distance / length);
            break;
        }
        distance -= length;
        p.pop_back();
    }
    if (at_start) std::ranges::reverse(p);
}

// A line beside another, `distance` to its right in y-down coordinates.
Polyline beside(const Polyline& line, double distance) {
    std::vector<Point> p;
    for (const auto q : line.points) if (p.empty() || std::hypot(q.x - p.back().x, q.y - p.back().y) > 1e-6) p.push_back(q);
    if (line.closed && p.size() > 1 && std::hypot(p[0].x - p.back().x, p[0].y - p.back().y) <= 1e-6) p.pop_back();
    if (p.size() < 2) return line;
    const auto n = p.size();
    const auto normal = [&](std::size_t i) {
        const auto a = p[i % n], b = p[(i + 1) % n];
        const double length = std::hypot(b.x - a.x, b.y - a.y);
        return CGPointMake(-(b.y - a.y) / length, (b.x - a.x) / length);
    };
    Polyline out{{}, line.closed};
    for (std::size_t i = 0; i < n; ++i) {
        const bool first = !line.closed && !i, last = !line.closed && i + 1 == n;
        const auto a = normal(first ? 0 : (i + n - 1) % n), b = normal(last ? n - 2 : i);
        const double x = a.x + b.x, y = a.y + b.y, k = std::max(.05, (x * x + y * y) / 2);
        out.points.push_back(CGPointMake(p[i].x + x / k * distance, p[i].y + y / k * distance));
    }
    return out;
}

double signed_area(const Polyline& line) {
    double sum = 0;
    for (std::size_t i = 0; i < line.points.size(); ++i) {
        const auto a = line.points[i], b = line.points[(i + 1) % line.points.size()];
        sum += a.x * b.y - b.x * a.y;
    }
    return sum;
}

void add_cap(std::vector<Shape>& out, int kind, const Cap* custom, Point at, Point u, double w) {
    const auto place = [&](double x, double y) { return CGPointMake(at.x - u.y * x + u.x * y, at.y + u.x * x + u.y * y); };
    const auto polygon = [&](std::initializer_list<std::pair<double, double>> list) {
        Polyline line{{}, true};
        for (const auto [x, y] : list) line.points.push_back(place(x, y));
        out.push_back({outline(std::span(&line, 1))});
    };
    const auto circle = [&](double r) {
        out.push_back({Ref<CGPathRef>(CGPathCreateWithEllipseInRect(CGRectMake(at.x - r, at.y - r, 2 * r, 2 * r), nullptr))});
    };
    const double h = w / 2;
    switch (kind) {
    case 1: polygon({{-h, 0}, {h, 0}, {h, h}, {-h, h}}); break;
    case 2: circle(h); break;
    case 3: polygon({{-h, 0}, {h, 0}, {0, h}}); break;
    case 0x11: { const double s = w * std::numbers::sqrt2 / 2; polygon({{-s, -s}, {s, -s}, {s, s}, {-s, s}}); break; }
    case 0x12: circle(w); break;
    case 0x13: polygon({{0, -w}, {w, 0}, {0, w}, {-w, 0}}); break;
    case 0x14: polygon({{0, 0}, {w, -w * std::numbers::sqrt3}, {-w, -w * std::numbers::sqrt3}}); break;
    case 0xff: {
        if (!custom) break;
        const double s = w * custom->scale;
        const auto m = CGAffineTransformMake(-u.y * s, u.x * s, u.x * s, u.y * s, at.x, at.y);
        if (!custom->fill.points.empty()) out.push_back({outline(polylines(custom->fill, m)), custom->fill.fill == 0});
        if (!custom->stroke.points.empty()) {
            const auto lines = outline(polylines(custom->stroke, m));
            const auto join = custom->join == 2 ? kCGLineJoinRound : custom->join == 1 ? kCGLineJoinBevel : kCGLineJoinMiter;
            out.push_back({Ref<CGPathRef>(CGPathCreateCopyByStrokingPath(lines.get(), nullptr, s, line_cap(custom->start), join, 10))});
        }
        break;
    }
    }
}

double cap_inset(int kind, const Cap* custom, double w) {
    if (kind == 0x14) return w * std::numbers::sqrt3 / 2;
    return kind == 0xff && custom ? custom->inset * custom->scale * w : 0;
}

} // namespace

std::vector<Shape> stroke(const Pen& pen, std::vector<Polyline> lines, double w) {
    std::vector<Shape> out;
    const auto pattern = dashes(pen);
    const bool plain = pen.start == pen.end && pen.start <= 2 && pattern.empty();
    if (!plain) {
        for (auto& line : lines) {
            if (line.closed) continue;
            const auto first = outward(line, true), last = outward(line, false);
            if (!first) continue;
            add_cap(out, pen.start, pen.start_cap.get(), line.points.front(), *first, w);
            add_cap(out, pen.end, pen.end_cap.get(), line.points.back(), *last, w);
            shorten(line, cap_inset(pen.start, pen.start_cap.get(), w), true);
            shorten(line, cap_inset(pen.end, pen.end_cap.get(), w), false);
        }
    }
    const auto add = [&](std::span<const Polyline> body, double width) {
        auto path = outline(body);
        if (!pattern.empty()) {
            std::vector<CGFloat> lengths;
            for (const auto v : pattern) lengths.push_back(std::max(v * w, 1e-3));
            path.reset(CGPathCreateCopyByDashingPath(path.get(), nullptr, pen.offset * w, lengths.data(), lengths.size()));
        }
        const auto cap = plain ? line_cap(pen.start) : line_cap(pattern.empty() ? 0 : pen.dash_cap ? 2 : 0);
        const auto join = pen.join == 2 ? kCGLineJoinRound : pen.join == 1 ? kCGLineJoinBevel : kCGLineJoinMiter;
        out.push_back({Ref<CGPathRef>(CGPathCreateCopyByStrokingPath(path.get(), nullptr, width, cap, join, std::max(1.f, pen.miter)))});
    };
    if (pen.mode == 1) { // PenAlignmentInset keeps closed figures inside
        for (auto& line : lines)
            if (line.closed) line = beside(line, signed_area(line) > 0 ? w / 2 : -w / 2);
    }
    if (pen.compound.size() >= 2) {
        for (std::size_t i = 0; i + 1 < pen.compound.size(); i += 2) {
            const double a = pen.compound[i], b = pen.compound[i + 1];
            std::vector<Polyline> moved;
            for (const auto& line : lines) moved.push_back(beside(line, ((a + b) / 2 - .5) * w));
            add(moved, (b - a) * w);
        }
    } else add(lines, w);
    return out;
}

// ---------------------------------------------------------------- masks

Rect pixel_box(CGRect box) {
    if (CGRectIsNull(box)) return {};
    const auto whole = [](double v) { return int(std::clamp(v, -double(far), double(far))); };
    return {whole(std::floor(CGRectGetMinX(box)) - 1), whole(std::floor(CGRectGetMinY(box)) - 1),
            whole(std::ceil(CGRectGetMaxX(box)) + 2), whole(std::ceil(CGRectGetMaxY(box)) + 2)};
}

namespace {

// Calls add(y, left, right) for the pixels whose centres are inside. Centres
// lie half a pixel in; coordinates are in sixteenths, as GDI+ keeps them.
template<class Add> void scan(std::span<const Polyline> lines, bool even_odd, double shift, Rect limit, const Add& add) {
    struct Crossing { double x; int direction; };
    if (limit.empty()) return;
    std::vector<std::vector<Crossing>> rows(std::size_t(limit.bottom - limit.top));
    const auto fixed = [&](double v) { return std::rint(v * 16) / 16 + shift; };
    for (const auto& line : lines) {
        for (std::size_t i = 0; i < line.points.size(); ++i) {
            const auto p = line.points[i], q = line.points[(i + 1) % line.points.size()];
            double x0 = fixed(p.x), y0 = fixed(p.y), x1 = fixed(q.x), y1 = fixed(q.y);
            if (y0 == y1) continue;
            const int direction = y0 < y1 ? 1 : -1;
            if (direction < 0) { std::swap(x0, x1); std::swap(y0, y1); }
            const int first = int(std::max<double>(limit.top, std::ceil(y0 - .5)));
            const int last = int(std::min<double>(limit.bottom, std::ceil(y1 - .5)));
            for (int y = first; y < last; ++y)
                rows[std::size_t(y - limit.top)].push_back({x0 + (y + .5 - y0) * (x1 - x0) / (y1 - y0), direction});
        }
    }
    for (int y = limit.top; y < limit.bottom; ++y) {
        auto& row = rows[std::size_t(y - limit.top)];
        std::ranges::sort(row, {}, &Crossing::x);
        int inside = 0;
        for (std::size_t i = 0; i + 1 < row.size(); ++i) {
            inside += even_odd ? 1 : row[i].direction;
            if (even_odd ? !(inside & 1) : !inside) continue;
            const int left = int(std::max<double>(limit.left, std::ceil(row[i].x - .5)));
            const int right = int(std::min<double>(limit.right, std::ceil(row[i + 1].x - .5)));
            if (left < right) add(y, left, right);
        }
    }
}

Rect limits(std::span<const Polyline> lines, Rect limit) {
    CGRect box = CGRectNull;
    for (const auto& line : lines) for (const auto p : line.points) box = CGRectUnion(box, CGRectMake(p.x, p.y, 0, 0));
    return regions::intersection(limit, pixel_box(box));
}

} // namespace

Mask mask_of(std::span<const Shape> shapes, Rect limit, double shift, bool smooth) {
    CGRect box = CGRectNull;
    for (const auto& s : shapes) box = CGRectUnion(box, CGPathGetPathBoundingBox(s.path.get()));
    Mask mask;
    mask.area = regions::intersection(limit, pixel_box(box));
    if (mask.area.empty()) { mask.area = {}; return mask; }
    const std::size_t w = std::size_t(mask.width()), h = std::size_t(mask.area.bottom - mask.area.top);
    mask.cover.resize(w * h);
    if (!smooth) {
        for (const auto& s : shapes)
            scan(polylines(s.path.get()), s.even_odd, shift, mask.area, [&](int y, int left, int right) {
                std::memset(mask.row(y) + left - mask.area.left, 255, std::size_t(right - left));
            });
        return mask;
    }
    Ref<CGContextRef> ctx(CGBitmapContextCreate(mask.cover.data(), w, h, 8, w, nullptr, CGBitmapInfo(kCGImageAlphaOnly)));
    if (!ctx) throw Failure{OutOfMemory};
    CGContextTranslateCTM(ctx.get(), shift - mask.area.left, double(h) + mask.area.top - shift);
    CGContextScaleCTM(ctx.get(), 1, -1);
    CGContextSetGrayFillColor(ctx.get(), 1, 1);
    for (const auto& s : shapes) {
        CGContextAddPath(ctx.get(), s.path.get());
        if (s.even_odd) CGContextEOFillPath(ctx.get()); else CGContextFillPath(ctx.get());
    }
    return mask;
}

Mask thin_lines(std::span<const Polyline> lines, Rect limit, double shift) {
    Mask mask;
    mask.area = limits(lines, limit);
    if (mask.area.empty()) { mask.area = {}; return mask; }
    mask.cover.resize(std::size_t(mask.width()) * std::size_t(mask.area.bottom - mask.area.top));
    const auto plot = [&](double x, double y) {
        const int px = int(std::floor(x)), py = int(std::floor(y));
        if (px >= mask.area.left && px < mask.area.right && py >= mask.area.top && py < mask.area.bottom)
            mask.row(py)[px - mask.area.left] = 255;
    };
    for (const auto& line : lines) {
        const auto n = line.points.size();
        for (std::size_t i = 0; i + 1 < n + (line.closed ? 1 : 0); ++i) {
            auto a = line.points[i], b = line.points[(i + 1) % n];
            for (auto* p : {&a, &b}) { p->x += shift; p->y += shift; }
            // Only the part near the visible area needs its steps.
            const double steps = std::max(std::abs(b.x - a.x), std::abs(b.y - a.y));
            const int count = int(std::ceil(std::min(steps, 1e6) - 1e-9));
            plot(a.x, a.y);
            for (int k = 1; k <= count; ++k) plot(a.x + (b.x - a.x) * k / count, a.y + (b.y - a.y) * k / count);
        }
    }
    return mask;
}

// -------------------------------------------------------------- regions

namespace {

Region::Tree node(Word kind) {
    auto n = std::make_shared<Region::Node>();
    n->kind = kind;
    return n;
}

Region::Tree moved(const Region::Tree& tree, const Transform& m) {
    if (tree->kind == Region::Infinite || tree->kind == Region::Empty) return tree;
    auto copy = std::make_shared<Region::Node>(*tree);
    if (tree->kind == Region::Rectangle) {
        const auto r = tree->rect;
        if (!m.b && !m.c && m.a > 0 && m.d > 0)
            copy->rect = {float(r.x * m.a + m.tx), float(r.y * m.d + m.ty), float(r.w * m.a), float(r.h * m.d)};
        else {
            copy->kind = Region::Figure;
            copy->path.rectangle(r);
            copy->path.transform(m);
        }
    } else if (tree->kind == Region::Figure) copy->path.transform(m);
    else {
        copy->a = moved(tree->a, m);
        copy->b = moved(tree->b, m);
    }
    return copy;
}

regions::Region pixels(const Region::Node& n, const Transform& m) {
    const Rect all{-far, -far, far, far};
    switch (n.kind) {
    case Region::Infinite: return {all};
    case Region::Empty: return {};
    case Region::Rectangle: case Region::Figure: {
        Path path = n.path;
        if (n.kind == Region::Rectangle) {
            if (!m.b && !m.c) {
                const auto edge = [](double v) { return int(std::ceil(std::clamp(std::rint(v * 16) / 16, -double(far), double(far)))); };
                const double x0 = n.rect.x * m.a + m.tx, x1 = (double(n.rect.x) + n.rect.w) * m.a + m.tx;
                const double y0 = n.rect.y * m.d + m.ty, y1 = (double(n.rect.y) + n.rect.h) * m.d + m.ty;
                return regions::rectangle({edge(std::min(x0, x1)), edge(std::min(y0, y1)), edge(std::max(x0, x1)), edge(std::max(y0, y1))});
            }
            path.rectangle(n.rect);
        }
        const auto lines = polylines(path, m);
        const auto area = limits(lines, all);
        if (area.bottom - area.top > (1 << 16)) throw Failure{ValueOverflow};
        regions::Region rows;
        scan(lines, n.kind == Region::Figure && !path.fill, .5, area, [&](int y, int left, int right) { rows.push_back({left, y, right, y + 1}); });
        return regions::normalized(rows);
    }
    case Region::Complement: return regions::combine(pixels(*n.b, m), pixels(*n.a, m), 4);
    default: return regions::combine(pixels(*n.a, m), pixels(*n.b, m), n.kind);
    }
}

constexpr Word stored_magic = 0xdbc01002u;

void save(std::vector<Byte>& out, const void* p, std::size_t n) {
    const auto* b = static_cast<const Byte*>(p);
    out.insert(out.end(), b, b + n);
}
void save(std::vector<Byte>& out, Word v) { save(out, &v, 4); }

void save(std::vector<Byte>& out, const Region::Node& n) {
    save(out, n.kind);
    switch (n.kind) {
    case Region::Rectangle: save(out, &n.rect, 16); break;
    case Region::Figure: {
        const auto size_at = out.size();
        save(out, Word{});
        const bool whole = std::ranges::all_of(n.path.points, [](PointF p) {
            return p.x == std::rint(p.x) && p.y == std::rint(p.y) && std::abs(p.x) < 32768 && std::abs(p.y) < 32768;
        });
        save(out, stored_magic);
        save(out, Word(n.path.points.size()));
        save(out, (whole ? 0x4000u : 0) | (n.path.fill ? 0x2000u : 0));
        for (const auto p : n.path.points) {
            const std::int16_t s[2]{std::int16_t(p.x), std::int16_t(p.y)};
            if (whole) save(out, s, 4); else save(out, &p, 8);
        }
        save(out, n.path.types.data(), n.path.types.size());
        while (out.size() % 4) out.push_back(0);
        const auto size = Word(out.size() - size_at - 4);
        std::memcpy(&out[size_at], &size, 4);
        break;
    }
    case Region::Empty: case Region::Infinite: break;
    default: save(out, *n.a); save(out, *n.b);
    }
}

unsigned children(const Region::Node& n) { return n.a ? 2 + children(*n.a) + children(*n.b) : 0; }

Word checksum(std::span<const Byte> data) {
    Word crc = ~0u;
    for (const auto b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return ~crc;
}

struct Reader {
    std::span<const Byte> data;
    std::size_t at{};
    template<class T> T get() {
        T v;
        require(data.size() - at >= sizeof(T), GenericError);
        std::memcpy(&v, &data[at], sizeof(T));
        at += sizeof(T);
        return v;
    }
};

Region::Tree load(Reader& in, int depth) {
    require(depth < 256, GenericError);
    auto n = std::make_shared<Region::Node>();
    n->kind = in.get<Word>();
    switch (n->kind) {
    case Region::Rectangle: n->rect = in.get<RectF>(); break;
    case Region::Figure: {
        const auto size = in.get<Word>();
        const auto end = in.at + size;
        const auto magic = in.get<Word>();
        require((magic & 0xfffff000u) == 0xdbc01000u && end <= in.data.size(), GenericError);
        const auto count = in.get<Word>(), flags = in.get<Word>();
        require(count && count <= size, GenericError);
        for (Word i = 0; i < count; ++i) {
            if (flags & 0x4000) { const auto x = in.get<std::int16_t>(), y = in.get<std::int16_t>(); n->path.points.push_back({float(x), float(y)}); }
            else n->path.points.push_back(in.get<PointF>());
        }
        for (Word i = 0; i < count; ++i) n->path.types.push_back(in.get<Byte>());
        n->path.fill = flags & 0x2000 ? 1 : 0;
        in.at = end;
        break;
    }
    case Region::Empty: case Region::Infinite: break;
    default:
        require(n->kind >= 1 && n->kind <= 5, GenericError);
        n->a = load(in, depth + 1);
        n->b = load(in, depth + 1);
    }
    return n;
}

} // namespace

Region::Region() : root(node(Infinite)) {}
Region Region::nothing() { return Region(node(Empty)); }

Region::Region(RectF r) {
    auto n = std::make_shared<Node>();
    n->kind = Rectangle;
    if (r.w < 0) { r.x += r.w; r.w = -r.w; }
    if (r.h < 0) { r.y += r.h; r.h = -r.h; }
    n->rect = r;
    root = n;
}

Region::Region(const Path& p) {
    auto n = std::make_shared<Node>();
    n->kind = Figure;
    n->path = p;
    root = n;
}

void Region::combine(const Region& other, int mode) {
    require(mode >= 0 && mode <= 5);
    const auto plain = [](const Tree& t, Word kind) { return t->kind == kind; };
    const auto &a = root, &b = other.root;
    if (mode == 0) { root = b; return; }
    // Combinations whose result is one of the operands stay simple.
    if (mode == Intersect) {
        if (plain(a, Infinite) || plain(b, Empty)) { root = Tree(b); return; }
        if (plain(b, Infinite) || plain(a, Empty)) return;
    }
    if (mode == Union) {
        if (plain(a, Infinite) || plain(b, Empty)) return;
        if (plain(b, Infinite) || plain(a, Empty)) { root = Tree(b); return; }
    }
    if (mode == Exclude && (plain(a, Empty) || plain(b, Empty))) return;
    if (mode == Exclude && plain(b, Infinite)) { root = node(Empty); return; }
    if (mode == Complement && plain(a, Empty)) { root = Tree(b); return; }
    if (mode == Complement && (plain(b, Empty) || plain(a, Infinite))) { root = node(Empty); return; }
    if (mode == Xor && plain(a, Empty)) { root = Tree(b); return; }
    if (mode == Xor && plain(b, Empty)) return;
    auto n = std::make_shared<Node>();
    n->kind = Word(mode);
    n->a = root;
    n->b = b;
    root = n;
}

void Region::transform(const Transform& m) { root = moved(root, m); }

regions::Region Region::scans(const Transform& m) const {
    try { return pixels(*root, m); }
    catch (const regions::Limit&) { throw Failure{OutOfMemory}; }
}

std::vector<Byte> Region::store() const {
    std::vector<Byte> out;
    save(out, Word{});
    save(out, Word{});
    save(out, stored_magic);
    save(out, children(*root));
    save(out, *root);
    const Word size = Word(out.size() - 8), sum = checksum(std::span(out).subspan(8));
    std::memcpy(&out[0], &size, 4);
    std::memcpy(&out[4], &sum, 4);
    return out;
}

Region Region::load(std::span<const Byte> data) {
    Reader in{data};
    const auto size = in.get<Word>();
    in.get<Word>();
    const auto magic = in.get<Word>();
    require((magic & 0xfffff000u) == 0xdbc01000u && size <= data.size() - 8, InvalidParameter);
    in.get<Word>();
    return Region(gdip::load(in, 0));
}

} // namespace transmute::win64::gdip
