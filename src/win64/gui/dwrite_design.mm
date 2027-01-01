#include "win64/gui/dwrite_design.hpp"

#include "win64/gui/unicode.hpp"
#include "win64/runtime/files.hpp"

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>

#include <algorithm>
#include <numeric>

#include "win64/gui/core_graphics.hpp"
#include "win64/gui/core_text.hpp"
#include "win64/runtime/foundation.hpp"

namespace transmute::win64::dwrite {
namespace {

using sfnt::tag;
using sfnt::u16;
using sfnt::s16;
using sfnt::u32;

CTFontRef ct(const void* font) { return static_cast<CTFontRef>(font); }

NSString* string(std::u16string_view value) {
    return [[TM_CLASS(Foundation, NSString) alloc] initWithCharacters:reinterpret_cast<const unichar*>(value.data()) length:value.size()];
}

NSNumber* number(Word value) { return [TM_CLASS(Foundation, NSNumber) numberWithUnsignedInt:value]; }

NSDictionary* dictionary(CFStringRef key, id value) {
    return [TM_CLASS(Foundation, NSDictionary) dictionaryWithObject:value forKey:(__bridge NSString*)key];
}

Word swapped(Word v) { return __builtin_bswap32(v); }

CTFontRef variant(const offscreen::fonts::Face& face, const std::vector<Axis>& axes, double size) {
    auto descriptor = static_cast<CTFontDescriptorRef>(face.descriptor);
    if (axes.empty()) return CTFontCreateWithFontDescriptor(descriptor, size, nullptr);
    NSMutableDictionary* values = [TM_CLASS(Foundation, NSMutableDictionary) dictionary];
    for (const auto& a : axes) values[number(swapped(a.tag))] = [TM_CLASS(Foundation, NSNumber) numberWithFloat:a.value];
    auto copy = CTFontDescriptorCreateCopyWithAttributes(descriptor,
        (__bridge CFDictionaryRef)dictionary(kCTFontVariationAttribute, values));
    auto font = CTFontCreateWithFontDescriptor(copy ? copy : descriptor, size, nullptr);
    if (copy) CFRelease(copy);
    return font;
}

Metrics describe(const Design& d) {
    const auto os2 = d.table(tag("OS/2")), head = d.table(tag("head")), hhea = d.table(tag("hhea")), post = d.table(tag("post"));
    Metrics m;
    m.units = Short(d.units);
    const int up = s16(hhea, 4), down = std::abs(s16(hhea, 6)), gap = s16(hhea, 8);
    if (head.size() >= 44) {
        m.left = std::int16_t(s16(head, 36));
        m.bottom = std::int16_t(s16(head, 38));
        m.right = std::int16_t(s16(head, 40));
        m.top = std::int16_t(s16(head, 42));
    }
    if (os2.size() >= 78) {
        if (u16(os2, 62) & 0x80) { // USE_TYPO_METRICS
            m.ascent = Short(s16(os2, 68));
            m.descent = Short(std::max(0, -s16(os2, 70)));
            m.gap = std::int16_t(s16(os2, 72));
            m.typographic = 1;
        } else {
            m.ascent = Short(u16(os2, 74));
            m.descent = Short(std::abs(s16(os2, 76)));
            m.gap = std::int16_t(std::max(0, up + down + gap - int(m.ascent) - int(m.descent)));
        }
        m.strike = std::int16_t(s16(os2, 28));
        m.strike_size = Short(u16(os2, 26));
        m.sub_width = std::int16_t(s16(os2, 10));
        m.sub_height = std::int16_t(s16(os2, 12));
        m.sub_x = std::int16_t(s16(os2, 14));
        m.sub_y = std::int16_t(-s16(os2, 16));
        m.super_width = std::int16_t(s16(os2, 18));
        m.super_height = std::int16_t(s16(os2, 20));
        m.super_x = std::int16_t(s16(os2, 22));
        m.super_y = std::int16_t(s16(os2, 24));
        if (u16(os2, 0) >= 2) {
            m.x_height = Short(std::max(0, s16(os2, 86)));
            m.cap = Short(std::max(0, s16(os2, 88)));
        }
    } else m.strike = std::int16_t(d.units / 3);
    if (!m.ascent && !m.descent) {
        m.ascent = Short(up);
        m.descent = Short(down);
        m.gap = std::int16_t(std::max(0, gap));
    }
    if (!m.ascent && !m.descent) {
        m.ascent = Short(std::lround(CTFontGetAscent(ct(d.font))));
        m.descent = Short(std::lround(CTFontGetDescent(ct(d.font))));
        m.gap = std::int16_t(std::lround(CTFontGetLeading(ct(d.font))));
    }
    m.underline = std::int16_t(s16(post, 8));
    m.underline_size = Short(u16(post, 10));
    if (!m.underline_size) m.underline_size = Short(d.units / 14);
    if (!m.strike_size) m.strike_size = m.underline_size;
    const auto top_of = [&](char32_t ch) {
        CGGlyph id = d.glyph(ch);
        if (!id) return 0L;
        const auto box = CTFontGetBoundingRectsForGlyphs(ct(d.font), kCTFontOrientationHorizontal, &id, nullptr, 1);
        return std::max(0L, std::lround(CGRectGetMaxY(box)));
    };
    if (!m.cap) m.cap = Short(top_of('H'));
    if (!m.cap) m.cap = Short(m.ascent * 7 / 10);
    if (!m.x_height) m.x_height = Short(top_of('x'));
    return m;
}

// "en-us": Windows language identifiers as DirectWrite spells them.
std::u16string locale_name(unsigned language) {
    static std::mutex lock;
    static std::map<unsigned, std::u16string> cache;
    std::scoped_lock hold(lock);
    if (const auto it = cache.find(language); it != cache.end()) return it->second;
    std::u16string result = u"en-us";
    NSString* name = CFBridgingRelease(CFLocaleCreateLocaleIdentifierFromWindowsLocaleCode(nullptr, language));
    if (name.length) {
        NSMutableArray<NSString*>* parts = [[name componentsSeparatedByString:TM_STRING("_")] mutableCopy];
        if (NSRange r = [parts[0] rangeOfString:TM_STRING("-")]; r.location != NSNotFound) parts[0] = [parts[0] substringToIndex:r.location];
        NSMutableArray<NSString*>* kept = [TM_CLASS(Foundation, NSMutableArray) array];
        for (NSString* part in parts) if (part.length != 4) [kept addObject:part.lowercaseString];
        NSString* joined = [kept componentsJoinedByString:TM_STRING("-")];
        std::u16string out(joined.length, u'\0');
        [joined getCharacters:reinterpret_cast<unichar*>(out.data())];
        if (!out.empty()) result = std::move(out);
    }
    if (cache.size() >= 512) cache.clear();
    return cache.emplace(language, std::move(result)).first->second;
}

bool has_feature(const std::vector<Byte>& table, std::uint32_t feature) {
    const unsigned list = u16(table, 6), count = u16(table, list);
    for (unsigned i = 0; i < count; ++i) if (u32(table, list + 2 + 6 * std::size_t(i)) == feature) return true;
    return false;
}

} // namespace

Design::Design(FacePtr f, std::vector<Axis> a) : face(std::move(f)), axes(std::move(a)) {
    @autoreleasepool {
        units = face->units;
        font = variant(*face, axes, units);
        if (!font) throw Failure{bad_format};
        count = unsigned(CTFontGetGlyphCount(ct(font)));
        weight = std::clamp(face->weight, 1u, 999u);
        stretch = face->width;
        style = face->selection & 0x200 ? 1 : face->italic ? 2 : 0;
        mono = face->mono;
        symbol = face->symbol;
        names = sfnt::names(table(tag("name")));
        color = !table(tag("COLR")).empty() && !table(tag("CPAL")).empty();
        cff = !table(tag("CFF ")).empty() || !table(tag("CFF2")).empty();
        const auto fvar = table(tag("fvar"));
        const auto at = u16(fvar, 4), size = u16(fvar, 10);
        for (unsigned i = 0; i < u16(fvar, 8) && size >= 20; ++i) {
            const auto entry = at + std::size_t(i) * size;
            const auto fixed = [&](std::size_t p) { return float(std::int32_t(u32(fvar, p)) / 65536.0); };
            variations.push_back({swapped(u32(fvar, entry)), fixed(entry + 4), fixed(entry + 8), fixed(entry + 12),
                                  u16(fvar, entry + 16), u16(fvar, entry + 18)});
            variations.back().own = variations.back().normal;
        }
        if (!variations.empty()) { // where a named instance of the host stands
            const auto base = axes.empty() ? CTFontRef(CFRetain(font)) : variant(*face, {}, units);
            NSDictionary* own = base ? CFBridgingRelease(CTFontCopyVariation(base)) : nil;
            for (auto& v : variations) if (NSNumber* value = own[number(swapped(v.tag))]) v.own = value.floatValue;
            if (base) CFRelease(base);
        }
        for (const auto& axis : axes) {
            // The face's own point keeps its own description, and some fonts
            // of the host count weight and width from one.
            const auto known = std::ranges::find(variations, axis.tag, &Variation::tag);
            if (known != variations.end() && (known->own == axis.value ||
                ((axis.tag == weight_axis || axis.tag == width_axis) && known->high < 50))) continue;
            if (axis.tag == weight_axis) weight = unsigned(std::clamp(axis.value, 1.f, 999.f));
            if (axis.tag == width_axis) {
                stretch = 5;
                for (unsigned i = 1; i <= 9; ++i)
                    if (std::abs(percent(i) - axis.value) < std::abs(percent(stretch) - axis.value)) stretch = i;
            }
            if (axis.tag == slant_axis && axis.value && !style) style = 1;
            if (axis.tag == italic_axis && axis.value >= 1) style = 2;
        }
        metrics = describe(*this);
    }
}

Design::~Design() { if (font) CFRelease(font); }

Short Design::glyph(char32_t ch) const {
    auto [it, fresh] = glyphs_.try_emplace(ch, Short{});
    if (!fresh) return it->second;
    if (ch > 0x10ffff || (ch >= 0xd800 && ch < 0xe000)) return 0;
    if (ch < 0x20) { // CoreText answers with a space whether or not the font maps it
        const auto& ranges = coverage();
        if (std::ranges::none_of(ranges, [&](const auto& r) { return ch >= r.first && ch <= r.second; })) return 0;
    }
    UniChar pair[2]{UniChar(ch), 0};
    CFIndex length = 1;
    if (ch >= 0x10000) {
        pair[0] = UniChar(0xd800 + ((ch - 0x10000) >> 10));
        pair[1] = UniChar(0xdc00 + ((ch - 0x10000) & 0x3ff));
        length = 2;
    }
    CGGlyph found[2]{};
    CTFontGetGlyphsForCharacters(ct(font), pair, found, length);
    return it->second = found[0];
}

double Design::advance(Short id) const {
    const CGGlyph glyph = id;
    return id < count ? CTFontGetAdvancesForGlyphs(ct(font), kCTFontOrientationHorizontal, &glyph, nullptr, 1) : 0;
}

GlyphMetrics Design::glyph_metrics(Short id, unsigned simulations) const {
    GlyphMetrics m;
    if (id >= count) return m;
    auto [it, fresh] = metrics_.try_emplace(id);
    if (fresh) {
        const CGGlyph glyph = id;
        const auto box = CTFontGetBoundingRectsForGlyphs(ct(font), kCTFontOrientationHorizontal, &glyph, nullptr, 1);
        const auto whole = [](double v) { return std::int32_t(std::lround(v)); };
        m.advance = Word(std::max(0, whole(advance(id))));
        const bool empty = CGRectIsEmpty(box) || CGRectIsNull(box);
        // Without vertical metrics a glyph is one em tall below the typographic ascender.
        const auto os2 = table(tag("OS/2"));
        const int ascender = os2.size() >= 72 && s16(os2, 68) ? s16(os2, 68) : int(metrics.ascent);
        const int descender = os2.size() >= 72 && s16(os2, 68) ? -s16(os2, 70) : int(metrics.descent);
        m.origin = ascender;
        m.height = Word(units);
        const auto vhea = table(tag("vhea")), vmtx = table(tag("vmtx"));
        if (const auto longs = u16(vhea, 34); longs && !vmtx.empty()) {
            m.height = u16(vmtx, 4 * std::size_t(std::min<unsigned>(id, longs - 1)));
            const int side = id < longs ? s16(vmtx, 4 * std::size_t(id) + 2)
                                        : s16(vmtx, 4 * std::size_t(longs) + 2 * std::size_t(id - longs));
            if (!empty) m.origin = whole(CGRectGetMaxY(box)) + side;
        } else if (!m.height) m.height = Word(std::max(1, ascender + descender));
        const int left = empty ? 0 : whole(CGRectGetMinX(box)), right = empty ? 0 : whole(CGRectGetMaxX(box));
        const int low = empty ? 0 : whole(CGRectGetMinY(box)), high = empty ? 0 : whole(CGRectGetMaxY(box));
        m.left = left;
        m.right = int(m.advance) - right;
        m.top = m.origin - high;
        m.bottom = int(m.height) - m.top - (high - low);
        it->second = m;
    }
    (void)simulations;
    return it->second;
}

const std::vector<std::pair<Word, Word>>& Design::coverage() const {
    if (!coverage_) {
        auto all = sfnt::coverage(table(tag("cmap")));
        std::ranges::sort(all);
        std::vector<std::pair<Word, Word>> merged;
        for (const auto& r : all) {
            if (!merged.empty() && r.first <= merged.back().second + 1) merged.back().second = std::max(merged.back().second, r.second);
            else merged.push_back(r);
        }
        coverage_ = std::move(merged);
    }
    return *coverage_;
}

bool Design::has(char32_t ch) const { return glyph(ch) != 0; }

bool Design::kerns() const {
    if (!kerning_) {
        const auto pairs = sfnt::kerning(table(tag("kern")));
        auto& out = kerning_.emplace();
        out.reserve(pairs.size());
        for (const auto& p : pairs) out.emplace_back((Word(Short(p.left)) << 16) | Word(Short(p.right)), p.amount);
        std::ranges::stable_sort(out, {}, &std::pair<Word, int>::first);
        out.erase(std::unique(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), out.end());
    }
    return !kerning_->empty();
}

int Design::kerning(Short left, Short right) const {
    if (!kerns()) return 0;
    const Word key = (Word(left) << 16) | Word(right);
    const auto it = std::ranges::lower_bound(*kerning_, key, {}, &std::pair<Word, int>::first);
    return it != kerning_->end() && it->first == key ? it->second : 0;
}

Shaped Design::shape(std::u16string_view text, bool rtl, std::span<const Feature> features, std::u16string_view locale) const {
    Shaped out;
    if (text.empty()) return out;
    @autoreleasepool {
        if (!positions_) positions_ = has_feature(table(tag("GPOS")), tag("kern")) || !table(tag("kerx")).empty();
        bool ligatures = true, kerning = *positions_;
        NSMutableArray* settings = [TM_CLASS(Foundation, NSMutableArray) array];
        for (const auto& f : features) {
            if (f.tag == axis_tag("liga")) ligatures = f.value != 0;
            if (f.tag == axis_tag("kern")) kerning = f.value != 0;
            char name[5]{};
            std::memcpy(name, &f.tag, 4);
            NSMutableDictionary* setting = [TM_CLASS(Foundation, NSMutableDictionary) dictionary];
            setting[(__bridge NSString*)kCTFontOpenTypeFeatureTag] = [TM_CLASS(Foundation, NSString) stringWithUTF8String:name];
            setting[(__bridge NSString*)kCTFontOpenTypeFeatureValue] = number(f.value);
            [settings addObject:setting];
        }
        auto styled = ct(CFRetain(font));
        if (settings.count) {
            auto extra = CTFontDescriptorCreateWithAttributes(
                (__bridge CFDictionaryRef)dictionary(kCTFontFeatureSettingsAttribute, settings));
            if (auto copy = CTFontCreateCopyWithAttributes(styled, units, nullptr, extra)) {
                CFRelease(styled);
                styled = copy;
            }
            CFRelease(extra);
        }
        NSMutableDictionary* attributes = [TM_CLASS(Foundation, NSMutableDictionary) dictionary];
        attributes[(__bridge NSString*)kCTFontAttributeName] = (__bridge id)styled;
        attributes[(__bridge NSString*)kCTLigatureAttributeName] = number(ligatures ? 1 : 0);
        attributes[(__bridge NSString*)kCTWritingDirectionAttributeName] =
            [TM_CLASS(Foundation, NSArray) arrayWithObject:number((rtl ? 1 : 0) | Word(kCTWritingDirectionOverride))];
        if (!kerning) attributes[(__bridge NSString*)kCTKernAttributeName] = number(0);
        if (!locale.empty()) attributes[(__bridge NSString*)kCTLanguageAttributeName] = string(locale);
        // CoreText leaves control characters out; they shape as spaces and
        // then show the glyph the font gives them.
        std::u16string plain(text);
        for (auto& ch : plain) if (ch < 0x20 || ch == 0x7f) ch = u' ';
        NSAttributedString* source = [[TM_CLASS(Foundation, NSAttributedString) alloc] initWithString:string(plain) attributes:attributes];
        auto line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)source);
        struct Item { Short glyph; CFIndex index; double advance, x, y; };
        std::vector<Item> items;
        NSString* own = CFBridgingRelease(CTFontCopyPostScriptName(styled));
        for (id value in (__bridge NSArray*)CTLineGetGlyphRuns(line)) {
            auto run = (__bridge CTRunRef)value;
            const auto n = std::size_t(CTRunGetGlyphCount(run));
            if (!n) continue;
            std::vector<CGGlyph> glyphs(n);
            std::vector<CGPoint> points(n);
            std::vector<CGSize> steps(n);
            std::vector<CFIndex> indices(n);
            CTRunGetGlyphs(run, CFRangeMake(0, 0), glyphs.data());
            CTRunGetPositions(run, CFRangeMake(0, 0), points.data());
            CTRunGetAdvances(run, CFRangeMake(0, 0), steps.data());
            CTRunGetStringIndices(run, CFRangeMake(0, 0), indices.data());
            auto used = (__bridge CTFontRef)((__bridge NSDictionary*)CTRunGetAttributes(run))[(__bridge NSString*)kCTFontAttributeName];
            NSString* name = CFBridgingRelease(CTFontCopyPostScriptName(used));
            // Another font means that this one has no glyph.
            const bool foreign = ![name isEqualToString:own];
            for (std::size_t i = 0; i < n; ++i) {
                auto id = foreign || glyphs[i] == 0xffff ? CGGlyph(0) : glyphs[i];
                double width = steps[i].width;
                if (glyphs[i] == 0xffff) { id = glyph(' '); width = 0; }
                else if (foreign) width = advance(0);
                items.push_back({id, indices[i], width, points[i].x, points[i].y});
                if (foreign) { // the fallback's positions mean nothing here
                    items.back().x = NAN;
                    items.back().y = 0;
                }
            }
        }
        CFRelease(line);
        CFRelease(styled);
        // Visual to logical order, with offsets from the running pen.
        double pen = 0;
        std::vector<std::pair<double, double>> offsets(items.size());
        for (std::size_t i = 0; i < items.size(); ++i) {
            const auto& item = items[i];
            if (std::isnan(item.x)) { offsets[i] = {0, 0}; continue; }
            // CoreText's own pen: positions accumulate its advances.
            offsets[i] = {item.x - pen, item.y};
            pen += item.advance;
            if (i + 1 < items.size() && std::isnan(items[i + 1].x)) pen = NAN;
        }
        for (auto& o : offsets) if (std::isnan(o.first) || std::abs(o.first) < 1e-3) o.first = 0;
        for (auto& item : items)
            if (const auto ch = text[std::size_t(item.index)]; ch < 0x20 || ch == 0x7f) {
                item.glyph = glyph(ch);
                item.advance = advance(item.glyph);
            }
        if (rtl) {
            std::ranges::reverse(items);
            std::ranges::reverse(offsets);
            for (auto& o : offsets) if (o.first) o.first = -o.first;
        }
        const auto n = items.size();
        out.starts.assign(n, 0);
        out.clusters.assign(text.size(), 0);
        for (std::size_t i = 0; i < n; ++i) {
            out.glyphs.push_back(items[i].glyph);
            out.advances.push_back(items[i].advance);
            out.offsets.push_back(offsets[i]);
        }
        if (!n) return out;
        // A cluster ends where all earlier text precedes all later text.
        std::vector<CFIndex> later(n + 1, CFIndex(text.size()));
        for (std::size_t i = n; i--;) later[i] = std::min(later[i + 1], items[i].index);
        std::vector<std::pair<std::size_t, std::size_t>> groups; // text start, glyph start
        CFIndex reached = -1;
        for (std::size_t i = 0; i < n; ++i) {
            if (later[i] > reached) groups.push_back({groups.empty() ? 0 : std::size_t(later[i]), i});
            reached = std::max(reached, items[i].index);
        }
        const auto letters = unicode::graphemes(text);
        std::erase_if(groups, [&](const auto& g) { return g.first && !letters[g.first]; });
        for (std::size_t i = 0; i < groups.size(); ++i) {
            const auto end = i + 1 < groups.size() ? groups[i + 1].first : text.size();
            for (auto t = groups[i].first; t < end; ++t) out.clusters[t] = Short(groups[i].second);
            out.starts[groups[i].second] = 1;
        }
    }
    return out;
}

std::vector<offscreen::PathElement> Design::outline(Short id, double em, unsigned simulations) const {
    std::vector<offscreen::PathElement> out;
    if (id >= count) return out;
    const double scale = em / units;
    const double skew = simulations & oblique_simulation ? slope : 0;
    if (simulations & bold_simulation) {
        const CGAffineTransform m = CGAffineTransformMake(scale, 0, skew * scale, scale, 0, 0);
        auto path = CTFontCreatePathForGlyph(ct(font), id, nullptr);
        if (!path) return out;
        auto stroke = CGPathCreateCopyByStrokingPath(path, nullptr, units / 36.0, kCGLineCapButt, kCGLineJoinMiter, 4);
        CGPathRef joined;
        if (@available(macOS 13.0, *)) joined = CGPathCreateCopyByUnioningPath(path, stroke, false);
        else {
            auto both = CGPathCreateMutableCopy(path);
            CGPathAddPath(both, nullptr, stroke);
            joined = both;
        }
        auto* elements = &out;
        auto placed = CGPathCreateCopyByTransformingPath(joined, &m);
        CGPathApplyWithBlock(placed, ^(const CGPathElement* e) {
            offscreen::PathElement p;
            const int kinds[]{0, 1, 2, 3, 4}, points[]{1, 1, 2, 3, 0};
            p.kind = kinds[e->type];
            for (int i = 0; i < points[e->type]; ++i) { p.x[i] = e->points[i].x; p.y[i] = e->points[i].y; }
            elements->push_back(p);
        });
        CGPathRelease(placed);
        CGPathRelease(joined);
        CGPathRelease(stroke);
        CGPathRelease(path);
        return out;
    }
    out = offscreen::fonts::outline({font, id, 0, 0});
    for (auto& e : out)
        for (int i = 0; i < 3; ++i) {
            e.x[i] = (e.x[i] + skew * e.y[i]) * scale;
            e.y[i] *= scale;
        }
    return out;
}

Strings Design::strings(unsigned id) const {
    Strings out;
    const auto add = [&](std::u16string locale, const std::u16string& text) {
        if (text.empty() || std::ranges::any_of(out, [&](const auto& s) { return s.first == locale; })) return;
        out.push_back({std::move(locale), text});
    };
    for (const auto& n : names) if (n.id == id && n.platform == 3) add(locale_name(n.language), n.text);
    if (out.empty()) for (const auto& n : names) if (n.id == id && n.platform == 1 && !n.language) add(u"en-us", n.text);
    if (out.empty()) for (const auto& n : names) if (n.id == id && n.platform == 0) add(u"en-us", n.text);
    return out;
}

Strings Design::family_names(bool typographic) const {
    Strings out = typographic ? Strings{} : strings(21);
    if (out.empty()) out = strings(16);
    if (out.empty()) out = strings(1);
    if (!face->file) {
        // The family the host lists the face under is the name programs use.
        const auto english = std::ranges::find(out, u"en-us", &std::pair<std::u16string, std::u16string>::first);
        if (english != out.end()) english->second = face->family;
        else out.insert(out.begin(), {u"en-us", face->family});
    }
    if (out.empty()) out.push_back({u"en-us", face->family});
    return out;
}

Strings Design::face_names(unsigned simulations, bool typographic) const {
    if (simulations)
        return {{u"en-us", simulations == 3 ? u"Bold Oblique" : simulations == bold_simulation ? u"Bold" : u"Oblique"}};
    Strings out = typographic ? Strings{} : strings(22);
    if (out.empty()) out = strings(17);
    if (out.empty()) out = strings(2);
    if (out.empty()) out.push_back({u"en-us", face->style});
    return out;
}

Strings Design::information(unsigned kind) const {
    constexpr int ids[]{-1, 0, 5, 7, 8, 9, 12, 10, 11, 13, 14, 1, 2, 16, 17, 19, 4, 6, 20, 21};
    if (!kind || kind >= std::size(ids)) return {};
    auto out = strings(unsigned(ids[kind]));
    if (!face->file) { // names the host knows by other means
        if (kind == 11 && out.empty()) out.push_back({u"en-us", face->family});
        if (kind == 16 && out.empty()) out.push_back({u"en-us", face->full});
    }
    return out;
}

std::vector<Axis> Design::axis_values(unsigned simulations) const {
    std::vector<Axis> out;
    if (!variations.empty()) {
        for (const auto& v : variations) {
            const auto given = std::ranges::find(axes, v.tag, &Axis::tag);
            out.push_back({v.tag, given == axes.end() ? v.own : std::clamp(given->value, v.low, v.high)});
        }
    }
    const auto angle = CTFontGetSlantAngle(ct(font));
    // The registered properties are there for every font.
    const Axis usual[]{{weight_axis, float(weight)}, {width_axis, float(percent(stretch))}, {italic_axis, style == 2 ? 1.f : 0.f},
            {slant_axis, simulations & oblique_simulation ? float(-std::atan(slope) * 180 / M_PI) : style ? float(angle) : 0.f}};
    for (const auto& a : usual) if (std::ranges::find(out, a.tag, &Axis::tag) == out.end()) out.push_back(a);
    return out;
}

DesignPtr design(const FacePtr& face, const std::vector<Axis>& axes) {
    static std::mutex lock;
    static std::map<std::pair<const void*, std::vector<std::pair<Word, float>>>, std::weak_ptr<const Design>> cache;
    static std::vector<DesignPtr> recent; // host designs stay for the next user
    std::pair<const void*, std::vector<std::pair<Word, float>>> key{face.get(), {}};
    for (const auto& a : axes) key.second.push_back({a.tag, a.value});
    std::scoped_lock hold(lock);
    if (cache.size() > 512) std::erase_if(cache, [](const auto& kv) { return kv.second.expired(); });
    auto& entry = cache[key];
    if (auto found = entry.lock(); found && found->face == face) return found;
    auto made = std::make_shared<const Design>(face, axes);
    entry = made;
    if (!face->file) {
        if (recent.size() >= 128) recent.erase(recent.begin(), recent.begin() + 32);
        recent.push_back(made);
    }
    return made;
}

FacePtr realized_face(const offscreen::fonts::Realized& font) {
    if (font.face) return font.face;
    auto descriptor = CTFontCopyFontDescriptor(ct(font.font));
    auto face = offscreen::fonts::describe_host(descriptor);
    CFRelease(descriptor);
    return face;
}

FacePtr fallback_face(const Design& base, std::u16string_view text, std::u16string_view locale) {
    @autoreleasepool {
        auto font = ct(CFRetain(base.font));
        // The host's interface fonts fall back to more fonts without a
        // public name; an ordinary font leads to ones programs can find.
        NSString* start = CFBridgingRelease(CTFontCopyFamilyName(font));
        if ([start hasPrefix:TM_STRING(".")]) {
            CFRelease(font);
            font = CTFontCreateWithName(CFSTR("Helvetica"), base.units, nullptr);
        }
        if (!locale.empty()) {
            auto wanted = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)dictionary(
                kCTFontLanguagesAttribute, [TM_CLASS(Foundation, NSArray) arrayWithObject:string(locale)]));
            if (auto copy = CTFontCreateCopyWithAttributes(font, 0, nullptr, wanted)) { CFRelease(font); font = copy; }
            CFRelease(wanted);
        }
        auto other = CTFontCreateForString(font, (__bridge CFStringRef)string(text), CFRangeMake(0, CFIndex(text.size())));
        CFRelease(font);
        if (!other) return {};
        NSString* family = CFBridgingRelease(CTFontCopyFamilyName(other));
        NSString* post = CFBridgingRelease(CTFontCopyPostScriptName(other));
        const id descriptor = CFBridgingRelease(CTFontCopyFontDescriptor(other));
        CFRelease(other);
        if ([post isEqualToString:TM_STRING("LastResort")] || [post isEqualToString:TM_STRING(".LastResort")]) return {};
        std::u16string name(family.length, u'\0');
        [family getCharacters:reinterpret_cast<unichar*>(name.data())];
        const auto faces = offscreen::fonts::faces(name);
        const auto lead = unicode::decode(text, 0).first;
        FacePtr best;
        int score = 0;
        for (const auto& f : faces) {
            const auto d = design(f);
            if (!d->has(lead)) continue;
            const int s = std::abs(int(d->weight) - int(base.weight)) + (d->style != base.style ? 200 : 0);
            if (!best || s < score) { best = f; score = s; }
        }
        return best ? best : offscreen::fonts::describe_host((__bridge const void*)descriptor);
    }
}

std::vector<FacePtr> interface_faces(std::u16string_view family) {
    static std::mutex lock;
    static std::map<std::u16string, std::vector<FacePtr>> made;
    const auto folded = fold_case(family);
    const bool fixed = folded == u"consolas";
    if (!fixed && folded != u"segoe ui") return {};
    std::scoped_lock hold(lock);
    auto [it, fresh] = made.try_emplace(folded);
    if (!fresh) return it->second;
    @autoreleasepool {
        for (const unsigned traits : {0u, 1u, 2u, 3u}) { // bold, italic
            const auto weight = traits & 1 ? TM_SYMBOL(AppKit, NSFontWeightBold) : TM_SYMBOL(AppKit, NSFontWeightRegular);
            NSFont* font = fixed ? [TM_CLASS(AppKit, NSFont) monospacedSystemFontOfSize:16 weight:weight] : [TM_CLASS(AppKit, NSFont) systemFontOfSize:16 weight:weight];
            if (traits & 2) {
                auto slanted = [font.fontDescriptor fontDescriptorWithSymbolicTraits:font.fontDescriptor.symbolicTraits | NSFontDescriptorTraitItalic];
                if (auto made_font = [TM_CLASS(AppKit, NSFont) fontWithDescriptor:slanted size:16]) font = made_font;
            }
            auto face = offscreen::fonts::describe_host((__bridge CTFontDescriptorRef)font.fontDescriptor);
            if (!face) continue;
            face->family = fixed ? u"Consolas" : u"Segoe UI";
            const std::u16string style = traits == 0 ? u"Regular" : traits == 1 ? u"Bold" : traits == 2 ? u"Italic" : u"Bold Italic";
            face->style = style;
            face->full = traits ? face->family + u" " + style : face->family;
            face->weight = traits & 1 ? 700 : 400;
            face->italic = traits & 2;
            face->selection = traits & 2 ? 1 : 0;
            face->width = 5;
            it->second.push_back(std::move(face));
        }
        return it->second;
    }
}

Raster rasterize(std::span<const Glyphs> runs, std::span<const Bar> bars, const Matrix& matrix, bool aliased, bool triple) {
    Raster out;
    @autoreleasepool {
        // Device space is y down; glyph space is y up.
        const CGAffineTransform world = CGAffineTransformMake(matrix.xx, matrix.xy, matrix.yx, matrix.yy, matrix.dx, matrix.dy);
        CGRect area = CGRectNull;
        struct Placed { const Glyphs* run; CGAffineTransform text; bool bold; };
        std::vector<Placed> placed;
        for (const auto& run : runs) {
            if (run.glyphs.empty() || !(run.em > 0)) continue;
            const double scale = run.em / run.design->units;
            const double skew = run.simulations & oblique_simulation ? slope : 0;
            CGAffineTransform text = CGAffineTransformMake(scale, 0, skew * scale, -scale, 0, 0);
            if (run.sideways) text = CGAffineTransformConcat(CGAffineTransformMake(0, 1, -1, 0, 0, 0), text);
            const bool bold = run.simulations & bold_simulation;
            placed.push_back({&run, text, bold});
            std::vector<CGRect> boxes(run.glyphs.size());
            CTFontGetBoundingRectsForGlyphs(ct(run.design->font), kCTFontOrientationHorizontal, run.glyphs.data(), boxes.data(),
                                            CFIndex(run.glyphs.size()));
            for (std::size_t i = 0; i < boxes.size(); ++i) {
                if (CGRectIsEmpty(boxes[i]) || CGRectIsNull(boxes[i])) continue;
                auto box = CGRectInset(boxes[i], bold ? -double(run.design->units) / 60 : 0, bold ? -double(run.design->units) / 60 : 0);
                box = CGRectApplyAffineTransform(box, text);
                box = CGRectOffset(box, run.origins[i].x, run.origins[i].y);
                area = CGRectUnion(area, CGRectApplyAffineTransform(box, world));
            }
        }
        for (const auto& b : bars)
            area = CGRectUnion(area, CGRectApplyAffineTransform(CGRectMake(b.left, b.top, b.right - b.left, b.bottom - b.top), world));
        if (CGRectIsNull(area) || CGRectIsEmpty(area)) return out;
        const double x0 = std::floor(CGRectGetMinX(area) - .5), y0 = std::floor(CGRectGetMinY(area) - .5);
        const double x1 = std::ceil(CGRectGetMaxX(area) + .5), y1 = std::ceil(CGRectGetMaxY(area) + .5);
        if (!(std::abs(x0) < 1e8 && std::abs(y0) < 1e8) || x1 - x0 > 32768 || y1 - y0 > 32768 || (x1 - x0) * (y1 - y0) > 1.5e8)
            throw Failure{invalid};
        out.x = int(x0);
        out.y = int(y0);
        out.width = int(x1 - x0);
        out.height = int(y1 - y0);
        const std::size_t across = std::size_t(out.width) * (triple ? 3 : 1);
        out.coverage.assign(across * std::size_t(out.height), 0);
        auto context = CGBitmapContextCreate(out.coverage.data(), across, std::size_t(out.height), 8, across, nullptr,
                                             CGBitmapInfo(kCGImageAlphaOnly));
        if (!context) throw Failure{no_memory};
        CGContextSetShouldAntialias(context, !aliased);
        CGContextSetShouldSmoothFonts(context, false);
        CGContextSetAllowsFontSubpixelPositioning(context, true);
        CGContextSetShouldSubpixelPositionFonts(context, true);
        CGContextSetShouldSubpixelQuantizeFonts(context, false);
        // The bitmap's first row is the top.
        CGContextTranslateCTM(context, 0, out.height);
        CGContextScaleCTM(context, triple ? 3 : 1, -1);
        CGContextTranslateCTM(context, -x0, -y0);
        CGContextConcatCTM(context, world);
        for (const auto& b : bars) CGContextFillRect(context, CGRectMake(b.left, b.top, b.right - b.left, b.bottom - b.top));
        for (const auto& p : placed) {
            const auto inverse = CGAffineTransformInvert(p.text);
            std::vector<CGPoint> points;
            for (const auto& origin : p.run->origins) points.push_back(CGPointApplyAffineTransform({origin.x, origin.y}, inverse));
            CGContextSaveGState(context);
            CGContextSetTextMatrix(context, CGAffineTransformIdentity);
            CGContextConcatCTM(context, p.text);
            if (p.bold) {
                CGContextSetTextDrawingMode(context, kCGTextFillStroke);
                CGContextSetLineWidth(context, p.run->design->units / 36.0);
            }
            CTFontDrawGlyphs(ct(p.run->design->font), p.run->glyphs.data(), points.data(), points.size(), context);
            CGContextRestoreGState(context);
        }
        CGContextRelease(context);
        if (aliased) for (auto& v : out.coverage) v = v >= 128 ? 255 : 0;
    }
    return out;
}

} // namespace transmute::win64::dwrite
