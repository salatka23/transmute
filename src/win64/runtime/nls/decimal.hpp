#pragma once

#include <algorithm>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64::nls {

struct DecimalFormat {
    unsigned digits, leading_zero, grouping, negative_order, positive_order;
    std::u16string decimal, thousands, symbol;
};

// LOCALE_S[MON]GROUPING and NUMBERFMT use opposite conventions for a
// trailing zero. For example, "3;2;0" becomes 32 and "3;2" becomes 320.
inline unsigned grouping_from_locale(std::u16string_view widths) {
    unsigned value = 0;
    for (auto ch : widths) if (ch != u';') value = value * 10 + (ch - u'0');
    return value % 10 ? value * 10 : value / 10;
}

inline std::u16string group_integer(std::u16string_view integer, const DecimalFormat& format) {
    if (!format.grouping || format.thousands.empty()) return std::u16string(integer);

    // NUMBERFMT encodes widths as decimal digits, starting at the units end.
    // 32 repeats groups of two after the first three. A final zero stops
    // grouping. Only split the ASCII digits, never the UTF-16 separator.
    const auto widths = std::to_string(format.grouping);
    auto width = [&](std::size_t index) {
        return static_cast<unsigned>(widths[std::min(index, widths.size() - 1)] - '0');
    };
    std::size_t groups = 0, first = integer.size();
    while (const auto n = width(groups)) {
        if (first <= n) break;
        first -= n;
        ++groups;
    }
    std::u16string result;
    result.reserve(integer.size() + groups * format.thousands.size());
    result += integer.substr(0, first);
    integer.remove_prefix(first);
    while (groups) {
        const auto n = width(--groups);
        result += format.thousands;
        result += integer.substr(0, n);
        integer.remove_prefix(n);
    }
    return result;
}

inline std::optional<std::u16string> format_decimal(std::u16string_view value,
                                                    const DecimalFormat& format, bool currency) {
    using View = std::u16string_view;
    // LOCALE_INEGNUMBER, LOCALE_ICURRENCY and LOCALE_INEGCURR, in mode order.
    constexpr View negative_number[]{u"(#)", u"-#", u"- #", u"#-", u"# -"};
    constexpr View positive_money[]{u"$#", u"#$", u"$ #", u"# $"};
    constexpr View negative_money[]{
        u"($#)", u"-$#", u"$-#", u"$#-", u"(#$)", u"-#$", u"#-$", u"#$-",
        u"-# $", u"-$ #", u"# $-", u"$ #-", u"$ -#", u"#- $", u"($ #)", u"(# $)"};
    if (format.digits > 9 || format.leading_zero > 1 ||
        format.negative_order >= (currency ? std::size(negative_money) : std::size(negative_number)) ||
        (currency && format.positive_order >= std::size(positive_money))) return std::nullopt;
    // LOCALE_SGROUPING holds up to five single-digit widths, separated by
    // semicolons. Zero may terminate a sequence, never separate two widths.
    if (format.grouping > 99999) return std::nullopt;
    for (auto rest = format.grouping / 10; rest; rest /= 10)
        if (rest % 10 == 0) return std::nullopt;

    const bool minus = value.starts_with(u'-');
    if (minus) value.remove_prefix(1);
    const auto dot = value.find(u'.');
    auto integer = value.substr(0, dot);
    const auto fraction = dot == View::npos ? View{} : value.substr(dot + 1);
    const auto digit = [](char16_t ch) { return ch >= u'0' && ch <= u'9'; };
    if ((integer.empty() && fraction.empty()) || !std::ranges::all_of(integer, digit) ||
        !std::ranges::all_of(fraction, digit)) return std::nullopt;

    // Round the ungrouped fixed-point coefficient. This keeps all significant
    // digits, including ties and carries that cross the decimal separator.
    while (integer.starts_with(u'0')) integer.remove_prefix(1);
    std::u16string coefficient(integer.empty() ? View{u"0"} : integer);
    coefficient += fraction.substr(0, format.digits);
    coefficient.resize(std::max<std::size_t>(integer.size(), 1) + format.digits, u'0');
    if (fraction.size() > format.digits && fraction[format.digits] >= u'5') {
        auto i = coefficient.size();
        while (i && coefficient[i-1] == u'9') coefficient[--i] = u'0';
        if (i) ++coefficient[i-1];
        else coefficient.insert(0, 1, u'1');
    }
    const bool negative = minus && coefficient.find_first_not_of(u'0') != View::npos;
    const auto split = coefficient.size() - format.digits;
    std::u16string number;
    if (format.leading_zero || !format.digits || coefficient.front() != u'0')
        number = group_integer(View(coefficient).substr(0, split), format);
    if (format.digits) {
        number += format.decimal;
        number += View(coefficient).substr(split);
    }
    if (!currency && !negative) return number;
    const auto pattern = !currency ? negative_number[format.negative_order] :
                         negative ? negative_money[format.negative_order] : positive_money[format.positive_order];
    std::u16string result;
    for (const auto token : pattern) {
        if (token == u'#') result += number;
        else if (token == u'$') result += format.symbol;
        else result += token;
    }
    return result;
}

} // namespace transmute::win64::nls
