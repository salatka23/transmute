#include "win64/gui/d2d_core.hpp"

#include <algorithm>
#include <bit>
#include <numbers>

namespace transmute::win64::d2d {
namespace {

constexpr double pi = std::numbers::pi;
CGPoint cg(Pair p) { return CGPointMake(p.x, p.y); }
Pair pair(CGPoint p) { return {float(p.x), float(p.y)}; }

template<class F> void each(CGPathRef path, F&& f) {
    CGPathApply(path, &f, [](void* info, const CGPathElement* e) { (*static_cast<std::remove_reference_t<F>*>(info))(*e); });
}

double tolerance(Call& c, unsigned i) {
    const auto value = positive(c, i);
    return std::max(value, 1e-3f);
}

// ---- Figures

std::vector<Figure> figures_of(CGPathRef path) {
    std::vector<Figure> out;
    Pair at{};
    const auto figure = [&]() -> Figure& {
        if (out.empty() || out.back().closed) out.push_back({at, true, false, {}});
        return out.back();
    };
    const auto add = [&](Segment s) {
        figure().segments.push_back(s);
        at = s.end();
    };
    each(path, [&](const CGPathElement& e) {
        switch (e.type) {
        case kCGPathElementMoveToPoint:
            at = pair(e.points[0]);
            out.push_back({at, true, false, {}});
            break;
        case kCGPathElementAddLineToPoint: add({Segment::Line, 0, {pair(e.points[0])}}); break;
        case kCGPathElementAddQuadCurveToPoint: {
            const auto a = at, b = pair(e.points[0]), z = pair(e.points[1]);
            add({Segment::Bezier, 0, {Pair{a.x + (b.x - a.x) * 2 / 3, a.y + (b.y - a.y) * 2 / 3},
                                      Pair{z.x + (b.x - z.x) * 2 / 3, z.y + (b.y - z.y) * 2 / 3}, z}});
            break;
        }
        case kCGPathElementAddCurveToPoint: add({Segment::Bezier, 0, {pair(e.points[0]), pair(e.points[1]), pair(e.points[2])}}); break;
        case kCGPathElementCloseSubpath:
            if (!out.empty()) {
                auto& f = out.back();
                f.closed = true;
                at = f.start;
                // Closing says it: a line back to the start is not needed.
                if (!f.segments.empty() && f.segments.back().type == Segment::Line &&
                    f.segments.back().points[0].x == at.x && f.segments.back().points[0].y == at.y) f.segments.pop_back();
            }
            break;
        }
    });
    std::erase_if(out, [](const Figure& f) { return f.segments.empty(); });
    return out;
}

// An arc in the terms of SVG: the ellipse of the given radii and rotation
// through both points, as at most four curves.
void arc(Pair from, const Segment& s, std::vector<Segment>& out) {
    const auto to = s.points[0];
    double rx = std::abs(s.points[1].x), ry = std::abs(s.points[1].y);
    if ((from.x == to.x && from.y == to.y)) return;
    if (!rx || !ry) { out.push_back({Segment::Line, s.flags, {to}}); return; }
    const double turn = s.angle * pi / 180, cs = std::cos(turn), sn = std::sin(turn);
    const double dx = (from.x - to.x) / 2., dy = (from.y - to.y) / 2.;
    const double x = cs * dx + sn * dy, y = -sn * dx + cs * dy;
    const double excess = x * x / (rx * rx) + y * y / (ry * ry);
    if (excess > 1) { rx *= std::sqrt(excess); ry *= std::sqrt(excess); }
    const double p = rx * rx * y * y + ry * ry * x * x;
    double k = std::sqrt(std::max(0., (rx * rx * ry * ry - p) / p));
    if (!s.large == !s.sweep) k = -k;
    const double u = k * rx * y / ry, v = -k * ry * x / rx;
    const double cx = cs * u - sn * v + (from.x + to.x) / 2., cy = sn * u + cs * v + (from.y + to.y) / 2.;
    const double first = std::atan2((y - v) / ry, (x - u) / rx);
    double sweep = std::atan2((-y - v) / ry, (-x - u) / rx) - first;
    if (s.sweep && sweep < 0) sweep += 2 * pi;
    if (!s.sweep && sweep > 0) sweep -= 2 * pi;
    const int parts = std::max(1, int(std::ceil(std::abs(sweep) / (pi / 2) - 1e-6)));
    const double step = sweep / parts, handle = 4. / 3 * std::tan(step / 4);
    const auto place = [&](double a, double b) {
        return Pair{float(cx + cs * rx * a - sn * ry * b), float(cy + sn * rx * a + cs * ry * b)};
    };
    for (int i = 0; i < parts; ++i) {
        const double a = first + i * step, b = a + step;
        Segment part{Segment::Bezier, s.flags,
                     {place(std::cos(a) - handle * std::sin(a), std::sin(a) + handle * std::cos(a)),
                      place(std::cos(b) + handle * std::sin(b), std::sin(b) - handle * std::cos(b)),
                      i + 1 == parts ? to : place(std::cos(b), std::sin(b))}};
        out.push_back(part);
    }
}

std::vector<Figure> simplified(const std::vector<Figure>& figures) {
    std::vector<Figure> out;
    for (const auto& f : figures) {
        out.push_back({f.start, f.filled, f.closed, {}});
        auto& list = out.back().segments;
        auto at = f.start;
        for (const auto& s : f.segments) {
            if (s.type == Segment::Arc) arc(at, s, list);
            else if (s.type == Segment::Quadratic) {
                const auto b = s.points[0], z = s.points[1];
                list.push_back({Segment::Bezier, s.flags, {Pair{at.x + (b.x - at.x) * 2 / 3, at.y + (b.y - at.y) * 2 / 3},
                                                           Pair{z.x + (b.x - z.x) * 2 / 3, z.y + (b.y - z.y) * 2 / 3}, z}});
            } else list.push_back(s);
            at = s.end();
        }
    }
    return out;
}

Path path_of(std::span<const Figure> figures, Part part) {
    auto* p = CGPathCreateMutable();
    auto held = own(p);
    for (const auto& f : figures) {
        if (part == Part::Fill && !f.filled) continue;
        auto at = f.start;
        const bool gaps = part == Part::Stroke && std::ranges::any_of(f.segments, [](const Segment& s) { return s.flags & 1; });
        CGPathMoveToPoint(p, nullptr, at.x, at.y);
        for (const auto& s : f.segments) {
            const auto z = s.end();
            if (gaps && s.flags & 1) CGPathMoveToPoint(p, nullptr, z.x, z.y);
            else if (s.type == Segment::Line) CGPathAddLineToPoint(p, nullptr, z.x, z.y);
            else CGPathAddCurveToPoint(p, nullptr, s.points[0].x, s.points[0].y, s.points[1].x, s.points[1].y, z.x, z.y);
            at = z;
        }
        if (part == Part::Stroke && !f.closed) continue;
        if (gaps) { if (at.x != f.start.x || at.y != f.start.y) CGPathAddLineToPoint(p, nullptr, f.start.x, f.start.y); }
        else CGPathCloseSubpath(p);
    }
    return held;
}

// ---- Polygons

struct Line { std::vector<CGPoint> points; bool closed{}; };

void bend(std::vector<CGPoint>& out, CGPoint a, CGPoint b, CGPoint c, CGPoint d, double error, int depth = 0) {
    // A curve whose controls divide its chord evenly is that chord.
    const auto off = [&](CGPoint p, double t) { return std::hypot(p.x - a.x - (d.x - a.x) * t, p.y - a.y - (d.y - a.y) * t); };
    if (depth >= 12 || std::max(off(b, 1. / 3), off(c, 2. / 3)) <= error) { out.push_back(d); return; }
    const auto mid = [](CGPoint p, CGPoint q) { return CGPointMake((p.x + q.x) / 2, (p.y + q.y) / 2); };
    const auto ab = mid(a, b), bc = mid(b, c), cd = mid(c, d), abc = mid(ab, bc), bcd = mid(bc, cd), m = mid(abc, bcd);
    bend(out, a, ab, abc, m, error, depth + 1);
    bend(out, m, bcd, cd, d, error, depth + 1);
}

double apart(CGPoint p, CGPoint a, CGPoint b) {
    const double dx = b.x - a.x, dy = b.y - a.y, n = dx * dx + dy * dy;
    const double t = n ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / n, 0., 1.) : 0;
    return std::hypot(p.x - a.x - dx * t, p.y - a.y - dy * t);
}

std::vector<Line> flat(CGPathRef path, double error) {
    std::vector<Line> out;
    for (const auto& f : figures_of(path)) {
        Line line{{cg(f.start)}, f.closed};
        for (const auto& s : f.segments) {
            if (s.type == Segment::Line) line.points.push_back(cg(s.points[0]));
            else bend(line.points, line.points.back(), cg(s.points[0]), cg(s.points[1]), cg(s.points[2]), error);
        }
        out.push_back(std::move(line));
    }
    return out;
}

// The filled part between two heights where no edges end or cross, as
// trapezoids: `emit(top, bottom, left-top, right-top, left-bottom, right-bottom)`.
template<class F> void trapezoids(const std::vector<Line>& lines, bool winding, F&& emit) {
    struct Edge { CGPoint a, b; int way; double at(double y) const { return a.x + (b.x - a.x) * (y - a.y) / (b.y - a.y); } };
    std::vector<Edge> edges;
    std::vector<double> heights;
    for (const auto& line : lines) {
        for (std::size_t i = 0; i < line.points.size(); ++i) {
            auto a = line.points[i], b = line.points[(i + 1) % line.points.size()];
            heights.push_back(a.y);
            if (a.y == b.y) continue;
            const int way = a.y < b.y ? 1 : -1;
            if (way < 0) std::swap(a, b);
            edges.push_back({a, b, way});
        }
    }
    std::ranges::sort(edges, {}, [](const Edge& e) { return e.a.y; });
    for (std::size_t i = 0; i < edges.size(); ++i) {
        for (std::size_t j = i + 1; j < edges.size() && edges[j].a.y < edges[i].b.y; ++j) {
            const auto &p = edges[i], &q = edges[j];
            const double top = std::max(p.a.y, q.a.y), bottom = std::min(p.b.y, q.b.y);
            const double d0 = p.at(top) - q.at(top), d1 = p.at(bottom) - q.at(bottom);
            if (d0 * d1 < 0) heights.push_back(top + (bottom - top) * d0 / (d0 - d1));
        }
    }
    std::ranges::sort(heights);
    heights.erase(std::ranges::unique(heights).begin(), heights.end());
    std::vector<const Edge*> active;
    std::size_t next{};
    for (std::size_t i = 0; i + 1 < heights.size(); ++i) {
        const double top = heights[i], bottom = heights[i + 1], middle = (top + bottom) / 2;
        std::erase_if(active, [&](const Edge* e) { return e->b.y <= top; });
        for (; next < edges.size() && edges[next].a.y <= top; ++next) active.push_back(&edges[next]);
        std::ranges::sort(active, {}, [&](const Edge* e) { return e->at(middle); });
        int count{};
        const Edge* left{};
        for (const auto* e : active) {
            const bool before = winding ? count != 0 : count & 1;
            count += winding ? e->way : 1;
            const bool after = winding ? count != 0 : count & 1;
            if (!before && after) left = e;
            else if (before && !after) emit(top, bottom, left->at(top), e->at(top), left->at(bottom), e->at(bottom));
        }
    }
}

double covered(CGPathRef path, bool winding, double error) {
    double sum{};
    trapezoids(flat(path, error), winding, [&](double t, double b, double lt, double rt, double lb, double rb) {
        sum += (b - t) * ((rt - lt) + (rb - lb)) / 2;
    });
    return sum;
}

// ---- Boolean operations. The system has them from macOS 13 on.

enum : Word { join_union, join_intersect, join_xor, join_exclude };

Path normalized(CGPathRef path, bool winding) {
    if (__builtin_available(macOS 13.0, *)) return own(CGPathCreateCopyByNormalizing(path, !winding));
    throw Failure{unimplemented};
}
Path combined(CGPathRef a, CGPathRef b, Word mode) {
    if (__builtin_available(macOS 13.0, *)) {
        switch (mode) {
        case join_union: return own(CGPathCreateCopyByUnioningPath(a, b, false));
        case join_intersect: return own(CGPathCreateCopyByIntersectingPath(a, b, false));
        case join_xor: return own(CGPathCreateCopyBySymmetricDifferenceOfPath(a, b, false));
        case join_exclude: return own(CGPathCreateCopyBySubtractingPath(a, b, false));
        default: throw Failure{invalid};
        }
    }
    throw Failure{unimplemented};
}

// ---- Sinks

struct PathObject;
struct Sink final : Object {
    Ref<PathObject> path;
    Sink(Engine& e, Ref<PathObject> p);
    ~Sink() override;
    int face(const Guid& id) const override {
        return id == unknown_id || id == guid(0x2cd9069e) || id == guid(0x2cd9069f) ? 0 : -1;
    }
    Va call(Call& c, Table table, Word slot) override;
};

struct PathObject final : Geometry {
    enum { New, Open, Closed, Broken } state{New};
    Word mode{}, flags{}, error{};
    bool within{};                 // a figure
    std::vector<Figure> list;
    PathObject(Engine& e, Ref<Factory> f) : Geometry(e, std::move(f), {PathTable}) {}
    int face(const Guid& id) const override {
        return implements(id) || id == guid(0x2cd906a5) || id == Guid{0x62baa2d2, 0xab54, 0x41b7, {0xb8, 0x72, 0x78, 0x7e, 0x01, 0x06, 0xa4, 0x21}} ? 0 : -1;
    }
    void ready() const { require(state == Closed, wrong_state); }
    std::vector<Figure> figures() const override { ready(); return simplified(list); }
    Path outline(Part part) const override {
        ready();
        auto& kept = part == Part::Fill ? fill_ : stroke_;
        if (!kept) kept = path_of(figures(), part);
        return own(CGPathRetain(kept.get()));
    }
    bool winding() const override { return mode != 0; }

    void fail(Word code) { if (!error) error = code; }
    void begin(Pair at, Word kind) {
        if (within || state != Open) { fail(wrong_state); return; }
        if (kind > 1 || !finite(at)) { fail(invalid); return; }
        within = true;
        list.push_back({at, kind == 0, true, {}});
    }
    void add(const Segment& s) {
        if (!within) { fail(wrong_state); return; }
        for (const auto p : s.points) if (!finite(p)) { fail(invalid); return; }
        list.back().segments.push_back(s);
        list.back().segments.back().flags = flags;
    }
    void end(Word kind) {
        if (!within) { fail(wrong_state); return; }
        within = false;
        list.back().closed = kind == 1;
    }
    Word close() {
        if (state != Open) return wrong_state;
        if (within) fail(wrong_state);
        state = error ? Broken : Closed;
        return error;
    }
    Va call(Call& c, Table table, Word slot) override;
private:
    mutable Path fill_{nullptr, CGPathRelease}, stroke_{nullptr, CGPathRelease};
};

Sink::Sink(Engine& e, Ref<PathObject> p) : Object(e, {SinkTable}), path(std::move(p)) {}
Sink::~Sink() { if (path && path->state == PathObject::Open) path->close(); }

Va Sink::call(Call& c, Table, Word slot) {
    auto& p = *path;
    switch (slot) {
    case 3:
        // The mode set last before closing counts.
        if (p.state != PathObject::Open) return 0;
        if (const auto mode = Word(c.arg(1)); mode <= 1) p.mode = mode;
        else p.fail(invalid);
        return 0;
    case 4:
        if (const auto flags = Word(c.arg(1)); flags <= 3) p.flags = flags;
        else p.fail(invalid);
        return 0;
    case 5: p.begin(std::bit_cast<Pair>(c.arg(1)), Word(c.arg(2))); return 0;
    case 6: for (const auto q : list<Pair>(c, 1, Word(c.arg(2)))) p.add({Segment::Line, 0, {q}}); return 0;
    case 7: for (const auto& q : list<std::array<Pair, 3>>(c, 1, Word(c.arg(2)))) p.add({Segment::Bezier, 0, q}); return 0;
    case 8: p.end(Word(c.arg(1))); return 0;
    case 9: return p.close();
    case 10: p.add({Segment::Line, 0, {std::bit_cast<Pair>(c.arg(1))}}); return 0;
    case 11: p.add({Segment::Bezier, 0, read<std::array<Pair, 3>>(c, 1)}); return 0;
    case 12: case 13:
        for (const auto& q : list<std::array<Pair, 2>>(c, 1, slot == 12 ? 1 : Word(c.arg(2)))) p.add({Segment::Quadratic, 0, {q[0], q[1]}});
        return 0;
    case 14: {
        struct Arc { Pair to, size; float angle; Word sweep, large; };
        const auto a = read<Arc>(c, 1);
        p.add({Segment::Arc, 0, {a.to, a.size}, a.angle, a.sweep, a.large});
        return 0;
    }
    default: return unimplemented;
    }
}

// Figures for a sink, which may be one of ours or belong to the program.
class Emitter {
    Call& c_;
    Engine& e_;
    Va sink_;
    Scratch memory_;
    static constexpr std::size_t batch = 128;
    void add(unsigned slot, std::span<const Pair> points, std::size_t each) {
        for (std::size_t i = 0; i < points.size(); i += batch * each) {
            const auto part = points.subspan(i, std::min(batch * each, points.size() - i));
            c_.memory.write(memory_.at, part.data(), part.size_bytes());
            invoke(c_, sink_, slot, {memory_.at, part.size() / each});
        }
    }
public:
    Emitter(Call& c, Engine& e, Va sink) : c_(c), e_(e), sink_(sink), memory_(e.vm, batch * 3 * sizeof(Pair)) {
        require(sink != 0, bad_pointer);
    }
    void figures(const std::vector<Figure>& list, bool winding, bool extended = false) {
        if (auto* own = e_.find<Sink>(sink_)) {
            auto& p = *own->path;
            if (p.state == PathObject::Open) p.mode = winding;
            for (const auto& f : list) {
                p.begin(f.start, !f.filled);
                const auto flags = p.flags;
                for (const auto& s : f.segments) { p.flags = s.flags; p.add(s); }
                p.flags = flags;
                p.end(f.closed);
            }
            return;
        }
        invoke(c_, sink_, 3, {winding});
        for (const auto& f : list) {
            invoke(c_, sink_, 5, {std::bit_cast<Va>(f.start), !f.filled});
            Word flags{};
            std::vector<Pair> run;
            for (std::size_t i = 0; i < f.segments.size();) {
                const auto& first = f.segments[i];
                if (first.flags != flags) invoke(c_, sink_, 4, {flags = first.flags});
                if (first.type == Segment::Arc) {
                    struct Arc { Pair to, size; float angle; Word sweep, large; };
                    c_.memory.write(memory_.at, Arc{first.points[0], first.points[1], first.angle, first.sweep, first.large});
                    invoke(c_, sink_, 14, {memory_.at});
                    ++i;
                    continue;
                }
                const std::size_t each = first.type == Segment::Line ? 1 : first.type == Segment::Quadratic ? 2 : 3;
                run.clear();
                for (; i < f.segments.size() && f.segments[i].type == first.type && f.segments[i].flags == flags; ++i)
                    run.insert(run.end(), f.segments[i].points.begin(), f.segments[i].points.begin() + long(each));
                if (extended && each == 1 && run.size() == 1) invoke(c_, sink_, 10, {std::bit_cast<Va>(run[0])});
                else add(each == 1 ? 6 : each == 2 ? 13 : 7, run, each);
            }
            if (flags) invoke(c_, sink_, 4, {0});
            invoke(c_, sink_, 8, {f.closed});
        }
    }
};

std::vector<Figure> unbent(std::vector<Figure> list, double error) {
    for (auto& f : list) {
        std::vector<Segment> out;
        auto at = f.start;
        for (const auto& s : f.segments) {
            if (s.type == Segment::Line) out.push_back(s);
            else {
                std::vector<CGPoint> points;
                bend(points, cg(at), cg(s.points[0]), cg(s.points[1]), cg(s.points[2]), error);
                // The joins inside a curve stay smooth.
                for (std::size_t i = 0; i < points.size(); ++i) out.push_back({Segment::Line, i ? 2 | s.flags : s.flags, {pair(points[i])}});
            }
            at = s.end();
        }
        f.segments = std::move(out);
    }
    return list;
}

// ---- Kinds of geometry

struct ShapeObject final : Geometry {
    Shape shape;
    ShapeObject(Engine& e, Ref<Factory> f, Shape s) : Geometry(e, std::move(f), {ShapeTable}), shape(s) {}
    int face(const Guid& id) const override {
        return implements(id) || id == guid(shape.kind == Shape::Rectangle ? 0x2cd906a2 : shape.kind == Shape::Rounded ? 0x2cd906a3 : 0x2cd906a4) ? 0 : -1;
    }
    Path outline(Part) const override { return shape.outline(); }
    std::vector<Figure> figures() const override { return shape.figures(); }

    Bounds box(const Affine& m) const override {
        // The support of a rounded rectangle is the sum of the inner
        // rectangle's projected half-width and the corner ellipse's radius.
        const double w = shape.width() / 2, h = shape.height() / 2, rx = shape.rx(), ry = shape.ry();
        const auto center = CGPointApplyAffineTransform(CGPointMake(shape.rect.box.left + w, shape.rect.box.top + h), m);
        const auto half = [&](double x, double y) {
            return std::abs(x) * (std::abs(w) - rx) + std::abs(y) * (std::abs(h) - ry) + std::hypot(x * rx, y * ry);
        };
        const auto x = half(m.a, m.c), y = half(m.b, m.d);
        return {float(center.x - x), float(center.y - y), float(center.x + x), float(center.y + y)};
    }
    bool strict() const override { return shape.kind == Shape::Rectangle; }
    double area(const Affine& m, double error) const override {
        if (shape.rx() && shape.ry()) return Geometry::area(m, error);
        return std::abs(shape.width() * shape.height() * determinant(m));
    }
    double length(const Affine& m) const override {
        const double horizontal = std::hypot(m.a, m.b), vertical = std::hypot(m.c, m.d), rx = shape.rx(), ry = shape.ry();
        if (!rx || !ry) return 2 * (std::abs(shape.width()) * horizontal + std::abs(shape.height()) * vertical);
        // Four corner arcs together trace one complete transformed ellipse.
        // Integrate speed over half a turn and use central symmetry.
        double arcs{};
        constexpr int steps = 256;
        for (int i = 0; i < steps; ++i) {
            const double a = (i + .5) * pi / steps, dx = -rx * std::sin(a), dy = ry * std::cos(a);
            arcs += std::hypot(m.a * dx + m.c * dy, m.b * dx + m.d * dy);
        }
        return 2 * ((shape.width() - 2 * rx) * horizontal + (shape.height() - 2 * ry) * vertical + arcs * pi / steps);
    }
    Va call(Call& c, Table, Word slot) override {
        if (slot != 17) return common(c, slot);
        const auto& [b, x, y] = shape.rect;
        if (shape.kind == Shape::Rectangle) put(c, 1, b);
        else if (shape.kind == Shape::Rounded) put(c, 1, shape.rect);
        else put(c, 1, Oval{{(b.left + b.right) / 2, (b.top + b.bottom) / 2}, x, y});
        return 0;
    }
};

struct TransformedObject final : Geometry {
    Ref<Geometry> source;
    Matrix relative;
    Affine by;
    TransformedObject(Engine& e, Ref<Factory> f, Ref<Geometry> g, Matrix m)
        : Geometry(e, std::move(f), {TransformedTable}), source(std::move(g)), relative(m), by(affine(m)) {
        require(depth() <= 128, no_memory);
    }
    int face(const Guid& id) const override { return implements(id) || id == guid(0x2cd906bb) ? 0 : -1; }
    unsigned depth() const override { return source->depth() + 1; }
    std::vector<Figure> figures() const override {
        auto list = source->figures();
        move(list, by);
        return list;
    }
    Path outline(Part part) const override { return moved(source->outline(part).get(), by); }
    bool winding() const override { return source->winding(); }
    Affine whole(const Affine& world) const {
        const auto m = CGAffineTransformConcat(by, world);
        require(usable(m));
        return m;
    }
    Bounds box(const Affine& world) const override { return source->box(whole(world)); }
    double area(const Affine& world, double error) const override { return source->area(whole(world), error); }
    double length(const Affine& world) const override { return source->length(whole(world)); }
    Va call(Call& c, Table, Word slot) override {
        if (slot == 17) return give(c, 1, source);
        if (slot != 18) return common(c, slot);
        put(c, 1, relative);
        return 0;
    }
};

struct GroupObject final : Geometry {
    std::vector<Ref<Geometry>> parts;
    Word mode;
    GroupObject(Engine& e, Ref<Factory> f, std::vector<Ref<Geometry>> list, Word m)
        : Geometry(e, std::move(f), {GroupTable}), parts(std::move(list)), mode(m) {}
    int face(const Guid& id) const override { return implements(id) || id == guid(0x2cd906a6) ? 0 : -1; }
    unsigned depth() const override {
        unsigned most{};
        for (const auto& p : parts) most = std::max(most, p->depth() + 1);
        return most;
    }
    std::vector<Figure> figures() const override {
        std::vector<Figure> out;
        for (const auto& p : parts) for (auto& f : p->figures()) out.push_back(std::move(f));
        return out;
    }
    Path outline(Part part) const override {
        auto* out = CGPathCreateMutable();
        auto held = own(out);
        for (const auto& p : parts) CGPathAddPath(out, nullptr, p->outline(part).get());
        return held;
    }
    bool winding() const override { return mode != 0; }
    Va call(Call& c, Table, Word slot) override {
        switch (slot) {
        case 17: return mode;
        case 18: return parts.size();
        case 19: {
            const auto count = std::min<std::size_t>(Word(c.arg(2)), parts.size());
            require(!count || c.arg(1), bad_pointer);
            for (std::size_t i = 0; i < count; ++i) {
                c.memory.write(c.arg(1) + i * 8, parts[i]->address);
                ++parts[i]->refs;
            }
            return 0;
        }
        default: return common(c, slot);
        }
    }
};

Va PathObject::call(Call& c, Table, Word slot) {
    switch (slot) {
    case 17: {
        put(c, 1, Va{});
        require(state == New, wrong_state);
        auto sink = engine.make<Sink>(Ref<PathObject>(this));
        state = Open;
        return give(c, 1, std::move(sink));
    }
    case 18: ready(); Emitter(c, engine, c.arg(1)).figures(list, winding(), true); return 0;
    case 19: {
        ready();
        std::size_t count{};
        for (const auto& f : list) count += f.segments.size() + f.closed;
        put(c, 1, Word(count));
        return 0;
    }
    case 20: ready(); put(c, 1, Word(list.size())); return 0;
    default: return common(c, slot);
    }
}

} // namespace

// ---- Geometry

void move(std::vector<Figure>& list, const Affine& by) {
    const auto to = [&](Pair& p) { p = pair(CGPointApplyAffineTransform(cg(p), by)); };
    for (auto& f : list) {
        to(f.start);
        for (auto& s : f.segments) for (auto& p : s.points) to(p);
    }
}

Path moved(CGPathRef path, const Affine& by) { return own(CGPathCreateCopyByTransformingPath(path, &by)); }

std::vector<Figure> Geometry::figures() const { return figures_of(outline(Part::Stroke).get()); }

Bounds Geometry::box(const Affine& world) const {
    // Hollow figures do not count, and nothing has bounds of its own.
    const auto path = moved(path_of(figures(), Part::Fill).get(), world);
    const auto r = CGPathIsEmpty(path.get()) ? CGRectNull : CGPathGetPathBoundingBox(path.get());
    constexpr auto none = std::numeric_limits<float>::infinity(), most = std::numeric_limits<float>::max();
    if (CGRectIsNull(r)) return {none, none, most, most};
    return {float(CGRectGetMinX(r)), float(CGRectGetMinY(r)), float(CGRectGetMaxX(r)), float(CGRectGetMaxY(r))};
}

// Curves count as the lines that the tolerance makes of them.
double Geometry::area(const Affine& world, double error) const {
    return covered(moved(outline(Part::Fill).get(), world).get(), winding(), std::max(error, 1e-4));
}

double Geometry::length(const Affine& world) const {
    double sum{};
    for (const auto& line : flat(moved(outline(Part::Stroke).get(), world).get(), 1e-3)) {
        for (std::size_t i = 1; i < line.points.size() + line.closed; ++i) {
            const auto a = line.points[i - 1], b = line.points[i % line.points.size()];
            sum += std::hypot(b.x - a.x, b.y - a.y);
        }
    }
    return sum;
}

Va Geometry::common(Call& c, Word slot) {
    // Points closer to the outline than the tolerance are inside too. (The
    // transform argument of CGPathContainsPoint maps the point; Direct2D
    // applies worldTransform to the geometry.)
    const auto contains = [&](Path path, const Affine& world, bool rule, double near, bool edge) {
        path = moved(path.get(), world);
        const auto p = cg(point(c, 1));
        const bool inside = CGPathContainsPoint(path.get(), nullptr, p, !rule);
        if (inside && (edge || near)) return Word(1);
        for (const auto& line : flat(path.get(), near ? near / 4 : .01)) {
            for (std::size_t i = 0; i < line.points.size(); ++i) {
                const auto gap = apart(p, line.points[i], line.points[(i + 1) % line.points.size()]);
                if (inside ? gap < 1e-6 : gap < near) return Word(!inside);
            }
        }
        return Word(inside);
    };
    const auto widened = [&](unsigned width, unsigned style) {
        return stroke(figures(), positive(c, width), engine.maybe<Style>(c.arg(style)));
    };
    switch (slot) {
    case 4: {
        const auto world = transform(c, 1);
        require(usable(world));
        put(c, 2, box(world));
        return 0;
    }
    case 5: {
        const auto world = transform(c, 3);
        positive(c, 4);
        const auto r = CGPathGetPathBoundingBox(moved(widened(1, 2).get(), world).get());
        put(c, 5, CGRectIsNull(r) ? Bounds{} : Bounds{float(CGRectGetMinX(r)), float(CGRectGetMinY(r)),
                                                      float(CGRectGetMaxX(r)), float(CGRectGetMaxY(r))});
        return 0;
    }
    case 6: {
        const auto world = transform(c, 4);
        const double wanted = c.fp<float>(5);
        require(std::isfinite(wanted));
        const double near = strict() ? std::abs(wanted) : wanted > 0 ? wanted : .25;
        put(c, 6, contains(widened(2, 3), world, true, near, !strict()));
        return 0;
    }
    case 7: {
        const auto world = transform(c, 2);
        const auto wanted = positive(c, 3);
        put(c, 4, contains(outline(Part::Fill), world, winding(), wanted ? wanted : .25f, true));
        return 0;
    }
    case 8: {
        // Areas tell whether one lies inside the other.
        auto& other = engine.get<Geometry>(c.arg(1));
        const auto error = tolerance(c, 3);
        const auto a = normalized(outline(Part::Fill).get(), winding());
        const auto b = normalized(moved(other.outline(Part::Fill).get(), transform(c, 2)).get(), other.winding());
        const auto first = covered(a.get(), true, error / 4), second = covered(b.get(), true, error / 4);
        const auto shared = covered(combined(a.get(), b.get(), join_intersect).get(), true, error / 4);
        const auto slack = std::max(1e-9, error * 1e-2);
        put(c, 4, Word(shared <= slack ? 1 : shared >= first - slack ? 2 : shared >= second - slack ? 3 : 4));
        return 0;
    }
    case 9: {
        require(Word(c.arg(1)) <= 1);
        auto list = figures();
        move(list, transform(c, 2));
        const auto error = tolerance(c, 3);
        if (Word(c.arg(1)) == 1) list = unbent(std::move(list), error);
        Emitter(c, engine, c.arg(4)).figures(list, winding());
        return 0;
    }
    case 10: {
        const auto error = tolerance(c, 2);
        const auto sink = c.arg(3);
        std::vector<Pair> corners;
        trapezoids(flat(moved(outline(Part::Fill).get(), transform(c, 1)).get(), error), winding(),
                   [&](double t, double b, double lt, double rt, double lb, double rb) {
            const auto at = [](double x, double y) { return Pair{float(x), float(y)}; };
            if (rt > lt) corners.insert(corners.end(), {at(lt, t), at(rt, t), at(rb, b)});
            if (rb > lb) corners.insert(corners.end(), {at(lt, t), at(rb, b), at(lb, b)});
        });
        constexpr std::size_t batch = 3 * 256;
        Scratch memory(engine.vm, batch * sizeof(Pair));
        for (std::size_t i = 0; i < corners.size(); i += batch) {
            const auto part = std::span(corners).subspan(i, std::min(batch, corners.size() - i));
            c.memory.write(memory.at, part.data(), part.size_bytes());
            invoke(c, sink, 3, {memory.at, part.size() / 3});
        }
        return 0;
    }
    case 11: {
        auto& other = engine.get<Geometry>(c.arg(1));
        positive(c, 4);
        const auto a = normalized(outline(Part::Fill).get(), winding());
        const auto b = normalized(moved(other.outline(Part::Fill).get(), transform(c, 3)).get(), other.winding());
        Emitter(c, engine, c.arg(5)).figures(figures_of(combined(a.get(), b.get(), Word(c.arg(2))).get()), false);
        return 0;
    }
    case 12: {
        positive(c, 2);
        const auto path = normalized(moved(outline(Part::Fill).get(), transform(c, 1)).get(), winding());
        Emitter(c, engine, c.arg(3)).figures(figures_of(path.get()), false);
        return 0;
    }
    case 13: case 14: {
        const auto world = transform(c, 1);
        require(usable(world));
        const auto error = positive(c, 2);
        put(c, 3, float(slot == 13 ? area(world, error) : length(world)));
        return 0;
    }
    case 15: {
        const auto wanted = c.fp<float>(1);
        require(std::isfinite(wanted));
        double left = std::max(wanted, 0.f);
        CGPoint at{}, way{1, 0};
        bool found{};
        const auto lines = flat(moved(outline(Part::Stroke).get(), transform(c, 2)).get(), tolerance(c, 3) / 4);
        for (std::size_t l = 0; l < lines.size() && !found; ++l) {
            const auto& points = lines[l].points;
            for (std::size_t i = 1; i < points.size() + lines[l].closed && !found; ++i) {
                const auto a = points[i - 1], b = points[i % points.size()];
                const double n = std::hypot(b.x - a.x, b.y - a.y);
                if (!n) continue;
                const double t = std::min(1., left / n);
                at = CGPointMake(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t);
                way = CGPointMake((b.x - a.x) / n, (b.y - a.y) / n);
                if (!(found = left <= n)) left -= n;
            }
        }
        require(!lines.empty());
        if (c.arg(4)) put(c, 4, pair(at));
        if (c.arg(5)) put(c, 5, pair(way));
        return 0;
    }
    case 16: {
        const auto world = transform(c, 3);
        positive(c, 4);
        Emitter(c, engine, c.arg(5)).figures(figures_of(moved(widened(1, 2).get(), world).get()), true);
        return 0;
    }
    default: return unimplemented;
    }
}

Shape Shape::read(Call& c, Kind kind, unsigned i) {
    Shape s{kind, {}};
    if (kind == Ellipse) {
        const auto [p, x, y] = d2d::read<Oval>(c, i);
        require(finite(p) && finite(Pair{x, y}) && x >= 0 && y >= 0);
        s.rect = {{p.x - x, p.y - y, p.x + x, p.y + y}, x, y};
    } else if (kind == Rounded) s.rect = d2d::read<RoundedRect>(c, i);
    else s.rect = {d2d::read<Bounds>(c, i), 0, 0};
    const auto& [b, x, y] = s.rect;
    require(finite(b) && finite(Pair{x, y}) && x >= 0 && y >= 0);
    return s;
}

std::vector<Figure> Shape::figures() const {
    const auto& b = rect.box;
    if (kind == Rectangle) {
        const auto line = [](float x, float y) { return Segment{Segment::Line, 0, {Pair{x, y}}}; };
        return {{{b.left, b.top}, true, true, {line(b.right, b.top), line(b.right, b.bottom), line(b.left, b.bottom)}, true}};
    }
    // Round shapes join smoothly, also where nothing is left but a line.
    if (!width() || !height()) return {{{b.left, b.top}, true, true, {{Segment::Line, 2, {Pair{b.right, b.bottom}}}}}};
    auto list = figures_of(outline().get());
    for (auto& f : list) for (auto& s : f.segments) s.flags = 2;
    return list;
}

Path Shape::outline() const {
    // A rounded rectangle has no direction.
    const auto left = std::min(rect.box.left, rect.box.right), top = std::min(rect.box.top, rect.box.bottom);
    const auto box = kind == Rectangle ? CGRectMake(rect.box.left, rect.box.top, width(), height())
                                       : CGRectMake(left, top, std::abs(width()), std::abs(height()));
    if (kind == Ellipse) return own(CGPathCreateWithEllipseInRect(box, nullptr));
    if (kind == Rounded && rx() > 0 && ry() > 0) return own(CGPathCreateWithRoundedRect(box, rx(), ry(), nullptr));
    return own(CGPathCreateWithRect(box, nullptr));
}

Word make_geometry(Call& c, Engine& e, Ref<Factory> f, Word slot) {
    const unsigned out = slot == 8 ? 4 : slot == 9 ? 3 : slot == 10 ? 1 : 2;
    put(c, out, Va{});
    const auto source = [&](Va address) {
        auto& g = e.get<Geometry>(address);
        require(g.factory.get() == f.get(), wrong_factory);
        return Ref<Geometry>(&g);
    };
    switch (slot) {
    case 5: case 6: case 7:
        return give(c, out, e.make<ShapeObject>(f, Shape::read(c, slot == 5 ? Shape::Rectangle : slot == 6 ? Shape::Rounded : Shape::Ellipse, 1)));
    case 8: {
        require(Word(c.arg(1)) <= 1);
        std::vector<Ref<Geometry>> parts;
        for (const auto address : list<Va>(c, 2, Word(c.arg(3)))) parts.push_back(source(address));
        auto group = e.make<GroupObject>(f, std::move(parts), Word(c.arg(1)));
        require(group->depth() <= 128, no_memory);
        return give(c, out, std::move(group));
    }
    case 9: return give(c, out, e.make<TransformedObject>(f, source(c.arg(1)), read<Matrix>(c, 2)));
    default: return give(c, out, e.make<PathObject>(f));
    }
}

int Realization::face(const Guid& id) const {
    return id == unknown_id || id == resource_id || id == Guid{0xa16907d7, 0xbc02, 0x4801, {0x99, 0xe8, 0x8c, 0xf7, 0xf4, 0x85, 0xf7, 0x74}} ? 0 : -1;
}

// ---- Strokes

int Style::face(const Guid& id) const {
    return id == unknown_id || id == resource_id || id == guid(0x2cd9069d) ||
           id == Guid{0x10a72a66, 0xe91c, 0x43f4, {0x99, 0x3f, 0xdd, 0xf4, 0xb8, 0x2b, 0x0b, 0x4a}} ? 0 : -1;
}

Va Style::call(Call& c, Table, Word slot) {
    switch (slot) {
    case 4: return props.start;
    case 5: return props.end;
    case 6: return props.dash_cap;
    case 7: c.return_float(props.miter); return 0;
    case 8: return props.join;
    case 9: c.return_float(props.offset); return 0;
    case 10: return props.dash;
    case 11: return dashes.size();
    case 12: {
        // Past the end the list is filled up with zeros.
        const auto count = std::min<std::size_t>(Word(c.arg(2)), 1 << 16);
        for (std::size_t i = 0; i < count; ++i) c.memory.write(c.arg(1) + i * 4, i < dashes.size() ? dashes[i] : 0.f);
        return 0;
    }
    case 13: return props.transform;
    default: return unimplemented;
    }
}

Ref<Style> make_style(Call& c, Engine& e, Ref<Factory> f, bool extended) {
    StyleProperties p;
    require(c.arg(1) != 0, bad_pointer);
    c.memory.read(c.arg(1), &p, extended ? 32 : 28);
    require(p.start <= 3 && p.end <= 3 && p.dash_cap <= 3 && p.join <= 3 && p.dash <= 5 && p.transform <= 2);
    require(std::isfinite(p.miter) && std::isfinite(p.offset));
    p.miter = std::max(p.miter, 1.f);
    static const std::vector<float> kinds[]{{}, {2, 2}, {0, 2}, {2, 2, 0, 2}, {2, 2, 0, 2, 0, 2}};
    const auto count = Word(c.arg(3));
    std::vector<float> dashes;
    if (p.dash == 5) {
        require(count != 0 && c.arg(2));
        dashes = list<float>(c, 2, count);
        bool any{};
        for (const auto d : dashes) { require(std::isfinite(d) && d >= 0); any |= d > 0; }
        require(any);
    } else {
        require(!count || !c.arg(2));
        dashes = kinds[p.dash];
    }
    return e.make<Style>(std::move(f), p, std::move(dashes));
}

namespace {

double turning(CGPathRef path) {
    double sum{};
    for (const auto& line : flat(path, .1))
        for (std::size_t i = 0; i < line.points.size(); ++i) {
            const auto a = line.points[i], b = line.points[(i + 1) % line.points.size()];
            sum += a.x * b.y - a.y * b.x;
        }
    return sum;
}

Path plain_stroke(CGPathRef path, double width, CGLineCap cap, const Style* style) {
    const auto join = !style ? kCGLineJoinMiter : style->props.join == 1 ? kCGLineJoinBevel : style->props.join == 2 ? kCGLineJoinRound : kCGLineJoinMiter;
    return own(CGPathCreateCopyByStrokingPath(path, nullptr, width, cap, join, style ? style->props.miter : 10));
}

// Caps and corners are turned the same way as the outlines of the system's
// strokes, so that all add up where they touch.
bool reversed() {
    static const bool value = [] {
        auto* p = CGPathCreateMutable();
        const auto held = own(p);
        CGPathMoveToPoint(p, nullptr, 0, 0);
        CGPathAddLineToPoint(p, nullptr, 10, 0);
        return turning(plain_stroke(p, 2, kCGLineCapButt, nullptr).get()) < 0;
    }();
    return value;
}

void add_polygon(CGMutablePathRef out, std::vector<CGPoint> points) {
    double turn{};
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto a = points[i], b = points[(i + 1) % points.size()];
        turn += a.x * b.y - a.y * b.x;
    }
    if ((turn < 0) != reversed()) std::ranges::reverse(points);
    CGPathAddLines(out, nullptr, points.data(), points.size());
    CGPathCloseSubpath(out);
}
void add_disc(CGMutablePathRef out, CGPoint at, double half) {
    CGPathMoveToPoint(out, nullptr, at.x + half, at.y);
    CGPathAddArc(out, nullptr, at.x, at.y, half, 0, reversed() ? -2 * pi : 2 * pi, reversed());
    CGPathCloseSubpath(out);
}

// A curve that runs back over itself along a line has two sides that cancel
// each other out in the system's stroke, so its runs are added on their own.
void add_retraced(CGMutablePathRef out, const Figure& f, double half) {
    auto a = cg(f.start);
    for (const auto& s : f.segments) {
        const auto from = std::exchange(a, cg(s.end()));
        if (s.type == Segment::Line || s.flags & 1) continue;
        const CGPoint p[]{from, cg(s.points[0]), cg(s.points[1]), cg(s.points[2])};
        double far{};
        CGPoint way{};
        for (const auto q : p)
            if (const double n = std::hypot(q.x - from.x, q.y - from.y); n > far) { far = n; way = CGPointMake((q.x - from.x) / n, (q.y - from.y) / n); }
        double at[4];
        bool line = far > 0;
        for (int i = 0; i < 4; ++i) {
            const double x = p[i].x - from.x, y = p[i].y - from.y;
            at[i] = x * way.x + y * way.y;
            line &= std::abs(x * way.y - y * way.x) <= far * 1e-5;
        }
        if (!line) continue;
        // Where the derivative is zero.
        const double u = at[1] - at[0], v = at[2] - at[1], w = at[3] - at[2], k = u - 2 * v + w, h = v - u, d = h * h - k * u;
        std::vector<double> turns;
        const auto add = [&](double t) { if (t > 0 && t < 1) turns.push_back(t); };
        if (std::abs(k) < far * 1e-9) { if (h) add(-u / (2 * h)); }
        else if (d > 0) { add((-h - std::sqrt(d)) / k); add((-h + std::sqrt(d)) / k); }
        if (turns.empty()) continue;
        std::ranges::sort(turns);
        turns.push_back(1);
        double last{};
        for (const double t : turns) {
            const double r = 1 - t, next = 3 * r * r * t * at[1] + 3 * r * t * t * at[2] + t * t * t * at[3];
            const auto corner = [&](double along, double side) {
                return CGPointMake(from.x + way.x * along - way.y * side, from.y + way.y * along + way.x * side);
            };
            if (next != last) add_polygon(out, {corner(last, half), corner(next, half), corner(next, -half), corner(last, -half)});
            last = next;
        }
    }
}

// What the system's strokes lack: corners cut off at the miter limit instead
// of beveled, single round corners, and figures of a single point.
void add_joins(CGMutablePathRef out, const Figure& f, double half, Word join, double limit) {
    struct Way { CGPoint from, to, first, last; Word flags; }; // directions at both ends
    std::vector<Way> ways;
    bool any{}, round{};
    auto at = cg(f.start);
    const auto add = [&](CGPoint b, CGPoint c, CGPoint d, Word flags) {
        const auto way = [](CGPoint p, std::initializer_list<CGPoint> to) {
            for (const auto q : to) if (const double n = std::hypot(q.x - p.x, q.y - p.y)) return CGPointMake((q.x - p.x) / n, (q.y - p.y) / n);
            return CGPointZero;
        };
        const auto first = way(at, {b, c, d}), back = way(d, {c, b, at});
        if (first.x || first.y) ways.push_back({at, d, first, {-back.x, -back.y}, flags});
        any = true;
        round |= (flags & 2) != 0;
        at = d;
    };
    for (const auto& s : f.segments) {
        if (s.type == Segment::Line) add(cg(s.points[0]), cg(s.points[0]), cg(s.points[0]), s.flags);
        else add(cg(s.points[0]), cg(s.points[1]), cg(s.points[2]), s.flags);
    }
    if (f.closed && any) add(cg(f.start), cg(f.start), cg(f.start), f.segments.back().flags);
    if (ways.empty()) {
        if (!f.closed || !any) return;
        if (round || join == 2) add_disc(out, at, half);
        else add_polygon(out, {{at.x - half, at.y - half}, {at.x + half, at.y - half}, {at.x + half, at.y + half}, {at.x - half, at.y + half}});
        return;
    }
    if (join == 2) return;
    for (std::size_t i = f.closed ? 0 : 1; i < ways.size(); ++i) {
        const auto &a = ways[i ? i - 1 : ways.size() - 1], &b = ways[i];
        if ((a.flags | b.flags) & 1) continue;
        const auto p = b.from, u = a.last, v = b.first;
        const double cross = u.x * v.y - u.y * v.x, dot = u.x * v.x + u.y * v.y;
        if (dot > 0 && std::abs(cross) < 1e-3) continue;
        if (b.flags & 2) { add_disc(out, p, half); continue; }
        const double sharp = std::sqrt(std::max(0., (1 - dot) / 2)), open = std::sqrt(std::max(0., (1 + dot) / 2)); // of half the turn
        if (join != 0 || open * limit >= 1) continue;
        // Both edges run on to a line across the corner at the limit.
        const double side = cross > 0 ? -1 : 1;
        const auto m = CGPointMake(-side * u.y * half + p.x, side * u.x * half + p.y), n = CGPointMake(-side * v.y * half + p.x, side * v.x * half + p.y);
        const double run = (limit - open) * half / sharp;
        add_polygon(out, {p, m, {m.x + u.x * run, m.y + u.y * run}, {n.x - v.x * run, n.y - v.y * run}, n});
    }
}

// An empty rectangle still has four corners.
bool add_box(CGMutablePathRef out, const Figure& f, double half) {
    const auto a = cg(f.start), b = cg(f.segments[0].points[0]), c = cg(f.segments[1].points[0]), d = cg(f.segments[2].points[0]);
    const double w = std::hypot(b.x - a.x, b.y - a.y), h = std::hypot(d.x - a.x, d.y - a.y);
    if (w && h) return false;
    auto u = CGPointMake(half, 0), v = CGPointMake(0, half);
    if (w) u = CGPointMake((b.x - a.x) / w * half, (b.y - a.y) / w * half), v = CGPointMake(-u.y, u.x);
    if (h) v = CGPointMake((d.x - a.x) / h * half, (d.y - a.y) / h * half), u = CGPointMake(v.y, -v.x);
    add_polygon(out, {{a.x - u.x - v.x, a.y - u.y - v.y}, {b.x + u.x - v.x, b.y + u.y - v.y}, {c.x + u.x + v.x, c.y + u.y + v.y}, {d.x - u.x + v.x, d.y - u.y + v.y}});
    return true;
}

// A cap beyond `at`.
void add_cap(CGMutablePathRef out, Word kind, CGPoint at, CGPoint way, double half) {
    if (kind == flat_cap) return;
    auto* cap = CGPathCreateMutable();
    const auto held = own(cap);
    // In a frame where the line comes from the left.
    CGPathMoveToPoint(cap, nullptr, 0, -1);
    if (kind == square_cap) { CGPathAddLineToPoint(cap, nullptr, 1, -1); CGPathAddLineToPoint(cap, nullptr, 1, 1); }
    else if (kind == triangle_cap) CGPathAddLineToPoint(cap, nullptr, 1, 0);
    else CGPathAddArc(cap, nullptr, 0, 0, 1, -pi / 2, pi / 2, false);
    CGPathAddLineToPoint(cap, nullptr, 0, 1);
    CGPathCloseSubpath(cap);
    const double side = reversed() ? -1 : 1;
    const auto frame = CGAffineTransformMake(way.x * half, way.y * half, -way.y * half * side, way.x * half * side, at.x, at.y);
    CGPathAddPath(out, &frame, cap);
}

} // namespace

Path stroke(std::span<const Figure> figures, double width, const Style* style) {
    constexpr CGLineCap system[]{kCGLineCapButt, kCGLineCapSquare, kCGLineCapRound};
    const StyleProperties plain;
    const auto& p = style ? style->props : plain;
    std::vector<CGFloat> lengths;
    double total{};
    if (style) for (const auto d : style->dashes) { lengths.push_back(d * width); total += d * width; }
    if (total <= 0) lengths.clear();
    if (lengths.size() & 1) lengths.insert(lengths.end(), lengths.begin(), lengths.end());

    auto* out = CGPathCreateMutable();
    auto held = own(out);
    for (const auto& figure : figures) {
        if (figure.box && lengths.empty() && p.join != 2 && add_box(out, figure, width / 2)) continue;
        auto line = path_of({&figure, 1}, Part::Stroke);
        if (lengths.empty()) {
            add_joins(out, figure, width / 2, p.join, p.miter);
            add_retraced(out, figure, width / 2);
        }
        if (lengths.empty() && p.start == p.end && p.start != triangle_cap) {
            CGPathAddPath(out, nullptr, plain_stroke(line.get(), width, system[p.start], style).get());
            continue;
        }
        // The ends differ, or dashes have caps of their own.
        if (!lengths.empty()) {
            // A dash of no length still has caps; keep a trace of it.
            auto pattern = lengths;
            for (std::size_t i = 0; i < pattern.size(); i += 2)
                if (!pattern[i]) { pattern[i] = width * 1e-3; pattern[i + 1] = std::max(0., pattern[i + 1] - width * 1e-3); }
            line = own(CGPathCreateCopyByDashingPath(line.get(), nullptr, p.offset * width, pattern.data(), pattern.size()));
            for (const auto& dash : figures_of(line.get())) add_joins(out, dash, width / 2, p.join, p.miter);
        }
        CGPathAddPath(out, nullptr, plain_stroke(line.get(), width, kCGLineCapButt, style).get());
        const auto pieces = flat(line.get(), std::max(width, 1.) * 1e-2);
        for (std::size_t i = 0; i < pieces.size(); ++i) {
            const auto& points = pieces[i].points;
            if (pieces[i].closed || points.size() < 2) continue;
            const auto end = [&](CGPoint at, CGPoint before, Word kind) {
                const double n = std::hypot(at.x - before.x, at.y - before.y);
                if (n) add_cap(out, kind, at, CGPointMake((at.x - before.x) / n, (at.y - before.y) / n), width / 2);
            };
            const bool first = !figure.closed && i == 0 && points[0].x == figure.start.x && points[0].y == figure.start.y;
            const auto last = figure.segments.back().end();
            const auto z = points.back();
            const bool final = !figure.closed && i + 1 == pieces.size() && std::hypot(z.x - last.x, z.y - last.y) < width * 1e-3;
            end(points[0], points[1], first ? p.start : p.dash_cap);
            end(z, points[points.size() - 2], final ? p.end : p.dash_cap);
        }
    }
    return held;
}

// ---- Meshes

namespace {
struct Triangles final : Object {
    Ref<Mesh> mesh;
    Triangles(Engine& e, Ref<Mesh> m) : Object(e, {TrianglesTable}), mesh(std::move(m)) {}
    int face(const Guid& id) const override { return id == unknown_id || id == guid(0x2cd906c1) ? 0 : -1; }
    Va call(Call& c, Table, Word slot) override {
        if (slot == 3) {
            if (mesh->state != Mesh::Open) return 0;
            const auto more = list<Pair>(c, 1, std::size_t(Word(c.arg(2))) * 3);
            mesh->corners.insert(mesh->corners.end(), more.begin(), more.end());
            return 0;
        }
        require(mesh->state == Mesh::Open, wrong_state);
        mesh->state = Mesh::Closed;
        return 0;
    }
};
}

int Mesh::face(const Guid& id) const { return id == unknown_id || id == resource_id || id == guid(0x2cd906c2) ? 0 : -1; }
Va Mesh::call(Call& c, Table, Word slot) {
    if (slot != 4) return unimplemented;
    put(c, 1, Va{});
    require(state == New, wrong_state);
    auto sink = engine.make<Triangles>(Ref<Mesh>(this));
    state = Open;
    return give(c, 1, std::move(sink));
}

} // namespace transmute::win64::d2d
