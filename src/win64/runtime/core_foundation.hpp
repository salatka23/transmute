#pragma once

#include "win64/runtime/darwin_framework.hpp"

#include <CoreFoundation/CoreFoundation.h>

namespace transmute::win64 {

#define kCFAbsoluteTimeIntervalSince1970 TM_SYMBOL(CoreFoundation, kCFAbsoluteTimeIntervalSince1970)
#define kCFAllocatorDefault TM_SYMBOL(CoreFoundation, kCFAllocatorDefault)
#define kCFAllocatorNull TM_SYMBOL(CoreFoundation, kCFAllocatorNull)
#define kCFBooleanFalse TM_SYMBOL(CoreFoundation, kCFBooleanFalse)
#define kCFBooleanTrue TM_SYMBOL(CoreFoundation, kCFBooleanTrue)
#define kCFDateFormatterAMSymbol TM_SYMBOL(CoreFoundation, kCFDateFormatterAMSymbol)
#define kCFDateFormatterMonthSymbols TM_SYMBOL(CoreFoundation, kCFDateFormatterMonthSymbols)
#define kCFDateFormatterPMSymbol TM_SYMBOL(CoreFoundation, kCFDateFormatterPMSymbol)
#define kCFDateFormatterShortMonthSymbols TM_SYMBOL(CoreFoundation, kCFDateFormatterShortMonthSymbols)
#define kCFDateFormatterShortStandaloneMonthSymbols TM_SYMBOL(CoreFoundation, kCFDateFormatterShortStandaloneMonthSymbols)
#define kCFDateFormatterShortWeekdaySymbols TM_SYMBOL(CoreFoundation, kCFDateFormatterShortWeekdaySymbols)
#define kCFDateFormatterStandaloneMonthSymbols TM_SYMBOL(CoreFoundation, kCFDateFormatterStandaloneMonthSymbols)
#define kCFDateFormatterVeryShortWeekdaySymbols TM_SYMBOL(CoreFoundation, kCFDateFormatterVeryShortWeekdaySymbols)
#define kCFDateFormatterWeekdaySymbols TM_SYMBOL(CoreFoundation, kCFDateFormatterWeekdaySymbols)
#define kCFGregorianCalendar TM_SYMBOL(CoreFoundation, kCFGregorianCalendar)
#define kCFLocaleCountryCode TM_SYMBOL(CoreFoundation, kCFLocaleCountryCode)
#define kCFLocaleCurrencyCode TM_SYMBOL(CoreFoundation, kCFLocaleCurrencyCode)
#define kCFLocaleLanguageCode TM_SYMBOL(CoreFoundation, kCFLocaleLanguageCode)
#define kCFLocaleScriptCode TM_SYMBOL(CoreFoundation, kCFLocaleScriptCode)
#define kCFLocaleUsesMetricSystem TM_SYMBOL(CoreFoundation, kCFLocaleUsesMetricSystem)
#define kCFNumberFormatterCurrencyCode TM_SYMBOL(CoreFoundation, kCFNumberFormatterCurrencyCode)
#define kCFNumberFormatterCurrencyDecimalSeparator TM_SYMBOL(CoreFoundation, kCFNumberFormatterCurrencyDecimalSeparator)
#define kCFNumberFormatterCurrencyGroupingSeparator TM_SYMBOL(CoreFoundation, kCFNumberFormatterCurrencyGroupingSeparator)
#define kCFNumberFormatterCurrencySymbol TM_SYMBOL(CoreFoundation, kCFNumberFormatterCurrencySymbol)
#define kCFNumberFormatterDecimalSeparator TM_SYMBOL(CoreFoundation, kCFNumberFormatterDecimalSeparator)
#define kCFNumberFormatterGroupingSeparator TM_SYMBOL(CoreFoundation, kCFNumberFormatterGroupingSeparator)
#define kCFNumberFormatterGroupingSize TM_SYMBOL(CoreFoundation, kCFNumberFormatterGroupingSize)
#define kCFNumberFormatterSecondaryGroupingSize TM_SYMBOL(CoreFoundation, kCFNumberFormatterSecondaryGroupingSize)
#define kCFStringTransformFullwidthHalfwidth TM_SYMBOL(CoreFoundation, kCFStringTransformFullwidthHalfwidth)
#define kCFStringTransformHiraganaKatakana TM_SYMBOL(CoreFoundation, kCFStringTransformHiraganaKatakana)
#define kCFStringTransformStripCombiningMarks TM_SYMBOL(CoreFoundation, kCFStringTransformStripCombiningMarks)
#define kCFTypeArrayCallBacks TM_SYMBOL(CoreFoundation, kCFTypeArrayCallBacks)
#define kCFTypeDictionaryKeyCallBacks TM_SYMBOL(CoreFoundation, kCFTypeDictionaryKeyCallBacks)
#define kCFTypeDictionaryValueCallBacks TM_SYMBOL(CoreFoundation, kCFTypeDictionaryValueCallBacks)
#define TM_BIND(name) TM_FUNCTION(CoreFoundation, name);
TM_BIND(CFAbsoluteTimeGetCurrent) TM_BIND(CFArrayCreate) TM_BIND(CFArrayGetCount) TM_BIND(CFArrayGetTypeID)
TM_BIND(CFArrayGetValueAtIndex) TM_BIND(CFAttributedStringCreate) TM_BIND(CFAttributedStringCreateMutable)
TM_BIND(CFAttributedStringCreateWithSubstring) TM_BIND(CFAttributedStringGetAttributes)
TM_BIND(CFAttributedStringReplaceAttributedString) TM_BIND(CFBooleanGetValue)
TM_BIND(CFCalendarCreateWithIdentifier) TM_BIND(CFCalendarGetFirstWeekday)
TM_BIND(CFCalendarGetMinimumDaysInFirstWeek) TM_BIND(CFCalendarSetLocale) TM_BIND(CFCharacterSetGetPredefined)
TM_BIND(CFCharacterSetIsCharacterMember) TM_BIND(CFCharacterSetIsLongCharacterMember) TM_BIND(CFDataCreate)
TM_BIND(CFDataCreateMutable) TM_BIND(CFDataCreateWithBytesNoCopy) TM_BIND(CFDataGetBytePtr)
TM_BIND(CFDataGetLength) TM_BIND(CFDateFormatterCopyProperty) TM_BIND(CFDateFormatterCreate)
TM_BIND(CFDateFormatterCreateDateFormatFromTemplate) TM_BIND(CFDateFormatterGetFormat)
TM_BIND(CFDictionaryCreate) TM_BIND(CFDictionaryCreateMutable) TM_BIND(CFDictionaryGetValue)
TM_BIND(CFDictionaryGetValueIfPresent) TM_BIND(CFDictionarySetValue) TM_BIND(CFEqual) TM_BIND(CFErrorGetCode)
TM_BIND(CFGetTypeID) TM_BIND(CFLocaleCopyDisplayNameForPropertyValue) TM_BIND(CFLocaleCreate)
TM_BIND(CFLocaleCreateLocaleIdentifierFromWindowsLocaleCode) TM_BIND(CFLocaleGetLanguageCharacterDirection)
TM_BIND(CFLocaleGetValue) TM_BIND(CFNumberCreate) TM_BIND(CFNumberFormatterCopyProperty)
TM_BIND(CFNumberFormatterCreate) TM_BIND(CFNumberFormatterGetDecimalInfoForCurrencyCode)
TM_BIND(CFNumberFormatterGetFormat) TM_BIND(CFNumberGetTypeID) TM_BIND(CFNumberGetValue) TM_BIND(CFRelease)
TM_BIND(CFRetain) TM_BIND(CFStringAppendCharacters) TM_BIND(CFStringCapitalize)
TM_BIND(CFStringConvertWindowsCodepageToEncoding) TM_BIND(CFStringCreateMutable) TM_BIND(CFStringCreateWithBytes)
TM_BIND(CFStringCreateWithCString) TM_BIND(CFStringCreateWithCharacters) TM_BIND(CFStringFindWithOptionsAndLocale)
TM_BIND(CFStringFold) TM_BIND(CFStringGetBytes) TM_BIND(CFStringGetCString) TM_BIND(CFStringGetCharacterAtIndex)
TM_BIND(CFStringGetCharacters) TM_BIND(CFStringGetLength) TM_BIND(CFStringGetTypeID)
TM_BIND(CFStringIsEncodingAvailable) TM_BIND(CFStringLowercase) TM_BIND(CFStringNormalize)
TM_BIND(CFStringTransform) TM_BIND(CFStringUppercase) TM_BIND(CFTimeZoneCopySystem)
TM_BIND(CFTimeZoneCreateWithName) TM_BIND(CFTimeZoneGetDaylightSavingTimeOffset) TM_BIND(CFTimeZoneGetName)
TM_BIND(CFTimeZoneGetNextDaylightSavingTimeTransition) TM_BIND(CFTimeZoneGetSecondsFromGMT)
#undef TM_BIND

// The compiler lays out CFSTR() as an object whose class pointer dyld binds
// at launch. Create the string on first use instead, and never release it.
template<darwin::Name Text> CFStringRef constant_string() {
    static const CFStringRef value = CFStringCreateWithCString(nullptr, Text.text, kCFStringEncodingUTF8);
    return value;
}
#undef CFSTR
#define CFSTR(text) (::transmute::win64::constant_string<text>())

} // namespace transmute::win64
