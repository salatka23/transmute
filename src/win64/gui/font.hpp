#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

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
            set_family<char16_t>(f, acp::decode(family(a)));
        }
    } else {
        using Byte = std::uint8_t;
        f.attr = {int(c.arg(0)), int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4)),
                  Byte(c.arg(5)), Byte(c.arg(6)), Byte(c.arg(7)), Byte(c.arg(8)),
                  Byte(c.arg(9)), Byte(c.arg(10)), Byte(c.arg(11)), Byte(c.arg(12))};
        if (c.arg(13)) set_family<char16_t>(f, wide ? c.wide(c.arg(13)) : acp::decode(c.narrow(c.arg(13))));
    }
    return f;
}

inline AnsiFont ansi(const Font& f) {
    AnsiFont a;
    a.attr = f.attr;
    set_family<char>(a, acp::encode(family(f)));
    return a;
}

// The face Windows would pick for a LOGFONT, as a family to realize and the
// name GetTextFace reports.
struct Choice {
    unsigned family{};   // fonts::intern; 0 is the host's interface font
    bool mono{}, bold{}, bitmap{};
    std::u16string name;
};
Choice choose(const Font& f);

offscreen::Style style(const Font& f);

template<class Char>
struct TextMetric {
    int height{}, ascent{}, descent{}, internal{}, external{}, average{}, maximum{}, weight{},
        overhang{}, aspect_x{96}, aspect_y{96};
    Char first{32}, last{Char(-1)}, fallback{'?'}, space{' '};
    std::uint8_t italic{}, underline{}, strike{}, pitch{}, charset{};
    std::uint8_t padding[3]{};
};
static_assert(sizeof(TextMetric<char16_t>) == 60 && sizeof(TextMetric<unsigned char>) == 56);

// Metrics on an unscaled device, as window code needs them.
template<class Char>
TextMetric<Char> metric(const Font& font);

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
// the ANSI forms carry the same values with narrow strings. A null `family`
// lists every family; the older functions report one character set a face.
Va enumerate_fonts(Call& c, Va scratch, std::optional<std::u16string_view> family, unsigned charset, bool single,
                   Va callback, Va context, bool ansi);

} // namespace transmute::win64::gdi
