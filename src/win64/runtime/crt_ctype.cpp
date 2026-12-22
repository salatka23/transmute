#include "win64/runtime/crt_ctype.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <array>

namespace transmute::win64::crt {
namespace {

// Windows ctype masks follow the C1 classification bits. Alpha includes
// uncased letters and the two case bits. The C byte locale is ASCII, so
// bytes from an incomplete multibyte character are never classified alone.
using Mask = std::uint16_t;
constexpr Mask upper = 1, lower = 2, digit = 4, space = 8, punct = 16, control = 32;
constexpr Mask blank = 64, hex = 128, alpha = 256 | upper | lower;
constexpr Mask alnum = alpha | digit, graph = alnum | punct, print = graph | blank;
struct Property {
    std::string_view name;
    Mask mask;
};
constexpr Property properties[]{
    {"alnum",alnum}, {"alpha",alpha}, {"blank",blank}, {"cntrl",control}, {"digit",digit},
    {"graph",graph}, {"lower",lower}, {"print",print}, {"punct",punct}, {"space",space},
    {"upper",upper}, {"xdigit",hex}
};

Mask property(std::string_view name) {
    for (auto [key,mask] : properties) if (name == key) return mask;
    return 0;
}

constexpr std::string_view others[]{
    "_isctype","iswctype","wctype","wctrans","towctrans",
    "tolower","toupper","_tolower","_toupper","towlower","towupper",
    "isascii","__isascii","iswascii","__toascii","__iscsym","__iscsymf"
};

bool known_other(std::string_view name) {
    return std::ranges::find(others,name) != std::end(others);
}

Mask class_mask(std::string_view name) {
    if (name.starts_with("isw")) return property(name.substr(3));
    if (name.starts_with("is")) return property(name.substr(2));
    return 0;
}

std::string descriptor_name(Call& call) {
    const auto address = call.arg(0);
    if (!address) return {};
    std::string name;
    // A longer spelling cannot be a standard property or transform.
    for (unsigned i=0; i<8; ++i) {
        const auto ch = call.memory.read<char>(address+i);
        if (!ch) return name;
        name += ch;
    }
    return {};
}

} // namespace

bool ctype_export(std::string_view name) {
    return class_mask(name) || known_other(name);
}

std::optional<Va> ctype(std::string_view name, Call& call, bool c_locale) {
    auto mask = class_mask(name);
    if (!mask && !known_other(name)) return std::nullopt;
    if (name == "wctype") return property(descriptor_name(call));
    if (name == "wctrans") {
        const auto key = descriptor_name(call);
        return key == "toupper" ? upper : key == "tolower" ? lower : 0;
    }
    const auto value = static_cast<std::uint32_t>(call.arg(0));
    // These two do not test their argument.
    if (name == "_tolower") return value + ('a'-'A');
    if (name == "_toupper") return value - ('a'-'A');
    const auto wide = static_cast<char16_t>(value);
    const bool is_wide = name.starts_with("isw") || name.starts_with("tow");
    const auto flags = is_wide ? Text::character_flags(wide) : value < 128 ? Text::character_flags(value) : 0;
    if (name == "_isctype" || name == "iswctype") mask = static_cast<Mask>(call.arg(1));
    if (mask) {
        // TAB is horizontal whitespace, but remains a control code and
        // does not become printable merely because C1_BLANK is also set.
        if (mask == print && (flags & control)) return 0;
        return flags & mask;
    }
    if (name == "iswctype" || name == "_isctype") return 0;
    if (name == "__isascii" || name == "isascii") return value < 128;
    if (name == "iswascii") return wide < 128;
    if (name == "__toascii") return value & 127;
    if (name == "__iscsym" || name == "__iscsymf")
        return value == '_' || (flags & (name == "__iscsym" ? alnum : alpha));
    if (name == "towctrans") {
        const auto descriptor = static_cast<Mask>(call.arg(1));
        if (descriptor != upper && descriptor != lower) return wide;
        return c_locale && wide >= 128 ? wide : Text::change_case(wide,descriptor == upper);
    }
    // Preserve EOF, WEOF and bytes outside the seven-bit C locale.
    // The C locale converts only the ASCII letters of wide text, too.
    if ((!is_wide || c_locale) && value >= 128) return value;
    return Text::change_case(wide,name.ends_with("upper"));
}

} // namespace transmute::win64::crt
