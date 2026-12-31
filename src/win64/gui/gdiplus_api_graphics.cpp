#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_engine.hpp"

#include <algorithm>

// Graphics: their state, clips and containers, and calls that draw.
namespace transmute::win64::gdip {

namespace {

std::shared_ptr<Graphics> graphics(const Args& a, unsigned i = 0) { return a.object<Graphics>(i); }
// For calls that a graphics refuses while its DC is given away.
std::shared_ptr<Graphics> idle(const Args& a, unsigned i = 0) {
    auto g = graphics(a, i);
    require(!g->busy, ObjectBusy);
    return g;
}

// ------------------------------------------------------ making and deleting

Va adopt(Args& a, unsigned out, Va dc, Va window, bool owned) {
    auto g = std::make_shared<Graphics>();
    g->dc = dc;
    g->window = window;
    g->owned_dc = owned;
    g->dpi_x = double(a.e.gdi(a.c, "GetDeviceCaps", {dc, 88}));
    g->dpi_y = double(a.e.gdi(a.c, "GetDeviceCaps", {dc, 90}));
    if (g->dpi_x <= 0) g->dpi_x = 96;
    if (g->dpi_y <= 0) g->dpi_y = 96;
    attach(a.e.gui, *g);
    return a.put_new(out, g);
}

template<unsigned out> Va from_hdc(Args& a) {
    a.need({out});
    require(a.at(0) != 0, OutOfMemory);
    return adopt(a, out, a.at(0), 0, false);
}

Va from_hwnd(Args& a) {
    a.need({1});
    const auto dc = a.e.gdi(a.c, "GetDC", {a.at(0)});
    require(dc != 0, OutOfMemory);
    return adopt(a, 1, dc, a.at(0), true);
}

Va delete_graphics(Args& a) {
    const auto g = idle(a);
    if (g->owned_dc) a.e.gdi(a.c, "ReleaseDC", {g->window, g->dc});
    if (g->lent_dc) {
        a.e.gdi(a.c, "SelectObject", {g->lent_dc, g->lent_old});
        a.e.gdi(a.c, "DeleteObject", {g->lent_bitmap});
        a.e.gdi(a.c, "DeleteDC", {g->lent_dc});
    }
    a.e.objects.erase(a.at(0));
    return Ok;
}

Va from_image(Args& a) {
    a.need({1});
    const auto image = a.object<Image>(0);
    require(image->format != format_16gray && image->format != format_32cmyk && image->format != format_16argb1555, OutOfMemory);
    auto g = std::make_shared<Graphics>();
    g->image = image;
    g->dpi_x = image->dpi_x;
    g->dpi_y = image->dpi_y;
    return a.put_new(1, g);
}

// The DC of a bitmap's graphics starts out in one colour. GDI does not know
// alpha, so what has another colour afterwards was drawn, and becomes opaque.
constexpr Word untouched = 0x000d0b0c;

Va get_dc(Args& a) {
    const auto g = idle(a);
    a.need({1});
    if (g->image) {
        const std::size_t count = std::size_t(g->image->width) * std::size_t(g->image->height);
        if (!g->lent_dc) {
            const Scratch scratch(a.e.vm, 48);
            a.m.write(scratch.at, DibHeader{40, g->image->width, -g->image->height, 1, 32, 0, 0, 0, 0, 0, 0});
            const auto dc = a.e.gdi(a.c, "CreateCompatibleDC", {0});
            const auto section = dc ? a.e.gdi(a.c, "CreateDIBSection", {dc, scratch.at, 0, scratch.at + 40, 0, 0}) : 0;
            if (!section) {
                if (dc) a.e.gdi(a.c, "DeleteDC", {dc});
                return OutOfMemory;
            }
            g->lent_dc = dc;
            g->lent_bitmap = section;
            g->lent_bits = a.m.read<Va>(scratch.at + 40);
            g->lent_old = a.e.gdi(a.c, "SelectObject", {dc, section});
        } else a.e.gdi(a.c, "GdiFlush", {});
        const std::vector<Word> blank(count, untouched);
        a.m.write(g->lent_bits, blank.data(), count * 4);
    }
    g->busy = true;
    return a.put<Va>(1, g->image ? g->lent_dc : g->dc);
}

Va release_dc(Args& a) {
    const auto g = graphics(a);
    require(g->busy && a.at(1) == (g->image ? g->lent_dc : g->dc));
    if (g->image) {
        a.e.gdi(a.c, "GdiFlush", {});
        auto& image = *g->image;
        std::vector<Word> drawn(std::size_t(image.width));
        for (int y = 0; y < image.height; ++y) {
            a.m.read(g->lent_bits + Va(y) * drawn.size() * 4, drawn.data(), drawn.size() * 4);
            const auto same = [](Word v) { return (v & 0xffffff) == untouched; };
            for (std::size_t x = 0; x < drawn.size();) {
                if (same(drawn[x])) { ++x; continue; }
                const auto first = x;
                for (; x < drawn.size() && !same(drawn[x]); ++x) drawn[x] |= 0xff000000u;
                image.write(int(first), y, {drawn.data() + first, x - first});
            }
        }
    }
    g->busy = false;
    return Ok;
}

// ------------------------------------------------------------------- state

using State = Graphics::State;
template<int State::* member, int low, int high> Va set_state(Args& a) {
    const auto g = idle(a);
    const int v = a.i32(1);
    require(v >= low && v <= high);
    g->now.*member = v;
    return Ok;
}
template<int State::* member> Va get_state(Args& a) {
    const auto g = idle(a);
    return a.put<int>(1, g->now.*member);
}

Va set_interpolation(Args& a) {
    const auto g = idle(a);
    const int mode = a.i32(1);
    require(mode >= 0 && mode <= 7);
    g->now.interpolation = mode < 2 ? 3 : mode == 2 ? 7 : mode;
    return Ok;
}

Va set_page_unit(Args& a) {
    const auto g = idle(a);
    require(a.word(1) >= 1 && a.word(1) <= 6);
    g->now.page_unit = a.word(1);
    return Ok;
}

Va set_page_scale(Args& a) {
    const auto g = idle(a);
    require(a.real(1) > 0 && a.real(1) <= 1e9f);
    g->now.page_scale = a.real(1);
    return Ok;
}

template<bool container> Va save(Args& a) {
    const auto g = idle(a);
    a.need({1});
    const auto id = a.e.next_state++;
    g->saved.push_back({id, g->now, container});
    if (container) {
        State fresh;
        fresh.container = g->device();
        fresh.outer = g->now.clip;
        if (g->now.outer) fresh.outer->combine(*g->now.outer, 1);
        g->now = fresh;
    }
    return a.put(1, id);
}

template<bool container> Va restore(Args& a) {
    const auto g = idle(a);
    const auto it = std::ranges::find_if(g->saved, [&](const auto& s) { return s.id == a.word(1) && s.container == container; });
    if (it == g->saved.end()) return Ok;
    g->now = std::move(it->state);
    g->saved.erase(it, g->saved.end());
    return Ok;
}

template<bool whole> Va begin_container(Args& a) {
    const auto g = idle(a);
    a.need({1, 2, 4});
    const auto unit = a.word(3);
    require(unit >= 2 && unit <= 6);
    const auto to = a.rect_at(1, whole), from = a.rect_at(2, whole);
    require(from.w != 0 && from.h != 0);
    const double ux = g->unit(unit), uy = g->unit(unit, true);
    const double sx = to.w / (from.w * ux), sy = to.h / (from.h * uy);
    const Transform m{sx, 0, 0, sy, to.x - from.x * ux * sx, to.y - from.y * uy * sy};
    const auto id = a.e.next_state++;
    g->saved.push_back({id, g->now, true});
    State fresh;
    fresh.container = CGAffineTransformConcat(m, g->device());
    fresh.outer = g->now.clip;
    if (g->now.outer) fresh.outer->combine(*g->now.outer, 1);
    g->now = fresh;
    return a.put(4, id);
}

template<bool whole> Va transform_points(Args& a) {
    const auto g = idle(a);
    const int to = a.i32(1), from = a.i32(2), count = a.i32(4);
    a.need({3});
    require(count > 0 && to >= 0 && to <= 2 && from >= 0 && from <= 2);
    const auto up = [&](int space) { return space == 0 ? g->device() : space == 1 ? g->page() : CGAffineTransformIdentity; };
    const auto back = up(to);
    require(std::abs(determinant(back)) > 1e-12);
    const auto m = CGAffineTransformConcat(up(from), CGAffineTransformInvert(back));
    auto list = a.points(3, count, whole);
    for (auto& p : list) { const auto q = apply(p, m); p = {float(q.x), float(q.y)}; }
    a.put_points(a.at(3), list, whole);
    return Ok;
}

// ------------------------------------------------------------------- clips

Transform inverse(const Graphics& g) {
    const auto m = g.device();
    return std::abs(determinant(m)) > 1e-12 ? CGAffineTransformInvert(m) : CGAffineTransformIdentity;
}

Va combine_clip(Graphics& g, Region region, int mode) {
    g.now.clip.combine(region, mode);
    return Ok;
}

template<bool whole> Va clip_rect(Args& a) {
    const auto g = idle(a);
    Region region(a.rect(1, whole));
    region.transform(g->device());
    return combine_clip(*g, std::move(region), a.i32(5));
}

Region from_scans(const regions::Region& scans) {
    if (scans.empty()) return Region::nothing();
    if (scans.size() == 1) {
        const auto r = scans[0];
        return Region(RectF{float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top)});
    }
    Path path;
    path.fill = 1;
    for (const auto r : scans) path.rectangle({float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top)});
    return Region(path);
}

Va clip_hrgn(Args& a) {
    const auto g = idle(a);
    require(a.at(1) != 0);
    const auto size = a.e.gdi(a.c, "GetRegionData", {a.at(1), 0, 0});
    require(size >= 32);
    const Scratch data(a.e.vm, size);
    require(a.e.gdi(a.c, "GetRegionData", {a.at(1), size, data.at}) == size);
    auto scans = a.list<Rect>(data.at + 32, a.m.read<Word>(data.at + 8));
    for (auto& r : scans) { r.left -= g->base.x; r.right -= g->base.x; r.top -= g->base.y; r.bottom -= g->base.y; }
    return combine_clip(*g, from_scans(scans), a.i32(2));
}

RectF world_box(const Graphics& g, Rect r) {
    const auto box = CGRectApplyAffineTransform(CGRectMake(r.left, r.top, r.right - r.left, r.bottom - r.top), inverse(g));
    return {float(box.origin.x), float(box.origin.y), float(box.size.width), float(box.size.height)};
}

template<bool whole> Va clip_bounds(Args& a) {
    const auto g = idle(a);
    const auto& root = *g->now.clip.root;
    if (root.kind == Region::Rectangle) {
        const auto r = root.rect;
        const auto box = CGRectApplyAffineTransform(CGRectMake(r.x, r.y, r.w, r.h), inverse(*g));
        return a.put_rect(1, {float(box.origin.x), float(box.origin.y), float(box.size.width), float(box.size.height)}, whole);
    }
    return a.put_rect(1, world_box(*g, regions::bounds(g->now.clip.scans())), whole);
}

template<bool whole> Va visible_bounds(Args& a) {
    const auto g = idle(a);
    return a.put_rect(1, world_box(*g, regions::bounds(visible(a.e.gui, *g))), whole);
}

template<bool whole> Va visible_point(Args& a) {
    const auto g = idle(a);
    a.need({3});
    const auto p = apply(a.point(1, whole), g->device());
    const int x = int(std::floor(p.x + .5)), y = int(std::floor(p.y + .5));
    return a.put_flag(3, std::ranges::any_of(visible(a.e.gui, *g), [&](Rect r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }));
}

template<bool whole> Va visible_rect(Args& a) {
    const auto g = idle(a);
    a.need({5});
    const auto part = Region(a.rect(1, whole)).scans(g->device());
    const auto seen = visible(a.e.gui, *g);
    return a.put_flag(5, std::ranges::any_of(part, [&](Rect p) {
        return std::ranges::any_of(seen, [&](Rect r) { return !regions::intersection(p, r).empty(); });
    }));
}

template<bool whole> Va translate_clip(Args& a) {
    const auto g = idle(a);
    const auto m = g->device();
    const auto p = a.point(1, whole);
    g->now.clip.transform(CGAffineTransformMakeTranslation(p.x * m.a + p.y * m.c, p.x * m.b + p.y * m.d));
    return Ok;
}

// ------------------------------------------------------- lines and surfaces

using Build = void (*)(Args&, Path&);

template<Build build> Va outline_of(Args& a) {
    const auto g = idle(a);
    const auto pen = a.object<Pen>(1);
    Path path;
    build(a, path);
    draw(a.e.gui, *g, *pen, path);
    return Ok;
}
template<Build build> Va inside_of(Args& a) {
    const auto g = idle(a);
    const auto brush = a.object<Brush>(1);
    Path path;
    build(a, path);
    fill(a.e.gui, *g, *brush, path);
    return Ok;
}

template<bool w> void line(Args& a, Path& p) { p.start(a.point(2, w)); p.line(a.point(4, w)); }
template<bool w> void lines(Args& a, Path& p) {
    require(a.i32(3) >= 2);
    const auto list = a.points(2, a.i32(3), w);
    p.start(list[0]);
    for (std::size_t i = 1; i < list.size(); ++i) p.line(list[i]);
}
template<bool w> void arc(Args& a, Path& p) {
    const auto r = a.rect(2, w);
    require(r.w > 0 && r.h > 0);
    p.arc(r, a.real(6), a.real(7));
}
template<bool w> void bezier(Args& a, Path& p) { p.start(a.point(2, w)); p.bezier(a.point(4, w), a.point(6, w), a.point(8, w)); }
template<bool w> void beziers(Args& a, Path& p) {
    const int count = a.i32(3);
    require(count > 0 && count % 3 == 1);
    if (count == 1) return;
    const auto list = a.points(2, count, w);
    p.start(list[0]);
    for (std::size_t i = 1; i + 2 < list.size(); i += 3) p.bezier(list[i], list[i + 1], list[i + 2]);
}
template<bool w> void rectangle(Args& a, Path& p) { p.rectangle(a.rect(2, w)); }
template<bool w> void rectangles(Args& a, Path& p) {
    require(a.i32(3) > 0);
    for (const auto r : a.rects(2, a.i32(3), w)) p.rectangle(r);
}
template<bool w> void filled_rectangle(Args& a, Path& p) {
    const auto r = a.rect(2, w);
    if (r.w > 0 && r.h > 0) p.rectangle(r);
}
template<bool w> void filled_rectangles(Args& a, Path& p) {
    require(a.i32(3) > 0);
    p.fill = 1; // each on its own, where they overlap too
    for (const auto r : a.rects(2, a.i32(3), w)) if (r.w > 0 && r.h > 0) p.rectangle(r);
}
template<bool w> void ellipse(Args& a, Path& p) { p.ellipse(a.rect(2, w)); }
template<bool w> void pie(Args& a, Path& p) {
    const auto r = a.rect(2, w);
    require(r.w > 0 && r.h > 0);
    p.pie(r, a.real(6), a.real(7));
}
template<bool w> void polygon(Args& a, Path& p) {
    require(a.i32(3) >= 2);
    p.polygon(a.points(2, a.i32(3), w));
}
template<bool w, bool mode> void filled_polygon(Args& a, Path& p) {
    require(a.i32(3) > 0);
    p.fill = mode ? a.i32(4) : 0;
    const auto list = a.points(2, a.i32(3), w);
    if (list.size() > 2) p.polygon(list);
}
void given(Args& a, Path& p) { p = *a.object<Path>(2); }
// A negative count of whole points fails where GDI+ would convert them.
void counted(int count, int least, bool whole) {
    if (whole) require(count >= 0, OutOfMemory);
    require(count >= least);
}
template<bool w, bool tension> void curve(Args& a, Path& p) {
    counted(a.i32(3), 2, w);
    const auto list = a.points(2, a.i32(3), w);
    p.curve(list, tension ? a.real(4) : .5f, 0, list.size() - 1);
}
template<bool w> void part_curve(Args& a, Path& p) {
    const int count = a.i32(3), first = a.i32(4), segments = a.i32(5);
    counted(count, 2, w);
    require( first >= 0 && segments >= 1 && first < count && segments < count - first);
    p.curve(a.points(2, count, w), a.real(6), std::size_t(first), std::size_t(segments));
}
template<bool w, bool tension> void closed_curve(Args& a, Path& p) {
    counted(a.i32(3), 3, w);
    p.closed_curve(a.points(2, a.i32(3), w), tension ? a.real(4) : .5f);
}
template<bool w, bool tension> void filled_closed_curve(Args& a, Path& p) {
    counted(a.i32(3), 1, w);
    const auto list = a.points(2, a.i32(3), w);
    p.fill = tension ? a.i32(5) : 0;
    if (list.size() > 2) p.closed_curve(list, tension ? a.real(4) : .5f);
}

// ------------------------------------------------------------------ images

RectF source_pixels(const Image& image, RectF r, Word unit) {
    if (unit == 2) return r;
    require(unit >= 3 && unit <= 6);
    Graphics g;
    g.dpi_x = image.dpi_x;
    g.dpi_y = image.dpi_y;
    const float x = float(g.unit(unit)), y = float(g.unit(unit, true));
    return {r.x * x, r.y * y, r.w * x, r.h * y};
}

// Takes `source` to the parallelogram with these corners.
Transform placing(RectF source, PointF origin, PointF right, PointF below) {
    Transform m{(double(right.x) - origin.x) / source.w, (double(right.y) - origin.y) / source.w,
                (double(below.x) - origin.x) / source.h, (double(below.y) - origin.y) / source.h, 0, 0};
    m.tx = origin.x - source.x * m.a - source.y * m.c;
    m.ty = origin.y - source.x * m.b - source.y * m.d;
    return m;
}
Transform placing(RectF source, RectF to) {
    return placing(source, {to.x, to.y}, {to.x + to.w, to.y}, {to.x, to.y + to.h});
}

Va show(Args& a, RectF source, const std::function<Transform()>& place, unsigned attributes = 0) {
    const auto g = idle(a);
    const auto image = a.object<Image>(1);
    require(!image->lock.active, WrongState);
    const auto adjust = attributes ? a.maybe<Attributes>(attributes) : nullptr;
    if (attributes && a.at(attributes + 1)) {
        const std::array<Va, 1> data{a.at(attributes + 2)};
        if (Word(a.c.callback(a.at(attributes + 1), data))) return Aborted;
    }
    if (!source.w || !source.h) return Ok;
    draw(a.e.gui, *g, *image, place(), source, adjust.get());
    return Ok;
}

RectF all_of(const Args& a) {
    const auto image = a.object<Image>(1);
    return {0, 0, float(image->width), float(image->height)};
}

// Without a size an image keeps its physical one.
RectF natural(const Args& a, PointF at, RectF source) {
    const auto g = graphics(a);
    const auto image = a.object<Image>(1);
    return {at.x, at.y, float(source.w * g->dpi_x / image->dpi_x / g->per_page_unit()),
            float(source.h * g->dpi_y / image->dpi_y / g->per_page_unit(true))};
}

template<bool w> Va image_at(Args& a) {
    const auto source = all_of(a);
    return show(a, source, [&] { return placing(source, natural(a, a.point(2, w), source)); });
}
template<bool w> Va image_in(Args& a) {
    const auto source = all_of(a);
    const auto to = a.rect(2, w);
    if (!to.w || !to.h) { idle(a); return Ok; }
    return show(a, source, [&] { return placing(source, to); });
}
template<bool w> Va image_points(Args& a) {
    const auto source = all_of(a);
    const int count = a.i32(3);
    a.need({2});
    require(count == 3 || count == 4);
    require(count == 3, NotImplemented);
    const auto p = a.points(2, 3, w);
    return show(a, source, [&] { return placing(source, p[0], p[1], p[2]); });
}
template<bool w> Va image_part_at(Args& a) {
    const auto source = source_pixels(*a.object<Image>(1), a.rect(4, w), a.word(8));
    return show(a, source, [&] { return placing(source, natural(a, a.point(2, w), source)); });
}
template<bool w> Va image_part_in(Args& a) {
    const auto source = source_pixels(*a.object<Image>(1), a.rect(6, w), a.word(10));
    const auto to = a.rect(2, w);
    if (!to.w || !to.h) { idle(a); return Ok; }
    return show(a, source, [&] { return placing(source, to); }, 11);
}
template<bool w> Va image_part_points(Args& a) {
    const auto image = a.object<Image>(1);
    const int count = a.i32(3);
    a.need({2});
    require(count == 3 || count == 4);
    require(count == 3, NotImplemented);
    const auto p = a.points(2, 3, w);
    const auto source = source_pixels(*image, a.rect(4, w), a.word(8));
    return show(a, source, [&] { return placing(source, p[0], p[1], p[2]); }, 9);
}
Va image_fx(Args& a) {
    auto image = a.object<Image>(1);
    if (const auto effect = a.maybe<Effect>(4)) {
        image = image->copy({0, 0, image->width, image->height}, format_32argb);
        apply(*effect, *image, {0, 0, image->width, image->height});
    }
    const auto adjust = a.maybe<Attributes>(5);
    auto source = a.at(2) ? source_pixels(*image, a.m.read<RectF>(a.at(2)), a.word(6)) : all_of(a);
    const auto m = or_identity(a.maybe<MatrixObject>(3));
    const auto g = idle(a);
    if (source.w && source.h)
        draw(a.e.gui, *g, *image, CGAffineTransformConcat(CGAffineTransformMakeTranslation(-source.x, -source.y), m), source, adjust.get());
    return Ok;
}

Va cache_bitmap(Args& a) {
    a.need({2});
    const auto image = a.object<Image>(0);
    graphics(a, 1);
    auto cached = std::make_shared<CachedBitmap>();
    cached->image = image->copy({0, 0, image->width, image->height}, format_32pargb);
    return a.put_new(2, cached);
}
Va draw_cached(Args& a) {
    const auto g = idle(a);
    const auto cached = a.object<CachedBitmap>(1);
    const auto at = apply(a.point(2, true), g->device());
    const RectF all{0, 0, float(cached->image->width), float(cached->image->height)};
    const auto place = CGAffineTransformMakeTranslation(std::floor(at.x + .5), std::floor(at.y + .5));
    draw(a.e.gui, *g, *cached->image, CGAffineTransformConcat(place, inverse(*g)), all, nullptr);
    return Ok;
}

Va nearest_color(Args& a) {
    const auto g = idle(a);
    a.need({1});
    const Word color = a.m.read<Word>(a.at(1));
    Word mask = 0;
    if (g->image) {
        if (g->image->format == format_16rgb565) mask = 0xf8fcf8;
        if (g->image->format == format_16rgb555) mask = 0xf8f8f8;
    } else if (a.e.gdi(a.c, "GetDeviceCaps", {g->dc, 12}) == 16) mask = 0xf8fcf8;
    return mask ? a.put<Word>(1, 0xff000000u | (color & mask)) : Va(Ok);
}

constexpr Entry entries[]{
    {"GdipCreateFromHDC", from_hdc<1>}, {"GdipCreateFromHDC2", from_hdc<2>},
    {"GdipCreateFromHWND", from_hwnd}, {"GdipCreateFromHWNDICM", from_hwnd},
    {"GdipDeleteGraphics", delete_graphics}, {"GdipGetImageGraphicsContext", from_image},
    {"GdipGetDC", get_dc}, {"GdipReleaseDC", release_dc},
    {"GdipFlush", [](Args& a) -> Va { idle(a); return Ok; }},
    {"GdipGraphicsSetAbort", [](Args& a) -> Va { graphics(a); return Ok; }},

    {"GdipSetSmoothingMode", set_state<&State::smoothing, 0, 5>}, {"GdipGetSmoothingMode", get_state<&State::smoothing>},
    {"GdipSetInterpolationMode", set_interpolation}, {"GdipGetInterpolationMode", get_state<&State::interpolation>},
    {"GdipSetCompositingMode", set_state<&State::compositing, 0, 1>}, {"GdipGetCompositingMode", get_state<&State::compositing>},
    {"GdipSetCompositingQuality", set_state<&State::quality, 0, 4>}, {"GdipGetCompositingQuality", get_state<&State::quality>},
    {"GdipSetTextRenderingHint", set_state<&State::text_hint, 0, 5>}, {"GdipGetTextRenderingHint", get_state<&State::text_hint>},
    {"GdipSetPixelOffsetMode", set_state<&State::pixel_offset, 0, 4>}, {"GdipGetPixelOffsetMode", get_state<&State::pixel_offset>},
    {"GdipSetTextContrast", set_state<&State::contrast, 0, 12>}, {"GdipGetTextContrast", get_state<&State::contrast>},
    {"GdipSetRenderingOrigin", [](Args& a) -> Va { idle(a)->now.origin = {a.i32(1), a.i32(2)}; return Ok; }},
    {"GdipGetRenderingOrigin", [](Args& a) -> Va {
        const auto g = idle(a);
        a.need({1, 2});
        a.put(1, g->now.origin.x);
        return a.put(2, g->now.origin.y);
    }},
    {"GdipSetPageUnit", set_page_unit}, {"GdipSetPageScale", set_page_scale},
    {"GdipGetPageUnit", [](Args& a) -> Va { return a.put(1, idle(a)->now.page_unit); }},
    {"GdipGetPageScale", [](Args& a) -> Va { return a.put(1, idle(a)->now.page_scale); }},
    {"GdipGetDpiX", [](Args& a) -> Va { return a.put_real(1, idle(a)->dpi_x); }},
    {"GdipGetDpiY", [](Args& a) -> Va { return a.put_real(1, idle(a)->dpi_y); }},
    {"GdipGetNearestColor", nearest_color},

    {"GdipSetWorldTransform", [](Args& a) -> Va {
        const auto m = a.object<MatrixObject>(1)->m;
        const auto g = idle(a);
        require(std::abs(determinant(m)) > 1e-12);
        g->now.world = m;
        return Ok;
    }},
    {"GdipGetWorldTransform", [](Args& a) -> Va { a.object<MatrixObject>(1)->m = idle(a)->now.world; return Ok; }},
    {"GdipResetWorldTransform", [](Args& a) -> Va { idle(a)->now.world = CGAffineTransformIdentity; return Ok; }},
    {"GdipResetPageTransform", [](Args& a) -> Va { const auto g = idle(a); g->now.page_unit = 1; g->now.page_scale = 1; return Ok; }},
    {"GdipMultiplyWorldTransform", [](Args& a) -> Va {
        const auto g = idle(a);
        auto m = g->now.world;
        multiply(m, a.object<MatrixObject>(1)->m, a.word(2));
        require(std::abs(determinant(m)) > 1e-12);
        g->now.world = m;
        return Ok;
    }},
    {"GdipTranslateWorldTransform", [](Args& a) -> Va {
        multiply(idle(a)->now.world, CGAffineTransformMakeTranslation(a.real(1), a.real(2)), a.word(3));
        return Ok;
    }},
    {"GdipScaleWorldTransform", [](Args& a) -> Va {
        const auto g = idle(a);
        require(a.real(1) != 0 && a.real(2) != 0);
        multiply(g->now.world, CGAffineTransformMakeScale(a.real(1), a.real(2)), a.word(3));
        return Ok;
    }},
    {"GdipRotateWorldTransform", [](Args& a) -> Va { multiply(idle(a)->now.world, rotation(a.real(1)), a.word(2)); return Ok; }},
    {"GdipTransformPoints", transform_points<false>}, {"GdipTransformPointsI", transform_points<true>},

    {"GdipSaveGraphics", save<false>}, {"GdipRestoreGraphics", restore<false>},
    {"GdipBeginContainer", begin_container<false>}, {"GdipBeginContainerI", begin_container<true>},
    {"GdipBeginContainer2", save<true>}, {"GdipEndContainer", restore<true>},

    {"GdipSetClipRect", clip_rect<false>}, {"GdipSetClipRectI", clip_rect<true>},
    {"GdipSetClipPath", [](Args& a) -> Va {
        const auto g = idle(a);
        Region region(*a.object<Path>(1));
        region.transform(g->device());
        return combine_clip(*g, std::move(region), a.i32(2));
    }},
    {"GdipSetClipRegion", [](Args& a) -> Va {
        const auto g = idle(a);
        auto region = *a.object<Region>(1);
        region.transform(g->device());
        return combine_clip(*g, std::move(region), a.i32(2));
    }},
    {"GdipSetClipGraphics", [](Args& a) -> Va { return combine_clip(*idle(a), idle(a, 1)->now.clip, a.i32(2)); }},
    {"GdipSetClipHrgn", clip_hrgn},
    {"GdipResetClip", [](Args& a) -> Va { idle(a)->now.clip = Region(); return Ok; }},
    {"GdipTranslateClip", translate_clip<false>}, {"GdipTranslateClipI", translate_clip<true>},
    {"GdipGetClip", [](Args& a) -> Va {
        const auto g = idle(a);
        auto region = g->now.clip;
        region.transform(inverse(*g));
        *a.object<Region>(1) = region;
        return Ok;
    }},
    {"GdipGetClipBounds", clip_bounds<false>}, {"GdipGetClipBoundsI", clip_bounds<true>},
    {"GdipGetVisibleClipBounds", visible_bounds<false>}, {"GdipGetVisibleClipBoundsI", visible_bounds<true>},
    {"GdipIsClipEmpty", [](Args& a) -> Va { a.need({1}); return a.put_flag(1, idle(a)->now.clip.scans().empty()); }},
    {"GdipIsVisibleClipEmpty", [](Args& a) -> Va { const auto g = idle(a); a.need({1}); return a.put_flag(1, visible(a.e.gui, *g).empty()); }},
    {"GdipIsVisiblePoint", visible_point<false>}, {"GdipIsVisiblePointI", visible_point<true>},
    {"GdipIsVisibleRect", visible_rect<false>}, {"GdipIsVisibleRectI", visible_rect<true>},

    {"GdipGraphicsClear", [](Args& a) -> Va { clear(a.e.gui, *idle(a), a.word(1)); return Ok; }},
    {"GdipDrawLine", outline_of<line<false>>}, {"GdipDrawLineI", outline_of<line<true>>},
    {"GdipDrawLines", outline_of<lines<false>>}, {"GdipDrawLinesI", outline_of<lines<true>>},
    {"GdipDrawArc", outline_of<arc<false>>}, {"GdipDrawArcI", outline_of<arc<true>>},
    {"GdipDrawBezier", outline_of<bezier<false>>}, {"GdipDrawBezierI", outline_of<bezier<true>>},
    {"GdipDrawBeziers", outline_of<beziers<false>>}, {"GdipDrawBeziersI", outline_of<beziers<true>>},
    {"GdipDrawRectangle", outline_of<rectangle<false>>}, {"GdipDrawRectangleI", outline_of<rectangle<true>>},
    {"GdipDrawRectangles", outline_of<rectangles<false>>}, {"GdipDrawRectanglesI", outline_of<rectangles<true>>},
    {"GdipDrawEllipse", outline_of<ellipse<false>>}, {"GdipDrawEllipseI", outline_of<ellipse<true>>},
    {"GdipDrawPie", outline_of<pie<false>>}, {"GdipDrawPieI", outline_of<pie<true>>},
    {"GdipDrawPolygon", outline_of<polygon<false>>}, {"GdipDrawPolygonI", outline_of<polygon<true>>},
    {"GdipDrawPath", outline_of<given>},
    {"GdipDrawCurve", outline_of<curve<false, false>>}, {"GdipDrawCurveI", outline_of<curve<true, false>>},
    {"GdipDrawCurve2", outline_of<curve<false, true>>}, {"GdipDrawCurve2I", outline_of<curve<true, true>>},
    {"GdipDrawCurve3", outline_of<part_curve<false>>}, {"GdipDrawCurve3I", outline_of<part_curve<true>>},
    {"GdipDrawClosedCurve", outline_of<closed_curve<false, false>>}, {"GdipDrawClosedCurveI", outline_of<closed_curve<true, false>>},
    {"GdipDrawClosedCurve2", outline_of<closed_curve<false, true>>}, {"GdipDrawClosedCurve2I", outline_of<closed_curve<true, true>>},

    {"GdipFillRectangle", inside_of<filled_rectangle<false>>}, {"GdipFillRectangleI", inside_of<filled_rectangle<true>>},
    {"GdipFillRectangles", inside_of<filled_rectangles<false>>}, {"GdipFillRectanglesI", inside_of<filled_rectangles<true>>},
    {"GdipFillPolygon", inside_of<filled_polygon<false, true>>}, {"GdipFillPolygonI", inside_of<filled_polygon<true, true>>},
    {"GdipFillPolygon2", inside_of<filled_polygon<false, false>>}, {"GdipFillPolygon2I", inside_of<filled_polygon<true, false>>},
    {"GdipFillEllipse", inside_of<ellipse<false>>}, {"GdipFillEllipseI", inside_of<ellipse<true>>},
    {"GdipFillPie", inside_of<pie<false>>}, {"GdipFillPieI", inside_of<pie<true>>},
    {"GdipFillPath", inside_of<given>},
    {"GdipFillClosedCurve", inside_of<filled_closed_curve<false, false>>}, {"GdipFillClosedCurveI", inside_of<filled_closed_curve<true, false>>},
    {"GdipFillClosedCurve2", inside_of<filled_closed_curve<false, true>>}, {"GdipFillClosedCurve2I", inside_of<filled_closed_curve<true, true>>},
    {"GdipFillRegion", [](Args& a) -> Va {
        const auto g = graphics(a);
        const auto brush = a.object<Brush>(1);
        const auto region = a.object<Region>(2);
        require(!g->busy, ObjectBusy);
        fill(a.e.gui, *g, *brush, *region);
        return Ok;
    }},

    {"GdipDrawImage", image_at<false>}, {"GdipDrawImageI", image_at<true>},
    {"GdipDrawImageRect", image_in<false>}, {"GdipDrawImageRectI", image_in<true>},
    {"GdipDrawImagePoints", image_points<false>}, {"GdipDrawImagePointsI", image_points<true>},
    {"GdipDrawImagePointRect", image_part_at<false>}, {"GdipDrawImagePointRectI", image_part_at<true>},
    {"GdipDrawImageRectRect", image_part_in<false>}, {"GdipDrawImageRectRectI", image_part_in<true>},
    {"GdipDrawImagePointsRect", image_part_points<false>}, {"GdipDrawImagePointsRectI", image_part_points<true>},
    {"GdipDrawImageFX", image_fx},
    {"GdipCreateCachedBitmap", cache_bitmap}, {"GdipDrawCachedBitmap", draw_cached},
    {"GdipDeleteCachedBitmap", [](Args& a) -> Va { a.object<CachedBitmap>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipCreateBitmapFromGraphics", [](Args& a) -> Va {
        a.need({3});
        const auto g = graphics(a, 2);
        check_size(a.i32(0), a.i32(1));
        auto image = std::make_shared<Image>(a.i32(0), a.i32(1), format_32pargb);
        image->dpi_x = g->dpi_x;
        image->dpi_y = g->dpi_y;
        return a.put_new(3, image);
    }},
};

} // namespace

std::span<const Entry> graphics_calls() { return entries; }

} // namespace transmute::win64::gdip
