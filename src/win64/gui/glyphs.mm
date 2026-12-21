#include "win64/gui/glyphs.hpp"

#import <CoreText/CoreText.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace transmute::win64::offscreen {
namespace {

struct Font {
    CTFontRef font;
    explicit Font(Style style) : font(static_cast<CTFontRef>(copy_font(style))) {}
    ~Font() { CFRelease(font); }
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;
};

std::u16string text(CFStringRef value) {
    if (!value) return {};
    std::u16string out(std::size_t(CFStringGetLength(value)), u'\0');
    CFStringGetCharacters(value, CFRangeMake(0, CFIndex(out.size())), reinterpret_cast<UniChar*>(out.data()));
    CFRelease(value);
    return out;
}

std::vector<std::uint8_t> bytes(CFDataRef data) {
    std::vector<std::uint8_t> out;
    if (!data) return out;
    out.assign(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
    CFRelease(data);
    return out;
}

unsigned u16(const std::vector<std::uint8_t>& t, std::size_t at) {
    return at + 2 <= t.size() ? unsigned(t[at]) << 8 | t[at + 1] : 0;
}
int s16(const std::vector<std::uint8_t>& t, std::size_t at) { return std::int16_t(u16(t, at)); }

} // namespace

std::vector<GlyphBox> glyph_boxes(Style style, std::span<const char32_t> codes, bool indices) {
    @autoreleasepool {
        Font face(style);
        std::vector<CGGlyph> glyphs(codes.size());
        for (std::size_t i = 0; i < codes.size(); ++i) {
            if (indices) { glyphs[i] = CGGlyph(codes[i]); continue; }
            UniChar units[2];
            CFIndex count = 1;
            const auto ch = codes[i];
            if (ch >= 0x10000) {
                units[0] = UniChar(0xd800 + ((ch - 0x10000) >> 10));
                units[1] = UniChar(0xdc00 + ((ch - 0x10000) & 0x3ff));
                count = 2;
            } else units[0] = UniChar(ch);
            CGGlyph found[2]{};
            if (CTFontGetGlyphsForCharacters(face.font, units, found, count)) glyphs[i] = found[0];
        }
        std::vector<CGSize> advances(glyphs.size());
        std::vector<CGRect> rects(glyphs.size());
        if (!glyphs.empty()) {
            CTFontGetAdvancesForGlyphs(face.font, kCTFontOrientationHorizontal, glyphs.data(), advances.data(), CFIndex(glyphs.size()));
            CTFontGetBoundingRectsForGlyphs(face.font, kCTFontOrientationHorizontal, glyphs.data(), rects.data(), CFIndex(glyphs.size()));
        }
        std::vector<GlyphBox> out(glyphs.size());
        for (std::size_t i = 0; i < glyphs.size(); ++i) {
            const auto r = CGRectIsNull(rects[i]) ? CGRectZero : rects[i];
            out[i] = {glyphs[i], advances[i].width, r.origin.x, r.origin.y, r.size.width, r.size.height};
        }
        return out;
    }
}

FontFacts font_facts(Style style) {
    @autoreleasepool {
        Font face(style);
        const auto font = face.font;
        FontFacts f;
        f.units = CTFontGetUnitsPerEm(font);
        f.size = CTFontGetSize(font);
        f.ascent = CTFontGetAscent(font);
        f.descent = CTFontGetDescent(font);
        f.leading = CTFontGetLeading(font);
        f.cap_height = CTFontGetCapHeight(font);
        f.x_height = CTFontGetXHeight(font);
        f.slant = CTFontGetSlantAngle(font);
        f.underline_position = CTFontGetUnderlinePosition(font);
        f.underline_thickness = CTFontGetUnderlineThickness(font);
        const auto box = CTFontGetBoundingBox(font);
        f.box_left = box.origin.x;
        f.box_bottom = box.origin.y;
        f.box_right = box.origin.x + box.size.width;
        f.box_top = box.origin.y + box.size.height;
        f.family = text(CTFontCopyName(font, kCTFontFamilyNameKey));
        f.style = text(CTFontCopyName(font, kCTFontStyleNameKey));
        f.full = text(CTFontCopyName(font, kCTFontFullNameKey));
        // OS/2 supplies the weight class, selection and embedding flags,
        // PANOSE classification and script and strikeout geometry.
        const auto os2 = bytes(CTFontCopyTable(font, kCTFontTableOS2, kCTFontTableOptionNoOptions));
        const double scale = f.units ? f.size / f.units : 1;
        if (os2.size() >= 78) {
            f.weight = u16(os2, 4);
            f.embedding = u16(os2, 8);
            f.sub_x = s16(os2, 10) * scale;
            f.sub_y = s16(os2, 12) * scale;
            f.sub_dx = s16(os2, 14) * scale;
            f.sub_dy = s16(os2, 16) * scale;
            f.super_x = s16(os2, 18) * scale;
            f.super_y = s16(os2, 20) * scale;
            f.super_dx = s16(os2, 22) * scale;
            f.super_dy = s16(os2, 24) * scale;
            f.strikeout_size = s16(os2, 26) * scale;
            f.strikeout_position = s16(os2, 28) * scale;
            std::copy_n(os2.begin() + 32, 10, f.panose.begin());
            f.selection = u16(os2, 62);
        } else {
            f.strikeout_size = f.underline_thickness;
            f.strikeout_position = f.x_height / 2;
        }
        const auto head = bytes(CTFontCopyTable(font, kCTFontTableHead, kCTFontTableOptionNoOptions));
        f.lowest_ppem = head.size() >= 48 ? u16(head, 46) : 0;
        return f;
    }
}

std::optional<std::vector<std::uint8_t>> font_table(Style style, std::uint32_t tag) {
    @autoreleasepool {
        Font face(style);
        if (tag) {
            auto data = CTFontCopyTable(face.font, tag, kCTFontTableOptionNoOptions);
            if (!data) return std::nullopt;
            return bytes(data);
        }
        // Rebuild an sfnt file: header, sorted table directory, then each
        // table padded to four bytes.
        auto list = CTFontCopyAvailableTables(face.font, kCTFontTableOptionNoOptions);
        if (!list) return std::nullopt;
        std::map<std::uint32_t, std::vector<std::uint8_t>> tables;
        for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
            const auto t = std::uint32_t(reinterpret_cast<std::uintptr_t>(CFArrayGetValueAtIndex(list, i)));
            if (auto data = CTFontCopyTable(face.font, t, kCTFontTableOptionNoOptions)) tables.emplace(t, bytes(data));
        }
        CFRelease(list);
        if (tables.empty()) return std::nullopt;
        std::vector<std::uint8_t> out;
        auto put16 = [&](unsigned v) { out.push_back(std::uint8_t(v >> 8)); out.push_back(std::uint8_t(v)); };
        auto put32 = [&](std::uint32_t v) { put16(v >> 16); put16(v & 0xffff); };
        const unsigned count = unsigned(tables.size());
        unsigned power = 1, log = 0;
        while (power * 2 <= count) { power *= 2; ++log; }
        put32(tables.contains('glyf') ? 0x00010000u : 'OTTO');
        put16(count);
        put16(power * 16);
        put16(log);
        put16(count * 16 - power * 16);
        std::size_t offset = 12 + 16 * count;
        for (auto& [t, data] : tables) {
            std::uint32_t sum = 0;
            for (std::size_t i = 0; i < data.size(); i += 4) {
                std::uint32_t word = 0;
                for (std::size_t j = 0; j < 4; ++j) word = word << 8 | (i + j < data.size() ? data[i + j] : 0);
                sum += word;
            }
            put32(t);
            put32(sum);
            put32(std::uint32_t(offset));
            put32(std::uint32_t(data.size()));
            offset += (data.size() + 3) & ~std::size_t(3);
        }
        for (auto& [t, data] : tables) {
            out.insert(out.end(), data.begin(), data.end());
            out.resize((out.size() + 3) & ~std::size_t(3), 0);
        }
        return out;
    }
}

std::vector<PathElement> glyph_path(Style style, unsigned glyph) {
    @autoreleasepool {
        Font face(style);
        std::vector<PathElement> out;
        auto path = CTFontCreatePathForGlyph(face.font, CGGlyph(glyph), nullptr);
        if (!path) return out;
        CGPathApply(path, &out, [](void* info, const CGPathElement* e) {
            auto& list = *static_cast<std::vector<PathElement>*>(info);
            PathElement element;
            int points = 0;
            switch (e->type) {
            case kCGPathElementMoveToPoint: element.kind = 0; points = 1; break;
            case kCGPathElementAddLineToPoint: element.kind = 1; points = 1; break;
            case kCGPathElementAddQuadCurveToPoint: element.kind = 2; points = 2; break;
            case kCGPathElementAddCurveToPoint: element.kind = 3; points = 3; break;
            case kCGPathElementCloseSubpath: element.kind = 4; break;
            }
            for (int i = 0; i < points; ++i) {
                element.x[i] = e->points[i].x;
                element.y[i] = e->points[i].y;
            }
            list.push_back(element);
        });
        CGPathRelease(path);
        return out;
    }
}

std::vector<std::uint8_t> glyph_coverage(Style style, unsigned glyph, int left, int top, int width, int height,
                                         const std::array<double, 4>& m) {
    std::vector<std::uint8_t> out(std::size_t(std::max(0, width)) * std::size_t(std::max(0, height)));
    if (out.empty()) return out;
    @autoreleasepool {
        Font face(style);
        auto space = CGColorSpaceCreateDeviceGray();
        auto context = CGBitmapContextCreate(out.data(), std::size_t(width), std::size_t(height), 8, std::size_t(width),
                                             space, CGBitmapInfo(kCGImageAlphaNone));
        CGColorSpaceRelease(space);
        if (!context) return out;
        // Bitmap contexts are y-up: the glyph origin lies `left` pixels
        // right of the raster's left edge and `top` pixels below its top.
        CGContextSetGrayFillColor(context, 1, 1);
        CGContextSetShouldAntialias(context, true);
        CGContextTranslateCTM(context, -left, height - top);
        CGContextConcatCTM(context, CGAffineTransformMake(m[0], m[1], m[2], m[3], 0, 0));
        const CGGlyph g = CGGlyph(glyph);
        const CGPoint origin{0, 0};
        CTFontDrawGlyphs(face.font, &g, &origin, 1, context);
        CGContextRelease(context);
    }
    return out;
}

} // namespace transmute::win64::offscreen
