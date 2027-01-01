#include "win64/runtime/crt_ctype.hpp"
#include "win64/runtime/text.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <cstring>

namespace transmute::win64::crt {
namespace {

// Windows ctype masks follow the C1 classification bits. Alpha includes
// uncased letters and the two case bits. The C byte locale is ASCII, so
// bytes from an incomplete multibyte character are never classified alone.
using Mask = std::uint16_t;
constexpr Mask upper = 1, lower = 2, digit = 4, space = 8, punct = 16, control = 32;
constexpr Mask blank = 64, hex = 128, alpha = 256 | upper | lower;
constexpr Mask alnum = alpha | digit, graph = alnum | punct, print = graph | blank;

// Exact compile-time mirror of Text::character_flags(ch) for 0 <= ch < 128.
constexpr auto ascii_flags = [] {
    std::array<Mask, 128> table{};
    for (unsigned ch = 0; ch < 128; ++ch) {
        Mask f = 0;
        if (ch >= 'A' && ch <= 'Z') f |= 0x100u | upper;
        else if (ch >= 'a' && ch <= 'z') f |= 0x100u | lower;
        else if (ch >= '0' && ch <= '9') f |= digit;
        else if (ch == ' ') f |= space | blank;
        else if (ch >= 9 && ch <= 13) f |= space | control | (ch == '\t' ? blank : Mask{0});
        else if (ch < 32 || ch == 127) f |= control;
        else f |= punct;
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f'))
            f |= hex;
        table[ch] = f;
    }
    return table;
}();

inline Mask property(std::string_view name) {
    if (name.size() == 5) {
        switch (name[0]) {
        case 'a':
            if (name == "alnum") return alnum;
            if (name == "alpha") return alpha;
            return 0;
        case 'b': return name == "blank" ? blank : Mask{0};
        case 'c': return name == "cntrl" ? control : Mask{0};
        case 'd': return name == "digit" ? digit : Mask{0};
        case 'g': return name == "graph" ? graph : Mask{0};
        case 'l': return name == "lower" ? lower : Mask{0};
        case 'p':
            if (name == "print") return print;
            if (name == "punct") return punct;
            return 0;
        case 's': return name == "space" ? space : Mask{0};
        case 'u': return name == "upper" ? upper : Mask{0};
        default: return 0;
        }
    }
    return name == "xdigit" ? hex : Mask{0};
}

Va descriptor_dispatch(Call& call, bool is_wctype) {
    const auto address = call.arg(0);
    if (!address) return 0;
    std::array<char, 8> buf;
    std::string_view key;
    // A longer spelling cannot be a standard property or transform.
    const auto max_n = std::min<Va>(buf.size(), page_size - address % page_size);
    if (const auto* p = direct_span(call.memory, address, max_n, fast_read)) {
        Va i = 0;
        for (; i < max_n; ++i) {
            const auto ch = std::to_integer<char>(p[i]);
            if (!ch) { key = {buf.data(), static_cast<std::size_t>(i)}; break; }
            buf[static_cast<std::size_t>(i)] = ch;
        }
        if (i == max_n) {
            for (; i < buf.size(); ++i) {
                const auto ch = call.memory.read<char>(address + i);
                if (!ch) { key = {buf.data(), static_cast<std::size_t>(i)}; break; }
                buf[static_cast<std::size_t>(i)] = ch;
            }
        }
    } else {
        for (std::size_t i = 0; i < buf.size(); ++i) {
            const auto ch = call.memory.read<char>(address + i);
            if (!ch) { key = {buf.data(), i}; break; }
            buf[i] = ch;
        }
    }
    if (is_wctype) return property(key);
    return key == "toupper" ? upper : key == "tolower" ? lower : 0;
}

inline Va fold_ascii(std::uint32_t value, bool to_upper) {
    if (to_upper) return (value >= 'a' && value <= 'z') ? value - ('a' - 'A') : value;
    return (value >= 'A' && value <= 'Z') ? value + ('a' - 'A') : value;
}

} // namespace

bool ctype_export(std::string_view name) {
    if (name.size() < 6 || name.size() > 9) return false;
    switch (name[0]) {
    case 'i':
        if (name[1] != 's') return false;
        if (name[2] == 'w')
            return property(name.substr(3)) != 0 || name == "iswctype" || name == "iswascii";
        return property(name.substr(2)) != 0 || name == "isascii";
    case 't':
        return name == "tolower" || name == "toupper" || name == "towlower" ||
               name == "towupper" || name == "towctrans";
    case '_':
        return name == "_tolower" || name == "_toupper" || name == "_isctype" ||
               name == "__isascii" || name == "__toascii" || name == "__iscsym" || name == "__iscsymf";
    case 'w':
        return name == "wctype" || name == "wctrans";
    default:
        return false;
    }
}

std::optional<Va> ctype(std::string_view name, Call& call, bool c_locale) {
    if (name.size() < 6 || name.size() > 9) return std::nullopt;
    switch (name[0]) {
    case 'i': {
        if (name[1] != 's') return std::nullopt;
        const bool is_wide = name[2] == 'w';
        if (const auto mask = property(name.substr(is_wide ? 3 : 2))) {
            const auto raw = static_cast<std::uint32_t>(call.arg(0));
            const auto value = is_wide ? static_cast<std::uint32_t>(static_cast<char16_t>(raw)) : raw;
            const auto flags = value < 128
                ? ascii_flags[value]
                : (is_wide ? Text::character_flags(static_cast<char16_t>(value)) : Mask{0});
            // TAB is horizontal whitespace, but remains a control code and
            // does not become printable merely because C1_BLANK is also set.
            if (mask == print && (flags & control)) return 0;
            return flags & mask;
        }
        if (name == "iswctype") {
            const auto mask = static_cast<Mask>(call.arg(1));
            if (!mask) return 0;
            const auto wide = static_cast<char16_t>(call.arg(0));
            const auto flags = wide < 128 ? ascii_flags[wide] : Text::character_flags(wide);
            if (mask == print && (flags & control)) return 0;
            return flags & mask;
        }
        if (name == "iswascii") return static_cast<char16_t>(call.arg(0)) < 128;
        if (name == "isascii") return static_cast<std::uint32_t>(call.arg(0)) < 128;
        return std::nullopt;
    }
    case 't': {
        const auto value = static_cast<std::uint32_t>(call.arg(0));
        if (name == "tolower") return value < 128 ? fold_ascii(value, false) : value;
        if (name == "toupper") return value < 128 ? fold_ascii(value, true) : value;
        if (name == "towlower") {
            if (value < 128) return fold_ascii(value, false);
            return c_locale ? value : Text::change_case(static_cast<char16_t>(value), false);
        }
        if (name == "towupper") {
            if (value < 128) return fold_ascii(value, true);
            return c_locale ? value : Text::change_case(static_cast<char16_t>(value), true);
        }
        if (name == "towctrans") {
            const auto wide = static_cast<char16_t>(value);
            const auto descriptor = static_cast<Mask>(call.arg(1));
            if (descriptor != upper && descriptor != lower) return wide;
            if (wide < 128) return fold_ascii(wide, descriptor == upper);
            return c_locale ? wide : Text::change_case(wide, descriptor == upper);
        }
        return std::nullopt;
    }
    case '_': {
        const auto value = static_cast<std::uint32_t>(call.arg(0));
        if (name == "_tolower") return value + ('a' - 'A');
        if (name == "_toupper") return value - ('a' - 'A');
        if (name == "_isctype") {
            const auto mask = static_cast<Mask>(call.arg(1));
            if (!mask) return 0;
            const auto flags = value < 128 ? ascii_flags[value] : Mask{0};
            if (mask == print && (flags & control)) return 0;
            return flags & mask;
        }
        if (name == "__isascii") return value < 128;
        if (name == "__toascii") return value & 127;
        if (name == "__iscsym" || name == "__iscsymf") {
            const auto flags = value < 128 ? ascii_flags[value] : Mask{0};
            return value == '_' || (flags & (name.size() == 8 ? alnum : alpha));
        }
        return std::nullopt;
    }
    case 'w':
        if (name == "wctype") return descriptor_dispatch(call, true);
        if (name == "wctrans") return descriptor_dispatch(call, false);
        return std::nullopt;
    default:
        return std::nullopt;
    }
}

} // namespace transmute::win64::crt
