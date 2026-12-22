#include "win64/gui/dwrite_render.hpp"

#include "win64/gui/font.hpp"

#include <algorithm>
#include <limits>

namespace transmute::win64::dwrite {
namespace {

namespace fonts = offscreen::fonts;
using sfnt::tag;

constexpr Word unsupported_operation = 0x88985009u, bad_state = 0x8007139fu;
constexpr Facet recorder_facets[]{{"Recorder", 10}};
constexpr Interface recorder_ids[]{{iid::text_renderer, 0}, {iid::pixel_snapping, 0}};
constexpr Class recorder_class{recorder_facets, recorder_ids};
constexpr Facet params_facets[]{{"RenderingParams", 11}};
constexpr Interface params_ids[]{{iid::rendering_params, 0}, {iid::rendering_params1, 0}, {iid::rendering_params2, 0}, {iid::rendering_params3, 0}};
constexpr Class params_class{params_facets, params_ids};
constexpr Facet analysis_facets[]{{"GlyphRunAnalysis", 6}};
constexpr Interface analysis_ids[]{{iid::glyph_run_analysis, 0}};
constexpr Class analysis_class{analysis_facets, analysis_ids};
constexpr Facet color_facets[]{{"ColorEnumerator", 6}};
constexpr Interface color_ids[]{{iid::color_glyph_run_enumerator, 0}, {iid::color_glyph_run_enumerator1, 0}};
constexpr Class color_class{color_facets, color_ids};
constexpr Facet interop_facets[]{{"GdiInterop", 12}};
constexpr Interface interop_ids[]{{iid::gdi_interop, 0}, {iid::gdi_interop1, 0}};
constexpr Class interop_class{interop_facets, interop_ids};
constexpr Facet target_facets[]{{"BitmapRenderTarget", 14}};
constexpr Interface target_ids[]{{iid::bitmap_render_target, 0}, {iid::bitmap_render_target1, 0}, {iid::bitmap_render_target2, 0}};
constexpr Class target_class{target_facets, target_ids};
constexpr Facet queue_facets[]{{"DownloadQueue", 9}};
constexpr Interface queue_ids[]{{iid::font_download_queue, 0}};
constexpr Class queue_class{queue_facets, queue_ids};

struct Box { std::int32_t left{}, top{}, right{}, bottom{}; bool empty() const { return left >= right || top >= bottom; } };

// Whole device pixels for glyphs laid out with GDI's integral widths.
void snap_origins(Glyphs& run, const Matrix& m) {
    if (m.xy != 0 || m.yx != 0 || m.xx == 0 || m.yy == 0) return;
    for (auto& p : run.origins) {
        p.x = float((std::floor(p.x * m.xx + m.dx + .5) - m.dx) / m.xx);
        p.y = float((std::floor(p.y * m.yy + m.dy + .5) - m.dy) / m.yy);
    }
}

// Spreads each subpixel over its neighbours so that thin stems stay grey.
void soften(Raster& r) {
    const auto across = std::size_t(r.width) * 3;
    std::vector<Byte> row(across);
    for (int y = 0; y < r.height; ++y) {
        auto* line = r.coverage.data() + std::size_t(y) * across;
        std::copy_n(line, across, row.begin());
        for (std::size_t x = 0; x < across; ++x)
            line[x] = Byte((unsigned(x ? row[x - 1] : 0) + row[x] + (x + 1 < across ? row[x + 1] : 0) + 1) / 3);
    }
}

// Drops blank rows and columns around a raster.
void trim(Raster& r, unsigned samples) {
    int left = r.width, right = 0, top = r.height, bottom = 0;
    const auto across = std::size_t(r.width) * samples;
    for (int y = 0; y < r.height; ++y)
        for (int x = 0; x < r.width; ++x)
            for (unsigned s = 0; s < samples; ++s)
                if (r.coverage[std::size_t(y) * across + std::size_t(x) * samples + s]) {
                    left = std::min(left, x);
                    right = std::max(right, x + 1);
                    top = std::min(top, y);
                    bottom = std::max(bottom, y + 1);
                }
    if (left >= right) { r = {}; return; }
    Raster out{r.x + left, r.y + top, right - left, bottom - top, {}};
    for (int y = top; y < bottom; ++y) {
        const auto* line = r.coverage.data() + std::size_t(y) * across;
        out.coverage.insert(out.coverage.end(), line + std::size_t(left) * samples, line + std::size_t(right) * samples);
    }
    r = std::move(out);
}

} // namespace

Glyphs run_glyphs(DesignPtr design, unsigned simulations, double em, bool sideways, bool rtl, std::vector<Short> glyphs,
                  std::span<const float> advances, std::span<const Offset> offsets, Point origin) {
    Glyphs out{std::move(design), simulations, em, sideways, std::move(glyphs), {}};
    const double scale = em / out.design->units;
    double pen = origin.x;
    for (std::size_t i = 0; i < out.glyphs.size(); ++i) {
        GlyphMetrics m;
        if (sideways) m = out.design->glyph_metrics(out.glyphs[i], simulations);
        const double step = !advances.empty() ? advances[i] : sideways ? m.height * scale : out.design->advance(out.glyphs[i]) * scale;
        if (rtl) pen -= step;
        double x = pen, y = origin.y;
        if (sideways) { x += m.origin * scale; y += m.advance * scale / 2; }
        if (!offsets.empty()) {
            x += rtl ? -offsets[i].advance : offsets[i].advance;
            y -= offsets[i].ascender;
        }
        out.origins.push_back({float(x), float(y)});
        if (!rtl) pen += step;
    }
    return out;
}

Glyphs read_run(Host& h, Call& c, Va address, Point origin) {
    if (!address) throw Failure{invalid};
    const auto run = c.memory.read<RunHeader>(address);
    const auto& face = h.get<FontFace>(run.face);
    if (!std::isfinite(run.em) || run.em < 0) throw Failure{invalid};
    auto glyphs = array<Short>(c, run.glyphs, run.count);
    const auto advances = run.advances ? array<float>(c, run.advances, run.count) : std::vector<float>{};
    const auto offsets = run.offsets ? array<Offset>(c, run.offsets, run.count) : std::vector<Offset>{};
    return run_glyphs(face.design, face.simulations(), run.em, run.sideways != 0, run.level & 1, std::move(glyphs), advances, offsets, origin);
}

// ---------------------------------------------------------------- recorder

Recorder::Recorder(Host& h, bool s, const Matrix& m, float p) : Object(h, recorder_class), snap(s), matrix(m), pixels(p) {}

Recorder::Item& Recorder::item(Call& c, Va effect) {
    if (items.empty() || items.back().effect.get() != effect) items.push_back({{}, {}, Com(host, c, effect)});
    return items.back();
}
void Recorder::run(Call& c, Glyphs glyphs, Va effect) { item(c, effect).runs.push_back(std::move(glyphs)); }
void Recorder::bar(Call& c, const Bar& bar, Va effect) { item(c, effect).bars.push_back(bar); }

Va Recorder::method(Call& c, unsigned, unsigned slot) {
    switch (slot) {
    case 3: put(c, 2, Word(!snap)); return ok;
    case 4: put(c, 2, matrix); return ok;
    case 5: put(c, 2, pixels); return ok;
    case 6: run(c, read_run(host, c, c.arg(5), {real(c, 2), real(c, 3)}), c.arg(7)); return ok;
    case 7: case 8: { // underline or strikethrough: width, thickness, offset
        if (!c.arg(4)) return invalid;
        const auto rule = c.memory.read<std::array<float, 3>>(c.arg(4));
        const double x = real(c, 2), y = double(real(c, 3)) + rule[2];
        bar(c, {x, y, x + rule[0], y + rule[1]}, c.arg(5));
        return ok;
    }
    case 9:
        if (!c.arg(4)) return invalid;
        return Com::invoke_fp(c, c.arg(4), 3, {c.arg(1), address, bits(real(c, 2)), bits(real(c, 3)), word(c, 5), word(c, 6), c.arg(7)}, 1 << 3);
    default: return unsupported;
    }
}

// ---------------------------------------------------- rendering parameters

RenderingParams::RenderingParams(Host& h) : Object(h, params_class) {}

Va RenderingParams::method(Call& c, unsigned, unsigned slot) {
    switch (slot) {
    case 3: c.return_float(gamma); return 0;
    case 4: c.return_float(contrast); return 0;
    case 5: c.return_float(level); return 0;
    case 6: return geometry;
    case 7: return mode == 7 ? 5 : mode;
    case 8: c.return_float(gray); return 0;
    case 9: return grid;
    case 10: return mode;
    default: return unsupported;
    }
}

Word create_rendering_params(Host& h, Call& c, unsigned slot) {
    const unsigned out = slot == 10 ? 1 : slot == 11 ? 2 : slot == 12 ? 6 : slot == 25 ? 7 : 8;
    put(c, out, Va{});
    auto p = h.make<RenderingParams>();
    if (slot >= 12) {
        const bool gray = slot != 12;
        p->gamma = real(c, 1);
        p->contrast = real(c, 2);
        if (gray) p->gray = real(c, 3);
        p->level = real(c, gray ? 4 : 3);
        p->geometry = word(c, gray ? 5 : 4);
        p->mode = word(c, gray ? 6 : 5);
        if (slot >= 29) p->grid = word(c, 7);
        if (!(p->gamma > 0) || !(p->contrast >= 0) || !(p->gray >= 0) || !(p->level >= 0) || p->geometry > 2 ||
            p->mode > (slot == 32 ? 7 : 6) || p->grid > 2) return invalid;
    }
    return give(c, out, std::move(p));
}

// ---------------------------------------------------------------- analysis

namespace {

class Analysis final : public Object {
public:
    Glyphs run;
    Matrix matrix;
    Word mode;
    bool gray;                      // one sample a pixel
    std::optional<Raster> raster;
    Analysis(Host& h, Glyphs r, const Matrix& m, Word mode_, bool grayscale)
        : Object(h, analysis_class), run(std::move(r)), matrix(m), mode(mode_), gray(grayscale || mode_ == 1) {}
    const Raster& pixels() {
        if (raster) return *raster;
        raster = rasterize(std::span(&run, 1), {}, matrix, mode == 1, !gray);
        if (!gray && raster->width) soften(*raster);
        if (raster->width) trim(*raster, gray ? 1 : 3);
        return *raster;
    }
    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: { // GetAlphaTextureBounds(type, rect)
            put(c, 2, Box{});
            if (word(c, 1) > 1) return invalid;
            if ((word(c, 1) == 0) != gray) return ok;
            const auto& r = pixels();
            put(c, 2, Box{r.x, r.y, r.x + r.width, r.y + r.height});
            return ok;
        }
        case 4: { // CreateAlphaTexture(type, rect, out, size)
            if (word(c, 1) > 1 || !c.arg(2) || !c.arg(3)) return invalid;
            const auto box = c.memory.read<Box>(c.arg(2));
            const bool mismatch = (word(c, 1) == 0) != gray;
            if (mismatch && gray && mode != 1) return unsupported_operation;
            const std::uint64_t samples = word(c, 1) ? 3 : 1;
            const auto size = box.empty() ? 0 : std::uint64_t(std::int64_t(box.right) - box.left) * samples *
                                                std::uint64_t(std::int64_t(box.bottom) - box.top);
            if (size > word(c, 4)) return insufficient;
            if (mismatch) return unsupported_operation;
            const auto& r = pixels();
            std::vector<Byte> out(size);
            const Box shared{std::max(box.left, r.x), std::max(box.top, r.y), std::min(box.right, r.x + r.width), std::min(box.bottom, r.y + r.height)};
            if (!shared.empty())
                for (int y = shared.top; y < shared.bottom; ++y)
                    std::copy_n(r.coverage.data() + (std::size_t(y - r.y) * std::size_t(r.width) + std::size_t(shared.left - r.x)) * samples,
                                std::size_t(shared.right - shared.left) * samples,
                                out.data() + (std::size_t(y - box.top) * std::size_t(box.right - box.left) + std::size_t(shared.left - box.left)) * samples);
            store(c, c.arg(3), out);
            return ok;
        }
        case 5: { // GetAlphaBlendParams(params, gamma, contrast, level)
            if (!c.arg(1)) return invalid;
            const auto& p = host.get<RenderingParams>(c.arg(1));
            const auto level = gray && mode != 1 ? 0.0f : p.level;
            if (mode == 2 || mode == 3) {
                Block value(host, 16);
                Word smoothing = 1400;
                if (host.system(c, "SystemParametersInfoW", {0x200c, 0, value, 0})) smoothing = value.read<Word>();
                put(c, 2, float(smoothing / 1000.0));
                put(c, 3, 0.0f);
                put(c, 4, 1.0f);
                return ok;
            }
            put(c, 2, p.gamma);
            put(c, 3, p.contrast);
            put(c, 4, level);
            return ok;
        }
        default: return unsupported;
        }
    }
};

} // namespace

Word create_analysis(Host& h, Call& c, unsigned slot) {
    // (run, pixels per DIP, transform, mode, measuring, x, y, out) or
    // (run, transform, mode, measuring, grid fit, antialias, x, y, out)
    const bool first = slot == 23;
    const unsigned out = first ? 8 : 9;
    put(c, out, Va{});
    const float pixels = first ? real(c, 2) : 1;
    const auto transform = c.arg(first ? 3 : 2);
    const auto mode = word(c, first ? 4 : 3), measuring = word(c, first ? 5 : 4);
    const Point origin{real(c, first ? 6 : 7), real(c, first ? 7 : 8)};
    if (!(pixels > 0) || mode == 0 || mode == 6 || mode > (slot == 31 ? 7 : 6) || measuring > 2) return invalid;
    if (!first && (word(c, 5) > 2 || word(c, 6) > 1)) return invalid;
    auto m = transform ? c.memory.read<Matrix>(transform) : Matrix{};
    m = {m.xx * pixels, m.xy * pixels, m.yx * pixels, m.yy * pixels, m.dx, m.dy};
    auto run = read_run(h, c, c.arg(1), origin);
    if (mode == 2 || mode == 3 || (mode == 1 && measuring)) snap_origins(run, m);
    return give(c, out, h.make<Analysis>(std::move(run), m, mode, !first && word(c, 6) == 1));
}

Word compute_origins(Host& h, Call& c, bool transformed) {
    // (run, origin, out) or (run, measuring, origin, transform, out)
    if (!c.arg(1)) return invalid;
    const auto run = c.memory.read<RunHeader>(c.arg(1));
    Point pen;
    const auto packed = c.arg(transformed ? 3 : 2);
    std::memcpy(&pen, &packed, 8);
    const Va out = c.arg(transformed ? 5 : 3);
    if (!out) return invalid;
    const auto glyphs = array<Short>(c, run.glyphs, run.count);
    const auto advances = run.advances ? array<float>(c, run.advances, run.count) : std::vector<float>{};
    const auto offsets = run.offsets ? array<Offset>(c, run.offsets, run.count) : std::vector<Offset>{};
    const bool rtl = run.level & 1;
    std::vector<GlyphMetrics> metrics(glyphs.size());
    float units = 1;
    if (run.sideways || rtl || !run.advances) {
        const auto& face = h.get<FontFace>(run.face);
        units = float(face.design->units);
        for (std::size_t i = 0; i < glyphs.size(); ++i) metrics[i] = face.design->glyph_metrics(glyphs[i], face.simulations());
    }
    const auto scaled = [&](std::int64_t v) { return run.em * float(v) / units; };
    const auto step = [&](std::size_t i) { return scaled(run.sideways ? metrics[i].height : metrics[i].advance); };
    if (rtl && !glyphs.empty()) pen.x -= step(0);
    std::vector<Point> origins;
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
        auto at = pen;
        if (run.sideways) {
            at.x += scaled(metrics[i].origin);
            at.y += scaled(metrics[i].advance) / 2;
        }
        if (!offsets.empty()) {
            at.x += rtl ? -offsets[i].advance : offsets[i].advance;
            at.y -= offsets[i].ascender;
        }
        origins.push_back(at);
        const auto next = advances.empty() ? step(rtl && i + 1 < glyphs.size() ? i + 1 : i) : advances[i];
        pen.x += rtl ? -next : next;
    }
    store(c, out, origins);
    return ok;
}

// ------------------------------------------------------------ colour runs

namespace {

struct ColorRun { // DWRITE_COLOR_GLYPH_RUN1
    RunHeader run;
    Va description{};
    float x{}, y{};
    std::array<float, 4> color{};
    Short palette{0xffff}, pad{};
    Word pad2{};
    Word format{}, measuring{};
};
static_assert(sizeof(ColorRun) == 96 && offsetof(ColorRun, format) == 88);

class ColorEnumerator final : public Object {
public:
    struct Layer { Short glyph; float advance; Offset offset; bool offsets; ColorRun run; };
    Ptr<FontFace> face;
    std::vector<Layer> layers;
    std::size_t next{};
    std::unique_ptr<Block> memory;
    ColorEnumerator(Host& h, Ptr<FontFace> f, std::vector<Layer> l)
        : Object(h, color_class), face(std::move(f)), layers(std::move(l)) {}
    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: { // MoveNext
            const bool more = next < layers.size();
            if (more) {
                auto& l = layers[next];
                if (!memory) memory = std::make_unique<Block>(host, 128);
                l.run.run.glyphs = *memory + 96;
                l.run.run.advances = *memory + 100;
                l.run.run.offsets = l.offsets ? *memory + 104 : 0;
                memory->write(0, l.run);
                memory->write(96, l.glyph);
                memory->write(100, l.advance);
                memory->write(104, l.offset);
            }
            next = std::min(next + 1, layers.size() + 1);
            put(c, 1, Word(more));
            return ok;
        }
        case 4: case 5: { // GetCurrentRun
            const bool valid = next && next <= layers.size();
            put(c, 1, valid ? memory->address() : Va{});
            return valid ? ok : bad_state;
        }
        default: return unsupported;
        }
    }
};

} // namespace

Word translate_color(Host& h, Call& c, unsigned slot) {
    // (x, y, run, description, measuring, transform, palette, out) or
    // (origin, run, description, formats, measuring, transform, palette, out)
    const bool newer = slot == 40;
    Point origin;
    if (newer) { const auto packed = c.arg(1); std::memcpy(&origin, &packed, 8); }
    else origin = {real(c, 1), real(c, 2)};
    const Va address = c.arg(newer ? 2 : 3), description = c.arg(newer ? 3 : 4);
    const Word formats = newer ? word(c, 4) : 5, measuring = word(c, 5), palette = word(c, 7);
    put(c, 8, Va{});
    if (!address) return invalid;
    const auto run = c.memory.read<RunHeader>(address);
    auto& face = h.get<FontFace>(run.face);
    const auto colr = face.design->table(tag("COLR")), cpal = face.design->table(tag("CPAL"));
    if (!(formats & 4) || colr.empty() || cpal.empty() || palette >= sfnt::u16(cpal, 4)) return no_color;
    const unsigned entries = sfnt::u16(cpal, 2), records = sfnt::u16(cpal, 6), start = sfnt::u16(cpal, 12 + 2 * std::size_t(palette));
    const auto colors = sfnt::u32(cpal, 8);
    const unsigned bases = sfnt::u16(colr, 2), total = sfnt::u16(colr, 12);
    const std::size_t base_at = sfnt::u32(colr, 4), layer_at = sfnt::u32(colr, 8);
    const auto glyphs = array<Short>(c, run.glyphs, run.count);
    const auto advances = run.advances ? array<float>(c, run.advances, run.count) : std::vector<float>{};
    const auto offsets = run.offsets ? array<Offset>(c, run.offsets, run.count) : std::vector<Offset>{};
    std::vector<ColorEnumerator::Layer> layers;
    bool colored = false;
    float pen = origin.x;
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
        const float advance = advances.empty() ? float(face.scaled(glyphs[i], run.em)) : advances[i];
        ColorEnumerator::Layer layer{glyphs[i], advance, offsets.empty() ? Offset{} : offsets[i], !offsets.empty(), {}};
        layer.run.run = run;
        layer.run.run.count = 1;
        layer.run.description = description;
        layer.run.x = pen;
        layer.run.y = origin.y;
        layer.run.measuring = measuring;
        pen += run.level & 1 ? -advance : advance;
        unsigned low = 0, high = bases;
        while (low < high) {
            const auto middle = (low + high) / 2;
            if (sfnt::u16(colr, base_at + 6 * std::size_t(middle)) < glyphs[i]) low = middle + 1; else high = middle;
        }
        const auto at = base_at + 6 * std::size_t(low);
        if (low == bases || sfnt::u16(colr, at) != glyphs[i]) {
            layer.run.format = formats & 3 & (face.design->cff ? 2 : 1);
            layers.push_back(layer);
            continue;
        }
        colored = true;
        layer.run.format = formats & (4 | (face.design->cff ? 2 : 1));
        for (unsigned l = sfnt::u16(colr, at + 2), end = l + sfnt::u16(colr, at + 4); l < std::min(end, total); ++l) {
            layer.glyph = Short(sfnt::u16(colr, layer_at + 4 * std::size_t(l)));
            layer.run.palette = Short(sfnt::u16(colr, layer_at + 4 * std::size_t(l) + 2));
            layer.run.color = {};
            if (layer.run.palette < entries && start + layer.run.palette < records) {
                const auto color = colors + 4 * std::size_t(start + layer.run.palette); // BGRA
                layer.run.color = {float(sfnt::u8(cpal, color + 2)) / 255, float(sfnt::u8(cpal, color + 1)) / 255,
                                   float(sfnt::u8(cpal, color)) / 255, float(sfnt::u8(cpal, color + 3)) / 255};
            }
            layers.push_back(layer);
        }
    }
    if (!colored) return no_color;
    return give(c, 8, h.make<ColorEnumerator>(Ptr<FontFace>(&face), std::move(layers)));
}

// --------------------------------------------------------------------- GDI

Ptr<Font> font_object(Host& h, Factory& f, const Instance& instance) {
    if (auto known = font_of(h, *f.system_collection(model_wws, false), instance)) return known;
    auto alone = std::make_shared<Families>();
    auto names = instance.design()->family_names();
    auto name = names.front().second;
    alone->list.push_back({std::move(name), std::move(names), {instance}, true});
    return font_of(h, *h.make<FontCollection>(f, std::move(alone), false), instance);
}

namespace {

std::u16string gdi_name(const Design& d) {
    if (!d.face->file) return d.face->family;
    const auto names = d.strings(1);
    for (const auto& [locale, text] : names) if (same_name(locale, u"en-us")) return text;
    return names.empty() ? d.face->family : names.front().second;
}

gdi::Font logfont(const Design& d, unsigned simulations) {
    gdi::Font f;
    f.attr = {};
    f.attr.height = 0;
    f.attr.weight = int(shown_weight(d, 0));
    if (f.attr.weight < 10) f.attr.weight *= 100;
    if (simulations & bold_simulation) f.attr.weight += 151;
    f.attr.weight = std::min(f.attr.weight, 950);
    f.attr.italic = d.style != 0 || (simulations & oblique_simulation);
    f.attr.precision = 8;
    gdi::set_family<char16_t>(f, gdi_name(d));
    return f;
}

class BitmapTarget final : public Object {
public:
    Va dc{}, bitmap{}, initial{}, bits{};
    int width{}, height{};
    float pixels{1};
    Matrix transform;
    Word antialias{};
    explicit BitmapTarget(Host& h) : Object(h, target_class) {}
    ~BitmapTarget() override {
        if (dc) host.later.push_back({"DeleteDC", dc});
        if (bitmap) host.later.push_back({"DeleteObject", bitmap});
    }

    void resize(Call& c, Word w, Word h) {
        if (w > 16384 || h > 16384) throw Failure{invalid};
        if (bitmap && int(w) == width && int(h) == height) return;
        Va made = 0, memory = 0;
        if (w && h) {
            Block info(host, 64);
            info.write(0, std::array<std::int32_t, 10>{40, int(w), -int(h), 1 | 32 << 16, 0, 0, 0, 0, 0, 0});
            made = host.system(c, "CreateDIBSection", {dc, info, 0, info + 48, 0, 0});
            memory = info.read<Va>(48);
            if (!made || !memory) throw Failure{no_memory};
        }
        const auto previous = host.system(c, "SelectObject", {dc, made ? made : initial});
        if (!initial) initial = previous;
        if (bitmap) host.system(c, "DeleteObject", {bitmap});
        bitmap = made;
        bits = memory;
        width = int(w);
        height = int(h);
    }

    Word draw(Call& c) { // (x, y, measuring, run, params, colour, box)
        if (!width || !height) return ok;
        if (!c.arg(5) || word(c, 3) > 2) return invalid;
        const auto& params = host.get<RenderingParams>(c.arg(5));
        auto run = read_run(host, c, c.arg(4), {real(c, 1), real(c, 2)});
        const Matrix m{transform.xx * pixels, transform.xy * pixels, transform.yx * pixels, transform.yy * pixels, transform.dx, transform.dy};
        const bool aliased = params.mode == 1;
        const bool colored = !aliased && !antialias && params.level > 0 && params.geometry;
        if (word(c, 3) || params.mode == 2 || params.mode == 3) snap_origins(run, m);
        auto r = rasterize(std::span(&run, 1), {}, m, aliased, colored);
        if (colored && r.width) soften(r);
        const Box box{r.x, r.y, r.x + r.width, r.y + r.height};
        const Box shown{std::max(box.left, 0), std::max(box.top, 0), std::min(box.right, width), std::min(box.bottom, height)};
        const auto color = word(c, 6);
        const unsigned ink[3]{color >> 16 & 255, color >> 8 & 255, color & 255}; // blue first
        std::vector<Byte> row;
        if (!shown.empty())
            for (int y = shown.top; y < shown.bottom; ++y) {
                row.resize(std::size_t(shown.right - shown.left) * 4);
                const auto at = bits + (Va(y) * Va(width) + Va(shown.left)) * 4;
                host.memory.read(at, row.data(), row.size());
                bool touched = false;
                for (int x = shown.left; x < shown.right; ++x) {
                    const auto from = std::size_t(y - r.y) * std::size_t(r.width) + std::size_t(x - r.x);
                    auto* p = &row[std::size_t(x - shown.left) * 4];
                    for (unsigned channel = 0; channel < 3; ++channel) {
                        // Red is the leftmost third of an RGB pixel.
                        const unsigned a = !colored ? r.coverage[from]
                            : r.coverage[from * 3 + (params.geometry == 1 ? 2 - channel : channel)];
                        touched |= a != 0;
                        p[channel] = Byte((p[channel] * (255 - a) + ink[channel] * a + 127) / 255);
                    }
                }
                if (touched) host.memory.write(at, row.data(), row.size());
            }
        put_optional(c, 7, box);
        return ok;
    }

    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: return draw(c);
        case 4: return dc;
        case 5: c.return_float(pixels); return 0;
        case 6:
            if (!(real(c, 1) > 0)) return invalid;
            pixels = real(c, 1);
            return ok;
        case 7: put(c, 1, transform); return ok;
        case 8: transform = c.arg(1) ? c.memory.read<Matrix>(c.arg(1)) : Matrix{}; return ok;
        case 9: put(c, 1, std::array<std::int32_t, 2>{width, height}); return ok;
        case 10: resize(c, word(c, 1), word(c, 2)); return ok;
        case 11: return antialias;
        case 12:
            if (word(c, 1) > 1) return invalid;
            antialias = word(c, 1);
            return ok;
        case 13: { // GetBitmapData
            struct { Word width, height; Va pixels; } data{Word(width), Word(height), bits};
            put(c, 1, data);
            return ok;
        }
        default: return unsupported;
        }
    }
};

} // namespace

class GdiInterop final : public Object {
public:
    Ptr<Factory> factory;
    GdiInterop(Host& h, Factory& f) : Object(h, interop_class), factory(&f) { f.interop = this; }
    ~GdiInterop() override { factory->interop = nullptr; }

    std::optional<Instance> find(Call& c, const gdi::Font& f, Va collection) {
        const std::u16string name(gdi::family(f));
        if (name.empty()) return {};
        const Wanted wanted{unsigned(f.attr.weight > 0 ? f.attr.weight : 400), 5, f.attr.italic ? 2u : 0u};
        if (auto found = find_font(host, c, *factory, collection, model_wws, name, wanted)) return found;
        if (collection) return {};
        for (const auto& family : {name, std::u16string(fonts::substitute(name))}) {
            if (family.empty()) continue;
            if (auto found = find_font(host, c, *factory, 0, model_wws, family, wanted)) return found;
            const auto faces = fonts::faces(family);
            if (faces.empty()) continue;
            Family all{family, {}, {}, true};
            for (const auto& face : faces) all.fonts.push_back({face, {}, face->index, 0, {}});
            return all.fonts[matching(all, wanted).front()];
        }
        return {};
    }

    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: case 8: { // CreateFontFromLOGFONT(logfont, [collection,] font)
            const unsigned out = slot == 3 ? 2 : 3;
            put(c, out, Va{});
            if (!c.arg(1)) return invalid;
            auto f = c.memory.read<gdi::Font>(c.arg(1));
            f.family[31] = 0;
            const auto collection = slot == 8 ? c.arg(2) : 0;
            const auto found = find(c, f, collection);
            if (!found) return no_font;
            if (auto* own = host.as<FontCollection>(collection))
                if (auto font = font_of(host, *own, *found)) return give(c, out, std::move(font));
            return give(c, out, font_object(host, *factory, *found));
        }
        case 4: { // ConvertFontToLOGFONT(font, logfont, system)
            put_optional(c, 3, Word{});
            if (!c.arg(2)) return invalid;
            c.memory.write(c.arg(2), std::array<Byte, sizeof(gdi::Font)>{});
            const auto* font = host.as<Font>(c.arg(1));
            if (!font) return invalid;
            c.memory.write(c.arg(2), logfont(*font->design, font->instance.simulations));
            put_optional(c, 3, Word(font->family->collection->families->system));
            return ok;
        }
        case 5: { // ConvertFontFaceToLOGFONT(face, logfont)
            if (!c.arg(2)) return invalid;
            c.memory.write(c.arg(2), std::array<Byte, sizeof(gdi::Font)>{});
            const auto* face = host.as<FontFace>(c.arg(1));
            if (!face) return invalid;
            c.memory.write(c.arg(2), logfont(*face->design, face->simulations()));
            return ok;
        }
        case 6: { // CreateFontFaceFromHdc(dc, face)
            put(c, 2, Va{});
            if (!c.arg(1)) return invalid;
            const auto handle = host.system(c, "GetCurrentObject", {c.arg(1), 6});
            if (!handle) return failure;
            Block block(host, sizeof(gdi::Font));
            if (!host.system(c, "GetObjectW", {handle, sizeof(gdi::Font), block})) return failure;
            auto f = block.read<gdi::Font>();
            f.family[31] = 0;
            const auto choice = gdi::choose(f);
            // Windows draws these names with bitmap fonts.
            static constexpr std::u16string_view bitmaps[]{u"ms sans serif", u"ms serif", u"courier", u"small fonts"};
            if (choice.bitmap || std::ranges::any_of(bitmaps, [&](auto n) { return same_name(n, gdi::family(f)); })) return bad_format;
            if (choice.family)
                if (const auto real = fonts::realize(gdi::style(f)); real && real->face) {
                    Instance instance{real->face, {}, real->face->index, 0, {}};
                    if (real->embolden) instance.simulations |= bold_simulation;
                    if (real->slanted) instance.simulations |= oblique_simulation;
                    return give(c, 2, factory->face(c, std::move(instance)));
                }
            const Wanted wanted{unsigned(f.attr.weight > 0 ? f.attr.weight : 400), 5, f.attr.italic ? 2u : 0u};
            auto found = find_font(host, c, *factory, 0, model_wws, choice.mono ? u"Consolas" : u"Segoe UI", wanted);
            if (!found) return failure;
            return give(c, 2, factory->face(c, std::move(*found)));
        }
        case 7: { // CreateBitmapRenderTarget(dc, width, height, target)
            put(c, 4, Va{});
            auto target = host.make<BitmapTarget>();
            target->dc = host.system(c, "CreateCompatibleDC", {c.arg(1)});
            if (!target->dc) return failure;
            host.system(c, "SetGraphicsMode", {target->dc, 2});
            target->initial = host.system(c, "GetCurrentObject", {target->dc, 7});
            target->resize(c, word(c, 2), word(c, 3));
            return give(c, 4, std::move(target));
        }
        case 9: case 10: { // GetFontSignature of a font or a face
            const auto* font = host.as<Font>(c.arg(1));
            const auto* face = host.as<FontFace>(c.arg(1));
            if (!font && !face) return invalid;
            const auto& f = *(font ? font->design : face->design)->face;
            put(c, 2, std::array<Word, 6>{f.unicode[0], f.unicode[1], f.unicode[2], f.unicode[3], f.codepages[0], f.codepages[1]});
            return ok;
        }
        case 11: { // GetMatchingFontsByLOGFONT(logfont, set, out)
            put(c, 3, Va{});
            const auto* set = host.as<FontSet>(c.arg(2));
            if (!c.arg(1) || !set) return invalid;
            const auto f = c.memory.read<gdi::Font>(c.arg(1));
            std::vector<SetItem> items;
            for (const auto& item : set->items) {
                auto known = item;
                known.instance.load(c);
                if (same_name(gdi_name(*known.instance.design()), gdi::family(f))) items.push_back(std::move(known));
            }
            return give(c, 3, host.make<FontSet>(*factory, std::move(items), false));
        }
        default: return unsupported;
        }
    }
};

class DownloadQueue final : public Object { // every font here is local
public:
    Ptr<Factory> factory;
    std::map<Word, Com> listeners;
    Word token{};
    DownloadQueue(Host& h, Factory& f) : Object(h, queue_class), factory(&f) { f.queue = this; }
    ~DownloadQueue() override { factory->queue = nullptr; }
    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: // AddListener(listener, token)
            if (!c.arg(1)) return invalid;
            put(c, 2, ++token);
            listeners.emplace(token, Com(host, c, c.arg(1)));
            return ok;
        case 4: return listeners.erase(word(c, 1)) ? ok : invalid;
        case 5: return 1;
        case 6: return 1; // BeginDownload: S_FALSE, nothing is queued
        case 7: return ok;
        case 8: return 0;
        default: return unsupported;
        }
    }
};

Ptr<Object> gdi_interop(Host& h, Factory& f) {
    return f.interop ? Ptr<Object>(f.interop) : Ptr<Object>(h.make<GdiInterop>(f));
}
Ptr<Object> download_queue(Host& h, Factory& f) {
    return f.queue ? Ptr<Object>(f.queue) : Ptr<Object>(h.make<DownloadQueue>(f));
}

} // namespace transmute::win64::dwrite
