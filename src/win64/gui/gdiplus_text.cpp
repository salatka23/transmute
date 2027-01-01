#include "win64/gui/dwrite_design.hpp"
#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_core.hpp"

#include <algorithm>
#include <map>
#include <numeric>

// Font families, and text laid out in rectangles.
namespace transmute::win64::gdip {

namespace fonts = offscreen::fonts;

namespace {

std::u16string lower(std::u16string_view name) {
    std::u16string out(name);
    for (auto& ch : out) if (ch >= u'A' && ch <= u'Z') ch += 32;
    return out;
}

Ref<CFStringRef> cf_string(std::u16string_view text) {
    return Ref<CFStringRef>(CFStringCreateWithCharacters(nullptr, reinterpret_cast<const UniChar*>(text.data()), CFIndex(text.size())));
}

} // namespace

// ------------------------------------------------------------- families

std::shared_ptr<Family> find_family(std::u16string_view name) {
    static std::mutex mutex;
    static std::map<std::u16string, std::shared_ptr<Family>> known;
    static std::uint64_t generation = 0;
    if (name.empty()) return nullptr;
    std::lock_guard guard(mutex);
    if (const auto now = fonts::generation(); now != generation) { known.clear(); generation = now; }
    const auto key = lower(name);
    if (const auto it = known.find(key); it != known.end()) return it->second;
    auto faces = fonts::faces(name);
    if (faces.empty())
        if (const auto other = fonts::substitute(name); !other.empty()) faces = fonts::faces(other);
    if (faces.empty()) faces = dwrite::interface_faces(name);
    if (faces.empty()) return nullptr;
    if (known.size() >= 512) known.clear();
    // A family is known by its own name, whichever name found it.
    const auto own = lower(faces[0]->family);
    if (own != key) {
        if (const auto entry = known.find(own); entry != known.end() && entry->second)
            return known[key] = entry->second;
    }
    auto family = std::make_shared<Family>();
    family->name = faces[0]->family;
    family->faces = std::move(faces);
    known[own] = family;
    return known[key] = family;
}

std::vector<std::u16string> installed_families() {
    auto names = fonts::family_names();
    for (const auto* extra : {u"Consolas", u"Segoe UI"})
        if (std::ranges::find(names, extra) == names.end()) names.push_back(extra);
    std::ranges::sort(names, {}, lower);
    return names;
}

std::vector<std::shared_ptr<Family>> group_families(std::span<const fonts::FacePtr> faces) {
    std::vector<std::shared_ptr<Family>> out;
    for (const auto& face : faces) {
        const auto at = std::ranges::find(out, face->family, [](const auto& f) { return f->name; });
        auto family = at == out.end() ? std::make_shared<Family>() : *at;
        family->name = face->family;
        family->faces.push_back(face);
        if (at == out.end()) out.push_back(std::move(family));
    }
    return out;
}

const fonts::FacePtr& pick(const Family& family, int style) {
    const auto distance = [&](const fonts::FacePtr& f) {
        const int weight = std::abs(int(f->weight) - (style & 1 ? 700 : 400));
        return weight + (f->italic != bool(style & 2) ? 5000 : 0) + std::abs(int(f->width) - 5) * 1000;
    };
    return *std::ranges::min_element(family.faces, {}, distance);
}

FamilyMetrics metrics(const Family& family, int style) {
    const auto& f = *pick(family, style);
    return {int(f.units), f.ascent, f.descent, f.ascent + f.descent + f.external};
}

FaceAt face_at(const Family& family, int style, double em) {
    const auto& face = *pick(family, style);
    const auto slant = CGAffineTransformMake(1, 0, dwrite::slope, 1, 0, 0);
    FaceAt out;
    out.font.reset(CTFontCreateWithFontDescriptor(static_cast<CTFontDescriptorRef>(face.descriptor), em, style & 2 && !face.italic ? &slant : nullptr));
    require(bool(out.font), GenericError);
    out.bold = style & 1 && face.weight < 600;
    return out;
}

// --------------------------------------------------------------- layout

namespace {

struct Text { // with the prefixes of hot keys taken out
    std::u16string shown;
    std::vector<std::size_t> source, marked;
};

Text show(std::u16string_view text, const Format& format) {
    Text out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (format.hotkey && text[i] == u'&') {
            if (i + 1 >= text.size()) break;
            if (text[i + 1] != u'&' && format.hotkey == 1) out.marked.push_back(out.shown.size());
            ++i;
        }
        out.shown.push_back(text[i]);
        out.source.push_back(i);
    }
    out.source.push_back(text.size());
    return out;
}

struct Setter {
    Ref<CFAttributedStringRef> text;
    Ref<CTTypesetterRef> setter;
    std::u16string_view shown;

    double width(CTLineRef line, bool trailing) const {
        return CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr) - (trailing ? 0 : CTLineGetTrailingWhitespaceWidth(line));
    }
    Ref<CTLineRef> line(std::size_t start, std::size_t n) const {
        return Ref<CTLineRef>(CTTypesetterCreateLine(setter.get(), CFRangeMake(CFIndex(start), CFIndex(n))));
    }
    // How many units from `start` on stay within `room`.
    std::size_t clusters(std::size_t start, std::size_t n, double room) const {
        auto count = std::size_t(std::max<CFIndex>(0, CTTypesetterSuggestClusterBreak(setter.get(), CFIndex(start), room)));
        count = std::min(count, n);
        // CoreText always gives one cluster, and rounds a little differently.
        while (count < n && width(line(start, count + 1).get(), true) <= room) ++count;
        while (count && width(line(start, count).get(), true) > room) --count;
        return count;
    }
};

Setter typeset(std::u16string_view shown, CTFontRef font, double em, const Format& format, bool bold) {
    std::vector<CTTextTabRef> stops;
    double at = format.first_tab * em, step = 4 * em;
    for (const auto t : format.tabs) {
        at += step = t * em;
        stops.push_back(CTTextTabCreate(kCTTextAlignmentLeft, at, nullptr));
    }
    Ref<CFArrayRef> tabs(CFArrayCreate(nullptr, reinterpret_cast<const void**>(stops.data()), CFIndex(stops.size()), &kCFTypeArrayCallBacks));
    for (const auto stop : stops) CFRelease(stop);
    const auto list = tabs.get();
    const CTWritingDirection direction = format.flags & format_rtl ? kCTWritingDirectionRightToLeft : kCTWritingDirectionLeftToRight;
    const CGFloat interval = step;
    const CTParagraphStyleSetting settings[]{
        {kCTParagraphStyleSpecifierTabStops, sizeof list, &list},
        {kCTParagraphStyleSpecifierDefaultTabInterval, sizeof interval, &interval},
        {kCTParagraphStyleSpecifierBaseWritingDirection, sizeof direction, &direction}};
    Ref<CTParagraphStyleRef> paragraph(CTParagraphStyleCreate(settings, std::size(settings)));
    const double around = bold ? -100 * bold_line : 0; // fill, with a line around
    Ref<CFNumberRef> line(CFNumberCreate(nullptr, kCFNumberDoubleType, &around));
    const void* keys[]{kCTFontAttributeName, kCTForegroundColorFromContextAttributeName, kCTParagraphStyleAttributeName, kCTStrokeWidthAttributeName};
    const void* values[]{font, kCFBooleanTrue, paragraph.get(), line.get()};
    Ref<CFDictionaryRef> attributes(CFDictionaryCreate(nullptr, keys, values, bold ? 4 : 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    Setter out;
    out.text.reset(CFAttributedStringCreate(nullptr, cf_string(shown).get(), attributes.get()));
    out.setter.reset(CTTypesetterCreateWithAttributedString(out.text.get()));
    require(bool(out.setter), GenericError);
    out.shown = shown;
    return out;
}

bool space(char16_t c) { return c == u' ' || c == u'\t' || c == u'\r' || c == u'\n'; }

} // namespace

TextLayout lay_out(std::u16string_view given, const Font& font, double em, RectF area, const Format& format) {
    TextLayout out;
    auto text = show(given, format);
    out.source = std::move(text.source);
    out.marked = std::move(text.marked);
    out.style = font.style;
    out.em = em;
    out.zoom = em >= 6 && em <= 500 ? 1 : 100 / em;
    const double size = em * out.zoom;
    const auto face = face_at(*font.family, font.style, size);
    const auto m = metrics(*font.family, font.style);
    out.bold = face.bold;
    out.ascent = em * m.ascent / m.em;
    out.spacing = em * m.spacing / m.em;
    out.thickness = CTFontGetUnderlineThickness(face.font.get()) / out.zoom;
    out.underline = -CTFontGetUnderlinePosition(face.font.get()) / out.zoom;
    out.strike = -CTFontGetXHeight(face.font.get()) / 2 / out.zoom;

    const bool vertical = format.flags & format_vertical;
    // Alignment and wrapping happen along the text.
    const double length = vertical ? area.h : area.w, depth = vertical ? area.w : area.h;
    const double lead = format.lead * em, trail = format.trail * em;
    const double room = length > 0 ? std::max(0., length - lead - trail) * out.zoom + 5e-3 : 0;
    const bool wrap = length > 0 && !(format.flags & format_no_wrap), trailing = format.flags & format_trailing;
    const std::u16string_view shown = text.shown;
    const auto setter = typeset(shown, face.font.get(), size, format, face.bold);
    // A line shows when part of it does, or with LineLimit all of it.
    const auto fits = [&](std::size_t n) {
        return depth <= 0 || (format.flags & format_line_limit ? double(n + 1) * out.spacing <= depth + out.spacing / 100 : !n || double(n) * out.spacing < depth);
    };

    double widest = 0;
    const auto add = [&](Ref<CTLineRef> line, std::size_t start, std::size_t n, double width) {
        width /= out.zoom;
        widest = std::max(widest, width);
        out.lines.push_back({std::move(line), start, n, 0, 0, width});
    };
    std::size_t start = 0, done = 0; // `done` is where the text that shows ends
    bool more = !shown.empty();
    while (more && fits(out.lines.size())) {
        auto end = start;
        while (end < shown.size() && shown[end] != u'\n' && shown[end] != u'\r') ++end;
        std::size_t after = end;
        if (after < shown.size()) after += shown[after] == u'\r' && after + 1 < shown.size() && shown[after + 1] == u'\n' ? 2 : 1;
        do {
            std::size_t n = end - start;
            auto line = setter.line(start, n);
            const bool wide = length > 0 && setter.width(line.get(), false) > room;
            const bool last = !fits(out.lines.size() + 1);
            if (wide && wrap) {
                n = std::min(n, std::size_t(std::max<CFIndex>(1, CTTypesetterSuggestLineBreak(setter.setter.get(), CFIndex(start), room))));
                line = setter.line(start, n);
            }
            // What is left of this paragraph does not show any more.
            const bool cut = wide && (!wrap || (last && start + n < end));
            auto shows = n;
            if (cut && format.trimming >= 3) {
                Ref<CFAttributedStringRef> dots(CFAttributedStringCreate(nullptr, CFSTR("\u2026"),
                    CFAttributedStringGetAttributes(setter.text.get(), CFIndex(start), nullptr)));
                Ref<CTLineRef> token(CTLineCreateWithAttributedString(dots.get()));
                const double dot = setter.width(token.get(), true);
                if (format.trimming == 5) { // the middle of a path
                    line.reset(CTLineCreateTruncatedLine(setter.line(start, end - start).get(), room, kCTLineTruncationMiddle, token.get()));
                    shows = end - start;
                } else {
                    shows = setter.clusters(start, end - start, room - dot);
                    if (format.trimming == 4) {
                        auto word = shows;
                        while (word && !space(shown[start + word]) && !space(shown[start + word - 1])) --word;
                        if (word) shows = word;
                        while (shows && space(shown[start + shows - 1])) --shows;
                    }
                    Ref<CFMutableAttributedStringRef> joined(CFAttributedStringCreateMutable(nullptr, 0));
                    Ref<CFAttributedStringRef> head(CFAttributedStringCreateWithSubstring(nullptr, setter.text.get(), CFRangeMake(CFIndex(start), CFIndex(shows))));
                    CFAttributedStringReplaceAttributedString(joined.get(), CFRangeMake(0, 0), head.get());
                    CFAttributedStringReplaceAttributedString(joined.get(), CFRangeMake(CFIndex(shows), 0), dots.get());
                    line.reset(CTLineCreateWithAttributedString(joined.get()));
                }
                if (!line) line = std::move(token);
            } else if (cut && !wrap && format.trimming) {
                shows = setter.clusters(start, n, room);
                if (!shows && n) shows = std::size_t(std::max<CFIndex>(1, CTTypesetterSuggestClusterBreak(setter.setter.get(), CFIndex(start), 1e-3)));
                if (format.trimming == 2) {
                    auto word = shows;
                    while (word && !space(shown[start + word]) && !space(shown[start + word - 1])) --word;
                    if (word) shows = word;
                }
                line = setter.line(start, shows);
            }
            const double width = setter.width(line.get(), trailing);
            add(std::move(line), start, shows, width);
            done = start + shows;
            if (cut && !wrap) break;
            start += n;
        } while (start < end && fits(out.lines.size()));
        if (after == end || (wrap && done < end)) break;
        start = done = after; // the next paragraph has a line of its own
        more = start < shown.size();
    }
    out.fitted = out.source[done];

    // Boxes have an eighth of the em below the lines, as they have a margin at the sides.
    const double below = lead > 0 || trail > 0 ? em / 8 : 0;
    double w = widest + (out.lines.empty() ? 0 : lead + trail), h = double(out.lines.size()) * out.spacing + (out.lines.empty() ? 0 : below);
    const bool clips = !(format.flags & format_no_clip);
    if (depth > 0 && clips) h = std::min(h, depth);
    if (length > 0 && clips) w = std::min(w, length);
    const auto place = [](int align, double space, double size) { return align == 1 ? (space - size) / 2 : align == 2 ? space - size : 0; };
    const bool reversed = format.flags & format_rtl;
    const int align = reversed && format.align != 1 ? 2 - format.align : format.align;
    const double text_h = double(out.lines.size()) * out.spacing;
    const double block = place(format.line_align, depth, text_h);
    for (std::size_t i = 0; i < out.lines.size(); ++i) {
        auto& l = out.lines[i];
        // Text at the far side goes without the margin there.
        l.x = align == 2 ? length - l.width : lead + place(align, length, l.width + lead + trail);
        const auto row = vertical && !reversed ? out.lines.size() - 1 - i : i;
        l.top = block + double(row) * out.spacing;
    }
    const double along = place(align, length, w), across = place(format.line_align, depth, h);
    if (!vertical) {
        out.box = {float(area.x + along), float(area.y + across), float(w), float(h)};
        out.turn = CGAffineTransformMakeTranslation(area.x, area.y);
    } else {
        // A quarter turn: along the text is down, below it is to the left.
        const double right = depth > 0 ? area.x + depth : area.x + (reversed ? 0 : text_h);
        out.turn = CGAffineTransformMake(0, 1, -1, 0, right, area.y);
        if (!reversed && depth > 0) // columns start at the left
            for (auto& l : out.lines) l.top += depth - text_h - 2 * block;
        out.box = {float(area.x + across), float(area.y + along), float(h), float(w)};
    }
    if (clips && (area.w > 0 || area.h > 0)) {
        constexpr double wide = 1e6;
        out.clip = CGRectMake(area.w > 0 ? area.x : -wide, area.h > 0 ? area.y : -wide, area.w > 0 ? area.w : 2 * wide, area.h > 0 ? area.h : 2 * wide);
    }
    return out;
}

std::vector<CGRect> TextLayout::boxes(std::size_t first, std::size_t count) const {
    std::vector<CGRect> out;
    for (const auto& l : lines) {
        double left = 0, right = 0;
        bool any = false;
        for (auto i = l.start; i < l.start + l.length; ++i) {
            if (source[i] < first || source[i] - first >= count) continue;
            const double a = CTLineGetOffsetForStringIndex(l.line.get(), CFIndex(i), nullptr) / zoom;
            const double b = CTLineGetOffsetForStringIndex(l.line.get(), CFIndex(i + 1), nullptr) / zoom;
            left = any ? std::min({left, a, b}) : std::min(a, b);
            right = any ? std::max({right, a, b}) : std::max(a, b);
            any = true;
        }
        if (!any) continue;
        auto r = CGRectApplyAffineTransform(CGRectMake(l.x + left, l.top, right - left, spacing), turn);
        if (!CGRectIsNull(clip)) r = CGRectIntersection(r, clip);
        if (!CGRectIsNull(r) && !CGRectIsEmpty(r)) out.push_back(r);
    }
    return out;
}

namespace {

// The bars of a line: underline, strike-out and hot keys.
template<class Each> void bars(const TextLayout& t, const TextLine& l, const Each& each) {
    const double base = l.top + t.ascent;
    if (t.style & 4) each(CGRectMake(l.x, base + t.underline - t.thickness / 2, l.width, t.thickness));
    if (t.style & 8) each(CGRectMake(l.x, base + t.strike - t.thickness / 2, l.width, t.thickness));
    for (const auto i : t.marked) {
        if (i < l.start || i >= l.start + l.length) continue;
        const double a = CTLineGetOffsetForStringIndex(l.line.get(), CFIndex(i), nullptr) / t.zoom;
        const double b = CTLineGetOffsetForStringIndex(l.line.get(), CFIndex(i + 1), nullptr) / t.zoom;
        each(CGRectMake(l.x + std::min(a, b), base + t.underline - t.thickness / 2, std::abs(b - a), t.thickness));
    }
}

} // namespace

void draw_text(CGContextRef ctx, const TextLayout& layout) {
    CGContextSaveGState(ctx);
    if (!CGRectIsNull(layout.clip)) CGContextClipToRect(ctx, layout.clip);
    CGContextConcatCTM(ctx, layout.turn);
    for (const auto& l : layout.lines) {
        CGContextSaveGState(ctx);
        CGContextTranslateCTM(ctx, l.x, l.top + layout.ascent);
        CGContextScaleCTM(ctx, 1 / layout.zoom, -1 / layout.zoom);
        CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
        CGContextSetTextPosition(ctx, 0, 0);
        CTLineDraw(l.line.get(), ctx);
        CGContextRestoreGState(ctx);
        bars(layout, l, [&](CGRect r) { CGContextFillRect(ctx, r); });
    }
    CGContextRestoreGState(ctx);
}

Path text_path(const TextLayout& layout) {
    Ref<CGMutablePathRef> path(CGPathCreateMutable());
    for (const auto& l : layout.lines) {
        const auto place = CGAffineTransformConcat(CGAffineTransformMake(1 / layout.zoom, 0, 0, -1 / layout.zoom, l.x, l.top + layout.ascent), layout.turn);
        const auto runs = CTLineGetGlyphRuns(l.line.get());
        for (CFIndex r = 0; r < CFArrayGetCount(runs); ++r) {
            const auto run = static_cast<CTRunRef>(CFArrayGetValueAtIndex(runs, r));
            const auto n = CTRunGetGlyphCount(run);
            const auto font = static_cast<CTFontRef>(CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName));
            std::vector<CGGlyph> glyphs(static_cast<std::size_t>(n));
            std::vector<CGPoint> at(glyphs.size());
            CTRunGetGlyphs(run, CFRangeMake(0, 0), glyphs.data());
            CTRunGetPositions(run, CFRangeMake(0, 0), at.data());
            for (std::size_t i = 0; i < glyphs.size(); ++i) {
                Ref<CGPathRef> glyph(CTFontCreatePathForGlyph(font, glyphs[i], nullptr));
                if (!glyph) continue;
                const auto m = CGAffineTransformConcat(CGAffineTransformMakeTranslation(at[i].x, at[i].y), place);
                CGPathAddPath(path.get(), &m, glyph.get());
                if (!layout.bold) continue;
                Ref<CGPathRef> around(CGPathCreateCopyByStrokingPath(glyph.get(), nullptr, layout.em * layout.zoom * bold_line, kCGLineCapButt, kCGLineJoinMiter, 4));
                CGPathAddPath(path.get(), &m, around.get());
            }
        }
        bars(layout, l, [&](CGRect r) { CGPathAddRect(path.get(), &layout.turn, r); });
    }
    return to_path(path.get(), 1);
}

} // namespace transmute::win64::gdip
