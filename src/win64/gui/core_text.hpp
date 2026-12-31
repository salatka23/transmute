#pragma once

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64 {

#define kCTFontAttributeName TM_SYMBOL(CoreText, kCTFontAttributeName)
#define kCTFontFamilyNameAttribute TM_SYMBOL(CoreText, kCTFontFamilyNameAttribute)
#define kCTFontFamilyNameKey TM_SYMBOL(CoreText, kCTFontFamilyNameKey)
#define kCTFontFeatureSettingsAttribute TM_SYMBOL(CoreText, kCTFontFeatureSettingsAttribute)
#define kCTFontFullNameKey TM_SYMBOL(CoreText, kCTFontFullNameKey)
#define kCTFontLanguagesAttribute TM_SYMBOL(CoreText, kCTFontLanguagesAttribute)
#define kCTFontOpenTypeFeatureTag TM_SYMBOL(CoreText, kCTFontOpenTypeFeatureTag)
#define kCTFontOpenTypeFeatureValue TM_SYMBOL(CoreText, kCTFontOpenTypeFeatureValue)
#define kCTFontStyleNameKey TM_SYMBOL(CoreText, kCTFontStyleNameKey)
#define kCTFontVariationAttribute TM_SYMBOL(CoreText, kCTFontVariationAttribute)
#define kCTForegroundColorFromContextAttributeName TM_SYMBOL(CoreText, kCTForegroundColorFromContextAttributeName)
#define kCTKernAttributeName TM_SYMBOL(CoreText, kCTKernAttributeName)
#define kCTLanguageAttributeName TM_SYMBOL(CoreText, kCTLanguageAttributeName)
#define kCTLigatureAttributeName TM_SYMBOL(CoreText, kCTLigatureAttributeName)
#define kCTParagraphStyleAttributeName TM_SYMBOL(CoreText, kCTParagraphStyleAttributeName)
#define kCTStrokeWidthAttributeName TM_SYMBOL(CoreText, kCTStrokeWidthAttributeName)
#define kCTWritingDirectionAttributeName TM_SYMBOL(CoreText, kCTWritingDirectionAttributeName)
#define TM_BIND(name) TM_FUNCTION(CoreText, name);
TM_BIND(CTFontCopyFamilyName) TM_BIND(CTFontCopyFontDescriptor) TM_BIND(CTFontCopyName)
TM_BIND(CTFontCopyPostScriptName) TM_BIND(CTFontCopyTable) TM_BIND(CTFontCopyVariation)
TM_BIND(CTFontCreateCopyWithAttributes) TM_BIND(CTFontCreateCopyWithSymbolicTraits)
TM_BIND(CTFontCreateForString) TM_BIND(CTFontCreatePathForGlyph) TM_BIND(CTFontCreateUIFontForLanguage)
TM_BIND(CTFontCreateWithFontDescriptor) TM_BIND(CTFontCreateWithName)
TM_BIND(CTFontDescriptorCreateCopyWithAttributes) TM_BIND(CTFontDescriptorCreateMatchingFontDescriptors)
TM_BIND(CTFontDescriptorCreateWithAttributes) TM_BIND(CTFontDrawGlyphs) TM_BIND(CTFontGetAdvancesForGlyphs)
TM_BIND(CTFontGetAscent) TM_BIND(CTFontGetBoundingBox) TM_BIND(CTFontGetBoundingRectsForGlyphs)
TM_BIND(CTFontGetCapHeight) TM_BIND(CTFontGetDescent) TM_BIND(CTFontGetGlyphCount)
TM_BIND(CTFontGetGlyphsForCharacters) TM_BIND(CTFontGetLeading) TM_BIND(CTFontGetSize)
TM_BIND(CTFontGetSlantAngle) TM_BIND(CTFontGetSymbolicTraits) TM_BIND(CTFontGetUnderlinePosition)
TM_BIND(CTFontGetUnderlineThickness) TM_BIND(CTFontGetUnitsPerEm) TM_BIND(CTFontGetXHeight)
TM_BIND(CTFontManagerCopyAvailableFontFamilyNames) TM_BIND(CTFontManagerCreateFontDescriptorsFromData)
TM_BIND(CTLineCreateTruncatedLine) TM_BIND(CTLineCreateWithAttributedString) TM_BIND(CTLineDraw)
TM_BIND(CTLineGetGlyphRuns) TM_BIND(CTLineGetOffsetForStringIndex) TM_BIND(CTLineGetTrailingWhitespaceWidth)
TM_BIND(CTLineGetTypographicBounds) TM_BIND(CTParagraphStyleCreate) TM_BIND(CTRunGetAdvances)
TM_BIND(CTRunGetAttributes) TM_BIND(CTRunGetGlyphCount) TM_BIND(CTRunGetGlyphs) TM_BIND(CTRunGetPositions)
TM_BIND(CTRunGetStringIndices) TM_BIND(CTTextTabCreate) TM_BIND(CTTypesetterCreateLine)
TM_BIND(CTTypesetterCreateWithAttributedString) TM_BIND(CTTypesetterSuggestClusterBreak)
TM_BIND(CTTypesetterSuggestLineBreak)
#undef TM_BIND

} // namespace transmute::win64
