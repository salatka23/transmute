#pragma once

// Font queries on the font selected into a DC that the main GDI text path
// does not cover: character set and signature, Unicode coverage, glyph
// indices and glyph extents, kerning, the rasterizer and a few device
// state toggles. Written from the Microsoft Learn function descriptions.

#include "win64/abi/call.hpp"
#include "win64/gui/font.hpp"
#include "win64/gui/glyphs.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <string_view>
#include <vector>

namespace transmute::win64::gdi::text_info {

struct Host {
    std::function<const Font*(Va dc)> font;            // null when not a DC
    std::function<Va(std::string_view, Call&, std::vector<Va>)> call; // nested GDI export
};

inline bool supports(std::string_view name) {
    constexpr std::string_view names[]{
        "GetTextCharsetInfo", "GetTextCharset", "GetFontLanguageInfo", "GetFontUnicodeRanges",
        "GetKerningPairsW", "GetKerningPairsA", "GetKerningPairs", "GetGlyphIndicesW", "GetGlyphIndicesA",
        "GetTextExtentPointI", "GetTextExtentExPointI", "SetTextJustification", "GetRasterizerCaps",
        "SetMapperFlags", "GetAspectRatioFilterEx", "GdiSetBatchLimit", "GdiGetBatchLimit", "SetICMMode",
        "GetBoundsRect", "SetBoundsRect", "CreateFontIndirectExW", "CreateFontIndirectExA",
        "GetCharacterPlacementA"};
    return std::ranges::find(names, name) != std::end(names);
}

// FONTSIGNATURE bits for the character sets the host fonts cover. Every
// selected host face has Latin, Greek and Cyrillic, which is what the
// usual Western UI fonts report.
struct Signature { std::uint32_t usb[4]; std::uint32_t csb[2]; };
inline Signature signature() {
    // Basic Latin, Latin-1, Latin Extended-A/B, Greek, Cyrillic; code pages 1252, 1250, 1251, 1253.
    return {{0x00000287u | 0x0000000fu, 0, 0, 0}, {0x0000000fu, 0}};
}

// The documented charset of a font: DEFAULT_CHARSET resolves to the
// system ANSI charset.
inline unsigned charset(const Font& font) {
    const unsigned value = font.attr.charset;
    return value == 1 ? 0 : value;
}

inline std::vector<std::pair<char16_t, char16_t>> coverage(const Font& font) {
    static std::map<std::pair<int, int>, std::vector<std::pair<char16_t, char16_t>>> cache;
    const auto style = gdi::style(font);
    const std::pair key{style.weight, int(style.mono) | (int(style.italic) << 1)};
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    std::vector<char32_t> codes;
    for (char32_t ch = 0x20; ch < 0xfffe; ++ch)
        if (ch < 0xd800 || ch > 0xdfff) codes.push_back(ch);
    const auto boxes = offscreen::glyph_boxes(style, codes, false);
    std::vector<std::pair<char16_t, char16_t>> ranges;
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        if (!boxes[i].glyph) continue;
        const auto ch = char16_t(codes[i]);
        if (!ranges.empty() && ranges.back().second + 1 == ch) ranges.back().second = ch;
        else ranges.push_back({ch, ch});
    }
    return cache[key] = ranges;
}

inline Va dispatch(std::string_view name, Call& c, Host& host) {
    auto fail = [&](unsigned code, Va value = 0) -> Va { c.error(code); return value; };
    constexpr Va gdi_error = 0xffffffff;
    try {
        if (name == "GetRasterizerCaps") {
            // RASTERIZER_STATUS { short nSize, wFlags, nLanguageID }: TT_AVAILABLE | TT_ENABLED.
            if (!c.arg(0)) return fail(87);
            const std::int16_t status[3]{6, 3, 0};
            const auto bytes = std::min<Va>(6, std::uint32_t(c.arg(1)));
            c.memory.write(c.arg(0), status, bytes);
            return 1;
        }
        if (name == "GdiSetBatchLimit" || name == "GdiGetBatchLimit") {
            // Drawing is never batched; the limit is remembered only.
            static std::uint32_t limit = 20;
            if (name == "GdiGetBatchLimit") return limit;
            const auto previous = limit;
            limit = std::uint32_t(c.arg(0)) ? std::uint32_t(c.arg(0)) : 20;
            return previous;
        }
        if (name == "CreateFontIndirectExW" || name == "CreateFontIndirectExA") {
            // ENUMLOGFONTEXDV begins with the ENUMLOGFONTEX, whose first
            // member is the LOGFONT. Design axes are not supported.
            if (!c.arg(0)) return fail(87);
            return host.call(name == "CreateFontIndirectExW" ? "CreateFontIndirectW" : "CreateFontIndirectA",
                             c, {c.arg(0)});
        }
        const Va dc = c.arg(0);
        const Font* font = host.font(dc);
        if (!font) {
            if (name == "GetTextCharsetInfo" || name == "GetTextCharset") return fail(6, 1); // DEFAULT_CHARSET
            if (name == "GetFontLanguageInfo" || name.starts_with("GetGlyphIndices")) return fail(6, gdi_error);
            return fail(6);
        }
        const auto style = gdi::style(*font);
        if (name == "GetTextCharsetInfo" || name == "GetTextCharset") {
            if (name == "GetTextCharsetInfo" && c.arg(1)) c.memory.write(c.arg(1), signature());
            return charset(*font);
        }
        if (name == "GetFontLanguageInfo") return 0; // no special placement, glyphs, kerning or DBCS
        if (name == "SetTextJustification") return 1;
        if (name == "SetMapperFlags") return 0;
        if (name == "SetICMMode") {
            const auto mode = std::uint32_t(c.arg(1));
            if (mode < 1 || mode > 4) return 0;
            return 1; // ICM_QUERY reports ICM_OFF; the other modes are accepted
        }
        if (name == "GetAspectRatioFilterEx") {
            if (!c.arg(1)) return fail(87);
            const std::int32_t size[2]{0, 0};
            c.memory.write(c.arg(1), size);
            return 1;
        }
        if (name == "GetBoundsRect") {
            if (!c.arg(1)) return fail(87);
            const std::int32_t empty[4]{};
            c.memory.write(c.arg(1), empty);
            return 1; // DCB_RESET
        }
        if (name == "SetBoundsRect") return 1 | 2; // DCB_RESET | DCB_ACCUMULATE: previous state
        if (name.starts_with("GetKerningPairs")) return 0; // the host faces report no GDI pairs
        if (name == "GetFontUnicodeRanges") {
            // GLYPHSET { cbThis, flAccel, cGlyphsSupported, cRanges, WCRANGE ranges[] }
            const auto ranges = coverage(*font);
            const Va size = 16 + 4 * std::max<std::size_t>(1, ranges.size());
            if (!c.arg(1)) return size;
            std::uint32_t total = 0;
            for (auto [low, high] : ranges) total += high - low + 1;
            const std::uint32_t head[4]{std::uint32_t(size), 0, total, std::uint32_t(ranges.size())};
            c.memory.write(c.arg(1), head);
            for (std::size_t i = 0; i < ranges.size(); ++i) {
                const std::uint16_t range[2]{std::uint16_t(ranges[i].first),
                                             std::uint16_t(ranges[i].second - ranges[i].first + 1)};
                c.memory.write(c.arg(1) + 16 + 4 * i, range);
            }
            return size;
        }
        if (name == "GetGlyphIndicesW" || name == "GetGlyphIndicesA") {
            // (dc, text, count, indices, GGI_MARK_NONEXISTING_GLYPHS)
            const auto count = std::uint32_t(c.arg(2));
            if (count > (1u << 20) || (count && (!c.arg(1) || !c.arg(3)))) return fail(87, gdi_error);
            std::vector<char32_t> codes(count);
            for (std::uint32_t i = 0; i < count; ++i)
                codes[i] = name.ends_with('W') ? char32_t(c.memory.read<std::uint16_t>(c.arg(1) + 2 * i))
                                               : char32_t(c.memory.read<std::uint8_t>(c.arg(1) + i));
            const auto boxes = offscreen::glyph_boxes(style, codes, false);
            const bool mark = std::uint32_t(c.arg(4)) & 1;
            for (std::uint32_t i = 0; i < count; ++i) {
                std::uint16_t glyph = std::uint16_t(boxes[i].glyph);
                if (!glyph && mark) glyph = 0xffff;
                c.memory.write(c.arg(3) + 2 * i, glyph);
            }
            return count;
        }
        if (name == "GetTextExtentPointI" || name == "GetTextExtentExPointI") {
            // GetTextExtentPointI(dc, glyphs, count, size)
            // GetTextExtentExPointI(dc, glyphs, count, max extent, fit, dx, size)
            const bool extended = name == "GetTextExtentExPointI";
            const auto count = std::uint32_t(c.arg(2));
            const Va size_out = c.arg(extended ? 6 : 3);
            if (count > (1u << 20) || (count && !c.arg(1)) || !size_out) return fail(87);
            std::vector<char32_t> glyphs(count);
            for (std::uint32_t i = 0; i < count; ++i) glyphs[i] = c.memory.read<std::uint16_t>(c.arg(1) + 2 * i);
            const auto boxes = offscreen::glyph_boxes(style, glyphs, true);
            const auto metrics = offscreen::metrics(style);
            double x = 0;
            std::vector<std::int32_t> ends;
            for (const auto& b : boxes) {
                x += b.advance;
                ends.push_back(std::int32_t(std::lround(x)));
            }
            if (extended) {
                const auto limit = std::int32_t(c.arg(3));
                if (c.arg(4)) {
                    std::int32_t fit = 0;
                    while (fit < std::int32_t(ends.size()) && ends[fit] <= limit) ++fit;
                    c.memory.write(c.arg(4), fit);
                }
                if (c.arg(5) && !ends.empty()) c.memory.write(c.arg(5), ends.data(), ends.size() * 4);
            }
            const std::int32_t size[2]{ends.empty() ? 0 : ends.back(), metrics.ascent + metrics.descent};
            c.memory.write(size_out, size);
            return 1;
        }
        if (name == "GetCharacterPlacementA") {
            // Same as the W form on a UTF-8 code page: report the plain
            // left-to-right order with nominal advances. GCP_RESULTSA
            // { lStructSize, lpOutString, lpOrder, lpDx, lpCaretPos, lpClass, lpGlyphs, nGlyphs, nMaxFit }
            const auto count = std::uint32_t(c.arg(2));
            if (count > (1u << 20) || (count && !c.arg(1))) return fail(87);
            std::vector<char32_t> codes(count);
            for (std::uint32_t i = 0; i < count; ++i) codes[i] = c.memory.read<std::uint8_t>(c.arg(1) + i);
            const auto boxes = offscreen::glyph_boxes(style, codes, false);
            double x = 0;
            const Va results = c.arg(5);
            for (std::uint32_t i = 0; i < count; ++i) {
                if (results) {
                    auto field = [&](unsigned offset) { return c.memory.read<Va>(results + offset); };
                    if (auto out = field(8)) c.memory.write<std::uint8_t>(out + i, std::uint8_t(codes[i]));
                    if (auto order = field(16)) c.memory.write<std::uint32_t>(order + 4 * i, i);
                    if (auto dx = field(24)) c.memory.write<std::int32_t>(dx + 4 * i, std::int32_t(std::lround(boxes[i].advance)));
                    if (auto caret = field(32)) c.memory.write<std::int32_t>(caret + 4 * i, std::int32_t(std::lround(x)));
                    if (auto glyphs = field(48)) c.memory.write<std::uint16_t>(glyphs + 2 * i, std::uint16_t(boxes[i].glyph));
                }
                x += boxes[i].advance;
            }
            if (results) {
                c.memory.write<std::uint32_t>(results + 56, count);
                c.memory.write<std::int32_t>(results + 60, std::int32_t(count));
            }
            const auto metrics = offscreen::metrics(style);
            return (std::uint32_t(std::lround(x)) & 0xffff) | (std::uint32_t(metrics.ascent + metrics.descent) << 16);
        }
    } catch (const MemoryFault&) { return fail(998); }
    return fail(87);
}

} // namespace transmute::win64::gdi::text_info
