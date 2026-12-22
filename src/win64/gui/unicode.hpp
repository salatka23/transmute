#pragma once

// Character properties from the ICU library macOS ships (libicucore). The
// SDK has no headers for it, so the few entry points used are declared
// here from ICU's public API reference.

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace transmute::win64::unicode {

enum Category { // UCharCategory
    unassigned = 0, upper, lower, title, modifier_letter, other_letter, nonspacing_mark, enclosing_mark, spacing_mark,
    decimal, letter_number, other_number, space_separator, line_separator, paragraph_separator, control, format,
    private_use, surrogate, dash, open, close, connector, other_punctuation, math, currency, modifier_symbol,
    other_symbol, initial_quote, final_quote
};

Category category(char32_t ch);
int bidi_class(char32_t ch);
int script(char32_t ch);                  // UScriptCode
bool inherits_script(int script);         // Zyyy or Zinh
bool script_extension(char32_t ch, int script);
std::string script_name(int script);      // four letters
int script_code(std::string_view four);   // -1 when unknown
char32_t mirror(char32_t ch);             // the other of a bracket pair
char32_t mirrored(char32_t ch);           // as drawn in right-to-left text
bool white_space(char32_t ch);
bool wide(char32_t ch);                   // East Asian wide or fullwidth
enum Joining { joins_none, joins_causing, joins_dual, joins_left, joins_right, joins_transparent };
int joining(char32_t ch);
bool upright(char32_t ch);                // in vertical text
bool language(std::string_view tag);      // a locale name with a known language
inline bool mark(char32_t ch) {
    const auto c = category(ch);
    return c == nonspacing_mark || c == enclosing_mark || c == spacing_mark;
}

inline bool high(char16_t c) { return (c & 0xfc00) == 0xd800; }
inline bool low(char16_t c) { return (c & 0xfc00) == 0xdc00; }
// The code point at `at` and the number of units it has.
inline std::pair<char32_t, unsigned> decode(std::u16string_view text, std::size_t at) {
    if (high(text[at]) && at + 1 < text.size() && low(text[at + 1]))
        return {0x10000 + ((char32_t(text[at]) & 0x3ff) << 10) + (text[at + 1] & 0x3ff), 2};
    return {text[at], 1};
}

struct Levels { std::uint8_t base{}; std::vector<std::uint8_t> resolved, explicit_; };
// Embedding levels of one paragraph; `base` 0 or 1.
Levels bidi(std::u16string_view text, unsigned base);

// For each boundary 0..size: 0 none, 1 a line may break, 2 it must.
std::vector<std::uint8_t> line_breaks(std::u16string_view text, const char* locale);
// True at the start of each user-perceived character.
std::vector<bool> graphemes(std::u16string_view text);

} // namespace transmute::win64::unicode
