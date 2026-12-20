#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64::gdi {

constexpr Va stock = 0x5fe00;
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

} // namespace transmute::win64::gdi
