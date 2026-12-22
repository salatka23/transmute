#pragma once

#include <string_view>

namespace transmute::win64 {

// The formats a user may choose: the LCTYPE, the name of its value in the
// registry and what an English (US) user starts with.
struct UserFormat {
    unsigned type;
    std::u16string_view name, value;
};
constexpr std::u16string_view user_formats_key = u"Control Panel\\International";
constexpr UserFormat user_formats[]{
    {0x0c,u"sList",u","}, {0x0d,u"iMeasure",u"1"}, {0x0e,u"sDecimal",u"."}, {0x0f,u"sThousand",u","},
    {0x10,u"sGrouping",u"3;0"}, {0x11,u"iDigits",u"2"}, {0x12,u"iLZero",u"1"}, {0x13,u"sNativeDigits",u"0123456789"},
    {0x14,u"sCurrency",u"$"}, {0x15,u"sIntlSymbol",u"USD"}, {0x16,u"sMonDecimalSep",u"."},
    {0x17,u"sMonThousandSep",u","}, {0x18,u"sMonGrouping",u"3;0"}, {0x19,u"iCurrDigits",u"2"},
    {0x1b,u"iCurrency",u"0"}, {0x1c,u"iNegCurr",u"0"}, {0x1d,u"sDate",u"/"}, {0x1e,u"sTime",u":"},
    {0x1f,u"sShortDate",u"M/d/yyyy"}, {0x20,u"sLongDate",u"dddd, MMMM d, yyyy"}, {0x23,u"iTime",u"0"},
    {0x28,u"s1159",u"AM"}, {0x29,u"s2359",u"PM"}, {0x50,u"sPositiveSign",u""}, {0x51,u"sNegativeSign",u"-"},
    {0x79,u"sShortTime",u"h:mm tt"}, {0x1003,u"sTimeFormat",u"h:mm:ss tt"}, {0x1006,u"sYearMonth",u"MMMM yyyy"},
    {0x1009,u"iCalendarType",u"1"}, {0x100a,u"iPaperSize",u"1"}, {0x100c,u"iFirstDayOfWeek",u"6"},
    {0x100d,u"iFirstWeekOfYear",u"0"}, {0x1010,u"iNegNumber",u"1"}, {0x1014,u"NumShape",u"1"},
};

} // namespace transmute::win64
