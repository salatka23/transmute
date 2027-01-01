#include "win64/gui/gdi_text.hpp"
#include "win64/gui/glyphs.hpp"
#include "win64/gui/message_acp.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numbers>
#include <set>

namespace transmute::win64::gdi {
namespace {

using Word = std::uint32_t;
using Short = std::uint16_t;
using Rect = offscreen::Rect;
using Size = offscreen::Size;
namespace faces = offscreen::fonts;

constexpr Va gdi_error = 0xffffffff;

Va fail(Call& c, unsigned code, Va value = 0) { c.error(code); return value; }

int add(int a, int b) { return int(Word(a) + Word(b)); }
int sub(int a, int b) { return int(Word(a) - Word(b)); }
int muldiv(std::int64_t a, std::int64_t b, std::int64_t c) {
    const auto v = a * b;
    return int((v + (v < 0 ? -c / 2 : c / 2)) / c);
}

bool lead(char16_t ch) { return ch >= 0xd800 && ch < 0xdc00; }
bool trail(char16_t ch) { return ch >= 0xdc00 && ch < 0xe000; }

} // namespace

unsigned page_of(unsigned charset) {
    switch (charset) {
    case 128: return 932;
    case 129: return 949;
    case 130: return 1361;
    case 134: return 936;
    case 136: return 950;
    case 161: return 1253;
    case 162: return 1254;
    case 163: return 1258;
    case 177: return 1255;
    case 178: return 1256;
    case 186: return 1257;
    case 204: return 1251;
    case 222: return 874;
    case 238: return 1250;
    case 2: return 42;
    default: return 65001; // the process code page
    }
}

namespace {

std::uint8_t pitch_of(const faces::Face* face, bool mono) {
    // TMPF_FIXED_PITCH set means a variable pitch font.
    std::uint8_t pitch = std::uint8_t(6 | (mono ? 0 : 1));
    if (!face) return std::uint8_t(pitch | (mono ? 0x30 : 0x20));
    const auto& p = face->panose;
    if (p[0] == 3) return pitch | 0x40;
    if (p[0] == 4) return pitch | 0x50;
    if (mono || (p[0] <= 5 && p[3] == 9)) return pitch | 0x30;
    if (p[1] >= 2 && p[1] <= 10) return pitch | 0x10;
    if (p[1] >= 11 && p[1] <= 15) return pitch | 0x20;
    return pitch;
}

// Text of one call and, for ANSI calls, how its bytes map to its units.
struct Input {
    std::u16string text;
    std::vector<int> units;   // UTF-16 units complete after each byte
    std::size_t length{};     // in the caller's own characters
};

Input read_text(Call& c, Va address, std::size_t length, bool wide, unsigned page) {
    Input in;
    in.length = length;
    if (wide) {
        in.text.resize(length);
        if (length) c.memory.read(address, in.text.data(), length * 2);
    } else {
        std::string bytes(length, '\0');
        if (length) c.memory.read(address, bytes.data(), length);
        in.text = faces::decode(page, bytes, &in.units);
    }
    return in;
}

// Logical distances from the start of the text to the end of each unit.
struct Extent {
    faces::Layout layout;
    std::vector<int> ends;
    int width{}, height{};
};

Extent measure(std::u16string_view text, const Frame& f, const DrawingState& state, bool indices = false) {
    Extent out;
    out.layout = faces::layout(text, f.style, {}, indices);
    out.ends.reserve(text.size());
    const int share = state.breaks > 0 ? state.justify / state.breaks : 0;
    int rest = state.breaks > 0 ? state.justify % state.breaks : 0;
    const auto space = indices ? out.layout.face->glyph(U' ').id : u' ';
    int device = 0, added = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        device += out.layout.advances[i];
        if (indices || !(trail(text[i]) && i && lead(text[i - 1]))) added += state.extra;
        if (state.breaks > 0 && text[i] == space) {
            added += share;
            if (rest) { added += rest > 0 ? 1 : -1; rest += rest > 0 ? -1 : 1; }
        }
        out.ends.push_back(f.across(device) + added);
    }
    if (!text.empty()) {
        out.width = out.ends.back();
        out.height = f.along(out.layout.height);
    }
    return out;
}

// Layout for drawing: the logical spacing applied on device pixels.
faces::Layout spaced(Extent&& extent, std::u16string_view text, const Frame& f, const DrawingState& state, bool indices) {
    if (!state.extra && !(state.justify && state.breaks > 0)) return std::move(extent.layout);
    std::vector<Size> steps(text.size());
    int before = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const int end = int(std::lround(extent.ends[i] * f.sx));
        steps[i] = {end - before, 0};
        before = end;
    }
    return faces::layout(text, f.style, steps, indices);
}

struct Painter {
    TextTarget& t;
    const Frame& f;

    std::vector<Rect> clipping(const Rect* box) const {
        std::vector<Rect> out;
        for (auto r : t.dst.clip) {
            if (box) r = {std::max(r.left, box->left), std::max(r.top, box->top), std::min(r.right, box->right), std::min(r.bottom, box->bottom)};
            if (!r.empty()) out.push_back(r);
        }
        return out;
    }

    // Fill device rectangles with the background colour.
    void fill(const std::vector<Rect>& area, offscreen::Color color) {
        for (auto r : area) {
            t.bitmaps->prepare(t.dst.bitmap, r);
            t.dst.surface->fill(r, color);
            t.bitmaps->publish(t.dst.bitmap, r);
        }
    }

    // Draw with the baseline starting at a device position.
    void draw(const std::vector<Rect>& clip, double x, double y, const faces::Layout& layout, bool opaque) {
        const auto& face = *layout.face;
        const auto at = [&](double px, double py) {
            return std::pair{x + px * f.turn.a + py * f.turn.c, y + px * f.turn.b + py * f.turn.d};
        };
        if (auto& path = t.state.path; path && path->open) return outline(*path, at, layout, opaque);
        // Only the pixels near the cell can change.
        double low_x = 1e300, low_y = 1e300, high_x = -1e300, high_y = -1e300;
        const double slack = face.em + 2;
        double left = 0, right = layout.width, top = 0, bottom = 0;
        for (const auto& g : layout.glyphs) {
            left = std::min(left, double(g.x)); right = std::max(right, double(g.x));
            top = std::min(top, double(g.y)); bottom = std::max(bottom, double(g.y));
        }
        for (double px : {left - slack, right + slack})
            for (double py : {top - face.ascent - slack, bottom + face.descent + slack}) {
                const auto [ax, ay] = at(px, py);
                low_x = std::min(low_x, ax); high_x = std::max(high_x, ax);
                low_y = std::min(low_y, ay); high_y = std::max(high_y, ay);
            }
        const auto whole = [](double v) { return int(std::clamp(v, -1e9, 1e9)); };
        const Rect box{whole(std::floor(low_x)), whole(std::floor(low_y)), whole(std::ceil(high_x)), whole(std::ceil(high_y))};
        std::vector<Rect> area;
        for (auto r : clip) {
            r = {std::max(r.left, box.left), std::max(r.top, box.top), std::min(r.right, box.right), std::min(r.bottom, box.bottom)};
            if (!r.empty()) area.push_back(r);
        }
        if (area.empty()) return;
        for (auto r : area) t.bitmaps->prepare(t.dst.bitmap, r);
        t.dst.surface->draw(area, x, y, layout, t.dst.ink, opaque ? &t.dst.background : nullptr, f.style, f.turn);
        for (auto r : area) t.bitmaps->publish(t.dst.bitmap, r);
    }

    // Inside BeginPath the glyph outlines join the path, over the cell
    // rectangle when the background is opaque.
    template<class At>
    void outline(Path& path, At at, const faces::Layout& layout, bool opaque) {
        const auto place = [&](double px, double py) {
            const auto [x, y] = at(px, py);
            return Path::Vertex{x, y};
        };
        const auto before = path.pen;
        const auto box = [&](double l, double t, double r, double b) {
            path.move(place(l, t));
            path.add(place(r, t), line_to);
            path.add(place(r, b), line_to);
            path.add(place(l, b), line_to);
            path.close();
        };
        if (opaque) box(0, -layout.face->ascent, layout.width, layout.face->descent);
        for (const auto& g : layout.glyphs) {
            Path::Vertex pen{};
            for (const auto& e : faces::outline(g)) {
                const auto v = [&](int i) { return place(g.x + e.x[i], g.y - e.y[i]); };
                switch (e.kind) {
                case 0: path.move(pen = v(0)); break;
                case 1: path.add(pen = v(0), line_to); break;
                case 2: {
                    const auto q = v(0), end = v(1);
                    path.add({pen.x + (q.x - pen.x) * 2 / 3, pen.y + (q.y - pen.y) * 2 / 3}, bezier_to);
                    path.add({end.x + (q.x - end.x) * 2 / 3, end.y + (q.y - end.y) * 2 / 3}, bezier_to);
                    path.add(pen = end, bezier_to);
                    break;
                }
                case 3:
                    path.add(v(0), bezier_to);
                    path.add(v(1), bezier_to);
                    path.add(pen = v(2), bezier_to);
                    break;
                default: path.close();
                }
            }
        }
        if (f.style.underline) box(0, 1, layout.width, 1 + std::max(1, layout.face->em / 16));
        path.end();
        path.pen = before;
    }
};

} // namespace

// ------------------------------------------------------------------ choosing

Choice choose(const Font& f) {
    static std::mutex lock;
    struct Key {
        std::u16string name;
        std::uint8_t pitch;
        bool symbol, light;
        auto operator<=>(const Key&) const = default;
    };
    static std::map<Key, Choice> cache;
    static std::uint64_t seen{};
    const auto name = family(f);
    const Key key{std::u16string(name), f.attr.pitch, f.attr.charset == 2, f.attr.weight == 0};
    std::scoped_lock hold(lock);
    if (const auto now = faces::generation(); now != seen) { cache.clear(); seen = now; }
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    Choice out;
    out.name = name;
    const auto bare = name.starts_with(u'@') ? name.substr(1) : name;
    const auto pick = [&](std::u16string_view family, bool rename) {
        const auto found = faces::faces(family);
        if (found.empty() || (key.symbol && std::ranges::none_of(found, [](const auto& face) { return face->covers(2); }))) return false;
        out.family = faces::intern(family);
        if (rename) out.name = found.front()->family;
        return true;
    };
    const auto fixed = [&] { return (f.attr.pitch & 3) == 1 || (f.attr.pitch & 0xf0) == 0x30; };
    if (!bare.empty() && pick(bare, !name.starts_with(u'@'))) { /* a real face */ }
    else if (const auto other = faces::substitute(bare); !other.empty() && pick(other, false)) { /* keeps the requested name */ }
    else {
        // Fonts of Windows itself that the host's interface fonts replace (sorted).
        constexpr std::pair<std::u16string_view, int> own[]{ // 1 fixed, 2 bold, 4 bitmap
            {u"cascadia code", 1}, {u"cascadia mono", 1}, {u"consolas", 1}, {u"fixedsys", 5},
            {u"lucida console", 1}, {u"monospace", 1}, {u"segoe ui", 0}, {u"segoe ui variable", 0},
            {u"segoe ui variable display", 0}, {u"segoe ui variable text", 0}, {u"system", 6},
            {u"terminal", 5}};
        const auto folded = fold_case(bare);
        const auto it = std::ranges::lower_bound(own, std::u16string_view(folded), {},
                                                 &std::pair<std::u16string_view, int>::first);
        if (it != std::end(own) && it->first == folded && !key.symbol) {
            out.mono = it->second & 1;
            out.bold = it->second & 2;
            out.bitmap = it->second & 4;
        } else if (key.symbol && (pick(u"Symbol", true) || pick(u"Wingdings", true))) { /* a symbol face */ }
        else {
            const auto family = fixed() ? u"Courier New" : (f.attr.pitch & 0xf0) == 0x10 ? u"Times New Roman" : u"Arial";
            // Without a weight the mapper keeps the name it was given.
            if (!pick(family, !key.light || bare.empty())) out.mono = fixed();
        }
    }
    if (cache.size() >= 2048) cache.clear();
    return cache[key] = out;
}

offscreen::Style style(const Font& f) {
    const auto choice = choose(f);
    offscreen::Style s;
    s.height = f.attr.height == INT_MIN || std::abs(f.attr.height) > 0x3fff ? -1 : f.attr.height;
    s.weight = choice.bold ? 700 : f.attr.weight;
    // The smallest bitmap of these families is a cell of 13 pixels.
    const auto folded = fold_case(family(f));
    const bool raster = folded == u"ms sans serif" || folded == u"ms serif" || folded == u"courier";
    if (s.height > 0 && s.height < 13 && raster) s.height = 13;
    s.mono = choice.mono;
    s.italic = f.attr.italic;
    s.underline = f.attr.underline;
    s.strike = f.attr.strike;
    s.family = choice.family;
    s.width = choice.bitmap || raster ? 0 : f.attr.width == INT_MIN ? 0 : std::abs(f.attr.width);
    s.aliased = f.attr.quality == 3; // NONANTIALIASED_QUALITY
    return s;
}

unsigned charset(const Font& font) {
    const auto face = faces::realize(style(font))->face;
    const unsigned value = font.attr.charset;
    if (!face) return value == 1 || value == 2 ? 0 : value;
    if (value != 1 && value != 0 && face->covers(value)) return value;
    return face->covers(0) ? 0 : face->charsets().front();
}

unsigned codepage(const Font& font) { return page_of(charset(font)); }

Frame frame(const Font& font, const Mapping& mapping) {
    Frame f;
    f.style = style(font);
    const double turned = font.attr.escapement * std::numbers::pi / 1800;
    if (!mapping.plain()) {
        const bool advanced = mapping.graphics == 2;
        // Page scales size the text but never flip it: in the compatible
        // mode text stays upright and runs to the right.
        const double px = std::abs(double(mapping.viewport_extent.x) / mapping.window_extent.x);
        const double py = std::abs(double(mapping.viewport_extent.y) / mapping.window_extent.y);
        f.sx = px;
        f.sy = py;
        Affine linear{px, 0, 0, py};
        if (advanced) {
            linear = Affine::from(mapping.world).then(linear);
            f.sx = std::hypot(linear.m11, linear.m12);
            f.sy = std::hypot(linear.m21, linear.m22);
        }
        if (!(f.sx > 1e-6)) f.sx = 1e-6;
        if (!(f.sy > 1e-6)) f.sy = 1e-6;
        if (font.attr.height) {
            const double height = std::clamp(f.style.height * f.sy, -1048575.0, 1048575.0);
            f.style.height = int(std::lround(height));
            if (!f.style.height) f.style.height = font.attr.height < 0 ? -1 : 1;
        }
        if (f.style.width) f.style.width = std::max(1, int(std::lround(std::min(f.style.width * f.sx, 1048575.0))));
        else if (advanced) f.style.stretch = float(f.sx / f.sy);
        if (advanced) {
            // Text space to logical units, the escapement, then the world.
            const Affine back{1 / f.sx, 0, 0, 1 / f.sy};
            const Affine spin{std::cos(turned), -std::sin(turned), std::sin(turned), std::cos(turned)};
            const auto m = back.then(spin).then(linear);
            const auto tidy = [](double v) { return std::abs(v - std::round(v)) < 1e-9 ? std::round(v) : v; };
            f.turn = {tidy(m.m11), tidy(m.m12), tidy(m.m21), tidy(m.m22)};
        }
        if (advanced) { f.face = faces::realize(f.style); return f; }
    }
    if (font.attr.escapement % 3600) {
        const auto tidy = [](double v) { return std::abs(v - std::round(v)) < 1e-9 ? std::round(v) : v; };
        const double cosine = tidy(std::cos(turned)), sine = tidy(std::sin(turned));
        f.turn = {cosine, -sine, sine, cosine};
    }
    f.face = faces::realize(f.style);
    return f;
}

// ------------------------------------------------------------------- metrics

namespace {

template<class Char>
TextMetric<Char> metrics_of(const Font& font, const Frame& f) {
    const auto& r = *f.face;
    TextMetric<Char> m;
    m.height = f.along(r.ascent + r.descent);
    m.ascent = f.along(r.ascent);
    m.descent = m.height - m.ascent;
    m.internal = f.along(std::max(0, r.ascent + r.descent - r.em));
    m.external = f.along(r.external);
    m.average = std::max(1, f.across(r.average) + (r.embolden ? 1 : 0));
    m.maximum = std::max(1, f.across(r.widest) + (r.embolden ? 1 : 0));
    m.italic = f.style.italic || (r.face && r.face->italic);
    m.underline = f.style.underline;
    m.strike = f.style.strike;
    m.charset = std::uint8_t(charset(font));
    if (!r.face) {
        m.weight = f.style.weight ? f.style.weight : 400;
        m.pitch = pitch_of(nullptr, f.style.mono);
        return m;
    }
    m.weight = r.embolden ? 700 : int(r.face->weight);
    m.pitch = pitch_of(r.face.get(), r.face->mono);
    const unsigned first = r.face->first, last = r.face->last;
    const unsigned space = r.face->symbol ? 0x20 : first <= 1 ? first + 2 : first > 0xff ? 0x20 : first;
    m.space = Char(space);
    m.fallback = Char(space - 1);
    if constexpr (sizeof(Char) == 1) {
        m.first = r.face->symbol ? 0x1e : Char(space - 2);
        m.last = Char(std::min(r.face->symbol ? last - first + 0x20 : last, 0xffu));
    } else if (r.face->symbol) {
        m.first = 0;
        m.last = 0xf0ff;
    } else {
        const auto ranges = sfnt::coverage(r.face->table(sfnt::tag("cmap")));
        m.first = ranges.empty() ? Char(first) : Char(std::min(ranges.front().first, 0xffffu));
        m.last = Char(last);
        for (auto it = ranges.rbegin(); it != ranges.rend(); ++it)
            if (it->first <= 0xffff) { m.last = Char(std::min(it->second, 0xffffu)); break; }
    }
    return m;
}

} // namespace

template<class Char>
TextMetric<Char> metric(const Font& font) {
    Mapping plain;
    return metrics_of<Char>(font, frame(font, plain));
}
template TextMetric<char16_t> metric<char16_t>(const Font&);
template TextMetric<unsigned char> metric<unsigned char>(const Font&);

TextMetric<char16_t> metrics(const Font& font, const Frame& f) { return metrics_of<char16_t>(font, f); }

// --------------------------------------------------------------- enumeration

Va enumerate_fonts(Call& c, Va scratch, std::optional<std::u16string_view> wanted, unsigned charset, bool single,
                   Va callback, Va context, bool ansi) {
    Va result = 1;
    static const std::map<unsigned, const char16_t*> names{
        {0, u"Western"}, {161, u"Greek"}, {162, u"Turkish"}, {163, u"Vietnamese"}, {177, u"Hebrew"}, {178, u"Arabic"},
        {186, u"Baltic"}, {204, u"Cyrillic"}, {238, u"Central European"}, {222, u"Thai"}, {128, u"Japanese"},
        {129, u"Hangul"}, {134, u"CHINESE_GB2312"}, {136, u"CHINESE_BIG5"}, {2, u"Symbol"}};
    // Visit one face in one character set; false stops the enumeration.
    const auto visit = [&](std::u16string_view name, const faces::Face& face, unsigned set) {
        EnumFont font{};
        auto& attr = font.logical.attr;
        NewMetric metrics{};
        auto& tm = metrics.text;
        const int cell = face.ascent + face.descent, units = int(face.units);
        // Windows lists scalable faces at 32 pixels an em.
        tm.height = muldiv(32, cell, units);
        tm.ascent = muldiv(tm.height, face.ascent, cell);
        tm.descent = tm.height - tm.ascent;
        tm.internal = muldiv(tm.height, std::max(0, cell - units), cell);
        tm.external = muldiv(tm.height, face.external, cell);
        tm.average = muldiv(tm.height, face.average, cell);
        tm.maximum = muldiv(tm.height, face.widest, cell);
        tm.weight = int(face.weight);
        tm.italic = face.italic;
        tm.charset = std::uint8_t(set);
        tm.pitch = pitch_of(&face, face.mono);
        const unsigned space = face.symbol ? 0x20 : face.first <= 1 ? face.first + 2 : face.first > 0xff ? 0x20 : face.first;
        tm.space = char16_t(space);
        tm.fallback = char16_t(space - 1);
        tm.first = char16_t(face.symbol ? 0 : face.first);
        tm.last = char16_t(face.symbol ? 0xf0ff : face.last);
        attr.height = tm.height;
        attr.width = tm.average;
        attr.weight = tm.weight;
        attr.italic = tm.italic;
        attr.charset = tm.charset;
        attr.precision = 3; // OUT_STROKE_PRECIS
        attr.clip = 2;
        attr.quality = 1;
        attr.pitch = std::uint8_t((tm.pitch & 0xf0) | (face.mono ? 1 : 2));
        set_family<char16_t>(font.logical, name.substr(0, 31));
        const auto copy = [](auto& dest, std::u16string_view text) {
            std::copy_n(text.begin(), std::min(text.size(), std::size(dest) - 1), std::begin(dest));
        };
        copy(font.full, face.full);
        copy(font.style, face.style);
        const auto script = names.find(set);
        const std::u16string_view label = script == names.end() ? u"Western" : script->second;
        copy(font.script, label);
        const bool bold = face.selection & 0x20;
        metrics.flags = (bold ? 0x20u : 0u) | (face.italic ? 1u : 0u);
        if (!metrics.flags) metrics.flags = 0x40; // NTM_REGULAR
        metrics.em = face.units;
        metrics.cell = unsigned(cell);
        metrics.average = unsigned(face.average);
        std::copy_n(face.unicode, 4, metrics.unicode);
        std::copy_n(face.codepages, 2, metrics.codepages);
        const auto dest = scratch + 512;
        if (ansi) {
            AnsiEnumFont narrow{};
            narrow.logical = gdi::ansi(font.logical);
            const auto shrink = [](auto& out, std::u16string_view text) {
                auto bytes = acp::encode(text);
                std::copy_n(bytes.begin(), std::min(bytes.size(), std::size(out) - 1), std::begin(out));
            };
            shrink(narrow.full, face.full);
            shrink(narrow.style, face.style);
            shrink(narrow.script, label);
            AnsiNewMetric small{};
            auto& t = small.text;
            t.height = tm.height; t.ascent = tm.ascent; t.descent = tm.descent; t.internal = tm.internal;
            t.external = tm.external; t.average = tm.average; t.maximum = tm.maximum; t.weight = tm.weight;
            t.first = std::uint8_t(face.symbol ? 0x1e : space - 2);
            t.last = std::uint8_t(std::min(face.symbol ? face.last - face.first + 0x20 : face.last, 0xffu));
            t.fallback = std::uint8_t(tm.fallback); t.space = std::uint8_t(tm.space);
            t.italic = tm.italic; t.pitch = tm.pitch; t.charset = tm.charset;
            small.flags = metrics.flags; small.em = metrics.em; small.cell = metrics.cell; small.average = metrics.average;
            std::copy_n(metrics.unicode, 4, small.unicode);
            std::copy_n(metrics.codepages, 2, small.codepages);
            c.memory.write(scratch, narrow);
            c.memory.write(dest, small);
        } else {
            c.memory.write(scratch, font);
            c.memory.write(dest, metrics);
        }
        result = Word(c.callback(callback, std::array<Va, 4>{scratch, dest, 4, context}));
        return result != 0;
    };
    const auto sets = [&](const faces::Face& face) {
        auto all = face.charsets();
        if (charset != 1) return face.covers(charset) ? std::vector<unsigned>{charset} : std::vector<unsigned>{};
        if (single) all.resize(1);
        return all;
    };
    if (!wanted) {
        faces::each_family([&](const std::u16string& name, const std::vector<faces::FacePtr>& list) {
            for (auto set : sets(*list.front())) if (!visit(name, *list.front(), set)) return false;
            return true;
        });
        return result;
    }
    // A family lists all its faces, a full name only that one. Substituted
    // names keep the name that was asked for.
    auto name = *wanted;
    auto list = faces::faces(name);
    std::erase_if(list, [](const auto& face) { return !face->listed; });
    bool kept = false;
    if (list.empty())
        if (const auto other = faces::substitute(name); !other.empty()) { list = faces::faces(other); kept = true; }
    for (const auto& face : list)
        for (auto set : sets(*face)) if (!visit(kept ? name : std::u16string_view(face->family), *face, set)) return result;
    return result;
}

// ------------------------------------------------------------------- drawing

Va text_out(Call& c, TextTarget& t, bool wide, bool extended) {
    Word flags = extended ? Word(c.arg(3)) : 0;
    const Va rect = extended ? c.arg(4) : 0, ptr = c.arg(extended ? 5 : 3), spacing = extended ? c.arg(7) : 0;
    const Word count = Word(c.arg(extended ? 6 : 4));
    if ((count && !ptr) || count > (extended ? 8192u : 65535u) || ((flags & 6) && !rect)) return fail(c, 87);
    const auto f = frame(t.font, t.state.mapping);
    const auto& mapping = t.state.mapping;
    Painter painter{t, f};
    Rect box{};
    if (flags & 6) {
        box = c.memory.read<Rect>(rect);
        if (!mapping.rectangle(box)) return fail(c, 534);
        if (box.left > box.right) std::swap(box.left, box.right);
        if (box.top > box.bottom) std::swap(box.top, box.bottom);
    }
    const bool recording = t.state.path && t.state.path->open;
    if ((flags & 2) && !recording) painter.fill(painter.clipping(&box), t.dst.background); // ETO_OPAQUE
    if (!count) return 1;
    const bool indices = flags & 0x10; // ETO_GLYPH_INDEX
    const auto in = read_text(c, ptr, count, wide || indices, codepage(t.font));

    auto extent = measure(in.text, f, t.state, indices);
    faces::Layout layout;
    int width = extent.width, rise = 0; // logical, along and across the baseline
    if (spacing) {
        // ETO_PDY carries X/Y pairs. An ANSI advance array is indexed by
        // encoded bytes, while a wide array is indexed by UTF-16 code units.
        const bool pairs = flags & 0x2000;
        std::vector<int> raw(count * (pairs ? 2 : 1));
        c.memory.read(spacing, raw.data(), raw.size() * sizeof(int));
        std::vector<Size> steps(in.text.size());
        std::int64_t across = 0, down = 0;
        int before_x = 0, before_y = 0;
        std::size_t unit = 0;
        for (std::size_t i = 0; i < count; ++i) {
            across += raw[pairs ? 2 * i : i];
            if (pairs) down += raw[2 * i + 1];
            const bool last = in.units.empty() || i + 1 == count || in.units[i + 1] != in.units[i];
            if (!last) continue;
            const auto end = in.units.empty() ? i + 1 : std::size_t(in.units[i]);
            if (unit < steps.size()) {
                const int x = int(std::lround(double(across) * f.sx)), y = int(std::lround(double(down) * f.sy));
                steps[unit] = {x - before_x, y - before_y};
                before_x = x;
                before_y = y;
            }
            unit = std::max(unit, end);
        }
        width = int(across);
        rise = int(down);
        layout = faces::layout(in.text, f.style, steps, indices);
    } else layout = spaced(std::move(extent), in.text, f, t.state, indices);

    auto& current = t.state.current;
    const bool update = t.align & 1;
    Point start{update ? current.x : int(c.arg(1)), update ? current.y : int(c.arg(2))};
    if (!mapping.device(start)) return fail(c, 534);
    unsigned across = t.align & 6;
    double x = start.x, y = start.y;
    // On a mirrored device the text extends to the left of its origin.
    if (mapping.mirrored()) { across = across == 6 ? 6 : across ^ 2; x += 1; }
    const double back = across == 2 ? layout.width : across == 6 ? layout.width / 2 : 0;
    const double down = (t.align & 0x18) == 8 ? -f.face->descent : (t.align & 0x18) == 0x18 ? 0 : f.face->ascent;
    x += -back * f.turn.a + down * f.turn.c;
    y += -back * f.turn.b + down * f.turn.d;
    painter.draw(painter.clipping(flags & 4 ? &box : nullptr), x, y, layout, t.opaque && !(flags & 2));

    if (update && (t.align & 6) != 6) {
        const int sign = t.align & 2 ? -1 : 1;
        if (f.upright() || mapping.plain()) {
            const double step = sign * double(width);
            current.x = add(current.x, int(std::lround(step * f.turn.a + rise * f.turn.c)));
            current.y = add(current.y, int(std::lround(step * f.turn.b + rise * f.turn.d)));
        } else {
            Point p{int(std::lround(start.x + sign * layout.width * f.turn.a)), int(std::lround(start.y + sign * layout.width * f.turn.b))};
            if (mapping.logical(p)) current = p;
        }
    }
    return 1;
}

namespace {

struct Params { Word size; int tab, left, right; Word drawn; };
static_assert(sizeof(Params) == 20);

enum : Word {
    dt_center = 1, dt_right = 2, dt_vcenter = 4, dt_bottom = 8, dt_wordbreak = 0x10, dt_singleline = 0x20,
    dt_expandtabs = 0x40, dt_tabstop = 0x80, dt_noclip = 0x100, dt_externalleading = 0x200, dt_calcrect = 0x400,
    dt_noprefix = 0x800, dt_editcontrol = 0x2000, dt_path_ellipsis = 0x4000, dt_end_ellipsis = 0x8000,
    dt_modifystring = 0x10000, dt_word_ellipsis = 0x40000, dt_hideprefix = 0x100000, dt_prefixonly = 0x200000
};

// One line ready to draw.
struct Line {
    std::u16string text;
    int prefix{-1};   // the underlined character
    int width{};
    std::size_t taken{}; // characters of the string used up to its end
};

// DrawText works in logical units; each run of text between tabs is
// measured and drawn on its own.
struct Paragraph {
    const Frame& f;
    const DrawingState& state;
    bool tabs;
    int stop;     // logical distance between tab stops

    int width(std::u16string_view text) const {
        if (!tabs || text.find(u'\t') == text.npos) return measure(text, f, state).width;
        int pen = 0;
        runs(text, [&](std::size_t, std::u16string_view, int, int end) { pen = end; });
        return pen;
    }

    // (offset, run, start, end) of every run; a tab ends at the next stop.
    template<class Visit>
    void runs(std::u16string_view text, Visit visit) const {
        int pen = 0;
        std::size_t at = 0;
        while (at <= text.size()) {
            auto end = tabs ? text.find(u'\t', at) : text.npos;
            if (end == text.npos) end = text.size();
            const auto run = text.substr(at, end - at);
            int next = pen + (run.empty() ? 0 : measure(run, f, state).width);
            if (end < text.size() && stop > 0) next = (next / stop + 1) * stop;
            visit(at, run, pen, next);
            pen = next;
            at = end + 1;
        }
    }

    // How many leading units fit in `limit`.
    std::size_t fit(std::u16string_view text, int limit) const {
        if (tabs && text.find(u'\t') != text.npos) {
            std::size_t n = 0;
            while (n < text.size() && width(text.substr(0, n + 1)) <= limit) ++n;
            return n;
        }
        const auto ends = measure(text, f, state).ends;
        std::size_t n = 0;
        while (n < ends.size() && ends[n] <= limit) ++n;
        while (n && n < text.size() && trail(text[n])) --n;
        return n;
    }

    std::u16string shorten(const std::u16string& text, int limit, bool path) const {
        const std::u16string dots = u"...";
        std::u16string tail;
        std::u16string_view head = text;
        if (path)
            if (const auto slash = text.find_last_of(u"\\/"); slash != text.npos) {
                tail = text.substr(slash);
                head = head.substr(0, slash);
            }
        const auto room = limit - width(dots + tail);
        auto n = room > 0 ? fit(head, room) : 0;
        if (!n && tail.empty() && !head.empty()) n = 1; // at least one character stays
        return std::u16string(head.substr(0, n)) + dots + tail;
    }
};

bool ideographic(char16_t ch) {
    return (ch >= 0x3040 && ch < 0x3100) || (ch >= 0x3400 && ch < 0xa000) || (ch >= 0xac00 && ch < 0xd7a4) || (ch >= 0xf900 && ch < 0xfb00);
}

} // namespace

Va draw_text(Call& c, TextTarget& t, bool wide, bool extended) {
    const Va ptr = c.arg(1), rect = c.arg(3), extra = extended ? c.arg(5) : 0;
    int count = int(c.arg(2));
    const Word flags = Word(c.arg(4));
    if (!rect || count < -1) return 0;
    if (!ptr && (wide || count > 0)) return 0;
    Params params{};
    if (extra) {
        params = c.memory.read<Params>(extra);
        if (params.size != sizeof(Params) && (count || !wide)) return 0;
    }
    const auto page = codepage(t.font);
    std::size_t length = std::size_t(std::max(count, 0));
    if (count == -1) length = !ptr ? 0 : wide ? c.wide(ptr, 1u << 20).size() : c.narrow(ptr, 1u << 20).size();
    const auto in = read_text(c, ptr, length, wide, page);
    const auto drawn = [&](std::size_t length) {
        if (!extra || params.size != sizeof(Params)) return;
        params.drawn = Word(length);
        c.memory.write(extra, params);
    };
    drawn(in.length);
    const auto f = frame(t.font, t.state.mapping);
    const auto tm = metrics(t.font, f);
    const int step = tm.height + (flags & dt_externalleading ? tm.external : 0);
    if (!count) return wide ? Va(step) : 0; // nothing is drawn or measured
    auto box = c.memory.read<Rect>(rect);
    const bool single = flags & dt_singleline, calculate = flags & dt_calcrect;
    const int left = add(box.left, params.left), right = sub(box.right, params.right);
    const int limit = std::max(0, sub(right, left));

    // DT_TABSTOP takes the tab width from bits 8 to 15 of the format.
    int tab = 8;
    Word format = flags;
    if (flags & dt_tabstop) {
        if (extra) tab = params.tab;
        else { tab = int(flags >> 8 & 0xff); format &= ~0xff00u; }
        if (tab <= 0) tab = 8;
    } else if (extra && params.tab > 0) tab = params.tab;
    const Paragraph words{f, t.state, bool(format & dt_expandtabs), tab * tm.average};
    const bool word_ellipsis = format & dt_word_ellipsis;
    const bool wrap = (format & dt_wordbreak) && !single;

    std::vector<Line> lines;
    const auto finish = [&](std::u16string_view text, int prefix, bool last, std::size_t taken) {
        Line line{std::u16string(text), prefix, 0, taken};
        line.width = words.width(line.text);
        const bool shorten = (format & (dt_end_ellipsis | dt_path_ellipsis)) && (last || (format & dt_path_ellipsis));
        if ((shorten || word_ellipsis) && line.width > limit && !line.text.empty()) {
            line.text = words.shorten(line.text, limit, format & dt_path_ellipsis);
            line.width = words.width(line.text);
        }
        lines.push_back(std::move(line));
    };
    // `start` is where the paragraph begins in the caller's string.
    const auto paragraph = [&](std::u16string_view raw, std::size_t start, bool last) {
        // Take out the prefix characters first: "&&" is one ampersand.
        std::u16string text;
        std::vector<std::size_t> source;
        int prefix = -1;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == u'&' && !(format & dt_noprefix)) {
                if (++i == raw.size()) break;
                if (raw[i] != u'&') prefix = int(text.size());
            }
            text += raw[i];
            source.push_back(start + i);
        }
        source.push_back(start + raw.size());
        std::u16string_view rest(text);
        int at = 0;
        const auto part = [&](std::size_t n, std::size_t next, bool ends) {
            finish(rest.substr(0, n), prefix >= at && prefix < at + int(n) ? prefix - at : -1, ends, source[std::size_t(at) + next]);
        };
        while (wrap) {
            auto n = words.fit(rest, limit);
            if (n >= rest.size()) break;
            // Trailing spaces may hang over the edge.
            std::size_t end = n;
            if (rest[n] != u' ' && rest[n] != u'\t') {
                auto space = n ? rest.find_last_of(u" \t", n - 1) : rest.npos;
                std::size_t wide_break = n;
                while (wide_break > 0 && !(ideographic(rest[wide_break]) || ideographic(rest[wide_break - 1]))) --wide_break;
                if (wide_break > 0 && (space == rest.npos || wide_break > space)) end = wide_break;
                else if (space != rest.npos) end = space;
                else if (format & dt_editcontrol) end = std::max<std::size_t>(1, n);
                else {
                    end = rest.find_first_of(u" \t", n);
                    if (end == rest.npos) break;
                }
            }
            auto stop = end;
            while (stop > 0 && rest[stop - 1] == u' ') --stop;
            auto next = end;
            if (rest[next] == u'\t') ++next;
            else while (next < rest.size() && rest[next] == u' ') ++next;
            if (next >= rest.size()) { rest = rest.substr(0, stop); break; }
            if (!next) break;
            part(stop, next, false);
            at += int(next);
            rest.remove_prefix(next);
        }
        part(rest.size(), text.size() - std::size_t(at), last);
    };
    if (single) {
        std::u16string flat;
        for (std::size_t i = 0; i < in.text.size(); ++i) {
            const auto ch = in.text[i];
            if (ch == u'\r' && i + 1 < in.text.size() && in.text[i + 1] == u'\n') ++i;
            flat += ch == u'\r' || ch == u'\n' ? u' ' : ch;
        }
        paragraph(flat, 0, true);
    } else {
        std::u16string_view rest(in.text);
        while (true) {
            const auto end = rest.find_first_of(u"\r\n");
            const bool last = end == rest.npos;
            paragraph(rest.substr(0, end), std::size_t(rest.data() - in.text.data()), last);
            if (last) break;
            const bool pair = rest[end] == u'\r' && end + 1 < rest.size() && rest[end + 1] == u'\n';
            rest.remove_prefix(end + (pair ? 2 : 1));
            if (rest.empty()) break; // a final line break opens no line
        }
    }
    // An edit control never shows a partly visible last line.
    if ((format & dt_editcontrol) && !single && !calculate) {
        const auto room = std::size_t(std::max(1, std::abs(sub(box.bottom, box.top)) / std::max(1, step)));
        if (room < lines.size()) {
            lines.resize(room);
            drawn(std::min(lines.back().taken, in.length));
        }
    }
    int widest = 0;
    for (const auto& line : lines) widest = std::max(widest, line.width);

    // Lines run down the device even where logical y points up.
    const int sense = t.state.mapping.matrix().m22 < 0 ? -1 : 1;
    const int total = in.text.empty() && !single ? 0 : int(lines.size()) * step;
    int y = box.top;
    if (single && (format & dt_vcenter)) y = add(y, sub(sub(box.bottom, box.top) / 2, sense * tm.height / 2));
    else if (single && (format & dt_bottom)) y = sub(box.bottom, sense * tm.height);
    const int bottom = add(y, sense * total);

    if ((format & dt_modifystring) && ptr && !lines.empty()) {
        std::u16string shown;
        for (const auto& line : lines) shown += line.text;
        if (shown != in.text && shown.find(u"...") != shown.npos) {
            // The buffer has room for four more characters.
            shown.resize(std::min(shown.size(), in.length + 3));
            if (wide) c.memory.write(ptr, shown.c_str(), (shown.size() + 1) * 2);
            else if (page == 65001) {
                const auto bytes = acp::encode(shown);
                c.memory.write(ptr, bytes.c_str(), bytes.size() + 1);
            }
        }
    }
    if (calculate) {
        box.right = add(add(left, widest), params.right);
        box.bottom = add(box.top, sense * total);
        c.memory.write(rect, box);
    } else if (t.dst.surface) {
        Painter painter{t, f};
        Rect device = c.memory.read<Rect>(rect);
        if (!t.state.mapping.rectangle(device)) return fail(c, 534);
        if (device.left > device.right) std::swap(device.left, device.right);
        if (device.top > device.bottom) std::swap(device.top, device.bottom);
        const auto clip = painter.clipping(flags & dt_noclip ? nullptr : &device);
        for (const auto& line : lines) {
            int x = left;
            if (format & dt_center) x = add(x, sub(sub(right, left), line.width) / 2);
            else if (format & dt_right) x = sub(right, line.width);
            words.runs(line.text, [&](std::size_t offset, std::u16string_view run, int begin, int end) {
                const auto at = [&](int logical, double down, double& dx, double& dy) {
                    Point p{add(x, logical), y};
                    if (!t.state.mapping.device(p)) return false;
                    dx = p.x + down * f.turn.c;
                    dy = p.y + down * f.turn.d;
                    return true;
                };
                double dx{}, dy{};
                if (!run.empty() && !(format & dt_prefixonly)) {
                    auto extent = measure(run, f, t.state);
                    const auto layout = spaced(std::move(extent), run, f, t.state, false);
                    if (at(t.state.mapping.mirrored() ? end : begin, f.face->ascent, dx, dy)) painter.draw(clip, dx, dy, layout, t.opaque);
                }
                const auto mark = std::size_t(line.prefix);
                if (line.prefix < 0 || (format & dt_hideprefix) || mark < offset || mark >= offset + run.size()) return;
                const auto ends = measure(run, f, t.state).ends;
                const int from = mark == offset ? 0 : ends[mark - offset - 1], to = ends[mark - offset];
                Point a{add(x, begin + from), y}, b{add(x, begin + to), y};
                if (!t.state.mapping.device(a) || !t.state.mapping.device(b)) return;
                const int row = a.y + f.face->ascent + 1;
                Rect bar{std::min(a.x, b.x), row, std::max(a.x, b.x), row + 1};
                if (f.upright()) for (auto r : clip) {
                    r = {std::max(r.left, bar.left), std::max(r.top, bar.top), std::min(r.right, bar.right), std::min(r.bottom, bar.bottom)};
                    if (!r.empty()) painter.fill({r}, t.dst.ink);
                }
            });
            y = add(y, sense * step);
        }
    }
    // The distance from the top of the rectangle to the end of the text.
    const int reached = sense * sub(bottom, box.top);
    return Va(reached ? reached : 1);
}

// ------------------------------------------------------------------- queries

namespace {

template<class Char>
std::vector<std::uint8_t> outline_metrics(const Font& font, const Frame& frame) {
    const auto facts = offscreen::font_facts(frame.style);
    const auto& face = frame.face->face;
    const auto tm = metrics_of<Char>(font, frame);
    std::vector<std::uint8_t> out(232);
    auto put = [&](std::size_t at, auto value) { std::memcpy(out.data() + at, &value, sizeof(value)); };
    const std::size_t base = 4 + sizeof(tm);
    std::memcpy(out.data() + 4, &tm, sizeof(tm));
    std::copy(facts.panose.begin(), facts.panose.end(), out.begin() + base + 1);
    auto across = [&](double v) { return frame.across(v); };
    auto along = [&](double v) { return frame.along(v); };
    double slant = facts.slant;
    if (frame.face->slanted) slant = -14;
    const double radians = slant * std::numbers::pi / 180;
    unsigned selection = facts.selection;
    if (frame.face->embolden) selection = (selection & ~0x40u) | 0x20;
    if (frame.face->slanted) selection = (selection & ~0x40u) | 1;
    double ascent = facts.ascent, descent = facts.descent, leading = facts.leading;
    if (face && face->file == nullptr) { /* the host's copy keeps its typographic metrics */ }
    std::int32_t fields[31]{
        std::int32_t(selection), std::int32_t(facts.embedding & 0x30e),
        slant ? 1000 : 1, slant ? int(std::lround(-1000 * std::tan(radians))) : 0, int(std::lround(slant * 10)),
        std::int32_t(facts.units), along(facts.typo_ascent), -along(facts.typo_descent), along(facts.typo_leading),
        along(facts.cap_height), along(facts.x_height),
        across(facts.box_left), along(facts.box_top), across(facts.box_right), along(facts.box_bottom),
        tm.ascent, -tm.descent, along(leading), std::int32_t(facts.lowest_ppem),
        across(facts.sub_x), along(facts.sub_y), across(facts.sub_dx), -along(facts.sub_dy),
        across(facts.super_x), along(facts.super_y), across(facts.super_dx), along(facts.super_dy),
        std::max(1, along(facts.strikeout_size)), along(facts.strikeout_position),
        std::max(1, along(facts.underline_thickness)), along(facts.underline_position)};
    (void)ascent;
    (void)descent;
    std::memcpy(out.data() + base + 12, fields, sizeof(fields));
    std::u16string family = face ? face->family : choose(font).name;
    if (family.empty()) family = facts.family;
    const auto style = face ? face->style : facts.style.empty() ? std::u16string(u"Regular") : facts.style;
    const auto full = face ? face->full : style == u"Regular" ? family : family + u" " + style;
    const std::u16string strings[]{family, full, style, full};
    for (int i = 0; i < 4; ++i) {
        put(200 + 8 * i, std::uint64_t(out.size()));
        if constexpr (sizeof(Char) == 2) {
            for (auto ch : strings[i]) { out.push_back(std::uint8_t(ch)); out.push_back(std::uint8_t(ch >> 8)); }
            out.push_back(0);
            out.push_back(0);
        } else {
            for (auto ch : acp::encode(strings[i])) out.push_back(std::uint8_t(ch));
            out.push_back(0);
        }
    }
    put(0, std::uint32_t(out.size()));
    return out;
}

// A glyph's integer cell on the device: the black box, its origin and the
// advance, all y up, after a further 2x2 map.
struct Cell {
    int left{}, top{}, width{1}, height{1};
    double step_x{}, step_y{};
    bool empty{true};
};
Cell cell_of(const offscreen::GlyphBox& g, const std::array<double, 4>& m, int advance, bool embolden) {
    Cell out;
    const auto map = [&](double x, double y) { return std::pair{m[0] * x + m[2] * y, m[1] * x + m[3] * y}; };
    std::tie(out.step_x, out.step_y) = map(advance, 0);
    if (g.width <= 0 || g.height <= 0) return out;
    double min_x = 1e300, min_y = 1e300, max_x = -1e300, max_y = -1e300;
    for (double x : {g.left, g.left + g.width + (embolden ? 1 : 0)})
        for (double y : {g.bottom, g.bottom + g.height}) {
            const auto [tx, ty] = map(x, y);
            min_x = std::min(min_x, tx); max_x = std::max(max_x, tx);
            min_y = std::min(min_y, ty); max_y = std::max(max_y, ty);
        }
    out.empty = false;
    out.left = int(std::floor(min_x + 1e-6));
    out.top = int(std::ceil(max_y - 1e-6));
    out.width = std::max(1, int(std::ceil(max_x - 1e-6)) - out.left);
    out.height = std::max(1, out.top - int(std::floor(min_y + 1e-6)));
    return out;
}

// GetGlyphOutline(dc, character, format, GLYPHMETRICS*, size, buffer, MAT2*)
Va glyph_outline(Call& c, const Font& font, const Frame& f, bool wide) {
    const Word format = Word(c.arg(2)), kind = format & ~0x180u;
    if (!c.arg(3) || !c.arg(6)) return gdi_error;
    if (kind > 6) return fail(c, 87, gdi_error);
    std::int32_t fixed[4];
    c.memory.read(c.arg(6), fixed, sizeof(fixed));
    const std::array<double, 4> given{fixed[0] / 65536.0, fixed[1] / 65536.0, fixed[2] / 65536.0, fixed[3] / 65536.0};
    // The escapement or world turn of the text comes first, seen y up.
    const std::array<double, 4> turn{f.turn.a, -f.turn.b, -f.turn.c, f.turn.d};
    const std::array<double, 4> m{
        given[0] * turn[0] + given[2] * turn[1], given[1] * turn[0] + given[3] * turn[1],
        given[0] * turn[2] + given[2] * turn[3], given[1] * turn[2] + given[3] * turn[3]};
    const auto& face = *f.face;
    unsigned id = Short(c.arg(1));
    if (format & 0x80) { // GGO_GLYPH_INDEX
        if (face.face && id >= face.face->glyphs()) return gdi_error;
    } else {
        char32_t code = id;
        if (!wide) {
            const auto page = codepage(font);
            const bool pair = page != 65001 && page != 42 && (code & 0xff00) &&
                              faces::decode(page, std::string{char(code >> 8), char(code)}).size() == 1;
            const auto text = faces::decode(page, pair ? std::string{char(code >> 8), char(code)} : std::string(1, char(code)));
            code = text.empty() ? char32_t(U'?') : char32_t(text[0]);
        }
        id = face.glyph(code).id;
    }
    const char32_t index[]{id};
    const auto glyph = offscreen::glyph_boxes(f.style, index, true).front();
    auto cell = cell_of(glyph, m, face.advance(std::uint16_t(id)) - (face.embolden ? 1 : 0), face.embolden);
    if (face.embolden) cell.step_x += 1; // simulated weight adds one device pixel
    struct { Word box_x, box_y; int origin_x, origin_y; std::int16_t step_x, step_y; } metrics{
        Word(cell.width), Word(cell.height), cell.left, cell.top,
        std::int16_t(std::lround(cell.step_x)), std::int16_t(std::lround(cell.step_y))};
    if (kind == 0) { c.memory.write(c.arg(3), metrics); return 1; } // GGO_METRICS
    const Word capacity = Word(c.arg(4));
    const Va buffer = c.arg(5);
    std::vector<std::uint8_t> data;
    if (kind == 1 || kind >= 4) {
        // GGO_BITMAP: 1 bpp; GGO_GRAY2/4/8: 5, 17 or 65 levels. Rows are
        // DWORD aligned, top row first.
        if (!cell.empty) {
            const auto coverage = offscreen::glyph_coverage(f.style, id, cell.left, cell.top, cell.width, cell.height, m);
            const std::size_t row = kind == 1 ? std::size_t((cell.width + 31) / 32 * 4) : std::size_t((cell.width + 3) & ~3);
            data.assign(row * std::size_t(cell.height), 0);
            const unsigned levels = kind == 4 ? 4 : kind == 5 ? 16 : 64;
            for (int y = 0; y < cell.height; ++y)
                for (int x = 0; x < cell.width; ++x) {
                    const unsigned v = coverage[std::size_t(y) * std::size_t(cell.width) + std::size_t(x)];
                    if (kind == 1) { if (v >= 128) data[std::size_t(y) * row + std::size_t(x / 8)] |= std::uint8_t(0x80 >> (x % 8)); }
                    else data[std::size_t(y) * row + std::size_t(x)] = std::uint8_t((v * levels + 127) / 255);
                }
        }
    } else {
        // GGO_NATIVE (quadratic) or GGO_BEZIER (cubic) outlines:
        // TTPOLYGONHEADER per contour followed by TTPOLYCURVE records.
        const bool cubic = kind == 3;
        struct Vertex { std::int32_t x, y; bool operator==(const Vertex&) const = default; };
        const auto convert = [&](double x, double y) {
            const auto map = [](double v) { return std::int32_t(std::lround(v * 65536)); };
            return Vertex{map(m[0] * x + m[2] * y), map(m[1] * x + m[3] * y)};
        };
        const auto put32 = [&](std::int32_t v) { for (int i = 0; i < 4; ++i) data.push_back(std::uint8_t(Word(v) >> (8 * i))); };
        const auto put = [&](Vertex v) { put32(v.x); put32(v.y); };
        struct Record { int type; std::vector<Vertex> points; };
        std::vector<Record> records;
        Vertex first{};
        double cx = 0, cy = 0;
        bool open = false;
        const auto extend = [&](int type) -> std::vector<Vertex>& {
            if (records.empty() || records.back().type != type) records.push_back({type, {}});
            return records.back().points;
        };
        const auto finish = [&] {
            if (!open) return;
            open = false;
            const auto header = data.size();
            put32(0);
            put32(24); // TT_POLYGON_TYPE
            put(first);
            for (auto& r : records) {
                data.push_back(std::uint8_t(r.type));
                data.push_back(0);
                data.push_back(std::uint8_t(r.points.size()));
                data.push_back(std::uint8_t(r.points.size() >> 8));
                for (auto p : r.points) put(p);
            }
            const auto length = Word(data.size() - header);
            std::memcpy(data.data() + header, &length, 4);
            records.clear();
        };
        for (const auto& e : offscreen::glyph_path(f.style, id)) {
            if (e.kind == 0) {
                finish();
                first = convert(e.x[0], e.y[0]);
                open = true;
                cx = e.x[0];
                cy = e.y[0];
                continue;
            }
            if (e.kind == 4) { finish(); continue; }
            if (!open) continue;
            const int last = e.kind == 1 ? 0 : e.kind == 2 ? 1 : 2;
            if (e.kind == 1) extend(1).push_back(convert(e.x[0], e.y[0])); // TT_PRIM_LINE
            else if (cubic) {
                auto& points = extend(3); // TT_PRIM_CSPLINE
                if (e.kind == 2) { // exact quadratic-to-cubic elevation
                    points.push_back(convert(cx + 2.0 / 3 * (e.x[0] - cx), cy + 2.0 / 3 * (e.y[0] - cy)));
                    points.push_back(convert(e.x[1] + 2.0 / 3 * (e.x[0] - e.x[1]), e.y[1] + 2.0 / 3 * (e.y[0] - e.y[1])));
                    points.push_back(convert(e.x[1], e.y[1]));
                } else for (int i = 0; i < 3; ++i) points.push_back(convert(e.x[i], e.y[i]));
            } else {
                // TT_PRIM_QSPLINE: controls, then the end; the points
                // between two controls are implied. A cubic segment becomes
                // the closest single quadratic.
                const Vertex control = e.kind == 2 ? convert(e.x[0], e.y[0])
                    : convert((3 * (e.x[0] + e.x[1]) - cx - e.x[2]) / 4, (3 * (e.y[0] + e.y[1]) - cy - e.y[2]) / 4);
                const auto end = convert(e.x[last], e.y[last]);
                if (records.empty() || records.back().type != 2) records.push_back({2, {}});
                auto& points = records.back().points;
                if (points.size() >= 2) {
                    const auto before = points[points.size() - 2], middle = points.back();
                    if (std::abs((std::int64_t(before.x) + control.x) / 2 - middle.x) <= 1 &&
                        std::abs((std::int64_t(before.y) + control.y) / 2 - middle.y) <= 1) points.pop_back();
                    else records.push_back({2, {}});
                }
                records.back().points.push_back(control);
                records.back().points.push_back(end);
            }
            cx = e.x[last];
            cy = e.y[last];
        }
        finish();
    }
    if (buffer && capacity && !data.empty() && capacity < data.size()) return fail(c, 122, gdi_error);
    if (buffer && capacity && data.empty()) return gdi_error;
    c.memory.write(c.arg(3), metrics);
    if (!buffer || !capacity) return data.size();
    c.memory.write(buffer, data.data(), data.size());
    return data.size();
}

using CoverageRanges = std::shared_ptr<const std::vector<std::pair<char16_t, char16_t>>>;

CoverageRanges coverage(const Frame& f) {
    static std::mutex lock;
    static std::map<std::pair<unsigned, bool>, CoverageRanges> host;
    static std::map<const faces::Face*, std::pair<faces::FacePtr, CoverageRanges>> known;
    static std::uint64_t seen{};
    if (const auto& face = f.face->face) {
        std::scoped_lock hold(lock);
        if (const auto now = faces::generation(); now != seen) { known.clear(); seen = now; }
        if (auto it = known.find(face.get()); it != known.end() && it->second.first == face) return it->second.second;
        auto ranges = std::make_shared<std::vector<std::pair<char16_t, char16_t>>>();
        for (auto [low, high] : sfnt::coverage(face->table(sfnt::tag("cmap"))))
            if (low <= 0xffff) ranges->push_back({char16_t(low), char16_t(std::min(high, 0xffffu))});
        if (known.size() >= 128) known.clear();
        known[face.get()] = {face, ranges};
        return ranges;
    }
    const std::pair<unsigned, bool> key{f.style.weight >= 600, f.style.mono};
    {
        std::scoped_lock hold(lock);
        if (auto it = host.find(key); it != host.end()) return it->second;
    }
    auto ranges = std::make_shared<std::vector<std::pair<char16_t, char16_t>>>();
    for (char32_t ch = 0x20; ch < 0xfffe; ++ch) {
        if ((ch >= 0xd800 && ch < 0xe000) || !f.face->glyph(ch).id) continue;
        if (!ranges->empty() && ranges->back().second + 1 == int(ch)) ranges->back().second = char16_t(ch);
        else ranges->push_back({char16_t(ch), char16_t(ch)});
    }
    std::scoped_lock hold(lock);
    return host.try_emplace(key, std::move(ranges)).first->second;
}

struct Kern { Short first, second; int amount; };

std::vector<Kern> kerning(const Frame& f) {
    std::vector<Kern> out;
    const auto& face = f.face->face;
    if (!face) return out;
    const auto pairs = sfnt::kerning(face->table(sfnt::tag("kern")));
    if (pairs.empty()) return out;
    const auto ranges = coverage(f);
    std::vector<std::pair<unsigned, Short>> codes; // (glyph id, char code)
    for (auto [low, high] : *ranges)
        for (unsigned ch = low; ch <= high; ++ch) codes.emplace_back(f.face->glyph(ch).id, Short(ch));
    std::ranges::stable_sort(codes, {}, &std::pair<unsigned, Short>::first);
    auto range_of = [&](unsigned glyph) {
        return std::ranges::equal_range(codes, glyph, {}, &std::pair<unsigned, Short>::first);
    };
    for (const auto& p : pairs) {
        const auto a = range_of(p.left), b = range_of(p.right);
        if (a.empty() || b.empty()) continue;
        const int amount = f.across(double(p.amount) * f.face->em * f.face->stretch / face->units);
        for (const auto& [ga, x] : a) for (const auto& [gb, y] : b) out.push_back({x, y, amount});
    }
    return out;
}

} // namespace

bool text_query(std::string_view name) {
    constexpr std::string_view names[]{
        "GdiGetCharDimensions", "GdiGetCodePage", "GetCharABCWidthsA", "GetCharABCWidthsFloatA",
        "GetCharABCWidthsFloatW", "GetCharABCWidthsI", "GetCharABCWidthsW", "GetCharWidth32A",
        "GetCharWidth32W", "GetCharWidthA", "GetCharWidthFloatA", "GetCharWidthFloatW",
        "GetCharWidthI", "GetCharWidthW", "GetCharacterPlacementA", "GetCharacterPlacementW",
        "GetFontData", "GetFontLanguageInfo", "GetFontUnicodeRanges", "GetGlyphIndicesA",
        "GetGlyphIndicesW", "GetGlyphOutline", "GetGlyphOutlineA", "GetGlyphOutlineW",
        "GetKerningPairs", "GetKerningPairsA", "GetKerningPairsW", "GetOutlineTextMetricsA",
        "GetOutlineTextMetricsW", "GetTextCharacterExtra", "GetTextCharset", "GetTextCharsetInfo",
        "GetTextExtentExPointA", "GetTextExtentExPointI", "GetTextExtentExPointW", "GetTextExtentPoint32A",
        "GetTextExtentPoint32W", "GetTextExtentPointA", "GetTextExtentPointI", "GetTextExtentPointW",
        "GetTextFaceA", "GetTextFaceW", "GetTextMetricsA", "GetTextMetricsW",
        "SetTextCharacterExtra", "SetTextJustification"};
    return std::ranges::binary_search(names, name);
}

Va query_text(std::string_view name, Call& c, TextTarget& t) {
    auto& state = t.state;
    if (name == "GetTextCharacterExtra") return Word(state.extra);
    if (name == "SetTextCharacterExtra") return Word(std::exchange(state.extra, int(c.arg(1))));
    if (name == "SetTextJustification") {
        state.justify = int(c.arg(1));
        state.breaks = int(c.arg(2));
        return 1;
    }
    const auto& font = t.font;
    if (name == "GdiGetCodePage") {
        const auto page = codepage(font);
        return page;
    }
    if (name == "GdiGetCharDimensions") { // the average width dialog units use
        const auto f = frame(font, state.mapping);
        const auto tm = metrics(font, f);
        if (c.arg(1)) c.memory.write(c.arg(1), tm);
        if (c.arg(2)) c.memory.write(c.arg(2), tm.height);
        const int width = measure(u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", f, state).width;
        return Va((width / 26 + 1) / 2);
    }
    if (name.starts_with("GetTextCharset")) {
        if (name == "GetTextCharsetInfo" && c.arg(1)) {
            struct { Word unicode[4]{}, codepages[2]{}; } signature;
            if (const auto face = faces::realize(style(font))->face) {
                std::copy_n(face->unicode, 4, signature.unicode);
                std::copy_n(face->codepages, 2, signature.codepages);
            } else {
                // The interface fonts cover the Latin, Greek and Cyrillic pages.
                signature.unicode[0] = 0x0000028f;
                signature.codepages[0] = 0x0000000f;
            }
            c.memory.write(c.arg(1), signature);
        }
        return charset(font);
    }
    if (name.starts_with("GetTextFace")) {
        const auto face = choose(font).name;
        const int count = int(c.arg(1));
        const auto buffer = c.arg(2);
        if (name.ends_with('W')) {
            if (!buffer) return face.size() + 1;
            if (count <= 0) return fail(c, 87);
            const auto n = std::min<std::size_t>(face.size(), std::size_t(count) - 1);
            const auto text = face.substr(0, n);
            c.memory.write(buffer, text.c_str(), (n + 1) * 2);
            return n + 1;
        }
        // Unlike the wide form, the count leaves out the terminator.
        auto narrow = acp::encode(face);
        if (!buffer) return narrow.size() + 1;
        if (count <= 0) return 0;
        narrow.resize(std::min<std::size_t>(narrow.size(), std::size_t(count) - 1));
        c.memory.write(buffer, narrow.c_str(), narrow.size() + 1);
        return narrow.size();
    }

    const auto f = frame(font, state.mapping);
    const auto& face = *f.face;
    if (name == "GetTextMetricsW") {
        if (!c.arg(1)) return fail(c, 87);
        c.memory.write(c.arg(1), metrics_of<char16_t>(font, f));
        return 1;
    }
    if (name == "GetTextMetricsA") {
        if (!c.arg(1)) return fail(c, 87);
        c.memory.write(c.arg(1), metrics_of<unsigned char>(font, f));
        return 1;
    }
    if (name.starts_with("GetOutlineTextMetrics")) {
        auto data = name.ends_with('W') ? outline_metrics<char16_t>(font, f) : outline_metrics<unsigned char>(font, f);
        if (!c.arg(2)) return data.size();
        const Word capacity = Word(c.arg(1));
        // A short buffer receives a whole structure without the strings, or
        // as much of the structure as it holds.
        if (capacity < data.size()) std::fill(data.begin() + 200, data.begin() + 232, std::uint8_t(0));
        const auto n = std::min<std::size_t>(capacity < data.size() ? std::min(capacity, 232u) : data.size(), data.size());
        if (capacity < data.size()) std::memcpy(data.data(), &capacity, 4);
        c.memory.write(c.arg(2), data.data(), n);
        return capacity < data.size() ? capacity : data.size();
    }
    if (name.starts_with("GetTextExtent")) {
        const bool indices = name.ends_with('I'), extended = name.starts_with("GetTextExtentEx");
        const bool wide = indices || name.ends_with('W');
        const auto length = Word(c.arg(2));
        const Va out = c.arg(extended ? 6 : 3);
        if (length > (1u << 20) || !out || (length && !c.arg(1))) return fail(c, 87);
        // The ANSI form takes only -1 for an unlimited extent.
        const int limit = extended ? int(c.arg(3)) : -1;
        if (extended && !wide && limit < -1) return fail(c, 87);
        const auto in = read_text(c, c.arg(1), length, wide, codepage(font));
        const auto extent = measure(in.text, f, state, indices);
        if (extended) {
            auto ends = extent.ends;
            if (!in.units.empty()) {
                ends.clear();
                for (auto n : in.units) ends.push_back(n ? extent.ends[std::size_t(n) - 1] : 0);
            }
            if (c.arg(4)) {
                int fit = 0;
                while (fit < int(ends.size()) && (limit < 0 || ends[std::size_t(fit)] <= limit)) ++fit;
                c.memory.write(c.arg(4), fit);
                if (c.arg(5)) c.memory.write(c.arg(5), ends.data(), std::size_t(fit) * 4);
            } else if (c.arg(5) && !ends.empty()) c.memory.write(c.arg(5), ends.data(), ends.size() * 4);
        }
        c.memory.write(out, Size{extent.width, extent.height});
        return 1;
    }
    if (name.starts_with("GetCharWidth") || name.starts_with("GetCharABCWidths")) {
        std::vector<char32_t> ids;
        Va output;
        if (name.ends_with('I')) {
            // (dc, first glyph, count, glyph array or NULL, output)
            const Word first = Word(c.arg(1)), count = Word(c.arg(2));
            if (count > 65536 || !c.arg(4)) return fail(c, 87);
            for (Word i = 0; i < count; ++i) ids.push_back(c.arg(3) ? c.memory.read<Short>(c.arg(3) + 2 * i) : Short(first + i));
            output = c.arg(4);
        } else {
            const Word first = Word(c.arg(1)), last = Word(c.arg(2));
            if (last < first || !c.arg(3)) return fail(c, 87);
            output = c.arg(3);
            if (name.ends_with('W')) {
                if (last - first >= 65536) return fail(c, 87);
                for (Word ch = first; ch <= last; ++ch) ids.push_back(face.glyph(Short(ch)).id);
            } else {
                // Characters of the font's code page; double-byte characters
                // carry their lead byte in the high byte.
                const auto page = codepage(font);
                if (last - first >= 256 || (last > 0xff && (page == 65001 || page == 42 || (first ^ last) >> 8 || last > 0xffff)))
                    return fail(c, 87);
                for (Word ch = first; ch <= last; ++ch) {
                    if (page == 65001) { ids.push_back(face.glyph(ch < 0x80 ? ch : U'?').id); continue; }
                    std::string bytes;
                    if (ch > 0xff) bytes += char(ch >> 8);
                    bytes += char(ch);
                    const auto text = faces::decode(page, bytes);
                    ids.push_back(face.glyph(text.empty() ? char32_t(U'?') : char32_t(text[0])).id);
                }
            }
        }
        if (name.starts_with("GetCharWidth")) {
            const bool real = name.starts_with("GetCharWidthFloat");
            for (std::size_t i = 0; i < ids.size(); ++i) {
                const int w = f.across(face.advance(std::uint16_t(ids[i])));
                if (real) c.memory.write(output + 4 * i, float(w) / 16);
                else c.memory.write(output + 4 * i, w);
            }
            return 1;
        }
        const auto boxes = offscreen::glyph_boxes(f.style, ids, true);
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            const int advance = face.advance(std::uint16_t(ids[i]));
            const auto cell = cell_of(boxes[i], {1, 0, 0, 1}, advance, face.embolden);
            const std::int32_t abc[3]{f.across(cell.left), std::max(1, f.across(cell.width)),
                                      f.across(advance) - f.across(cell.left) - std::max(1, f.across(cell.width))};
            if (name.starts_with("GetCharABCWidthsFloat")) {
                const float real[3]{float(abc[0]), float(abc[1]), float(abc[2])};
                c.memory.write(output + 12 * i, real);
            } else c.memory.write(output + 12 * i, abc);
        }
        return 1;
    }
    if (name.starts_with("GetGlyphOutline")) return glyph_outline(c, font, f, name.ends_with('W'));
    if (name == "GetFontData") {
        // (dc, table or 0, offset, buffer, size). Only a font the guest
        // supplied itself is available; host files never cross over, and
        // a few tables describe their faces instead.
        const Word given = Word(c.arg(1)), offset = Word(c.arg(2)), size = Word(c.arg(4));
        const bool own = face.face && face.face->file;
        const auto described = own ? std::vector<std::uint8_t>{} : offscreen::fonts::described_table(face.face, __builtin_bswap32(given));
        if (!own && described.empty()) return fail(c, 50, gdi_error);
        const auto& bytes = own ? face.face->file->bytes : described;
        sfnt::Bytes data = bytes;
        if (!own) data = described;
        else if (given == 0x66637474) data = bytes; // "ttcf"
        else if (given) {
            const auto found = sfnt::table(bytes, face.face->index, __builtin_bswap32(given));
            if (!found) return gdi_error;
            data = *found;
        } else data = data.subspan(std::min(sfnt::directory(bytes, face.face->index), bytes.size()));
        if (offset > data.size()) return gdi_error;
        data = data.subspan(offset);
        if (!c.arg(3) || !size) return data.size();
        const auto n = std::min<std::size_t>(size, data.size());
        if (n) c.memory.write(c.arg(3), data.data(), n);
        return n;
    }
    if (name == "GetFontLanguageInfo") return kerning(f).empty() ? 0 : 0x0008; // GCP_USEKERNING
    if (name == "GetFontUnicodeRanges") {
        // GLYPHSET { cbThis, flAccel, cGlyphsSupported, cRanges, WCRANGE ranges[] }
        const auto ranges_ptr = coverage(f);
        const auto& ranges = *ranges_ptr;
        const Va size = 16 + 4 * std::max<std::size_t>(1, ranges.size());
        if (!c.arg(1)) return size;
        Word total = 0;
        for (auto [low, high] : ranges) total += high - low + 1;
        const Word head[4]{Word(size), 0, total, Word(ranges.size())};
        c.memory.write(c.arg(1), head);
        for (std::size_t i = 0; i < ranges.size(); ++i) {
            const Short range[2]{ranges[i].first, Short(ranges[i].second - ranges[i].first + 1)};
            c.memory.write(c.arg(1) + 16 + 4 * i, range);
        }
        return size;
    }
    if (name.starts_with("GetKerningPairs")) {
        auto pairs = kerning(f);
        if (!name.ends_with('W')) std::erase_if(pairs, [](const Kern& k) { return k.first >= 0x80 || k.second >= 0x80; });
        const Word count = Word(c.arg(1));
        if (!c.arg(2)) return pairs.size();
        if (!count) return fail(c, 87);
        const auto n = std::min<std::size_t>(count, pairs.size());
        if (n) c.memory.write(c.arg(2), pairs.data(), n * sizeof(Kern));
        return n;
    }
    if (name.starts_with("GetGlyphIndices")) {
        // (dc, text, count, indices, GGI_MARK_NONEXISTING_GLYPHS)
        const auto count = Word(c.arg(2));
        if (count > (1u << 20) || (count && !c.arg(1))) return fail(c, 87, gdi_error);
        const auto in = read_text(c, c.arg(1), count, name.ends_with('W'), codepage(font));
        if (!c.arg(3)) return in.text.size();
        const bool mark = Word(c.arg(4)) & 1;
        for (std::size_t i = 0; i < in.text.size(); ++i) {
            auto glyph = face.glyph(in.text[i]).id;
            if (!glyph && mark) glyph = 0xffff;
            c.memory.write(c.arg(3) + 2 * i, glyph);
        }
        return in.text.size();
    }
    // GetCharacterPlacement(dc, text, count, max extent, GCP_RESULTS*, flags)
    const bool wide = name.ends_with('W');
    const Word count = Word(c.arg(2)), flags = Word(c.arg(5));
    const int limit = int(c.arg(3));
    const Va results = c.arg(4);
    if (!count) return 0;
    if (count > 65536 || !c.arg(1)) return fail(c, 87);
    const auto in = read_text(c, c.arg(1), count, wide, codepage(font));
    const auto extent = measure(in.text, f, state);
    std::size_t fit = in.text.size();
    if (flags & 0x100000) // GCP_MAXEXTENT
        fit = std::size_t(std::ranges::find_if(extent.ends, [&](int x) { return x > limit; }) - extent.ends.begin());
    const int width = fit ? extent.ends[fit - 1] : 0;
    if (results) {
        struct Results { Word size, pad; Va out, order, dx, caret, kind, glyphs; Word count; int fit; };
        const auto r = c.memory.read<Results>(results);
        const auto n = std::min<std::size_t>(fit, r.count);
        for (std::size_t i = 0; i < n; ++i) {
            const int start = i ? extent.ends[i - 1] : 0;
            if (r.out) {
                if (wide) c.memory.write<char16_t>(r.out + 2 * i, in.text[i]);
                else c.memory.write<char>(r.out + i, in.text[i] < 0x80 ? char(in.text[i]) : '?');
            }
            if (r.order) c.memory.write<Word>(r.order + 4 * i, Word(i));
            if (r.dx) c.memory.write<int>(r.dx + 4 * i, extent.ends[i] - start);
            if (r.caret) c.memory.write<int>(r.caret + 4 * i, start);
            if (r.kind) c.memory.write<std::uint8_t>(r.kind + i, 1); // GCPCLASS_LATIN
            if (r.glyphs) c.memory.write<Short>(r.glyphs + 2 * i, face.glyph(in.text[i]).id);
        }
        c.memory.write<Word>(results + 56, Word(n));
        c.memory.write<int>(results + 60, int(fit));
    }
    return Word(width & 0xffff) | Word(f.along(face.ascent + face.descent) & 0xffff) << 16;
}

} // namespace transmute::win64::gdi
