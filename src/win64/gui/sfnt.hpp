#pragma once

// A bounds-checked reader for OpenType tables, written from the OpenType
// specification. It reads fonts supplied by the guest as well as table
// copies CoreText returns, so every offset is untrusted.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace transmute::win64::sfnt {

using Bytes = std::span<const std::uint8_t>;

constexpr std::uint32_t tag(const char (&name)[5]) {
    return std::uint32_t(std::uint8_t(name[0])) << 24 | std::uint32_t(std::uint8_t(name[1])) << 16 |
           std::uint32_t(std::uint8_t(name[2])) << 8 | std::uint8_t(name[3]);
}

inline unsigned u8(Bytes b, std::size_t at) { return at < b.size() ? b[at] : 0; }
inline unsigned u16(Bytes b, std::size_t at) {
    return at < b.size() && b.size() - at >= 2 ? unsigned(b[at]) << 8 | b[at + 1] : 0;
}
inline int s16(Bytes b, std::size_t at) { return std::int16_t(u16(b, at)); }
inline std::uint32_t u32(Bytes b, std::size_t at) { return std::uint32_t(u16(b, at)) << 16 | u16(b, at + 2); }
inline Bytes slice(Bytes b, std::size_t at, std::size_t size = std::dynamic_extent) {
    if (at > b.size()) return {};
    return b.subspan(at, std::min(size, b.size() - at));
}

// The faces of a font file: one, or several in a collection.
inline unsigned faces(Bytes file) {
    const auto kind = u32(file, 0);
    if (kind == tag("ttcf")) return std::min<std::uint32_t>(u32(file, 8), 4096);
    return kind == 0x00010000 || kind == tag("OTTO") || kind == tag("true") || kind == tag("typ1");
}

inline std::size_t directory(Bytes file, unsigned face) {
    return u32(file, 0) == tag("ttcf") ? u32(file, 12 + 4 * std::size_t(face)) : 0;
}

struct Entry { std::uint32_t tag, checksum, offset, length; };

inline std::vector<Entry> entries(Bytes file, unsigned face) {
    std::vector<Entry> out;
    const auto base = directory(file, face);
    const unsigned count = u16(file, base + 4);
    for (unsigned i = 0; i < count; ++i) {
        const auto at = base + 12 + 16 * std::size_t(i);
        if (at + 16 > file.size()) break;
        out.push_back({u32(file, at), u32(file, at + 4), u32(file, at + 8), u32(file, at + 12)});
    }
    return out;
}

inline std::optional<Bytes> table(Bytes file, unsigned face, std::uint32_t name) {
    for (const auto& e : entries(file, face))
        if (e.tag == name && e.offset <= file.size() && e.length <= file.size() - e.offset)
            return file.subspan(e.offset, e.length);
    return std::nullopt;
}

struct Name { unsigned platform, encoding, language, id; std::u16string text; };

// Strings GDI and DirectWrite can use: Windows and Unicode platform names,
// and Macintosh Roman names restricted to ASCII.
inline std::vector<Name> names(Bytes t) {
    std::vector<Name> out;
    const unsigned count = u16(t, 2), storage = u16(t, 4);
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t at = 6 + 12 * std::size_t(i);
        if (at + 12 > t.size()) break;
        Name n{u16(t, at), u16(t, at + 2), u16(t, at + 4), u16(t, at + 6), {}};
        const auto text = slice(t, storage + std::size_t(u16(t, at + 10)), u16(t, at + 8));
        if (n.platform == 1 && n.encoding == 0)
            for (auto ch : text) n.text += ch < 0x80 ? char16_t(ch) : u'?';
        else if (n.platform == 3 || n.platform == 0)
            for (std::size_t j = 0; j + 2 <= text.size(); j += 2) n.text += char16_t(u16(text, j));
        else continue;
        out.push_back(std::move(n));
    }
    return out;
}

// The name GDI reports: US English, then any English, then any Windows
// name, then the others.
inline std::u16string name(const std::vector<Name>& all, unsigned id, unsigned language = 0x409) {
    const Name* best{};
    int score = -1;
    for (const auto& n : all) {
        if (n.id != id || n.text.empty()) continue;
        const int s = n.platform == 3 ? (n.language == language ? 6 : n.language == 0x409 ? 5 :
                                         (n.language & 0x3ff) == 9 ? 4 : 2)
                    : n.platform == 1 ? (n.language == 0 ? 3 : 0) : 1;
        if (s > score) { score = s; best = &n; }
    }
    return best ? best->text : std::u16string{};
}

// GDI also finds a font by the Windows name with the lowest language
// identifier besides its reported one.
inline std::u16string second_name(const std::vector<Name>& all, unsigned id) {
    const auto first = name(all, id);
    const Name* best{};
    for (const auto& n : all)
        if (n.id == id && n.platform == 3 && !n.text.empty() && n.text != first && (!best || n.language < best->language)) best = &n;
    return best ? best->text : std::u16string{};
}

// True for a font whose Windows cmap is the symbol encoding.
inline bool symbol(Bytes cmap) {
    bool found{};
    for (unsigned i = 0; i < u16(cmap, 2); ++i) {
        const auto platform = u16(cmap, 4 + 8 * std::size_t(i)), encoding = u16(cmap, 6 + 8 * std::size_t(i));
        if (platform == 3 && encoding == 0) found = true;
        if (platform == 3 && (encoding == 1 || encoding == 10)) return false;
    }
    return found;
}

// Character ranges with a glyph, from the best Unicode (or symbol) subtable.
inline std::vector<std::pair<std::uint32_t, std::uint32_t>> coverage(Bytes cmap) {
    Bytes best;
    int score = -1;
    for (unsigned i = 0; i < u16(cmap, 2); ++i) {
        const std::size_t at = 4 + 8 * std::size_t(i);
        const auto platform = u16(cmap, at), encoding = u16(cmap, at + 2);
        const auto t = slice(cmap, u32(cmap, at + 4));
        const auto format = u16(t, 0);
        if (format != 4 && format != 12 && format != 6 && format != 0) continue;
        const int s = platform == 3 && encoding == 10 ? 5 : platform == 0 && encoding >= 4 && encoding != 5 ? 4 :
                      platform == 3 && encoding == 1 ? 3 : platform == 0 && encoding != 5 ? 2 :
                      platform == 3 && encoding == 0 ? 1 : 0;
        if (s > score) { score = s; best = t; }
    }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    auto add = [&](std::uint32_t first, std::uint32_t last) {
        if (!out.empty() && out.back().second + 1 == first) out.back().second = last;
        else out.push_back({first, last});
    };
    switch (best.empty() ? ~0u : u16(best, 0)) {
    case 0:
        for (unsigned ch = 0; ch < 256; ++ch) if (u8(best, 6 + ch)) add(ch, ch);
        break;
    case 4: {
        const std::size_t segments = u16(best, 6) / 2;
        for (std::size_t s = 0; s < segments; ++s) {
            const auto last = u16(best, 14 + 2 * s), first = u16(best, 16 + 2 * segments + 2 * s);
            const auto delta = u16(best, 16 + 4 * segments + 2 * s);
            const auto place = 16 + 6 * segments + 2 * s;
            const auto range = u16(best, place);
            for (unsigned ch = first; ch <= last && ch < 0xffff; ++ch) {
                unsigned glyph = range ? u16(best, place + range + 2 * std::size_t(ch - first)) : ch;
                if (!range || glyph) glyph = (glyph + delta) & 0xffff;
                if (glyph) add(ch, ch);
            }
        }
        break;
    }
    case 6:
        for (unsigned i = 0; i < u16(best, 8); ++i) if (u16(best, 10 + 2 * std::size_t(i))) add(u16(best, 6) + i, u16(best, 6) + i);
        break;
    case 12:
        for (std::size_t i = 0, n = std::min<std::size_t>(u32(best, 12), best.size() / 12); i < n; ++i) {
            auto first = u32(best, 16 + 12 * i), last = u32(best, 20 + 12 * i);
            if (first > last || last > 0x10ffff) continue;
            if (!u32(best, 24 + 12 * i) && first++ == last) continue;
            add(first, last);
        }
        break;
    default: break;
    }
    return out;
}

struct Pair { unsigned left, right; int amount; };

// Horizontal format 0 subtables of the Windows `kern` table.
inline std::vector<Pair> kerning(Bytes t) {
    std::vector<Pair> out;
    if (u16(t, 0) != 0) return out;
    std::size_t at = 4;
    for (unsigned i = 0; i < u16(t, 2); ++i) {
        const auto length = u16(t, at + 2), coverage = u16(t, at + 4);
        const auto count = u16(t, at + 6);
        if ((coverage >> 8) == 0 && (coverage & 7) == 1)
            for (unsigned p = 0; p < count; ++p) {
                const auto pair = at + 14 + 6 * std::size_t(p);
                if (pair + 6 > t.size()) break;
                out.push_back({u16(t, pair), u16(t, pair + 2), s16(t, pair + 4)});
            }
        if (!length) break;
        at += length;
    }
    return out;
}

struct Cell { int em, ascent, descent; };

// Vertical device metrics for square pixels: the scan-converted cell of
// each size. `cell` asks for the largest size whose cell fits.
inline std::optional<Cell> device_metrics(Bytes t, unsigned charset_subset, int em, int cell = 0) {
    const unsigned count = u16(t, 4);
    std::size_t group{};
    for (unsigned i = 0; i < count && !group; ++i) {
        const std::size_t at = 6 + 4 * std::size_t(i);
        const auto x = u8(t, at + 1), low = u8(t, at + 2), high = u8(t, at + 3);
        if (!x && !low && !high) group = u16(t, 6 + 4 * std::size_t(count) + 2 * std::size_t(i));
        else if (x && u8(t, at) == charset_subset && low <= x && high >= x)
            group = u16(t, 6 + 4 * std::size_t(count) + 2 * std::size_t(i));
    }
    if (!group) return std::nullopt;
    // The table speaks only for the sizes it lists.
    std::optional<Cell> best;
    int tallest = 0;
    for (unsigned i = 0; i < u16(t, group); ++i) {
        const auto at = group + 4 + 6 * std::size_t(i);
        if (at + 6 > t.size()) break;
        const Cell entry{int(u16(t, at)), s16(t, at + 2), -s16(t, at + 4)};
        tallest = std::max(tallest, entry.ascent + entry.descent);
        if (cell) {
            if (entry.ascent + entry.descent <= cell && (!best || entry.em > best->em)) best = entry;
        } else if (entry.em == em) return entry;
    }
    return cell > tallest ? std::nullopt : best;
}

} // namespace transmute::win64::sfnt
