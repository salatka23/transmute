#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_core.hpp"

#include "win64/gui/bitmaps.hpp"
#include "win64/gui/gui.hpp"

#include <algorithm>
#include <cstring>

// Drawing: coverage of pixels, colours for them, and the bitmaps and device
// contexts that both go to. Coordinates are pixels of the graphics; those of
// a device context start at the origin it had when the graphics was made.
namespace transmute::win64::gdip {

namespace {

Word swap_ends(Word v) { return (v & 0xff00ff00u) | (v >> 16 & 255) | (v & 255) << 16; }

// One place that rows of pixels can go to.
struct Target {
    regions::Region parts;           // that may be written
    bool premultiplied{};
    std::function<void(int x, int y, std::span<Word>)> load;
    std::function<void(int x, int y, std::span<Word>)> store; // may spoil the row
};

const regions::Region& clip_of(Graphics& g) {
    auto& seen = g.seen;
    const auto outer = g.now.outer ? g.now.outer->root : nullptr;
    if (seen.clip != g.now.clip.root || seen.outer != outer) {
        auto pixels = g.now.clip.scans();
        if (outer) {
            try { pixels = regions::combine(pixels, g.now.outer->scans(), 1); }
            catch (const regions::Limit&) { throw Failure{OutOfMemory}; }
        }
        seen = {g.now.clip.root, outer, std::move(pixels)};
    }
    return seen.pixels;
}

regions::Region within(const regions::Region& clip, std::span<const Rect> limits) {
    if (clip.size() == 1 && limits.size() == 1) return regions::rectangle(regions::intersection(clip[0], limits[0]));
    regions::Region out;
    for (const auto l : limits)
        for (const auto c : clip)
            if (const auto r = regions::intersection(c, l); !r.empty()) out.push_back(r);
    return out;
}

void with_target(Gui& gui, Graphics& g, const std::function<void(const Target&)>& draw) {
    require(!g.busy, ObjectBusy);
    if (g.image) {
        auto& image = *g.image;
        require(!image.lock.active, WrongState);
        const Rect all{0, 0, image.width, image.height};
        Target t{within(clip_of(g), {&all, 1}), image.format == format_32pargb, {}, {}};
        if (t.premultiplied) {
            t.load = [&](int x, int y, std::span<Word> row) { image.read_row(y, reinterpret_cast<Byte*>(row.data()), std::size_t(x) * 4, row.size_bytes()); };
            t.store = [&](int x, int y, std::span<Word> row) { image.write_row(y, reinterpret_cast<const Byte*>(row.data()), std::size_t(x) * 4, row.size_bytes()); };
        } else {
            t.load = [&](int x, int y, std::span<Word> row) { image.read(x, y, row); };
            t.store = [&](int x, int y, std::span<Word> row) { image.write(x, y, row); };
        }
        draw(t);
        return;
    }
    const bool found = gui.with_dc(g.dc, [&](const gdi::Target& dc, gdi::Bitmaps& bitmaps) {
        const auto area = dc.surface->area();
        const auto base = g.base;
        std::vector<Rect> limits;
        // The clip of a memory DC stays what it was, but a window's visible
        // part can change at any time.
        const bool kept = dc.bitmap && dc.bitmap == g.base_bitmap;
        for (auto r : kept ? std::span<const Rect>(g.base_clip) : dc.clip) {
            r = regions::intersection(r, area);
            if (!r.empty()) limits.push_back({r.left - base.x, r.top - base.y, r.right - base.x, r.bottom - base.y});
        }
        Target t{within(clip_of(g), limits), true, {}, {}};
        const auto line = [base](int x, int y, std::size_t n) { return Rect{x + base.x, y + base.y, x + base.x + int(n), y + base.y + 1}; };
        t.load = [&](int x, int y, std::span<Word> row) {
            if (dc.bitmap) bitmaps.blend_row(dc.bitmap, line(x, y, row.size()), row, false);
            else dc.surface->read(line(x, y, row.size()), row);
            for (auto& v : row) v = swap_ends(v);
        };
        t.store = [&](int x, int y, std::span<Word> row) {
            for (auto& v : row) v = dc.bitmap ? swap_ends(v) : swap_ends(v) | 0xff000000u;
            if (dc.bitmap) bitmaps.blend_row(dc.bitmap, line(x, y, row.size()), row, true);
            else dc.surface->write(line(x, y, row.size()), row);
        };
        draw(t);
    });
    require(found, Win32Error);
}

// Premultiplied colours, `source` straight.
Word over(Word under, Word source, unsigned coverage, bool copy) {
    if (!coverage) return under;
    const Word s = premultiply(source);
    if (coverage == 255 && (copy || s >> 24 == 255)) return s;
    const unsigned keep = copy ? (255 - coverage) * 255 : 255 * 255 - (s >> 24) * coverage;
    Word out = 0;
    for (unsigned shift = 0; shift < 32; shift += 8)
        out |= std::min<Word>(255, ((s >> shift & 255) * coverage * 255 + (under >> shift & 255) * keep + 32512) / 65025) << shift;
    return out;
}

// Colours the pixels of `area`; without a mask it covers all of them.
void paint(const Target& target, Rect area, Mask* mask, const Shader& colors, bool copy) {
    std::vector<Word> row, source;
    for (const auto part : target.parts) {
        const auto r = regions::intersection(part, area);
        if (r.empty()) continue;
        const std::size_t n = std::size_t(r.right - r.left);
        row.resize(n);
        source.resize(n);
        for (int y = r.top; y < r.bottom; ++y) {
            std::size_t first = 0, last = n;
            const Byte* cover = mask ? mask->row(y) + (r.left - mask->area.left) : nullptr;
            if (cover) {
                while (first < last && !cover[first]) ++first;
                while (last > first && !cover[last - 1]) --last;
                if (first == last) continue;
            }
            const std::span out(row.data() + first, last - first), in(source.data() + first, last - first);
            const int x = r.left + int(first);
            colors(x, y, in);
            target.load(x, y, out);
            for (std::size_t i = 0; i < out.size(); ++i) {
                const unsigned c = cover ? cover[first + i] : 255;
                out[i] = target.premultiplied ? over(out[i], in[i], c, copy) : blend(out[i], in[i], c, copy);
            }
            target.store(x, y, out);
        }
    }
}

Rect reach(const Target& t) { return regions::bounds(t.parts); }

void paint(Gui& gui, Graphics& g, const Brush& brush, std::span<const Shape> shapes) {
    if (shapes.empty()) return;
    with_target(gui, g, [&](const Target& t) {
        auto mask = mask_of(shapes, reach(t), g.shift(), g.smooth());
        if (!mask.area.empty()) paint(t, mask.area, &mask, shader(brush, g.device(), g.now.origin, g.smooth(), g.shift()), g.now.compositing == 1);
    });
}

bool usable(const Transform& m) {
    for (const double v : {m.a, m.b, m.c, m.d, m.tx, m.ty}) if (!std::isfinite(v)) return false;
    return std::abs(determinant(m)) > 1e-12;
}

struct Stroke { std::vector<Polyline> lines; Transform after; double width; bool thin; };
Stroke measured(const Graphics& g, const Pen& pen, const Path& path) {
    auto device = g.device();
    const bool world = pen.unit == 0;
    // A pen's own transform shapes its tip, not the line's position.
    Transform tip = usable(pen.transform) ? pen.transform : CGAffineTransformIdentity;
    tip.tx = tip.ty = 0;
    const auto after = world ? CGAffineTransformConcat(tip, device) : tip;
    const double scale = std::max(scale_of(after), 1e-9);
    double width = world ? pen.width : pen.width * g.unit(pen.unit);
    const double pixels = width * scale;
    if (pixels < 1) width = 1 / scale;
    const auto before = world ? CGAffineTransformInvert(tip) : CGAffineTransformConcat(device, CGAffineTransformInvert(tip));
    return {polylines(path, before, .1 / scale), after, width, pixels <= 1.0001};
}

// Draws marks into the coverage of the pixels that `box` spans.
template<class Marks> void stamp(Gui& gui, Graphics& g, const Brush& brush, CGRect box, const Marks& marks) {
    with_target(gui, g, [&](const Target& t) {
        Mask mask;
        mask.area = regions::intersection(reach(t), pixel_box(box));
        if (mask.area.empty()) return;
        const std::size_t w = std::size_t(mask.width()), h = std::size_t(mask.area.bottom - mask.area.top);
        mask.cover.resize(w * h);
        Ref<CGContextRef> ctx(CGBitmapContextCreate(mask.cover.data(), w, h, 8, w, nullptr, CGBitmapInfo(kCGImageAlphaOnly)));
        if (!ctx) throw Failure{OutOfMemory};
        const bool single = g.now.text_hint == 1 || g.now.text_hint == 2;
        CGContextSetShouldAntialias(ctx.get(), !single);
        CGContextSetGrayFillColor(ctx.get(), 1, 1);
        CGContextSetGrayStrokeColor(ctx.get(), 1, 1);
        CGContextTranslateCTM(ctx.get(), -mask.area.left, double(h) + mask.area.top);
        CGContextScaleCTM(ctx.get(), 1, -1);
        CGContextConcatCTM(ctx.get(), g.device());
        marks(ctx.get());
        CGContextFlush(ctx.get());
        paint(t, mask.area, &mask, shader(brush, g.device(), g.now.origin, true, g.shift()), false);
    });
}

} // namespace

double Graphics::unit(Word u, bool vertical) const {
    const double dpi = vertical ? dpi_y : dpi_x;
    switch (u) {
    case 3: return dpi / 72;
    case 4: return dpi;
    case 5: return dpi / 300;
    case 6: return dpi / 25.4;
    default: return 1;
    }
}

double Graphics::per_page_unit(bool vertical) const {
    return unit(now.page_unit, vertical) * (now.page_unit == 1 ? 1 : now.page_scale);
}

Transform Graphics::page() const {
    return CGAffineTransformConcat(CGAffineTransformMakeScale(per_page_unit(), per_page_unit(true)), now.container);
}

void attach(Gui& gui, Graphics& g) {
    const bool found = gui.with_dc(g.dc, [&](const gdi::Target& dc, gdi::Bitmaps&) {
        const auto m = dc.mapping.matrix();
        g.base = {int(std::lround(m.dx)), int(std::lround(m.dy))};
        g.now.container = CGAffineTransformMakeScale(m.m11, m.m22);
        g.base_bitmap = dc.bitmap;
        g.base_clip.assign(dc.clip.begin(), dc.clip.end());
    });
    require(found, OutOfMemory);
}

regions::Region visible(Gui& gui, Graphics& g) {
    regions::Region out;
    with_target(gui, g, [&](const Target& t) { out = t.parts; });
    return out;
}

void clear(Gui& gui, Graphics& g, Word color) {
    with_target(gui, g, [&](const Target& t) {
        paint(t, reach(t), nullptr, [color](int, int, std::span<Word> out) { std::ranges::fill(out, color); }, true);
    });
}

void fill(Gui& gui, Graphics& g, const Brush& brush, const Path& path) {
    if (path.points.empty()) return;
    const Shape shape{outline(polylines(path, g.device())), !path.fill};
    paint(gui, g, brush, {&shape, 1});
}

void fill(Gui& gui, Graphics& g, const Brush& brush, const Region& region) {
    const auto area = region.scans(g.device());
    with_target(gui, g, [&](const Target& t) {
        const auto colors = shader(brush, g.device(), g.now.origin, g.smooth(), g.shift());
        for (const auto r : area) paint(t, r, nullptr, colors, g.now.compositing == 1);
    });
}

std::vector<Shape> pen_shapes(const Graphics& g, const Pen& pen, const Path& path) {
    if (!usable(g.device())) return {};
    auto s = measured(g, pen, path);
    auto shapes = stroke(pen, std::move(s.lines), s.width);
    for (auto& shape : shapes) shape.path.reset(CGPathCreateCopyByTransformingPath(shape.path.get(), &s.after));
    return shapes;
}

void draw(Gui& gui, Graphics& g, const Pen& pen, const Path& path) {
    if (path.points.empty() || !usable(g.device())) { require(!g.busy, ObjectBusy); return; }
    const bool plain = !pen.dash && pen.compound.empty() && !pen.start_cap && !pen.end_cap &&
                       pen.start < 0x10 && pen.end < 0x10 && !g.smooth();
    if (plain && measured(g, pen, path).thin) {
        const auto lines = polylines(path, g.device());
        with_target(gui, g, [&](const Target& t) {
            auto mask = thin_lines(lines, reach(t), g.shift());
            if (!mask.area.empty()) paint(t, mask.area, &mask, shader(pen.brush, g.device(), g.now.origin, false, g.shift()), g.now.compositing == 1);
        });
        return;
    }
    const auto shapes = pen_shapes(g, pen, path);
    paint(gui, g, pen.brush, shapes);
}

void draw(Gui& gui, Graphics& g, const Image& image, const Transform& place, RectF source, const Attributes* attributes) {
    const auto whole = CGAffineTransformConcat(place, g.device());
    if (!usable(whole) || !source.w || !source.h) { require(!g.busy, ObjectBusy); return; }
    const auto back = CGAffineTransformInvert(whole);
    const CGRect area = CGRectStandardize(CGRectMake(source.x, source.y, source.w, source.h));
    int mode = g.now.interpolation;
    if (mode == 0 || mode == 1) mode = 3;
    if (mode == 2) mode = 7;
    const int wrap = attributes ? attributes->wrap : int(Clamp);
    const double across = std::hypot(back.a, back.b), down = std::hypot(back.c, back.d); // source pixels in one pixel
    const bool reduce = (mode == 6 || mode == 7) && (across > 1.001 || down > 1.001);
    Rect part{0, 0, image.width, image.height};
    if (wrap == Clamp && !reduce) {
        const auto near = CGRectIntersection(CGRectInset(area, -3, -3), CGRectMake(0, 0, image.width, image.height));
        part = CGRectIsEmpty(near) ? Rect{} : Rect{int(std::floor(CGRectGetMinX(near))), int(std::floor(CGRectGetMinY(near))),
                                                  int(std::ceil(CGRectGetMaxX(near))), int(std::ceil(CGRectGetMaxY(near)))};
    }
    Tiles tiles(image, wrap, part, attributes ? &attributes->of(1) : nullptr);
    if (attributes && wrap == Clamp) tiles.outside = premultiply(attributes->outside);
    double kx = 1, ky = 1;
    if (reduce) {
        tiles.shrink(std::max(1, int(std::lround(image.width / std::max(1., across)))), std::max(1, int(std::lround(image.height / std::max(1., down)))));
        kx = double(tiles.width) / image.width;
        ky = double(tiles.height) / image.height;
    }

    const Shape shape{Ref<CGPathRef>(CGPathCreateWithRect(area, &whole)), false};
    const double shift = g.shift(), centre = .5 - shift;
    const Shader colors = [&](int x, int y, std::span<Word> out) {
        auto p = CGPointApplyAffineTransform(CGPointMake(x + centre, y + centre), back);
        for (auto& v : out) {
            // From edges to centres of the pixels, in a reduced picture too.
            const double u = kx == 1 ? p.x - centre : (p.x - centre + .5) * kx - .5;
            const double w = ky == 1 ? p.y - centre : (p.y - centre + .5) * ky - .5;
            switch (mode) {
            case 5: v = tiles.nearest(u, w); break;
            case 4: case 7: v = tiles.cubic(u, w); break;
            default: v = tiles.linear(u, w); break;
            }
            v = unpremultiply(v);
            p.x += back.a;
            p.y += back.b;
        }
    };
    with_target(gui, g, [&](const Target& t) {
        auto mask = mask_of({&shape, 1}, reach(t), shift, false);
        if (!mask.area.empty()) paint(t, mask.area, &mask, colors, g.now.compositing == 1);
    });
}

void draw(Gui& gui, Graphics& g, const Brush& brush, const TextLayout& text) {
    CGRect box = CGRectNull;
    for (const auto& l : text.lines)
        box = CGRectUnion(box, CGRectInset(CGRectMake(l.x, l.top, l.width, std::max(text.spacing, text.em)), -text.em, -text.em));
    if (CGRectIsNull(box) || !usable(g.device())) { require(!g.busy, ObjectBusy); return; }
    stamp(gui, g, brush, CGRectApplyAffineTransform(box, CGAffineTransformConcat(text.turn, g.device())),
          [&](CGContextRef ctx) { draw_text(ctx, text); });
}

void draw(Gui& gui, Graphics& g, const Brush& brush, const Glyphs& glyphs) {
    CGRect box = CGRectNull;
    for (const auto p : glyphs.at)
        box = CGRectUnion(box, CGRectApplyAffineTransform(CGRectMake(-glyphs.em * 2, -glyphs.em * 2, glyphs.em * 4, glyphs.em * 4),
                                                          CGAffineTransformConcat(glyphs.turn, CGAffineTransformMakeTranslation(p.x, p.y))));
    if (CGRectIsNull(box) || !usable(g.device())) { require(!g.busy, ObjectBusy); return; }
    stamp(gui, g, brush, CGRectApplyAffineTransform(box, g.device()), [&](CGContextRef ctx) {
        for (std::size_t i = 0; i < glyphs.glyphs.size(); ++i) {
            CGContextSaveGState(ctx);
            CGContextTranslateCTM(ctx, glyphs.at[i].x, glyphs.at[i].y);
            CGContextConcatCTM(ctx, glyphs.turn);
            CGContextScaleCTM(ctx, 1, -1);
            CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
            if (glyphs.face.bold) {
                CGContextSetTextDrawingMode(ctx, kCGTextFillStroke);
                CGContextSetLineWidth(ctx, glyphs.em * bold_line);
            }
            const CGPoint zero = CGPointZero;
            CTFontDrawGlyphs(glyphs.face.font.get(), &glyphs.glyphs[i], &zero, 1, ctx);
            CGContextRestoreGState(ctx);
        }
    });
}

} // namespace transmute::win64::gdip
