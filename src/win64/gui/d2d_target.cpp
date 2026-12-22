#include "win64/gui/d2d_core.hpp"

#include <algorithm>
#include <bit>

namespace transmute::win64::d2d {
namespace {

constexpr Guid render_id = guid(0x2cd90694), offscreen_id = guid(0x2cd90695), window_id = guid(0x2cd90698);
constexpr Guid dc_id{0x1c51bc64, 0xde61, 0x46fd, {0x98, 0x99, 0x63, 0xa5, 0xd8, 0xf0, 0x39, 0x50}};
constexpr Guid interop_id{0xe0db51c3, 0x6f77, 0x4bae, {0xb3, 0xd5, 0xe4, 0x75, 0x09, 0xb3, 0x58, 0x38}};
constexpr Guid context_id{0xe8f7fe7a, 0x191c, 0x466d, {0xad, 0x95, 0x97, 0x56, 0x78, 0xbd, 0xa9, 0x98}};
constexpr Guid context1_id{0xd37f57e4, 0x6908, 0x459f, {0xa1, 0x99, 0xe7, 0x2f, 0x24, 0xf7, 0x99, 0x87}};

struct BitmapProperties { Format pixel; Pair dpi; };
struct BitmapProperties1 { Format pixel; Pair dpi; Word options, pad; Va profile; };
static_assert(sizeof(BitmapProperties1) == 32);

// Every render target is a device context as well. Its own interface comes
// first, then that of a device context and the one for GDI.
struct Target final : Resource {
    Properties props;
    Ref<Bitmap> image;             // what is drawn to
    Ref<Device> device;
    Va domain;
    DrawingState state;
    Va text{};                     // IDWriteRenderingParams
    std::array<Word, 3> rendering{}; // D2D1_RENDERING_CONTROLS
    Pair dpi{96, 96};
    Word error{};
    Va first{}, second{};
    bool drawing{};
    std::optional<Canvas> canvas;
    std::vector<Ref<Layer>> layers;
    struct { Va dc{}, bitmap{}, old{}, bits{}; } lent; // by GetDC
    UintPair bound;                // size of the bound DC area
    Va window{};

    Target(Engine& e, Ref<Factory> f, Table own, Properties p, Va d)
        : Resource(e, std::move(f), own == ContextTable ? std::vector{own, InteropTable} : std::vector{own, ContextTable, InteropTable}),
          props(p), domain(d) {}
    ~Target() override { if (text) engine.dropped.push_back(text); }

    int face(const Guid& id) const override {
        const auto kind = faces[0];
        if (id == interop_id) return int(faces.size()) - 1;
        if (id == context_id || id == context1_id) return kind == ContextTable ? 0 : 1;
        return id == unknown_id || id == resource_id || id == render_id || (id == dc_id && kind == DcTable) ||
               (id == window_id && kind == WindowTable) || (id == offscreen_id && kind == OffscreenTable) ? 0 : -1;
    }

    void fail(Word code) {
        if (error) return;
        error = code;
        first = state.tag1;
        second = state.tag2;
    }
    Affine scale() const { return state.unit ? CGAffineTransformIdentity : CGAffineTransformMakeScale(dpi.x / 96, dpi.y / 96); }
    Affine world() const { return CGAffineTransformConcat(affine(state.transform), scale()); }

    // ---- Batches

    void aim() {                   // draw to the current image
        canvas.reset();
        if (image) canvas.emplace(image->pixels, image->opaque());
    }
    void begin(Call& c) {
        if (drawing) { fail(wrong_state); return; }
        drawing = true;
        ++engine.batch;
        aim();
        if (!image) return;
        if (image->backing == Bitmap::Surface) image->stale = true;
        if (image->backing != Bitmap::Dc && image->backing != Bitmap::Wic) return;
        try { image->load(c); }
        catch (const Failure& e) { fail(e.code); canvas.reset(); }
    }
    void publish(Call& c) {
        if (!canvas || !image) return;
        auto r = std::exchange(canvas->changed, {});
        // EndDraw brings all of a DC back to what it was at BeginDraw, plus
        // the drawing.
        if (image->backing == Bitmap::Dc) r = {0, 0, image->pixels->width, image->pixels->height};
        if (image->backing != Bitmap::Memory && !(r.empty() && image->backing != Bitmap::Window)) image->store(c, r);
    }
    Word finish(Call& c, bool end) {
        if (!drawing || (faces[0] == DcTable && !image)) {
            error = wrong_state;
            first = second = 0;
        }
        if (!error && canvas && canvas->open()) fail(end ? unbalanced : open_clip);
        // What was drawn before an error stays.
        try { publish(c); }
        catch (const Failure& e) { fail(e.code); }
        catch (const MemoryFault&) { fail(bad_pointer); }
        catch (const std::bad_alloc&) { fail(no_memory); }
        if (end) {
            drawing = false;
            canvas.reset();
            if (image && image->backing == Bitmap::Wic && image->lock) invoke(c, std::exchange(image->lock, 0), 2);
            for (const auto& l : layers) if (l) l->used = false;
            layers.clear();
        }
        const auto result = std::exchange(error, 0);
        if (c.arg(1)) put(c, 1, result ? first : 0);
        if (c.arg(2)) put(c, 2, result ? second : 0);
        return result;
    }

    // ---- Painting

    std::unique_ptr<Shader> shader(Call& c, Va address) {
        require(address != 0);
        auto& brush = engine.get<Brush>(address);
        require(brush.factory.get() == factory.get(), wrong_factory);
        require(brush.domain == domain, wrong_domain);
        return brush.shader(c, world());
    }
    void paint(const Mask& m, const Shader& s) { canvas->paint(m, s, state.blend); }
    Mask cover(CGPathRef path, bool winding, const Affine& by) const {
        if (!usable(by)) return {};
        return mask(moved(path, by).get(), winding, state.antialias != 0, canvas->clip());
    }
    // A stroke in device pixels, as its style wants it transformed.
    Mask stroked(std::vector<Figure> figures, float width, const Style* style) const {
        const auto kind = style ? style->props.transform : 0;
        const auto m = world();
        if (!kind) return cover(stroke(figures, width, style).get(), true, m);
        move(figures, m);
        const double wide = kind == 2 ? 1 : width * (state.unit ? 1 : (dpi.x + dpi.y) / 192);
        return cover(stroke(figures, wide, style).get(), true, CGAffineTransformIdentity);
    }
    Mask box(Bounds b, const Affine& m) const {
        if (b.left > b.right) std::swap(b.left, b.right);
        if (b.top > b.bottom) std::swap(b.top, b.bottom);
        if (!usable(m)) return {};
        if ((!m.b && !m.c) || (!m.a && !m.d)) return mask(bounding(m, b), state.antialias != 0, canvas->clip());
        return cover(own(CGPathCreateWithRect(CGRectMake(b.left, b.top, double(b.right) - b.left, double(b.bottom) - b.top), nullptr)).get(), true, m);
    }
    const Style* style(Va address) const {
        const auto* s = engine.maybe<Style>(address);
        require(!s || s->factory.get() == factory.get(), wrong_factory);
        return s;
    }

    void draw_shape(Call& c, Word slot) {
        const auto brush = shader(c, c.arg(slot == 15 ? 3 : 2));
        if (slot == 15) {
            const auto a = point(c, 1), b = point(c, 2);
            paint(stroked({{a, true, false, {{Segment::Line, 0, {b}}}}}, positive(c, 4), style(c.arg(5))), *brush);
            return;
        }
        const bool fill = slot & 1;
        if (slot >= 22) {
            auto& g = engine.get<Geometry>(c.arg(1));
            require(g.factory.get() == factory.get(), wrong_factory);
            if (!fill) { paint(stroked(g.figures(), positive(c, 3), style(c.arg(4))), *brush); return; }
            auto m = cover(g.outline(Part::Fill).get(), g.winding(), world());
            if (c.arg(3)) {
                require(is_texture(engine.get<Brush>(c.arg(2))), brush_types);
                multiply(m, *shader(c, c.arg(3)));
            }
            paint(m, *brush);
            return;
        }
        const auto shape = Shape::read(c, slot < 18 ? Shape::Rectangle : slot < 20 ? Shape::Rounded : Shape::Ellipse, 1);
        if (slot == 17) paint(box(shape.rect.box, world()), *brush);
        else if (fill) paint(cover(shape.outline().get(), true, world()), *brush);
        else paint(stroked(shape.figures(), positive(c, 3), style(c.arg(4))), *brush);
    }

    // Part of a bitmap over a rectangle, in the units of the brush space.
    std::unique_ptr<Texture> texture(Call& c, Bitmap& from, Bounds to, Bounds part, bool smooth, Word opacity) {
        require(!(from.options & no_draw), cannot_draw);
        from.refresh(c);
        auto t = std::make_unique<Texture>();
        t->source = from.pixels == image->pixels ? std::make_shared<Pixels>(*from.pixels) : from.pixels;
        const double w = double(to.right) - to.left, h = double(to.bottom) - to.top;
        const double sx = (double(part.right) - part.left) / w, sy = (double(part.bottom) - part.top) / h;
        const double px = from.dpi.x / 96, py = from.dpi.y / 96;
        const auto unit = CGAffineTransformMake(sx * px, 0, 0, sy * py, (part.left - to.left * sx) * px, (part.top - to.top * sy) * py);
        t->map = CGAffineTransformConcat(CGAffineTransformInvert(world()), unit);
        // Samples come from this part only.
        const auto edge = [](double a, double b, int size) {
            if (a > b) std::swap(a, b);
            const int low = std::clamp(int(std::floor(a + 1e-3)), 0, std::max(size - 1, 0));
            return std::pair(low, std::clamp(int(std::ceil(b - 1e-3)), std::min(low + 1, size), size));
        };
        const auto [l, r] = edge(part.left * px, part.right * px, from.pixels->width);
        const auto [u, d] = edge(part.top * py, part.bottom * py, from.pixels->height);
        t->limit = {l, u, r, d};
        t->smooth = smooth;
        t->opaque = from.opaque();
        t->opacity = opacity;
        return t;
    }
    Bitmap& drawable(Va address) {
        auto& b = engine.get<Bitmap>(address);
        require(b.factory.get() == factory.get(), wrong_factory);
        require(b.domain == domain, wrong_domain);
        return b;
    }
    // Inverted rectangles do not mirror, and a source is limited to the
    // bitmap. The rest of it still fills a destination given by DrawBitmap,
    // while DrawImage (`trim`) leaves the space of what is missing empty.
    void draw_bitmap(Call& c, Bitmap& from, std::optional<Bounds> to, float opacity, Word mode, std::optional<Bounds> part, bool trim = false) {
        require(!std::isnan(opacity) && opacity >= 0);
        const auto [w, h] = from.size();
        auto source = part.value_or(Bounds{0, 0, w, h});
        require(finite(source));
        order(source);
        auto dest = to.value_or(Bounds{0, 0, source.right - source.left, source.bottom - source.top});
        require(finite(dest));
        order(dest);
        const auto wanted = source;
        source = {std::max(source.left, 0.f), std::max(source.top, 0.f), std::min(source.right, w), std::min(source.bottom, h)};
        if (source.left >= source.right || source.top >= source.bottom) return;
        if (trim) {
            const float x = (dest.right - dest.left) / (wanted.right - wanted.left), y = (dest.bottom - dest.top) / (wanted.bottom - wanted.top);
            dest = {dest.left + (source.left - wanted.left) * x, dest.top + (source.top - wanted.top) * y,
                    dest.right - (wanted.right - source.right) * x, dest.bottom - (wanted.bottom - source.bottom) * y};
        }
        const auto m = world();
        if (dest.left >= dest.right || dest.top >= dest.bottom || !usable(m) || !determinant(m)) return;
        const auto t = texture(c, from, dest, source, mode != 0, Word(std::lround(std::min(opacity, 1.f) * 255)));
        paint(box(dest, m), *t);
    }
    static void order(Bounds& b) {
        if (b.left > b.right) std::swap(b.left, b.right);
        if (b.top > b.bottom) std::swap(b.top, b.bottom);
    }
    void fill_mask(Call& c, unsigned to, unsigned part) {
        require(state.antialias == 1, wrong_state);
        auto& from = drawable(c.arg(1));
        const auto brush = shader(c, c.arg(2));
        const auto [w, h] = from.size();
        const auto source = maybe<Bounds>(c, part).value_or(Bounds{0, 0, w, h});
        const auto dest = maybe<Bounds>(c, to).value_or(Bounds{0, 0, source.right - source.left, source.bottom - source.top});
        require(finite(source) && finite(dest));
        if (dest.left == dest.right || dest.top == dest.bottom || !determinant(world())) return;
        auto m = box(dest, world());
        auto t = texture(c, from, dest, source, true, 255);
        t->opaque = false;
        multiply(m, *t);
        paint(m, *brush);
    }

    // DrawText, DrawTextLayout and DrawGlyphRun. Drawing effects and inline
    // objects may call the program.
    void draw_text(Call& c, Word slot) {
        const bool layout = slot == 28, run = slot == 29 || slot == 82, described = slot == 82;
        auto ink = shader(c, c.arg(slot == 27 ? 5 : described ? 4 : 3));
        const auto options = run ? 1 : Word(c.arg(layout ? 4 : 6));
        const auto measuring = layout ? 0 : Word(c.arg(described ? 5 : run ? 4 : 7));
        require(!(options & ~31u) && measuring <= 2);
        const auto m = world();
        if (!usable(m) || !determinant(m)) return;
        // The rendering mode of the parameters must suit the antialiasing.
        const auto rendering = text ? Word(invoke(c, text, 7)) : 0;
        enum { automatic, cleartype, grayscale, aliased };
        const auto smoothing = state.text_antialias;
        require(rendering == 0 || rendering == 6 ? !(rendering && smoothing == cleartype)
                                                 : smoothing == automatic || (rendering == 1) == (smoothing == aliased));
        DirectWrite::View view{{float(m.a), float(m.b), float(m.c), float(m.d), float(m.tx), float(m.ty)}, 0, 0, !(options & 1),
                               smoothing == aliased || (smoothing == automatic && rendering == 1)};
        const auto length = Word(c.arg(2));
        require(slot != 27 || length <= (1u << 20));
        auto area = slot == 27 ? read<Bounds>(c, 4) : Bounds{};
        require(finite(area));
        const auto origin = slot == 27 ? Pair{area.left, area.top} : point(c, 1);
        view.x = origin.x;
        view.y = origin.y;
        DirectWrite::Drawing drawn;
        if (slot == 27) {
            drawn = engine.text.draw_text(c, c.arg(1), length, c.arg(3), area.right - area.left, area.bottom - area.top, measuring, view);
        } else {
            drawn = layout ? engine.text.draw_layout(c, c.arg(2), view) : engine.text.draw_run(c, c.arg(2), view);
            area = {origin.x, origin.y, origin.x + drawn.width, origin.y + drawn.height};
        }
        require(!drawn.error, drawn.error);
        if (!canvas) return;
        std::optional<Mask> inside;
        if (options & 2) {
            const auto old = std::exchange(state.antialias, 1);
            inside = box(area, m);
            state.antialias = old;
        }
        for (auto& part : drawn.layers) {
            const auto* own = engine.find<Brush>(part.effect);
            const auto other = own ? shader(c, part.effect) : nullptr;
            Mask m2{{part.x, part.y, part.x + part.width, part.y + part.height}, std::move(part.coverage)};
            if (inside) {
                for (int y = m2.area.top; y < m2.area.bottom; ++y)
                    for (int x = m2.area.left; x < m2.area.right; ++x)
                        if (!inside->area.contains(x, y) || (inside->row(y) && !inside->row(y)[x - inside->area.left])) m2.row(y)[x - m2.area.left] = 0;
            }
            paint(m2, other ? *other : *ink);
        }
    }

    void push_layer(Call& c) {
        struct Parameters { Bounds bounds; Va geometry; Word antialias; Matrix transform; float opacity; Va brush; Word options, pad; };
        static_assert(sizeof(Parameters) == 72);
        const auto p = read<Parameters>(c, 1);
        const auto m = world();
        const auto clip = canvas->clip();
        auto mask = d2d::mask(bounding(m, p.bounds), false, clip);
        if (p.geometry) {
            auto& g = engine.get<Geometry>(p.geometry);
            require(g.factory.get() == factory.get(), wrong_factory);
            const auto old = std::exchange(state.antialias, p.antialias);
            const auto by = CGAffineTransformConcat(affine(p.transform), m);
            auto shape = cover(g.outline(Part::Fill).get(), g.winding(), by);
            state.antialias = old;
            shape.fill();
            // Both, over the area they share.
            Mask both{cut(shape.area, mask.area), {}};
            both.fill();
            for (int y = both.area.top; y < both.area.bottom; ++y)
                for (int x = both.area.left; x < both.area.right; ++x) {
                    const Word a = shape.row(y)[x - shape.area.left], b = mask.row(y) ? mask.row(y)[x - mask.area.left] : 255;
                    both.row(y)[x - both.area.left] = std::uint8_t(b == 255 ? a : scaled(a, b));
                }
            mask = std::move(both);
        }
        if (!(p.opacity >= 1)) multiply(mask, *solid(Word(std::lround(std::clamp(p.opacity, 0.f, 1.f) * 255)) << 24));
        if (p.brush) multiply(mask, *shader(c, p.brush));
        auto* layer = engine.maybe<Layer>(c.arg(2));
        require(!layer || !layer->used, layer_in_use);
        canvas->push_layer(std::move(mask));
        if (layer) layer->used = true;
        layers.emplace_back(layer);
    }

    // ---- Creation

    // Without one of its own a bitmap has the resolution of the target.
    Pair own_dpi(Pair wanted) const { return wanted.x || wanted.y ? wanted : dpi; }
    void adopt(Bitmap& b) { b.domain = domain; b.home = device; }
    Word create_bitmap(Call& c, bool extended) {
        const auto out = 5u;
        put(c, out, Va{});
        BitmapProperties1 p{};
        if (extended) p = maybe<BitmapProperties1>(c, 4).value_or(p);
        else { const auto q = read<BitmapProperties>(c, 4); p.pixel = q.pixel; p.dpi = q.dpi; }
        if (extended && !p.pixel.format && !c.arg(4)) p.pixel = format();
        require(!(p.options & ~15u));
        const auto kind = p.options & ~gdi_shared;
        require(p.options == 0 || kind == can_target || kind == (can_target | no_draw) || p.options == (no_draw | cpu_read));
        auto b = make_bitmap(c, engine, factory, std::bit_cast<UintPair>(c.arg(1)), c.arg(2), Word(c.arg(3)), p.pixel, own_dpi(p.dpi), p.options);
        adopt(*b);
        return give(c, out, std::move(b));
    }
    Word shared_bitmap(Call& c) {
        put(c, 4, Va{});
        const auto id = read<Guid>(c, 1);
        const auto props = maybe<BitmapProperties>(c, 3);
        Ref<Bitmap> out;
        if (id == Guid{0xa2296057, 0xea42, 0x4099, {0x98, 0x3b, 0x53, 0x9f, 0xb6, 0x50, 0x54, 0x26}}) {
            auto& source = engine.get<Bitmap>(c.arg(2));
            require(source.factory.get() == factory.get(), wrong_factory);
            require(source.domain == domain, unsupported);
            auto wanted = props ? props->pixel : source.format;
            if (!wanted.format) wanted.format = source.format.format;
            if (!wanted.alpha) wanted.alpha = source.format.alpha;
            require(wanted.format == source.format.format, pixel_format);
            source.refresh(c);
            out = make_bitmap(c, engine, factory, {}, 0, 0, wanted, props ? props->dpi : source.dpi, source.options);
            out->pixels = source.pixels;
            if (source.backing == Bitmap::Surface || (source.home && source.home->dxgi)) {
                // Both stay the same surface.
                if (source.backing == Bitmap::Memory) source.share(c);
                invoke(c, source.handle, 1);
                out->handle = source.handle;
                out->backing = Bitmap::Surface;
                out->seen = source.seen;
            }
        } else if (id == Guid{0xcafcb56c, 0x6ac3, 0x4889, {0xbf, 0x47, 0x9e, 0x23, 0xbb, 0xd2, 0x60, 0xec}} || // IDXGISurface to IDXGISurface2
                   id == Guid{0x4ae63092, 0x6327, 0x4c1b, {0x80, 0xae, 0xbf, 0xe1, 0x2e, 0xa3, 0x2b, 0x86}} ||
                   id == Guid{0xaba496dd, 0xb617, 0x4cb8, {0xa8, 0x66, 0xbc, 0x44, 0xd7, 0xeb, 0x1f, 0xa2}}) {
            require(!props || props->pixel.alpha, pixel_format);
            out = bitmap_on_surface(c, engine, factory, c.arg(2), props ? props->pixel : Format{0, premultiplied}, props ? props->dpi : Pair{}, std::nullopt);
        } else if (id == Guid{0x00000123, 0xa8f2, 0x4877, {0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94}}) { // IWICBitmapLock
            Scratch memory(engine.vm, 16);
            const auto lock = c.arg(2);
            invoke(c, lock, 3, {memory.at, memory.at + 4});
            const auto size = c.memory.read<UintPair>(memory.at);
            invoke(c, lock, 4, {memory.at});
            const auto pitch = c.memory.read<Word>(memory.at);
            invoke(c, lock, 5, {memory.at, memory.at + 8});
            const auto bits = c.memory.read<Va>(memory.at + 8);
            const auto p = props.value_or(BitmapProperties{{bgra8, premultiplied}, {}});
            out = make_bitmap(c, engine, factory, size, bits, pitch, p.pixel, p.dpi, 0);
            invoke(c, lock, 1);
            out->lock = lock;
        } else throw Failure{invalid};
        adopt(*out);
        return give(c, 4, std::move(out));
    }
    Word compatible(Call& c) {
        put(c, 5, Va{});
        const auto wanted = maybe<Pair>(c, 1);
        const auto pixels = maybe<UintPair>(c, 2);
        const auto pixel = maybe<Format>(c, 3);
        const auto options = Word(c.arg(4));
        require(!(options & ~1u));
        const auto mine = image ? UintPair{Word(image->pixels->width), Word(image->pixels->height)} : UintPair{};
        auto size = mine;
        auto res = dpi;
        if (wanted) {
            require(wanted->x >= 0 && wanted->y >= 0 && finite(*wanted));
            if (pixels) {
                size = *pixels;
                if (size.x && wanted->x > 0) res.x = float(size.x) * 96 / wanted->x;
                if (size.y && wanted->y > 0) res.y = float(size.y) * 96 / wanted->y;
            } else {
                size = {Word(std::ceil(wanted->x * dpi.x / 96)), Word(std::ceil(wanted->y * dpi.y / 96))};
                if (size.x && size.y) res = {float(size.x) * 96 / wanted->x, float(size.y) * 96 / wanted->y};
            }
        } else if (pixels) size = *pixels;
        auto f = pixel.value_or(format());
        if (!f.format) f.format = format().format;
        if (!f.alpha) f.alpha = f.format == a8 ? Word(premultiplied) : pixel ? Word(premultiplied) : format().alpha;
        require(f.format, pixel_format);
        auto p = props;
        p.pixel = f;
        p.usage = options ? 2 : 0;
        auto target = engine.make<Target>(factory, OffscreenTable, p, domain);
        target->image = make_bitmap(c, engine, factory, size, 0, 0, f, res, options ? can_target | gdi_shared : can_target);
        adopt(*target->image);
        target->dpi = res;
        target->device = device;
        return give(c, 5, std::move(target));
    }

    Format format() const { return image ? image->format : faces[0] == DcTable ? props.pixel : Format{}; }

    // ---- GDI

    Va gdi_call(Call& c, Word slot) {
        if (slot == 3) {           // GetDC
            put(c, 2, Va{});
            require(bool(image), wrong_state);
            require(props.usage & 2 || image->options & gdi_shared, not_gdi);
            require(drawing && canvas && !lent.dc, wrong_state);
            image->refresh(c);
            const auto w = image->pixels->width, h = image->pixels->height;
            Scratch memory(engine.vm, 64);
            c.memory.write(memory.at, std::array<int, 11>{40, w, -h, 0x200001});
            lent.dc = engine.user(c, "CreateCompatibleDC", {0});
            lent.bitmap = engine.user(c, "CreateDIBSection", {lent.dc, memory.at, 0, memory.at + 48, 0, 0});
            lent.bits = c.memory.read<Va>(memory.at + 48);
            require(lent.dc && lent.bitmap && lent.bits, no_memory);
            lent.old = engine.user(c, "SelectObject", {lent.dc, lent.bitmap});
            std::vector<Word> line(std::size_t(w), 0);
            Bitmap& b = *image;
            for (int y = 0; y < h; ++y) {
                if (Word(c.arg(1)) == 0) swap(std::as_const(*b.pixels).row(y), line);
                c.memory.write(lent.bits + std::size_t(y) * std::size_t(w) * 4, line.data(), line.size() * 4);
            }
            put(c, 2, lent.dc);
            return 0;
        }
        if (slot != 4) return unimplemented;
        require(lent.dc != 0, wrong_state);
        const auto w = image->pixels->width, h = image->pixels->height;
        const auto r = cut(maybe<Rect>(c, 1).value_or(Rect{0, 0, w, h}), {0, 0, w, h});
        engine.user(c, "GdiFlush", {});
        const auto row = std::size_t(w);
        std::vector<Word> line(row), swapped(row);
        for (int y = r.top; y < r.bottom; ++y) {
            c.memory.read(lent.bits + std::size_t(y) * std::size_t(w) * 4, line.data(), line.size() * 4);
            swap(line, swapped);
            if (image->opaque()) for (auto& v : swapped) v |= 0xff000000u;
            std::copy(swapped.begin() + r.left, swapped.begin() + r.right, image->pixels->row(y).begin() + r.left);
        }
        if (canvas && !r.empty()) canvas->changed = canvas->changed.empty() ? r : Rect{0, 0, w, h};
        engine.user(c, "SelectObject", {lent.dc, lent.old});
        engine.user(c, "DeleteDC", {lent.dc});
        engine.user(c, "DeleteObject", {lent.bitmap});
        lent = {};
        return 0;
    }
    static void swap(std::span<const Word> from, std::span<Word> to) {
        for (std::size_t i = 0; i < to.size(); ++i) to[i] = (from[i] & 0xff00ff00u) | (from[i] & 255) << 16 | ((from[i] >> 16) & 255);
    }

    // ---- Methods

    Va call(Call& c, Table table, Word slot) override;
    Va own_call(Call& c, Table table, Word slot);
    Va context_call(Call& c, Word slot);
    void draw(Call& c, Word slot);

    void set_text(Call& c, Va& to, Va value) {
        if (value) invoke(c, value, 1);
        if (to) engine.dropped.push_back(to);
        to = value;
    }
    bool supported(const Properties& p) const {
        const auto here = format();
        const auto usable_format = p.pixel.format == 0 || p.pixel.format == here.format;
        const auto usable_alpha = p.pixel.alpha == 0 || p.pixel.alpha == here.alpha;
        const auto usage = faces[0] == DcTable ? props.usage | 2 : props.usage;
        return p.type <= 1 && !p.level && usable_format && usable_alpha && (p.usage & usage) == p.usage;
    }
};

// Where drawing does nothing but keep the error for Flush or EndDraw.
bool is_drawing(Word slot) { return slot >= 15 && slot <= 48 && slot != 33 && slot != 35 && slot != 42; }

void Target::draw(Call& c, Word slot) {
    if (error) return;
    require(drawing, wrong_state);
    require(canvas.has_value(), wrong_state); // no target
    if (image->stale) {
        // An unclipped Clear replaces everything.
        if (slot == 47 && !canvas->open()) image->stale = false;
        else image->load(c);
    }
    switch (slot) {
    case 15: case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23: draw_shape(c, slot); break;
    case 24: {
        require(state.antialias == 1, wrong_state);
        auto& mesh = engine.get<Mesh>(c.arg(1));
        require(mesh.factory.get() == factory.get(), wrong_factory);
        require(mesh.state == Mesh::Closed, wrong_state);
        const auto brush = shader(c, c.arg(2));
        auto* path = CGPathCreateMutable();
        const auto held = own(path);
        for (std::size_t i = 0; i + 2 < mesh.corners.size(); i += 3) {
            auto p = mesh.corners[i], q = mesh.corners[i + 1], r = mesh.corners[i + 2];
            if ((q.x - p.x) * (r.y - p.y) < (q.y - p.y) * (r.x - p.x)) std::swap(q, r);
            CGPathMoveToPoint(path, nullptr, p.x, p.y);
            CGPathAddLineToPoint(path, nullptr, q.x, q.y);
            CGPathAddLineToPoint(path, nullptr, r.x, r.y);
            CGPathCloseSubpath(path);
        }
        paint(cover(path, true, world()), *brush);
        break;
    }
    case 25: require(Word(c.arg(3)) <= 2); fill_mask(c, 4, 5); break;
    case 26: case 85:
        require(Word(c.arg(4)) <= (slot == 26 ? 1u : 5u));
        require(slot == 26 || !c.arg(6), unsupported);
        draw_bitmap(c, drawable(c.arg(1)), maybe<Bounds>(c, 2), c.fp<float>(3), Word(c.arg(4)), maybe<Bounds>(c, 5));
        break;
    case 27: case 28: case 29: case 82: draw_text(c, slot); break;
    case 40: case 86: push_layer(c); break;
    case 41:
        canvas->pop(true);
        if (layers.back()) layers.back()->used = false;
        layers.pop_back();
        break;
    case 45: {
        const auto b = read<Bounds>(c, 1);
        const auto mode = Word(c.arg(2));
        require(mode <= 1);
        Box area{};
        if (b.left < b.right && b.top < b.bottom) area = bounding(world(), b);
        canvas->push(area, mode != 0);
        break;
    }
    case 46: canvas->pop(false); break;
    case 47: {
        auto color = maybe<Color>(c, 1).value_or(Color{});
        if (image->opaque()) color.a = 1;
        canvas->clear(premultiply(color));
        break;
    }
    case 83: {
        const auto offset = maybe<Pair>(c, 2).value_or(Pair{});
        const auto part = maybe<Bounds>(c, 3);
        const auto mode = Word(c.arg(5));
        require(Word(c.arg(4)) <= 5 && mode <= 12);
        // Other composite modes and images with more than pixels.
        require(mode == 0 || mode == 9 || mode == 10, unimplemented);
        auto* from = engine.find<Bitmap>(c.arg(1));
        require(from != nullptr);
        const auto [w, h] = from->size();
        auto p = part.value_or(Bounds{0, 0, w, h});
        order(p);
        const auto old = state.blend;
        if (mode == 10) state.blend = source_copy;
        if (mode == 9) state.blend = blend_add;
        draw_bitmap(c, *from, Bounds{offset.x, offset.y, offset.x + p.right - p.left, offset.y + p.bottom - p.top}, 1, Word(c.arg(4)), p, true);
        state.blend = old;
        break;
    }
    case 91: fill_mask(c, 3, 4); break;
    case 94: {
        auto& r = engine.get<Realization>(c.arg(1));
        const auto brush = shader(c, c.arg(2));
        paint(cover(r.outline.get(), r.winding, world()), *brush);
        break;
    }
    default: throw Failure{unimplemented};
    }
}

Va Target::call(Call& c, Table table, Word slot) {
    if (table == InteropTable) return gdi_call(c, slot);
    const bool later = table == ContextTable && slot >= 57;
    const bool draws = later ? (slot >= 82 && slot <= 86) || slot == 91 || slot == 94
                             : slot < 57 && is_drawing(slot);
    try {
        if (later && !draws) return context_call(c, slot);
        if (!later && !draws) return own_call(c, table, slot);
        switch (later ? 0 : slot) {
        case 30: {
            const auto m = read<Matrix>(c, 1);
            require(m.valid());
            state.transform = m;
            break;
        }
        case 31: put(c, 1, state.transform); break;
        case 32: case 34: {
            const auto mode = Word(c.arg(1));
            if (mode > (slot == 32 ? 1u : 3u)) { if (drawing) fail(invalid); break; }
            (slot == 32 ? state.antialias : state.text_antialias) = mode;
            break;
        }
        case 36: set_text(c, text, c.arg(1)); break;
        case 37:
            if (text) invoke(c, text, 1);
            put(c, 1, text);
            break;
        case 38: state.tag1 = c.arg(1); state.tag2 = c.arg(2); break;
        case 39:
            if (c.arg(1)) put(c, 1, state.tag1);
            if (c.arg(2)) put(c, 2, state.tag2);
            break;
        case 43: case 44: {
            // What is no state block is ignored.
            auto* block = engine.find<StateBlock>(c.arg(1));
            if (!block) break;
            (slot == 43 ? block->state : state) = slot == 43 ? state : block->state;
            if (slot == 43) set_text(c, block->text, text);
            else set_text(c, text, block->text);
            break;
        }
        case 48: begin(c); break;
        default: draw(c, slot);
        }
    }
    catch (const Failure& e) { if (!draws) throw; fail(e.code); }
    catch (const MemoryFault&) { if (!draws) throw; fail(bad_pointer); }
    catch (const std::bad_alloc&) { if (!draws) throw; fail(no_memory); }
    return 0;
}

Va Target::own_call(Call& c, Table table, Word slot) {
    const auto pixels = image ? UintPair{Word(image->pixels->width), Word(image->pixels->height)} : UintPair{};
    switch (slot) {
    case 4: return create_bitmap(c, false);
    case 5: {
        put(c, 3, Va{});
        const auto p = maybe<BitmapProperties>(c, 2);
        auto b = bitmap_from_wic(c, engine, factory, c.arg(1), p ? std::optional(p->pixel) : std::nullopt, own_dpi(p ? p->dpi : Pair{}), 0);
        adopt(*b);
        return give(c, 3, std::move(b));
    }
    case 6: return shared_bitmap(c);
    case 7: case 9: case 10: case 11: return make_brush(c, engine, factory, domain, slot, false);
    case 8: {
        put(c, 3, Va{});
        const auto ink = read<Color>(c, 1);
        return give(c, 3, engine.make<Solid>(factory, domain, brush_properties(c, 2), ink));
    }
    case 12: return compatible(c);
    case 13: return give(c, 2, engine.make<Layer>(factory, maybe<Pair>(c, 1).value_or(Pair{})));
    case 14: return give(c, 1, engine.make<Mesh>(factory));
    case 33: return state.antialias;
    case 35: return state.text_antialias;
    case 42: return finish(c, false);
    case 49: return finish(c, true);
    case 50: return record(c, format());
    case 51: {
        const Pair value{c.fp<float>(1), c.fp<float>(2)};
        if (!value.x && !value.y) dpi = {96, 96};
        else if (value.x > 0 && value.y > 0 && finite(value)) dpi = value;
        return 0;
    }
    case 52: put(c, 1, dpi.x); put(c, 2, dpi.y); return 0;
    case 53: return record(c, state.unit ? Pair{float(pixels.x), float(pixels.y)} : Pair{pixels.x * 96.f / dpi.x, pixels.y * 96.f / dpi.y});
    case 54: return record(c, pixels);
    case 55: return max_side;
    case 56: return supported(read<Properties>(c, 1));
    default: break;
    }
    if (table == DcTable && slot == 57) {
        const auto r = read<Rect>(c, 2);
        require(!drawing, wrong_state);
        const auto w = std::int64_t(r.right) - r.left, h = std::int64_t(r.bottom) - r.top;
        require(w > 0 && w <= max_side && h > 0 && h <= max_side && engine.gui.with_dc(c.arg(1), [](const auto&, auto&) {}));
        require(engine.user(c, "GetObjectType", {c.arg(1)}) != 4); // OBJ_METADC
        // The pixels are kept from one paint to the next.
        if (!image || image->pixels->width != w || image->pixels->height != h) {
            image = make_bitmap(c, engine, factory, {Word(w), Word(h)}, 0, 0, props.pixel, dpi, can_target | no_draw | gdi_shared);
            adopt(*image);
        }
        image->backing = Bitmap::Dc;
        image->handle = c.arg(1);
        image->area = r;
        return 0;
    }
    if (table == WindowTable) switch (slot) {
    case 57: return engine.user(c, "IsWindowVisible", {window}) ? 0 : 1; // D2D1_WINDOW_STATE_OCCLUDED
    case 58: {
        const auto size = read<UintPair>(c, 1);
        require(size.x <= Word(max_side) && size.y <= Word(max_side));
        if (image && size == pixels) return 0;
        auto next = make_bitmap(c, engine, factory, size, 0, 0, props.pixel, dpi, can_target | no_draw);
        next->backing = Bitmap::Window;
        next->handle = window;
        adopt(*next);
        image = std::move(next);
        if (drawing) aim();
        return 0;
    }
    case 59: return window;
    default: break;
    }
    if (table == OffscreenTable && slot == 57) return give(c, 1, image);
    return unimplemented;
}

Va Target::context_call(Call& c, Word slot) {
    switch (slot) {
    case 57: return create_bitmap(c, true);
    case 58: {
        put(c, 3, Va{});
        const auto p = maybe<BitmapProperties1>(c, 2);
        auto b = bitmap_from_wic(c, engine, factory, c.arg(1), p ? std::optional(p->pixel) : std::nullopt, own_dpi(p ? p->dpi : Pair{}), p ? p->options : 0);
        adopt(*b);
        return give(c, 3, std::move(b));
    }
    case 62: {
        put(c, 3, Va{});
        const auto p = maybe<BitmapProperties1>(c, 2);
        auto b = bitmap_on_surface(c, engine, factory, c.arg(1), p ? p->pixel : Format{}, p ? p->dpi : Pair{},
                                   p ? std::optional(p->options) : std::nullopt);
        adopt(*b);
        return give(c, 3, std::move(b));
    }
    case 63: put(c, 2, Va{}); return no_effect;
    case 64: return make_brush(c, engine, factory, domain, 9, true);
    case 65: return make_image_brush(c, engine, factory, domain);
    case 66: return make_brush(c, engine, factory, domain, 7, true);
    case 68: { const auto f = Word(c.arg(1)); return f == rgba8 || f == bgra8 || f == a8; }
    case 69: return Word(c.arg(1)) <= 2;
    case 70: case 71: {
        auto& of = engine.get<Bitmap>(c.arg(1));
        const auto [w, h] = state.unit ? Pair{float(of.pixels->width), float(of.pixels->height)} : of.size();
        Box b{0, 0, w, h};
        if (slot == 71) b = bounding(affine(state.transform), {0, 0, w, h});
        put(c, 2, Bounds{float(b.left), float(b.top), float(b.right), float(b.bottom)});
        return 0;
    }
    case 73: return give(c, 1, device);
    case 74: {
        auto* next = engine.maybe<Bitmap>(c.arg(1));
        if (next && !(next->options & can_target)) { fail(invalid_target); return 0; }
        if (next && (next->domain != domain || next->factory.get() != factory.get())) { fail(wrong_domain); return 0; }
        if (drawing && !error) publish(c);
        image = Ref<Bitmap>(next);
        if (drawing) {
            aim();
            if (image && image->backing == Bitmap::Surface) image->stale = true;
        }
        return 0;
    }
    case 75: return give(c, 1, image);
    case 76: rendering = read<std::array<Word, 3>>(c, 1); return 0;
    case 77: put(c, 1, rendering); return 0;
    case 78: if (Word(c.arg(1)) <= 4) state.blend = Word(c.arg(1)); return 0;
    case 79: return state.blend;
    case 80: if (Word(c.arg(1)) <= 1) state.unit = Word(c.arg(1)); return 0;
    case 81: return state.unit;
    case 92: case 93: {
        const bool wide = slot == 93;
        const unsigned out = wide ? 5 : 3;
        put(c, out, Va{});
        Ref<Geometry> g(&engine.get<Geometry>(c.arg(1)));
        require(g->factory.get() == factory.get(), wrong_factory);
        auto path = wide ? stroke(g->figures(), positive(c, 3), style(c.arg(4))) : g->outline(Part::Fill);
        const bool rule = wide || g->winding();
        return give(c, out, engine.make<Realization>(factory, std::move(g), std::move(path), rule));
    }
    default: return unimplemented;
    }
}

Properties checked(Call& c, unsigned i) {
    const auto p = maybe<Properties>(c, i).value_or(Properties{});
    require(p.type <= 2 && finite(p.dpi) && p.dpi.x >= 0 && p.dpi.y >= 0 && !p.dpi.x == !p.dpi.y && p.usage <= 3);
    return p;
}

} // namespace

Bitmap& drawn(Engine& e, Va target) {
    auto& t = e.get<Target>(target);
    require(bool(t.image), recreate);
    return *t.image;
}

Word make_target(Call& c, Engine& e, Ref<Factory> f, Word slot) {
    const unsigned out = slot == 16 ? 2 : 3;
    put(c, out, Va{});
    auto p = checked(c, slot == 16 || slot == 14 ? 1 : 2);
    // Everything here is drawn in software.
    require(p.type != 2 || slot == 15, no_hardware);
    require(slot == 15 || !p.level, unsupported);
    const auto res = p.dpi.x ? p.dpi : Pair{96, 96};
    const auto start = [&](Table table) {
        auto t = e.make<Target>(f, table, p, f->domain);
        t->dpi = res;
        t->device = e.make<Device>(f, 0);
        t->device->domain = f->domain;
        return t;
    };
    if (slot == 16) {
        require(p.pixel.format == bgra8 && (p.pixel.alpha == premultiplied || p.pixel.alpha == ignored), pixel_format);
        return give(c, out, start(DcTable));
    }
    if (slot == 14) {
        struct WindowProperties { Va window; UintPair size; Word options, pad; };
        auto w = read<WindowProperties>(c, 2);
        require(e.user(c, "IsWindow", {w.window}) != 0);
        if (!p.pixel.format) p.pixel.format = bgra8;
        if (!p.pixel.alpha) p.pixel.alpha = ignored;
        require((p.pixel.format == bgra8 || p.pixel.format == rgba8) && (p.pixel.alpha == premultiplied || p.pixel.alpha == ignored), pixel_format);
        if (!w.size.x && !w.size.y) {
            Scratch memory(e.vm, 16);
            e.user(c, "GetClientRect", {w.window, memory.at});
            const auto r = c.memory.read<Rect>(memory.at);
            w.size = {Word(std::max(r.right, 1)), Word(std::max(r.bottom, 1))};
        }
        auto t = start(WindowTable);
        t->window = w.window;
        t->image = make_bitmap(c, e, f, w.size, 0, 0, p.pixel, res, can_target | no_draw | (p.usage & 2 ? gdi_shared : 0));
        t->image->backing = Bitmap::Window;
        t->image->handle = w.window;
        t->adopt(*t->image);
        return give(c, out, std::move(t));
    }
    auto t = start(TargetTable);
    if (slot == 15) {
        require(c.arg(1) != 0, bad_pointer);
        t->device = device_of(c, e, f, c.arg(1));
        t->domain = t->device->domain;
    }
    t->image = slot == 13 ? bitmap_on_wic(c, e, f, c.arg(1), p.pixel, res)
                          : bitmap_on_surface(c, e, f, c.arg(1), p.pixel, res, std::nullopt);
    if (slot == 15) {
        require(!(p.usage & 2) || t->image->options & gdi_shared);
        t->image->options = can_target | no_draw | (p.usage & 2 ? gdi_shared : 0);
    }
    t->adopt(*t->image);
    return give(c, out, std::move(t));
}

Ref<Device> device_of(Call& c, Engine& e, Ref<Factory> f, Va surface) {
    Scratch memory(e.vm, 32);
    c.memory.write(memory.at, Guid{0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}});
    c.memory.write(memory.at + 16, Va{});
    const auto code = Word(invoke(c, surface, 7, {memory.at, memory.at + 16}));
    require(code < 0x80000000u, code);
    const auto dxgi = c.memory.read<Va>(memory.at + 16);
    auto out = e.make<Device>(std::move(f), dxgi);
    for (const auto& [address, entry] : e.objects) {
        const auto* other = dynamic_cast<const Device*>(entry.object);
        if (other && other != out.get() && other->dxgi == dxgi) { out->domain = other->domain; break; }
    }
    return out;
}

Word make_device(Call& c, Engine& e, Ref<Factory> f, Va dxgi, unsigned out) {
    put(c, out, Va{});
    require(dxgi != 0);
    invoke(c, dxgi, 1);
    return give(c, out, e.make<Device>(std::move(f), dxgi));
}

Word make_surface_context(Call& c, Engine& e, Ref<Factory> f, Va surface, Format format, Pair dpi, unsigned out) {
    put(c, out, Va{});
    require(surface != 0);
    auto device = device_of(c, e, f, surface);
    auto t = e.make<Target>(f, ContextTable, Properties{}, device->domain);
    t->device = device;
    t->image = bitmap_on_surface(c, e, f, surface, format, dpi, std::nullopt);
    t->adopt(*t->image);
    t->dpi = t->image->dpi;
    return give(c, out, std::move(t));
}

// ---- Smaller objects

int Layer::face(const Guid& id) const { return id == unknown_id || id == resource_id || id == guid(0x2cd9069b) ? 0 : -1; }
Va Layer::call(Call& c, Table, Word slot) { return slot == 4 ? record(c, size) : Va(unimplemented); }

int StateBlock::face(const Guid& id) const {
    return id == unknown_id || id == resource_id || id == Guid{0x28506e39, 0xebf6, 0x46a1, {0xbb, 0x47, 0xfd, 0x85, 0x56, 0x5a, 0xb9, 0x57}} ||
           id == Guid{0x689f1f85, 0xc72e, 0x4e33, {0x8f, 0x19, 0x85, 0x75, 0x4e, 0xfd, 0x5a, 0xce}} ? 0 : -1;
}
Va StateBlock::call(Call& c, Table, Word slot) {
    static_assert(sizeof(DrawingState) == 56);
    switch (slot) {
    case 4: c.memory.write(c.arg(1), &state, 48); return 0;
    case 5: c.memory.read(c.arg(1), &state, 48); return 0;
    case 6:
        if (c.arg(1)) invoke(c, c.arg(1), 1);
        if (text) engine.dropped.push_back(text);
        text = c.arg(1);
        return 0;
    case 7:
        if (text) invoke(c, text, 1);
        put(c, 1, text);
        return 0;
    case 8: put(c, 1, state); return 0;
    case 9: state = read<DrawingState>(c, 1); return 0;
    default: return unimplemented;
    }
}

int Device::face(const Guid& id) const {
    return id == unknown_id || id == resource_id || id == Guid{0x47dd575d, 0xac05, 0x4cdd, {0x80, 0x49, 0x9b, 0x02, 0xcd, 0x16, 0xf4, 0x4c}} ||
           id == Guid{0xd21768e1, 0x23a4, 0x4823, {0xa1, 0x4b, 0x7c, 0x3e, 0xba, 0x85, 0xd6, 0x58}} ? 0 : -1;
}
Va Device::call(Call& c, Table, Word slot) {
    switch (slot) {
    case 4: case 11: {
        put(c, 2, Va{});
        require(Word(c.arg(1)) <= 1);
        auto t = engine.make<Target>(factory, ContextTable, Properties{}, domain);
        t->device = Ref<Device>(this);
        return give(c, 2, std::move(t));
    }
    case 6: texture_memory = c.arg(1); return 0;
    case 7: return texture_memory;
    case 8: return 0;              // nothing is kept
    case 9: return 0;              // D2D1_RENDERING_PRIORITY_NORMAL
    case 10: return 0;
    default: return unimplemented;
    }
}

} // namespace transmute::win64::d2d
