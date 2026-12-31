#include "win64/gui/characters.hpp"

#include "win64/runtime/core_foundation.hpp"
#include <algorithm>
#include <string>

namespace transmute::win64::characters {
namespace {

using Word = std::uint32_t;
constexpr std::size_t limit = 1u << 24;

constexpr std::string_view names[]{
    "IsCharAlphaW", "IsCharAlphaA", "IsCharAlphaNumericW", "IsCharAlphaNumericA", "IsCharLowerW",
    "IsCharLowerA", "IsCharUpperW", "IsCharUpperA", "CharNextW", "CharPrevW", "CharNextExA",
    "CharLowerA", "CharUpperBuffA", "CharLowerBuffA", "CharToOemA", "CharToOemW",
    "CharToOemBuffA", "CharToOemBuffW", "OemToCharA", "OemToCharW", "OemToCharBuffA", "OemToCharBuffW",
};

bool member(CFCharacterSetPredefinedSet set, char32_t ch) {
    return CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(set), UTF32Char(ch));
}

// C1_ALPHA covers letters; marks and digits are not alphabetic.
bool alpha(char32_t ch) {
    return member(kCFCharacterSetLetter, ch) && !member(kCFCharacterSetNonBase, ch);
}

bool combining(char16_t ch) {
    return (ch >= 0x300 && ch <= 0x36f) || (ch >= 0x1ab0 && ch <= 0x1aff) || (ch >= 0x1dc0 && ch <= 0x1dff) ||
           (ch >= 0x20d0 && ch <= 0x20ff) || (ch >= 0xfe20 && ch <= 0xfe2f);
}

char32_t change_case(char32_t ch, bool upper) {
    UniChar units[2];
    CFIndex count = 1;
    if (ch >= 0x10000) {
        units[0] = UniChar(0xd800 + ((ch - 0x10000) >> 10));
        units[1] = UniChar(0xdc00 + ((ch - 0x10000) & 0x3ff));
        count = 2;
    } else units[0] = UniChar(ch);
    auto text = CFStringCreateMutable(nullptr, 0);
    CFStringAppendCharacters(text, units, count);
    if (upper) CFStringUppercase(text, nullptr);
    else CFStringLowercase(text, nullptr);
    char32_t result = ch;
    // Only one-to-one mappings apply; "ß" stays "ß" in place.
    if (CFStringGetLength(text) == count) {
        const auto first = CFStringGetCharacterAtIndex(text, 0);
        if (count == 1) result = first;
        else result = 0x10000 + ((char32_t(first) - 0xd800) << 10) + (CFStringGetCharacterAtIndex(text, 1) - 0xdc00);
    }
    CFRelease(text);
    return result;
}

// One UTF-8 sequence starting at `bytes`, or nothing when ill-formed.
std::optional<std::pair<char32_t, unsigned>> decode(std::string_view bytes) {
    const auto lead = static_cast<unsigned char>(bytes[0]);
    if (lead < 0x80) return std::pair{char32_t(lead), 1u};
    const unsigned n = lead < 0xc2 ? 0 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : lead < 0xf5 ? 4 : 0;
    if (!n || bytes.size() < n) return {};
    char32_t value = lead & (0x7f >> n);
    for (unsigned i = 1; i < n; ++i) {
        const auto b = static_cast<unsigned char>(bytes[i]);
        if ((b & 0xc0) != 0x80) return {};
        value = value << 6 | (b & 0x3f);
    }
    if ((n == 3 && (value < 0x800 || (value >= 0xd800 && value < 0xe000))) || (n == 4 && (value < 0x10000 || value > 0x10ffff)))
        return {};
    return std::pair{value, n};
}

std::string encode(char32_t ch) {
    std::string out;
    if (ch < 0x80) out += char(ch);
    else if (ch < 0x800) { out += char(0xc0 | ch >> 6); out += char(0x80 | (ch & 0x3f)); }
    else if (ch < 0x10000) {
        out += char(0xe0 | ch >> 12); out += char(0x80 | ((ch >> 6) & 0x3f)); out += char(0x80 | (ch & 0x3f));
    } else {
        out += char(0xf0 | ch >> 18); out += char(0x80 | ((ch >> 12) & 0x3f));
        out += char(0x80 | ((ch >> 6) & 0x3f)); out += char(0x80 | (ch & 0x3f));
    }
    return out;
}

// Case-map UTF-8 in place. A character whose mapping needs a different
// number of bytes is left unchanged, so the length never changes.
void map_case(std::string& text, bool upper) {
    for (std::size_t i = 0; i < text.size();) {
        auto sequence = decode(std::string_view(text).substr(i));
        if (!sequence) { ++i; continue; }
        auto replacement = encode(change_case(sequence->first, upper));
        if (replacement.size() == sequence->second) text.replace(i, replacement.size(), replacement);
        i += sequence->second;
    }
}

std::u16string widen(std::string_view bytes) {
    std::u16string out;
    for (std::size_t i = 0; i < bytes.size();) {
        auto sequence = decode(bytes.substr(i));
        if (!sequence) { out += u'\xfffd'; ++i; continue; }
        const auto ch = sequence->first;
        if (ch >= 0x10000) {
            out += char16_t(0xd800 + ((ch - 0x10000) >> 10));
            out += char16_t(0xdc00 + ((ch - 0x10000) & 0x3ff));
        } else out += char16_t(ch);
        i += sequence->second;
    }
    return out;
}

// UTF-16 to UTF-8, stopping before a character that would pass `capacity`.
std::string narrow(std::u16string_view text, std::size_t capacity = limit) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char32_t ch = text[i];
        if (ch >= 0xd800 && ch < 0xdc00 && i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] < 0xe000)
            ch = 0x10000 + ((ch - 0xd800) << 10) + (text[++i] - 0xdc00);
        else if (ch >= 0xd800 && ch < 0xe000) ch = '?';
        auto bytes = encode(ch);
        if (out.size() + bytes.size() > capacity) break;
        out += bytes;
    }
    return out;
}

Va classify(std::string_view name, Call& c) {
    char32_t ch = name.ends_with('W') ? char16_t(c.arg(0)) : static_cast<unsigned char>(c.arg(0));
    // A lone ANSI byte above 0x7f is part of a UTF-8 sequence, not a letter.
    if (name.ends_with('A') && ch >= 0x80) return 0;
    if (name.starts_with("IsCharAlphaNumeric")) return alpha(ch) || member(kCFCharacterSetDecimalDigit, ch);
    if (name.starts_with("IsCharAlpha")) return alpha(ch);
    if (name.starts_with("IsCharLower")) return member(kCFCharacterSetLowercaseLetter, ch);
    return member(kCFCharacterSetUppercaseLetter, ch);
}

} // namespace

bool supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    if (name.starts_with("IsChar")) return classify(name, c);
    if (name == "CharNextW") {
        // A character is a code point with its trailing combining marks.
        auto p = c.arg(0);
        auto unit = [&](Va at) { return c.memory.read<char16_t>(at); };
        const auto first = unit(p);
        if (!first) return p;
        p += 2;
        if (first >= 0xd800 && first < 0xdc00 && unit(p) >= 0xdc00 && unit(p) < 0xe000) p += 2;
        while (combining(unit(p))) p += 2;
        return p;
    }
    if (name == "CharPrevW") {
        const auto start = c.arg(0);
        auto p = c.arg(1);
        if (p <= start) return start;
        auto unit = [&](Va at) { return c.memory.read<char16_t>(at); };
        p -= 2;
        while (p > start && combining(unit(p))) p -= 2;
        if (p > start && unit(p) >= 0xdc00 && unit(p) < 0xe000 && unit(p - 2) >= 0xd800 && unit(p - 2) < 0xdc00) p -= 2;
        return p;
    }
    if (name == "CharNextExA") {
        // Arguments: code page, current position, flags (reserved).
        auto p = c.arg(1);
        if (!c.memory.read<char>(p)) return p;
        const Word page = Word(c.arg(0)) & 0xffff;
        if (page != 0 && page != 1 && page != 3 && page != 65001) return p + 1; // single-byte pages
        auto lead = c.memory.read<std::uint8_t>(p);
        unsigned n = lead < 0xc2 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : lead < 0xf5 ? 4 : 1;
        unsigned step = 1;
        while (step < n && (c.memory.read<std::uint8_t>(p + step) & 0xc0) == 0x80) ++step;
        return p + step;
    }
    if (name == "CharLowerA" || name == "CharUpperBuffA" || name == "CharLowerBuffA") {
        const bool upper = name.starts_with("CharUpper"), counted = name.ends_with("BuffA");
        const auto p = c.arg(0);
        if (!counted && p <= 0xffff) {
            // A single character in the low byte; the high word is zero.
            const auto ch = p & 0xff;
            return ch < 0x80 ? Va(change_case(char32_t(ch), upper)) : p;
        }
        if (!p) return 0;
        std::string text;
        if (counted) {
            text.resize(Word(c.arg(1)));
            c.memory.read(p, text.data(), text.size());
        } else text = c.narrow(p, limit);
        map_case(text, upper);
        c.memory.write(p, text.data(), text.size());
        return counted ? Va(text.size()) : p;
    }
    // ANSI and OEM share the UTF-8 code page.
    const auto src = c.arg(0), dst = c.arg(1);
    if (!src || !dst) { c.error(87); return 0; }
    if (name == "CharToOemA" || name == "OemToCharA") {
        auto text = c.narrow(src, limit);
        c.memory.write(dst, text.c_str(), text.size() + 1);
        return 1;
    }
    if (name == "CharToOemBuffA" || name == "OemToCharBuffA") {
        std::string bytes(Word(c.arg(2)), '\0');
        c.memory.read(src, bytes.data(), bytes.size());
        c.memory.write(dst, bytes.data(), bytes.size());
        return 1;
    }
    if (name == "CharToOemW") {
        auto text = narrow(c.wide(src, limit));
        c.memory.write(dst, text.c_str(), text.size() + 1);
        return 1;
    }
    if (name == "CharToOemBuffW") {
        // The destination holds as many bytes as there are source characters.
        std::u16string text(Word(c.arg(2)), u'\0');
        c.memory.read(src, text.data(), text.size() * 2);
        auto bytes = narrow(text, text.size());
        c.memory.write(dst, bytes.data(), bytes.size());
        return 1;
    }
    if (name == "OemToCharW") {
        auto text = widen(c.narrow(src, limit));
        c.memory.write(dst, text.c_str(), (text.size() + 1) * 2);
        return 1;
    }
    // OemToCharBuffW: at most one UTF-16 unit per source byte.
    std::string bytes(Word(c.arg(2)), '\0');
    c.memory.read(src, bytes.data(), bytes.size());
    auto text = widen(bytes);
    c.memory.write(dst, text.data(), std::min(text.size(), bytes.size()) * 2);
    return 1;
}

} // namespace transmute::win64::characters
