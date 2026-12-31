#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_engine.hpp"

#include <algorithm>

// Paths, their iterators, and regions.
namespace transmute::win64::gdip {

namespace {

using Build = void (*)(Args&, Path&);
// A failed addition leaves the path as it was.
template<Build build> Va add(Args& a) {
    const auto path = a.object<Path>(0);
    build(a, *path);
    return Ok;
}

template<bool w> void add_line(Args& a, Path& p) { p.start(a.point(1, w)); p.line(a.point(3, w)); }
template<bool w> void add_lines(Args& a, Path& p) {
    require(a.i32(2) > 0);
    const auto list = a.points(1, a.i32(2), w);
    p.start(list[0]);
    for (std::size_t i = 1; i < list.size(); ++i) p.line(list[i]);
}
template<bool w> void add_arc(Args& a, Path& p) {
    const auto r = a.rect(1, w);
    require(r.w > 0 && r.h > 0);
    p.arc(r, a.real(5), a.real(6));
}
template<bool w> void add_bezier(Args& a, Path& p) { p.start(a.point(1, w)); p.bezier(a.point(3, w), a.point(5, w), a.point(7, w)); }
template<bool w> void add_beziers(Args& a, Path& p) {
    const int count = a.i32(2);
    require(count > 0 && count % 3 == 1);
    const auto list = a.points(1, count, w);
    p.start(list[0]);
    for (std::size_t i = 1; i + 2 < list.size(); i += 3) p.bezier(list[i], list[i + 1], list[i + 2]);
}
template<bool w, bool tension> void add_curve(Args& a, Path& p) {
    require(a.i32(2) >= 2);
    const auto list = a.points(1, a.i32(2), w);
    p.curve(list, tension ? a.real(3) : .5f, 0, list.size() - 1);
}
template<bool w> void add_part_curve(Args& a, Path& p) {
    const int count = a.i32(2), first = a.i32(3), segments = a.i32(4);
    require(count >= 2 && first >= 0 && segments >= 1 && first < count && segments < count - first);
    p.curve(a.points(1, count, w), a.real(5), std::size_t(first), std::size_t(segments));
}
template<bool w, bool tension> void add_closed_curve(Args& a, Path& p) {
    require(a.i32(2) >= 2);
    p.closed_curve(a.points(1, a.i32(2), w), tension ? a.real(3) : .5f);
}
void add_rectangle(Path& p, RectF r) { if (r.w > 0 && r.h > 0) p.rectangle(r); }
template<bool w> void add_rectangle(Args& a, Path& p) { add_rectangle(p, a.rect(1, w)); }
template<bool w> void add_rectangles(Args& a, Path& p) {
    require(a.i32(2) > 0);
    for (const auto r : a.rects(1, a.i32(2), w)) add_rectangle(p, r);
}
template<bool w> void add_ellipse(Args& a, Path& p) { p.ellipse(a.rect(1, w)); }
template<bool w> void add_pie(Args& a, Path& p) {
    const auto r = a.rect(1, w);
    if (!(r.w > 0 && r.h > 0)) { // GDI+ has added the centre before it fails
        p.fresh = true;
        p.start({r.x + r.w / 2, r.y + r.h / 2});
        p.close();
        throw Failure{InvalidParameter};
    }
    p.pie(r, a.real(5), a.real(6));
}
template<bool w> void add_polygon(Args& a, Path& p) {
    require(a.i32(2) >= 3);
    p.polygon(a.points(1, a.i32(2), w));
}
template<bool w> void add_string(Args& a, Path& p) {
    a.need({1, 6});
    const auto family = a.object<Family>(3);
    const int length = a.i32(2);
    require(length >= -1);
    std::u16string text = length < 0 ? a.c.wide(a.at(1), 1 << 20) : std::u16string();
    if (length > 0) {
        const auto units = a.list<char16_t>(a.at(1), std::size_t(length));
        text.assign(units.begin(), std::ranges::find(units, u'\0'));
    }
    const auto format = a.maybe<Format>(7);
    Font font;
    font.family = family;
    font.style = a.i32(4);
    font.size = a.real(5);
    require(font.size > 0);
    p.append(text_path(lay_out(text, font, font.size, a.rect_at(6, w), format ? *format : Format())), false);
}

template<bool w> Va make_from_points(Args& a) {
    a.need({0, 1, 4});
    const int count = a.i32(2);
    if (count <= 0) { a.put<Va>(4, 0); return OutOfMemory; }
    auto path = std::make_shared<Path>();
    path->fill = a.i32(3);
    auto points = a.points(0, count, w);
    auto types = a.list<Byte>(a.at(1), std::size_t(count));
    types[0] = type_start;
    // A list that no sequence of additions could give makes an empty path.
    bool good = true;
    for (std::size_t i = 1; i < types.size() && good; ++i) {
        const auto kind = types[i] & type_mask;
        if (kind == type_start) good = i + 1 < types.size() && (types[i + 1] & type_mask) != type_start;
        else if (kind == type_bezier) {
            good = i + 2 < types.size() && (types[i + 1] & type_mask) == type_bezier && (types[i + 2] & type_mask) == type_bezier;
            i += 2;
        } else good = kind == type_line;
    }
    if (good) {
        path->points = std::move(points);
        path->types = std::move(types);
        path->fresh = path->types.back() & type_close;
    }
    return a.put_new(4, path);
}

template<bool w> Va get_points(Args& a) {
    const auto path = a.object<Path>(0);
    a.need({1});
    require(a.i32(2) > 0);
    require(std::size_t(a.i32(2)) >= path->points.size(), InsufficientBuffer);
    a.put_points(a.at(1), path->points, w);
    return Ok;
}

struct Data { int count, pad; Va points, types; };
Va get_data(Args& a) {
    const auto path = a.object<Path>(0);
    a.need({1});
    auto data = a.m.read<Data>(a.at(1));
    // Callers size the arrays for GdipGetPointCount.
    a.put_points(data.points, path->points, false);
    a.put_list(data.types, std::span<const Byte>(path->types));
    a.m.write(a.at(1), int(path->points.size()));
    return Ok;
}

template<bool w> Va bounds(Args& a) {
    const auto path = a.object<Path>(0);
    a.need({1});
    const auto matrix = a.maybe<MatrixObject>(2);
    const auto pen = a.maybe<Pen>(3);
    const auto m = or_identity(matrix);
    if (path->points.size() < 2) return a.put_rect(1, {}, w);
    // A matrix turns the box, not the points in it.
    Path box;
    box.rectangle(path->bounds(CGAffineTransformIdentity));
    auto r = box.bounds(m);
    if (pen) {
        // Room for the longest corner the pen can make, or for its anchors.
        double margin = pen->width / 2;
        if (path->points.size() > 2) margin *= std::max(1.f, pen->miter);
        else if (pen->start >= 0x10 || pen->end >= 0x10) margin *= 4.4;
        margin *= scale_of(m);
        r = {float(r.x - margin), float(r.y - margin), float(r.w + 2 * margin), float(r.h + 2 * margin)};
    }
    return a.put_rect(1, r, w);
}

bool inside(CGPathRef path, bool even_odd, Point p) {
    // A pixel's point belongs to the shape on its right and below.
    p.x = std::floor(p.x + .5) + 1. / 64;
    p.y = std::floor(p.y + .5) + 1. / 64;
    return CGPathContainsPoint(path, nullptr, p, even_odd);
}

template<bool w> Va visible_point(Args& a) {
    const auto path = a.object<Path>(0);
    const auto g = a.maybe<Graphics>(3);
    a.need({4});
    const auto m = g ? g->device() : CGAffineTransformIdentity;
    const auto shape = outline(polylines(*path, m));
    return a.put_flag(4, !path->points.empty() && inside(shape.get(), !path->fill, apply(a.point(1, w), m)));
}

template<bool w> Va visible_on_outline(Args& a) {
    const auto path = a.object<Path>(0);
    const auto pen = a.object<Pen>(3);
    const auto g = a.maybe<Graphics>(4);
    a.need({5});
    static const Graphics plain;
    const auto& view = g ? *g : plain;
    const auto p = apply(a.point(1, w), view.device());
    const auto shapes = pen_shapes(view, *pen, *path);
    return a.put_flag(5, std::ranges::any_of(shapes, [&](const Shape& s) { return inside(s.path.get(), s.even_odd, p); }));
}

Va widen(Args& a) {
    const auto path = a.object<Path>(0);
    const auto pen = a.object<Pen>(1);
    const auto m = or_identity(a.maybe<MatrixObject>(2));
    require(!path->points.empty(), OutOfMemory);
    Path out;
    out.fill = 1;
    if (pen->width > 0 || !pen->unit) {
        Graphics view;
        view.now.world = m;
        for (const auto& shape : pen_shapes(view, *pen, *path)) out.append(to_path(shape.path.get(), 1), false);
    }
    out.fresh = true;
    *path = std::move(out);
    return Ok;
}

Va wind(Args& a) {
    const auto path = a.object<Path>(0);
    path->flatten(or_identity(a.maybe<MatrixObject>(1)), a.real(2));
    if (__builtin_available(macOS 13.0, *)) {
        Ref<CGPathRef> one(CGPathCreateCopyByNormalizing(outline(polylines(*path, CGAffineTransformIdentity)).get(), !path->fill));
        *path = to_path(one.get(), 1);
    } else path->fill = 1;
    return Ok;
}

// Bends a path so that a rectangle fits four corners, or three of a
// parallelogram.
Va warp(Args& a) {
    const auto path = a.object<Path>(0);
    const auto m = or_identity(a.maybe<MatrixObject>(1));
    const int count = a.i32(3);
    a.need({2});
    require(count == 3 || count == 4);
    const auto p = a.points(2, count, false);
    const auto source = a.rect(4, false);
    const int mode = a.i32(8);
    require(source.w != 0 && source.h != 0 && (mode == 0 || mode == 1));
    const PointF last = count == 4 ? p[3] : PointF{p[1].x + p[2].x - p[0].x, p[1].y + p[2].y - p[0].y};
    path->flatten(CGAffineTransformIdentity, std::max(a.real(9), .01f));
    // The projection of the unit square to the corners.
    const double dx1 = double(p[1].x) - last.x, dx2 = double(p[2].x) - last.x, sx = double(p[0].x) - p[1].x + last.x - p[2].x;
    const double dy1 = double(p[1].y) - last.y, dy2 = double(p[2].y) - last.y, sy = double(p[0].y) - p[1].y + last.y - p[2].y;
    const double area = dx1 * dy2 - dx2 * dy1;
    require(mode == 1 || area != 0);
    const double g = mode ? 0 : (sx * dy2 - dx2 * sy) / area, h = mode ? 0 : (dx1 * sy - sx * dy1) / area;
    for (auto& q : path->points) {
        const double u = (double(q.x) - source.x) / source.w, v = (double(q.y) - source.y) / source.h;
        Point r;
        if (mode) {
            const auto between = [&](double c0, double c1, double c2, double c3) {
                return (1 - u) * (1 - v) * c0 + u * (1 - v) * c1 + (1 - u) * v * c2 + u * v * c3;
            };
            r = {between(p[0].x, p[1].x, p[2].x, last.x), between(p[0].y, p[1].y, p[2].y, last.y)};
        } else {
            const double z = g * u + h * v + 1;
            r = {(( p[1].x - p[0].x + g * p[1].x) * u + (p[2].x - p[0].x + h * p[2].x) * v + p[0].x) / z,
                 (( p[1].y - p[0].y + g * p[1].y) * u + (p[2].y - p[0].y + h * p[2].y) * v + p[0].y) / z};
        }
        r = CGPointApplyAffineTransform(r, m);
        q = {float(r.x), float(r.y)};
    }
    return Ok;
}

// --------------------------------------------------------------- iterators

Path piece(const Path& path, std::size_t first, std::size_t last) {
    Path out;
    out.fill = path.fill;
    out.points.assign(path.points.begin() + std::ptrdiff_t(first), path.points.begin() + std::ptrdiff_t(last) + 1);
    out.types.assign(path.types.begin() + std::ptrdiff_t(first), path.types.begin() + std::ptrdiff_t(last) + 1);
    if (!out.types.empty()) {
        out.types[0] = type_start;
        out.fresh = out.types.back() & type_close;
    }
    return out;
}

struct Span { std::size_t first, last; };
std::optional<Span> next_subpath(PathIterator& it) {
    const auto& types = it.path.types;
    if (it.subpath >= types.size()) return {};
    Span s{it.subpath, it.subpath};
    while (s.last + 1 < types.size() && (types[s.last + 1] & type_mask) != type_start) ++s.last;
    it.subpath = s.last + 1;
    it.kind = s.first;
    it.kind_end = s.last;
    return s;
}
std::optional<Span> next_marker(PathIterator& it) {
    const auto& types = it.path.types;
    if (it.marker >= types.size()) return {};
    Span s{it.marker, it.marker};
    while (s.last + 1 < types.size() && !(types[s.last] & type_marker)) ++s.last;
    it.marker = s.last + 1;
    return s;
}

Va iterate_subpath(Args& a) {
    const auto it = a.object<PathIterator>(0);
    a.need({1, 2, 3, 4});
    const auto s = next_subpath(*it);
    if (!s) {
        if (!it->path.types.empty()) { a.put(2, 0); a.put(3, 0); a.put_flag(4, true); }
        it->kind = it->kind_end = it->path.types.size();
        return a.put(1, 0);
    }
    a.put(2, int(s->first));
    a.put(3, int(s->last));
    a.put_flag(4, it->path.types[s->last] & type_close);
    return a.put(1, int(s->last - s->first + 1));
}
Va iterate_subpath_path(Args& a) {
    const auto it = a.object<PathIterator>(0);
    a.need({1, 3});
    const auto out = a.maybe<Path>(2);
    const auto s = next_subpath(*it);
    if (!s) { a.put_flag(3, true); return a.put(1, 0); }
    if (out) *out = piece(it->path, s->first, s->last);
    a.put_flag(3, it->path.types[s->last] & type_close);
    return a.put(1, int(s->last - s->first + 1));
}
Va iterate_marker(Args& a) {
    const auto it = a.object<PathIterator>(0);
    a.need({1, 2, 3});
    const auto s = next_marker(*it);
    if (!s) return a.put(1, 0);
    a.put(2, int(s->first));
    a.put(3, int(s->last));
    return a.put(1, int(s->last - s->first + 1));
}
Va iterate_marker_path(Args& a) {
    const auto it = a.object<PathIterator>(0);
    a.need({1});
    const auto out = a.maybe<Path>(2);
    const auto s = next_marker(*it);
    if (s && out) *out = piece(it->path, s->first, s->last);
    return a.put(1, s ? int(s->last - s->first + 1) : 0);
}
Va iterate_type(Args& a) {
    const auto it = a.object<PathIterator>(0);
    a.need({1, 2, 3, 4});
    const auto& types = it->path.types;
    if (!it->subpath || it->kind > it->kind_end || it->kind >= types.size()) return a.put(1, 0);
    const auto first = it->kind;
    if (first == it->kind_end) {
        if (first && (types[first] & type_mask) != type_start) return a.put(1, 0); // the end of the last run
        it->kind = it->kind_end + 1;
        a.put(3, int(first));
        a.put(4, int(first));
        return a.put(1, 1);
    }
    const auto kind = types[first + 1] & type_mask;
    auto last = first + 1;
    while (last < it->kind_end && (types[last + 1] & type_mask) == kind) ++last;
    it->kind = last; // a run starts with the last point of the one before
    a.put(2, Byte(kind));
    a.put(3, int(first));
    a.put(4, int(last));
    return a.put(1, int(last - first + 1));
}
Va iterate_all(Args& a) {
    const auto it = a.object<PathIterator>(0);
    a.need({1, 2, 3});
    const auto count = it->path.points.size();
    require(a.i32(4) >= 0 && std::size_t(a.i32(4)) >= count);
    a.put_points(a.at(2), it->path.points, false);
    a.put_list(a.at(3), std::span<const Byte>(it->path.types));
    return a.put(1, int(count));
}
Va iterate_copy(Args& a) {
    const auto it = a.object<PathIterator>(0);
    a.need({1, 2, 3});
    const int first = a.i32(4), last = a.i32(5);
    if (first < 0 || last < first || std::size_t(last) >= it->path.points.size()) return a.put(1, 0);
    const auto n = std::size_t(last - first + 1);
    a.put_points(a.at(2), std::span(it->path.points).subspan(std::size_t(first), n), false);
    a.put_list(a.at(3), std::span<const Byte>(it->path.types).subspan(std::size_t(first), n));
    return a.put(1, int(n));
}

constexpr Entry paths[]{
    {"GdipCreatePath", [](Args& a) -> Va {
        a.need({1});
        auto path = std::make_shared<Path>();
        path->fill = a.i32(0);
        return a.put_new(1, path);
    }},
    {"GdipCreatePath2", make_from_points<false>}, {"GdipCreatePath2I", make_from_points<true>},
    {"GdipClonePath", [](Args& a) -> Va { return a.put_new(1, std::make_shared<Path>(*a.object<Path>(0))); }},
    {"GdipDeletePath", [](Args& a) -> Va { a.object<Path>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipResetPath", [](Args& a) -> Va { *a.object<Path>(0) = Path(); return Ok; }},
    {"GdipGetPointCount", [](Args& a) -> Va { return a.put(1, int(a.object<Path>(0)->points.size())); }},
    {"GdipGetPathTypes", [](Args& a) -> Va {
        const auto path = a.object<Path>(0);
        a.need({1});
        require(a.i32(2) > 0);
        require(std::size_t(a.i32(2)) >= path->types.size(), InsufficientBuffer);
        a.put_list(a.at(1), std::span<const Byte>(path->types));
        return Ok;
    }},
    {"GdipGetPathPoints", get_points<false>}, {"GdipGetPathPointsI", get_points<true>}, {"GdipGetPathData", get_data},
    {"GdipGetPathFillMode", [](Args& a) -> Va { return a.put(1, a.object<Path>(0)->fill); }},
    {"GdipSetPathFillMode", [](Args& a) -> Va { a.object<Path>(0)->fill = a.i32(1); return Ok; }},
    {"GdipGetPathLastPoint", [](Args& a) -> Va {
        const auto path = a.object<Path>(0);
        a.need({1});
        return a.put(1, path->points.empty() ? PointF{} : path->points.back());
    }},
    {"GdipStartPathFigure", [](Args& a) -> Va { a.object<Path>(0)->fresh = true; return Ok; }},
    {"GdipClosePathFigure", [](Args& a) -> Va { a.object<Path>(0)->close(); return Ok; }},
    {"GdipClosePathFigures", [](Args& a) -> Va {
        const auto path = a.object<Path>(0);
        for (const auto& [first, last] : figures(*path)) path->types[last] |= type_close;
        path->fresh = true;
        return Ok;
    }},
    {"GdipSetPathMarker", [](Args& a) -> Va { const auto p = a.object<Path>(0); if (!p->types.empty()) p->types.back() |= type_marker; return Ok; }},
    {"GdipClearPathMarkers", [](Args& a) -> Va { for (auto& t : a.object<Path>(0)->types) t &= Byte(~type_marker); return Ok; }},
    {"GdipReversePath", [](Args& a) -> Va { a.object<Path>(0)->reverse(); return Ok; }},
    {"GdipAddPathLine", add<add_line<false>>}, {"GdipAddPathLineI", add<add_line<true>>},
    {"GdipAddPathLine2", add<add_lines<false>>}, {"GdipAddPathLine2I", add<add_lines<true>>},
    {"GdipAddPathArc", add<add_arc<false>>}, {"GdipAddPathArcI", add<add_arc<true>>},
    {"GdipAddPathBezier", add<add_bezier<false>>}, {"GdipAddPathBezierI", add<add_bezier<true>>},
    {"GdipAddPathBeziers", add<add_beziers<false>>}, {"GdipAddPathBeziersI", add<add_beziers<true>>},
    {"GdipAddPathCurve", add<add_curve<false, false>>}, {"GdipAddPathCurveI", add<add_curve<true, false>>},
    {"GdipAddPathCurve2", add<add_curve<false, true>>}, {"GdipAddPathCurve2I", add<add_curve<true, true>>},
    {"GdipAddPathCurve3", add<add_part_curve<false>>}, {"GdipAddPathCurve3I", add<add_part_curve<true>>},
    {"GdipAddPathClosedCurve", add<add_closed_curve<false, false>>}, {"GdipAddPathClosedCurveI", add<add_closed_curve<true, false>>},
    {"GdipAddPathClosedCurve2", add<add_closed_curve<false, true>>}, {"GdipAddPathClosedCurve2I", add<add_closed_curve<true, true>>},
    {"GdipAddPathRectangle", add<add_rectangle<false>>}, {"GdipAddPathRectangleI", add<add_rectangle<true>>},
    {"GdipAddPathRectangles", add<add_rectangles<false>>}, {"GdipAddPathRectanglesI", add<add_rectangles<true>>},
    {"GdipAddPathEllipse", add<add_ellipse<false>>}, {"GdipAddPathEllipseI", add<add_ellipse<true>>},
    {"GdipAddPathPie", add<add_pie<false>>}, {"GdipAddPathPieI", add<add_pie<true>>},
    {"GdipAddPathPolygon", add<add_polygon<false>>}, {"GdipAddPathPolygonI", add<add_polygon<true>>},
    {"GdipAddPathString", add<add_string<false>>}, {"GdipAddPathStringI", add<add_string<true>>},
    {"GdipAddPathPath", [](Args& a) -> Va {
        const auto path = a.object<Path>(0);
        const Path other = *a.object<Path>(1);
        path->append(other, a.flag(2));
        return Ok;
    }},
    {"GdipTransformPath", [](Args& a) -> Va {
        const auto path = a.object<Path>(0);
        if (const auto m = a.maybe<MatrixObject>(1)) path->transform(m->m);
        return Ok;
    }},
    {"GdipFlattenPath", [](Args& a) -> Va {
        const auto path = a.object<Path>(0);
        path->flatten(or_identity(a.maybe<MatrixObject>(1)), a.real(2));
        return Ok;
    }},
    {"GdipWidenPath", widen}, {"GdipWindingModeOutline", wind}, {"GdipWarpPath", warp},
    {"GdipGetPathWorldBounds", bounds<false>}, {"GdipGetPathWorldBoundsI", bounds<true>},
    {"GdipIsVisiblePathPoint", visible_point<false>}, {"GdipIsVisiblePathPointI", visible_point<true>},
    {"GdipIsOutlineVisiblePathPoint", visible_on_outline<false>}, {"GdipIsOutlineVisiblePathPointI", visible_on_outline<true>},

    {"GdipCreatePathIter", [](Args& a) -> Va {
        a.need({0});
        auto it = std::make_shared<PathIterator>();
        if (const auto path = a.maybe<Path>(1)) it->path = *path;
        return a.put_new(0, it);
    }},
    {"GdipDeletePathIter", [](Args& a) -> Va { a.object<PathIterator>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipPathIterNextSubpath", iterate_subpath}, {"GdipPathIterNextSubpathPath", iterate_subpath_path},
    {"GdipPathIterNextMarker", iterate_marker}, {"GdipPathIterNextMarkerPath", iterate_marker_path},
    {"GdipPathIterNextPathType", iterate_type}, {"GdipPathIterEnumerate", iterate_all}, {"GdipPathIterCopyData", iterate_copy},
    {"GdipPathIterGetCount", [](Args& a) -> Va { return a.put(1, int(a.object<PathIterator>(0)->path.points.size())); }},
    {"GdipPathIterGetSubpathCount", [](Args& a) -> Va { return a.put(1, int(figures(a.object<PathIterator>(0)->path).size())); }},
    {"GdipPathIterIsValid", [](Args& a) -> Va { a.object<PathIterator>(0); return a.put_flag(1, true); }},
    {"GdipPathIterHasCurve", [](Args& a) -> Va {
        return a.put_flag(1, std::ranges::any_of(a.object<PathIterator>(0)->path.types, [](Byte t) { return (t & type_mask) == type_bezier; }));
    }},
    {"GdipPathIterRewind", [](Args& a) -> Va {
        const auto it = a.object<PathIterator>(0);
        it->subpath = it->marker = it->kind = it->kind_end = 0;
        return Ok;
    }},
};

// ----------------------------------------------------------------- regions

template<bool w> Va region_from_rect(Args& a) { a.need({0, 1}); return a.put_new(1, std::make_shared<Region>(a.rect_at(0, w))); }

Va region_from_data(Args& a) {
    a.need({0, 2});
    require(a.i32(1) >= 16);
    return a.put_new(2, std::make_shared<Region>(Region::load(a.list<Byte>(a.at(0), a.word(1)))));
}

Va region_from_hrgn(Args& a) {
    a.need({0, 1});
    const auto size = a.e.gdi(a.c, "GetRegionData", {a.at(0), 0, 0});
    require(size >= 32);
    const Scratch data(a.e.vm, size);
    require(a.e.gdi(a.c, "GetRegionData", {a.at(0), size, data.at}) == size);
    Path path;
    path.fill = 1;
    for (const auto r : a.list<Rect>(data.at + 32, a.m.read<Word>(data.at + 8)))
        path.rectangle({float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top)});
    return a.put_new(1, std::make_shared<Region>(path.points.empty() ? Region::nothing() : Region(path)));
}

Va region_to_hrgn(Args& a) {
    const auto region = a.object<Region>(0);
    a.need({2});
    const auto g = a.maybe<Graphics>(1);
    if (region->infinite()) return a.put<Va>(2, 0);
    auto scans = region->scans(g ? g->device() : CGAffineTransformIdentity);
    if (g) for (auto& r : scans) r = {r.left + g->base.x, r.top + g->base.y, r.right + g->base.x, r.bottom + g->base.y};
    const auto box = regions::bounds(scans);
    if (scans.size() < 2) return a.put(2, a.e.gdi(a.c, "CreateRectRgn", {Va(box.left), Va(box.top), Va(box.right), Va(box.bottom)}));
    const Scratch data(a.e.vm, 32 + scans.size() * 16);
    a.m.write(data.at, std::array<Word, 4>{32, 1, Word(scans.size()), Word(scans.size() * 16)});
    a.m.write(data.at + 16, box);
    a.put_list(data.at + 32, std::span<const Rect>(scans));
    const auto made = a.e.gdi(a.c, "ExtCreateRegion", {0, 32 + scans.size() * 16, data.at});
    require(made != 0, Win32Error);
    return a.put(2, made);
}

Va combine(Args& a, const Region& other) {
    a.object<Region>(0)->combine(other, a.i32(2));
    return Ok;
}

template<bool w> Va region_bounds(Args& a) {
    const auto region = a.object<Region>(0);
    const auto g = a.object<Graphics>(1);
    a.need({2});
    const auto& root = *region->root;
    if (root.kind == Region::Rectangle) return a.put_rect(2, root.rect, w);
    if (root.kind == Region::Infinite) return a.put_rect(2, {-far, -far, far * 2.f, far * 2.f}, w);
    if (root.kind == Region::Figure) return a.put_rect(2, root.path.bounds(CGAffineTransformIdentity), w);
    const auto m = g->device();
    const auto box = regions::bounds(region->scans(m));
    require(std::abs(determinant(m)) > 1e-12);
    const auto r = CGRectApplyAffineTransform(CGRectMake(box.left, box.top, box.right - box.left, box.bottom - box.top), CGAffineTransformInvert(m));
    return a.put_rect(2, {float(r.origin.x), float(r.origin.y), float(r.size.width), float(r.size.height)}, w);
}

template<bool w> Va region_point(Args& a) {
    const auto region = a.object<Region>(0);
    const auto g = a.maybe<Graphics>(3);
    a.need({4});
    const auto m = g ? g->device() : CGAffineTransformIdentity;
    const auto p = apply(a.point(1, w), m);
    const int x = int(std::floor(p.x + .5)), y = int(std::floor(p.y + .5));
    return a.put_flag(4, std::ranges::any_of(region->scans(m), [&](Rect r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }));
}
template<bool w> Va region_rect(Args& a) {
    const auto region = a.object<Region>(0);
    const auto g = a.maybe<Graphics>(5);
    a.need({6});
    const auto m = g ? g->device() : CGAffineTransformIdentity;
    auto part = *region;
    part.combine(Region(a.rect(1, w)), 1);
    return a.put_flag(6, !part.scans(m).empty());
}

template<bool w> Va region_scans(Args& a) {
    const auto region = a.object<Region>(0);
    a.need({2});
    const auto m = a.object<MatrixObject>(3);
    const auto scans = region->scans(m->m);
    if (a.at(1)) {
        std::vector<RectF> list;
        for (const auto r : scans) list.push_back({float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top)});
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (!w) a.m.write(a.at(1) + i * 16, list[i]);
            else a.m.write(a.at(1) + i * 16, RectI{int(list[i].x), int(list[i].y), int(list[i].w), int(list[i].h)});
        }
    }
    return a.put(2, int(scans.size()));
}

constexpr Entry region_entries[]{
    {"GdipCreateRegion", [](Args& a) -> Va { return a.put_new(0, std::make_shared<Region>()); }},
    {"GdipCreateRegionRect", region_from_rect<false>}, {"GdipCreateRegionRectI", region_from_rect<true>},
    {"GdipCreateRegionPath", [](Args& a) -> Va { a.need({1}); return a.put_new(1, std::make_shared<Region>(*a.object<Path>(0))); }},
    {"GdipCreateRegionRgnData", region_from_data}, {"GdipCreateRegionHrgn", region_from_hrgn},
    {"GdipCloneRegion", [](Args& a) -> Va { return a.put_new(1, std::make_shared<Region>(*a.object<Region>(0))); }},
    {"GdipDeleteRegion", [](Args& a) -> Va { a.object<Region>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipSetInfinite", [](Args& a) -> Va { *a.object<Region>(0) = Region(); return Ok; }},
    {"GdipSetEmpty", [](Args& a) -> Va { *a.object<Region>(0) = Region::nothing(); return Ok; }},
    {"GdipCombineRegionRect", [](Args& a) -> Va { a.object<Region>(0); return combine(a, Region(a.rect_at(1, false))); }},
    {"GdipCombineRegionRectI", [](Args& a) -> Va { a.object<Region>(0); return combine(a, Region(a.rect_at(1, true))); }},
    {"GdipCombineRegionPath", [](Args& a) -> Va { return combine(a, Region(*a.object<Path>(1))); }},
    {"GdipCombineRegionRegion", [](Args& a) -> Va { return combine(a, Region(*a.object<Region>(1))); }},
    {"GdipTranslateRegion", [](Args& a) -> Va { a.object<Region>(0)->transform(CGAffineTransformMakeTranslation(a.real(1), a.real(2))); return Ok; }},
    {"GdipTranslateRegionI", [](Args& a) -> Va { a.object<Region>(0)->transform(CGAffineTransformMakeTranslation(a.i32(1), a.i32(2))); return Ok; }},
    {"GdipTransformRegion", [](Args& a) -> Va { const auto m = a.object<MatrixObject>(1); a.object<Region>(0)->transform(m->m); return Ok; }},
    {"GdipGetRegionBounds", region_bounds<false>}, {"GdipGetRegionBoundsI", region_bounds<true>},
    {"GdipGetRegionHRgn", region_to_hrgn},
    {"GdipIsEmptyRegion", [](Args& a) -> Va {
        const auto region = a.object<Region>(0);
        return a.put_flag(2, region->scans(a.object<Graphics>(1)->device()).empty());
    }},
    {"GdipIsInfiniteRegion", [](Args& a) -> Va { a.object<Graphics>(1); return a.put_flag(2, a.object<Region>(0)->infinite()); }},
    {"GdipIsEqualRegion", [](Args& a) -> Va {
        const auto one = a.object<Region>(0), other = a.object<Region>(1);
        const auto m = a.object<Graphics>(2)->device();
        a.need({3});
        if (one->infinite() || other->infinite()) return a.put_flag(3, one->infinite() && other->infinite());
        auto difference = *one;
        difference.combine(*other, Region::Xor);
        return a.put_flag(3, difference.scans(m).empty());
    }},
    {"GdipGetRegionDataSize", [](Args& a) -> Va { return a.put(1, Word(a.object<Region>(0)->store().size())); }},
    {"GdipGetRegionData", [](Args& a) -> Va {
        const auto region = a.object<Region>(0);
        a.need({1});
        require(a.word(2) != 0);
        const auto data = region->store();
        if (a.at(3)) a.put(3, Word(std::min<std::size_t>(data.size(), a.word(2))));
        require(a.word(2) >= data.size(), InsufficientBuffer);
        a.put_list(a.at(1), std::span<const Byte>(data));
        return Ok;
    }},
    {"GdipIsVisibleRegionPoint", region_point<false>}, {"GdipIsVisibleRegionPointI", region_point<true>},
    {"GdipIsVisibleRegionRect", region_rect<false>}, {"GdipIsVisibleRegionRectI", region_rect<true>},
    {"GdipGetRegionScans", region_scans<false>}, {"GdipGetRegionScansI", region_scans<true>},
    {"GdipGetRegionScansCount", [](Args& a) -> Va {
        const auto region = a.object<Region>(0);
        a.need({1});
        return a.put(1, Word(region->scans(a.object<MatrixObject>(2)->m).size()));
    }},
};

} // namespace

std::span<const Entry> path_calls() { return paths; }
std::span<const Entry> region_calls() { return region_entries; }

} // namespace transmute::win64::gdip
