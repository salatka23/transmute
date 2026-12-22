#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64::gdi {

constexpr Va stock = 0x5fe00;
constexpr bool is_stock(Va id) { return id >= stock && id < stock + 0x100; }
constexpr bool stock_font(Va id) {
    return (id >= stock + 10 && id <= stock + 14) || id == stock + 16 || id == stock + 17;
}

struct Attributes {
    int height{-13}, width{}, escapement{}, orientation{}, weight{400};
    std::uint8_t italic{}, underline{}, strike{}, charset{1}, precision{}, clip{}, quality{}, pitch{};
};

template<class Char>
struct LogicalFont {
    Attributes attr;
    Char family[32]{'S','y','s','t','e','m'};
};

using Font = LogicalFont<char16_t>;
using AnsiFont = LogicalFont<char>;
static_assert(sizeof(Attributes) == 28 && sizeof(Font) == 92 && sizeof(AnsiFont) == 60);

template<class T>
std::basic_string_view<T> family(const LogicalFont<T>& f) {
    return {f.family, std::find(std::begin(f.family), std::end(f.family), T{})};
}

template<class T>
void set_family(LogicalFont<T>& f, std::basic_string_view<T> name) {
    std::fill(std::begin(f.family), std::end(f.family), T{});
    std::copy_n(name.begin(), std::min<std::size_t>(31, name.size()), f.family);
}

inline Font create_font(Call& c, bool indirect, bool wide) {
    Font f;
    if (indirect) {
        if (wide) {
            f = c.memory.read<Font>(c.arg(0));
            f.family[31] = 0;
        } else {
            auto a = c.memory.read<AnsiFont>(c.arg(0));
            f.attr = a.attr;
            set_family<char16_t>(f, utf16(family(a)));
        }
    } else {
        using Byte = std::uint8_t;
        f.attr = {int(c.arg(0)), int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4)),
                  Byte(c.arg(5)), Byte(c.arg(6)), Byte(c.arg(7)), Byte(c.arg(8)),
                  Byte(c.arg(9)), Byte(c.arg(10)), Byte(c.arg(11)), Byte(c.arg(12))};
        if (c.arg(13)) set_family<char16_t>(f, wide ? c.wide(c.arg(13)) : utf16(c.narrow(c.arg(13))));
    }
    return f;
}

inline AnsiFont ansi(const Font& f) {
    AnsiFont a;
    a.attr = f.attr;
    set_family<char>(a, utf8(family(f)));
    return a;
}

inline offscreen::Style style(const Font& f) {
    auto name = fold_case(family(f));
    bool mono = (f.attr.pitch & 3) == 1 || (f.attr.pitch & 0xf0) == 0x30 ||
                name == u"consolas" || name == u"courier new" || name == u"monospace";
    return {f.attr.height, f.attr.weight, mono, bool(f.attr.italic), bool(f.attr.underline), bool(f.attr.strike)};
}

template<class Char>
struct TextMetric {
    int height{}, ascent{}, descent{}, internal{}, external{}, average{}, maximum{}, weight{},
        overhang{}, aspect_x{96}, aspect_y{96};
    Char first{32}, last{Char(-1)}, fallback{'?'}, space{' '};
    std::uint8_t italic{}, underline{}, strike{}, pitch{}, charset{};
    std::uint8_t padding[3]{};
};
static_assert(sizeof(TextMetric<char16_t>) == 60 && sizeof(TextMetric<unsigned char>) == 56);

template<class Char>
TextMetric<Char> metric(const Font& font) {
    const auto selected = style(font);
    auto m = offscreen::metrics(selected);
    TextMetric<Char> result;
    result.ascent = m.ascent;
    result.descent = m.descent;
    result.height = m.ascent + m.descent;
    result.internal = std::max(0, result.height - m.em);
    result.external = m.leading;
    result.average = m.average;
    result.maximum = m.maximum;
    result.weight = font.attr.weight ? font.attr.weight : 400;
    result.italic = selected.italic;
    result.underline = selected.underline;
    result.strike = selected.strike;
    result.pitch = selected.mono ? 0x36 : 0x27;
    result.charset = font.attr.charset;
    return result;
}

struct EnumFont {
    Font logical;
    char16_t full[64]{}, style[32]{}, script[32]{};
};
struct NewMetric {
    TextMetric<char16_t> text;
    unsigned flags{}, em{}, cell{}, average{}, unicode[4]{}, codepages[2]{};
};
static_assert(sizeof(EnumFont) == 348 && sizeof(NewMetric) == 100);

struct AnsiEnumFont {
    AnsiFont logical;
    char full[64]{}, style[32]{}, script[32]{};
};
struct AnsiNewMetric {
    TextMetric<unsigned char> text;
    unsigned flags{}, em{}, cell{}, average{}, unicode[4]{}, codepages[2]{};
};
static_assert(sizeof(AnsiEnumFont) == 188 && sizeof(AnsiNewMetric) == 96);

// EnumFontFamiliesEx callbacks receive ENUMLOGFONTEX and NEWTEXTMETRICEX;
// the ANSI forms carry the same values with narrow strings.
inline Va enumerate_fonts(Call& c, Va scratch, const Font& query, Va callback, Va context, bool ansi = false) {
    unsigned result = 1;
    offscreen::font_families(family(query), query.attr.charset, [&](const offscreen::Family& face) {
        EnumFont font{};
        const auto& m = face.metrics;
        auto& attr = font.logical.attr;
        attr.height = m.ascent + m.descent;
        attr.width = m.average;
        attr.weight = face.bold ? 700 : 400;
        attr.italic = face.italic;
        attr.charset = face.charset;
        attr.pitch = face.mono ? 0x31 : 0x22;
        set_family<char16_t>(font.logical, face.name);
        auto copy = [](auto& dest, const auto& text) {
            std::copy_n(text.begin(), std::min(text.size(), std::size(dest) - 1), std::begin(dest));
        };
        copy(font.full, face.full);
        copy(font.style, face.style);
        copy(font.script, face.script);
        NewMetric metrics{};
        auto& tm = metrics.text;
        tm.height = attr.height;
        tm.ascent = m.ascent;
        tm.descent = m.descent;
        tm.internal = std::max(0, tm.height - m.em);
        tm.external = m.leading;
        tm.average = m.average;
        tm.maximum = m.maximum;
        tm.weight = attr.weight;
        tm.italic = attr.italic;
        tm.charset = attr.charset;
        tm.pitch = face.mono ? 0x36 : 0x27;
        metrics.flags = (face.bold ? 32u : 0u) | (face.italic ? 1u : 0u);
        if (!metrics.flags) metrics.flags = 64;
        metrics.em = face.units;
        metrics.cell = unsigned(tm.height) * face.units / m.em;
        metrics.average = unsigned(tm.average) * face.units / m.em;
        std::copy_n(face.unicode, 4, metrics.unicode);
        metrics.codepages[0] = face.codepages;
        const auto dest = scratch + 512;
        if (ansi) {
            AnsiEnumFont narrow{};
            narrow.logical = gdi::ansi(font.logical);
            auto copy = [](auto& out, std::u16string_view text) {
                auto bytes = utf8(text);
                std::copy_n(bytes.begin(), std::min(bytes.size(), std::size(out) - 1), std::begin(out));
            };
            copy(narrow.full, face.full);
            copy(narrow.style, face.style);
            copy(narrow.script, face.script);
            AnsiNewMetric narrow_metrics{};
            auto& t = narrow_metrics.text;
            t.height = tm.height; t.ascent = tm.ascent; t.descent = tm.descent; t.internal = tm.internal;
            t.external = tm.external; t.average = tm.average; t.maximum = tm.maximum; t.weight = tm.weight;
            t.first = 32; t.last = 255; t.fallback = '?'; t.space = ' ';
            t.italic = tm.italic; t.pitch = tm.pitch; t.charset = tm.charset;
            narrow_metrics.flags = metrics.flags; narrow_metrics.em = metrics.em; narrow_metrics.cell = metrics.cell;
            narrow_metrics.average = metrics.average;
            std::copy_n(metrics.unicode, 4, narrow_metrics.unicode);
            narrow_metrics.codepages[0] = metrics.codepages[0];
            c.memory.write(scratch, narrow);
            c.memory.write(dest, narrow_metrics);
        } else {
            c.memory.write(scratch, font);
            c.memory.write(dest, metrics);
        }
        result = unsigned(c.callback(callback, std::array<Va, 4>{scratch, dest, 4, context}));
        return result != 0;
    });
    return result;
}

inline Va enumerate_fonts(Call& c, Va scratch) {
    if (!c.arg(1) || !c.arg(2) || unsigned(c.arg(4))) { c.error(87); return 0; }
    return enumerate_fonts(c, scratch, c.memory.read<Font>(c.arg(1)), c.arg(2), c.arg(3));
}

} // namespace transmute::win64::gdi
