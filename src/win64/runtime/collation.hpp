#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace transmute::win64 {

// The linguistic order behind CompareString, lstrcmp and LCMAP_SORTKEY.
namespace collation {

enum Flags : std::uint32_t {
    ignore_case = 1, ignore_accents = 2, ignore_symbols = 4, digits_as_numbers = 8,
    linguistic_ignore_case = 0x10, linguistic_ignore_accents = 0x20, string_sort = 0x1000,
    ignore_kana_type = 0x10000, ignore_width = 0x20000, linguistic_casing = 0x08000000,
    all_flags = 0x0803103f
};

// Whether NORM_IGNORESYMBOLS leaves the character out.
bool symbol(char16_t ch);

// Comparing two keys byte by byte gives the order of their texts. The levels
// are weights, diacritics, case and presentation, and the places of hyphens
// and apostrophes; 1 separates and 0 ends them. `locale` is a Windows name.
std::string key(std::u16string_view text, std::uint32_t flags, std::string_view locale);

// Below, at or above zero, as the keys compare.
int compare(std::u16string_view a, std::u16string_view b, std::uint32_t flags, std::string_view locale);

} // namespace collation
} // namespace transmute::win64
