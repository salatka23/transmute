#include "win64/gui/fonts.hpp"

#import <CoreText/CoreText.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>

#include "win64/gui/core_graphics.hpp"
#include "win64/gui/core_text.hpp"
#include "win64/runtime/core_foundation.hpp"

// Tables for the faces of the host, written here from what GDI and
// DirectWrite tell a program about a face anyway: its names and metrics, the
// glyph for each character, and each glyph's width and left bearing. Text shapers such as
// HarfBuzz ask for them. The host's own tables, outlines and layout rules
// stay behind, so ligatures and kerning are absent from such a face.
//
// https://learn.microsoft.com/typography/opentype/spec/otff
namespace transmute::win64::offscreen::fonts {

namespace {

using sfnt::tag;
using Table = std::vector<std::uint8_t>;

struct Writer {
    Table out;
    void u8(unsigned v) { out.push_back(std::uint8_t(v)); }
    void u16(long v) { u8(unsigned(v >> 8)); u8(unsigned(v)); }
    void u32(std::uint32_t v) { u16(long(v >> 16)); u16(long(v & 0xffff)); }
    void set(std::size_t at, std::uint32_t v) { for (unsigned i = 0; i < 4; ++i) out[at + i] = std::uint8_t(v >> (24 - 8 * i)); }
};

struct Source {
    const Face& face;
    CTFontRef font; // one unit is one point
    explicit Source(const Face& f)
        : face(f), font(CTFontCreateWithFontDescriptor(static_cast<CTFontDescriptorRef>(f.descriptor), f.units, nullptr)) {}
    ~Source() { if (font) CFRelease(font); }
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    long count() const { return std::clamp<long>(CTFontGetGlyphCount(font), 1, 65535); }
    static long whole(double v) { return std::clamp(std::lround(v), -32768l, 32767l); }
    CGGlyph glyph(char32_t ch) const {
        UniChar units[2]{UniChar(ch), 0};
        const bool pair = ch >= 0x10000;
        if (pair) {
            units[0] = UniChar(0xd800 + ((ch - 0x10000) >> 10));
            units[1] = UniChar(0xdc00 + ((ch - 0x10000) & 0x3ff));
        }
        CGGlyph out[2]{};
        return CTFontGetGlyphsForCharacters(font, units, out, pair ? 2 : 1) ? out[0] : 0;
    }
    double advance(CGGlyph g) const { return CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &g, nullptr, 1); }
};

using Map = std::vector<std::pair<char32_t, CGGlyph>>;

Map characters(const Source& s) {
    Map out;
    if (s.face.symbol) {
        // The symbol encoding keeps bytes at U+F000.
        out.reserve(224);
        for (char32_t ch = 0x20; ch < 0x100; ++ch)
            if (const auto g = symbol_glyph(s.font, unsigned(ch))) out.emplace_back(0xf000 + ch, g);
        return out;
    }
    for (const auto [first, last] : sfnt::coverage(s.face.table(tag("cmap"))))
        for (char32_t ch = first; ch <= last && ch < 0x110000; ++ch)
            if (const auto g = s.glyph(ch); g && ch != 0xffff) out.emplace_back(ch, g);
    std::ranges::sort(out, {}, &std::pair<char32_t, CGGlyph>::first);
    out.erase(std::unique(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), out.end());
    return out;
}

struct Run { char32_t first, last; CGGlyph glyph; };
std::vector<Run> runs(const Map& map, char32_t limit) {
    std::vector<Run> out;
    for (const auto [ch, g] : map) {
        if (ch > limit) break;
        if (!out.empty() && ch == out.back().last + 1 && g == CGGlyph(out.back().glyph + (ch - out.back().first))) out.back().last = ch;
        else out.push_back({ch, ch, g});
    }
    return out;
}

Table cmap(const Source& s) {
    const auto map = characters(s);
    // Format 4 has a segment for each run, or for each gapless range with a
    // list of its glyphs where runs are too many for its 16-bit length.
    auto list = runs(map, 0xfffe);
    std::vector<std::pair<char32_t, char32_t>> spans;
    const bool arrays = list.size() > 7000;
    if (arrays) {
        for (const auto& r : list)
            if (!spans.empty() && r.first == spans.back().second + 1) spans.back().second = r.last;
            else spans.push_back({r.first, r.last});
    } else for (const auto& r : list) spans.push_back({r.first, r.last});

    const auto wide = [&] {
        Writer w;
        const auto all = runs(map, 0x10ffff);
        w.u16(12); w.u16(0);
        w.u32(std::uint32_t(16 + 12 * all.size())); w.u32(0); w.u32(std::uint32_t(all.size()));
        for (const auto& r : all) { w.u32(r.first); w.u32(r.last); w.u32(r.glyph); }
        return w.out;
    }();
    Writer four;
    std::size_t glyphs = 0;
    if (arrays) for (const auto [a, b] : spans) glyphs += b - a + 1;
    const std::size_t segments = spans.size() + 1, size = 16 + 8 * segments + 2 * glyphs;
    const bool fits = size <= 0xffff;
    if (fits) {
        unsigned log = 0;
        while (std::size_t(2) << log <= segments) ++log;
        const long range = long(2) << log;
        four.u16(4); four.u16(long(size)); four.u16(0);
        four.u16(long(segments * 2)); four.u16(range); four.u16(long(log)); four.u16(long(segments * 2) - range);
        for (const auto [a, b] : spans) four.u16(long(b));
        four.u16(0xffff); four.u16(0);
        for (const auto [a, b] : spans) four.u16(long(a));
        four.u16(0xffff);
        for (std::size_t i = 0; i < spans.size(); ++i) four.u16(arrays ? 0 : long(list[i].glyph) - long(list[i].first));
        four.u16(1);
        std::size_t before = 0;
        for (std::size_t i = 0; i < spans.size(); ++i) {
            four.u16(arrays ? long((segments - i + before) * 2) : 0);
            before += spans[i].second - spans[i].first + 1;
        }
        four.u16(0);
        if (arrays) {
            std::size_t cursor = 0;
            for (const auto [a, b] : spans)
                for (auto ch = a; ch <= b; ++ch) {
                    while (cursor < map.size() && map[cursor].first < ch) ++cursor;
                    four.u16(map[cursor].second);
                }
        }
    }
    Writer w;
    const bool symbol = s.face.symbol;
    w.u16(0); w.u16(fits + !symbol);
    std::uint32_t at = 4 + 8 * std::uint32_t(fits + !symbol);
    if (fits) { w.u16(3); w.u16(symbol ? 0 : 1); w.u32(at); at += std::uint32_t(four.out.size()); }
    if (!symbol) { w.u16(3); w.u16(10); w.u32(at); }
    w.out.insert(w.out.end(), four.out.begin(), four.out.end());
    if (!symbol) w.out.insert(w.out.end(), wide.begin(), wide.end());
    return w.out;
}

Table head(const Source& s) {
    const auto box = CTFontGetBoundingBox(s.font);
    Writer w;
    w.u32(0x00010000); w.u32(0x00010000);
    w.u32(0); w.u32(0x5f0f3cf5);
    w.u16(0x000b); w.u16(long(s.face.units));
    for (int i = 0; i < 4; ++i) w.u32(0); // the dates
    w.u16(s.whole(CGRectGetMinX(box))); w.u16(s.whole(CGRectGetMinY(box)));
    w.u16(s.whole(CGRectGetMaxX(box))); w.u16(s.whole(CGRectGetMaxY(box)));
    w.u16((s.face.weight >= 600 ? 1 : 0) | (s.face.italic ? 2 : 0));
    w.u16(8); w.u16(2); w.u16(0); w.u16(0);
    return w.out;
}

Table hhea(const Source& s) {
    long widest = 0;
    for (long g = 0; g < s.count(); ++g) widest = std::max(widest, s.whole(s.advance(CGGlyph(g))));
    const auto box = CTFontGetBoundingBox(s.font);
    const double slant = CTFontGetSlantAngle(s.font);
    Writer w;
    w.u32(0x00010000);
    const auto host = s.face.table(tag("hhea"));
    if (host.size() >= 10) for (const std::size_t at : {4, 6, 8}) w.u16(sfnt::s16(host, at));
    else { w.u16(s.whole(CTFontGetAscent(s.font))); w.u16(-s.whole(CTFontGetDescent(s.font))); w.u16(s.whole(CTFontGetLeading(s.font))); }
    w.u16(widest); w.u16(s.whole(CGRectGetMinX(box))); w.u16(0); w.u16(s.whole(CGRectGetMaxX(box)));
    if (slant) { w.u16(1000); w.u16(std::lround(-1000 * std::tan(slant * M_PI / 180))); }
    else { w.u16(1); w.u16(0); }
    for (int i = 0; i < 6; ++i) w.u16(0);
    w.u16(s.count());
    return w.out;
}

Table hmtx(const Source& s) {
    std::vector<CGGlyph> glyphs(static_cast<std::size_t>(s.count()));
    for (std::size_t i = 0; i < glyphs.size(); ++i) glyphs[i] = CGGlyph(i);
    std::vector<CGSize> advances(glyphs.size());
    std::vector<CGRect> boxes(glyphs.size());
    CTFontGetAdvancesForGlyphs(s.font, kCTFontOrientationHorizontal, glyphs.data(), advances.data(), CFIndex(glyphs.size()));
    CTFontGetBoundingRectsForGlyphs(s.font, kCTFontOrientationHorizontal, glyphs.data(), boxes.data(), CFIndex(glyphs.size()));
    Writer w;
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
        w.u16(std::clamp(std::lround(advances[i].width), 0l, 65535l));
        w.u16(s.whole(boxes[i].origin.x));
    }
    return w.out;
}

Table maxp(const Source& s) {
    Writer w;
    w.u32(0x00005000); w.u16(s.count()); // the version without outlines in glyf
    return w.out;
}

Table os2(const Source& s) {
    const auto& f = s.face;
    // The positions that GetOutlineTextMetrics and DWRITE_FONT_METRICS1 report.
    const auto host = f.table(tag("OS/2"));
    const auto given = [&](std::size_t at, double fallback) { return host.size() >= at + 2 ? long(sfnt::s16(host, at)) : s.whole(fallback); };
    const double em = f.units, x = CTFontGetXHeight(s.font), cap = CTFontGetCapHeight(s.font), line = CTFontGetUnderlineThickness(s.font);
    const bool tall = sfnt::u16(host, 0) >= 2;
    Writer w;
    w.u16(4); w.u16(f.average); w.u16(long(f.weight)); w.u16(long(f.width)); w.u16(long(f.embedding));
    std::size_t at = 10;
    for (const double v : {.65 * em, .6 * em, 0., .075 * em, .65 * em, .6 * em, 0., .35 * em, line, x / 2}) { w.u16(given(at, v)); at += 2; }
    w.u16(0);
    for (const auto v : f.panose) w.u8(v);
    for (const auto v : f.unicode) w.u32(v);
    w.u32(0x20202020);
    const bool bold = f.weight >= 600;
    w.u16(long((f.selection & ~0x61u) | (f.italic ? 1 : 0) | (bold ? 0x20 : 0) | (bold || f.italic ? 0 : 0x40)));
    w.u16(long(f.first)); w.u16(long(f.last));
    w.u16(given(68, CTFontGetAscent(s.font))); w.u16(given(70, -CTFontGetDescent(s.font))); w.u16(given(72, CTFontGetLeading(s.font)));
    w.u16(f.ascent); w.u16(f.descent);
    for (const auto v : f.codepages) w.u32(v);
    w.u16(tall ? given(86, x) : s.whole(x)); w.u16(tall ? given(88, cap) : s.whole(cap));
    w.u16(0); w.u16(0x20); w.u16(0);
    return w.out;
}

Table post(const Source& s) {
    Writer w;
    w.u32(0x00030000);
    w.u32(std::uint32_t(std::int32_t(std::lround(CTFontGetSlantAngle(s.font) * 65536))));
    const auto host = s.face.table(tag("post"));
    w.u16(host.size() >= 12 ? sfnt::s16(host, 8) : s.whole(CTFontGetUnderlinePosition(s.font)));
    w.u16(host.size() >= 12 ? sfnt::s16(host, 10) : s.whole(CTFontGetUnderlineThickness(s.font)));
    w.u32(s.face.mono);
    for (int i = 0; i < 4; ++i) w.u32(0);
    return w.out;
}

Table name(const Source& s) {
    std::u16string script;
    for (const auto ch : s.face.full) if (ch > 32 && ch < 127) script += ch;
    const std::pair<unsigned, const std::u16string*> all[]{{1, &s.face.family}, {2, &s.face.style}, {3, &s.face.full}, {4, &s.face.full}, {6, &script}};
    Writer w;
    w.u16(0); w.u16(long(std::size(all))); w.u16(long(6 + 12 * std::size(all)));
    std::size_t at = 0;
    for (const auto& [id, text] : all) {
        w.u16(3); w.u16(1); w.u16(0x409); w.u16(long(id)); w.u16(long(text->size() * 2)); w.u16(long(at));
        at += text->size() * 2;
    }
    for (const auto& [id, text] : all) for (const auto ch : *text) w.u16(ch);
    return w.out;
}

} // namespace

std::vector<std::uint8_t> described_table(const FacePtr& face, std::uint32_t name_) {
    struct Maker { std::uint32_t name; Table (*make)(const Source&); };
    static constexpr Maker makers[]{{tag("cmap"), cmap}, {tag("head"), head}, {tag("hhea"), hhea}, {tag("hmtx"), hmtx},
                                    {tag("maxp"), maxp}, {tag("OS/2"), os2}, {tag("post"), post}, {tag("name"), name}};
    const auto maker = std::ranges::find(makers, name_, &Maker::name);
    if (!face || !face->descriptor || maker == std::end(makers)) return {};
    static std::mutex mutex;
    static std::map<std::pair<FacePtr, std::uint32_t>, Table> made;
    static std::uint64_t seen{};
    std::lock_guard hold(mutex);
    if (const auto now = generation(); now != seen) { made.clear(); seen = now; }
    if (const auto it = made.find({face, name_}); it != made.end()) return it->second;
    Table built;
    @autoreleasepool {
        const Source source(*face);
        if (source.font) built = maker->make(source);
    }
    if (made.size() >= 256) made.clear();
    made.emplace(std::pair{face, name_}, built);
    return built;
}

} // namespace transmute::win64::offscreen::fonts
