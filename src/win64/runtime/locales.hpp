#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

// What is known of the languages other than the guest's own English (US):
// their identifiers, as MS-LCID lists them, and their names and formats,
// which come from the host's CLDR data.
namespace locales {

struct Field {
    std::u16string_view text;
    std::optional<std::uint32_t> number{};
};

// An identifier with its sort order removed, or 0 when no such locale exists.
std::uint32_t known(std::uint32_t id);
// By name without regard to case. A name with a sort order (de-DE_phoneb)
// gives an identifier that has one.
std::uint32_t find(std::u16string_view name);
// The nearest locale, leaving out parts from the end: en-US for en-XX.
std::uint32_t nearest(std::u16string_view name);
std::u16string_view name(std::uint32_t id);
// The locales with an order of their own, until the visitor returns false.
void each_sort(const std::function<bool(std::uint32_t)>& visit);
bool neutral(std::uint32_t id);              // a language without a country
std::uint32_t specific(std::uint32_t id);    // the language's default country
// Every locale, a language before its countries, until the visitor returns false.
void each(const std::function<bool(std::uint32_t)>& visit);

// The value of an LCTYPE. Texts stay valid for the life of the process.
std::optional<Field> field(std::uint32_t id, std::uint32_t type);

} // namespace locales
} // namespace transmute::win64
