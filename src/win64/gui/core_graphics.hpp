#pragma once

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64 {

#define CGAffineTransformIdentity TM_SYMBOL(CoreGraphics, CGAffineTransformIdentity)
#define CGPointZero TM_SYMBOL(CoreGraphics, CGPointZero)
#define CGRectNull TM_SYMBOL(CoreGraphics, CGRectNull)
#define CGRectZero TM_SYMBOL(CoreGraphics, CGRectZero)
#define kCGColorSpaceSRGB TM_SYMBOL(CoreGraphics, kCGColorSpaceSRGB)
#define TM_BIND(name) TM_FUNCTION(CoreGraphics, name);
TM_BIND(CGAffineTransformConcat) TM_BIND(CGAffineTransformEqualToTransform) TM_BIND(CGAffineTransformInvert)
TM_BIND(CGAffineTransformIsIdentity) TM_BIND(CGAffineTransformMakeRotation) TM_BIND(CGAffineTransformMakeScale)
TM_BIND(CGAffineTransformMakeTranslation) TM_BIND(CGBitmapContextCreate) TM_BIND(CGBitmapContextCreateImage)
TM_BIND(CGBitmapContextGetBytesPerRow) TM_BIND(CGBitmapContextGetData) TM_BIND(CGBitmapContextGetHeight)
TM_BIND(CGBitmapContextGetWidth) TM_BIND(CGColorSpaceCreateDeviceGray) TM_BIND(CGColorSpaceCreateDeviceRGB)
TM_BIND(CGColorSpaceCreateIndexed) TM_BIND(CGColorSpaceCreateWithName) TM_BIND(CGColorSpaceGetModel)
TM_BIND(CGColorSpaceRelease) TM_BIND(CGColorSpaceRetain) TM_BIND(CGContextAddPath) TM_BIND(CGContextAddRect)
TM_BIND(CGContextBeginPath) TM_BIND(CGContextClip) TM_BIND(CGContextClipToRect) TM_BIND(CGContextConcatCTM)
TM_BIND(CGContextDrawImage) TM_BIND(CGContextEOFillPath) TM_BIND(CGContextFillPath) TM_BIND(CGContextFillRect)
TM_BIND(CGContextFlush) TM_BIND(CGContextRelease) TM_BIND(CGContextRestoreGState) TM_BIND(CGContextSaveGState)
TM_BIND(CGContextScaleCTM) TM_BIND(CGContextSetAllowsFontSubpixelPositioning) TM_BIND(CGContextSetBlendMode)
TM_BIND(CGContextSetGrayFillColor) TM_BIND(CGContextSetGrayStrokeColor)
TM_BIND(CGContextSetInterpolationQuality) TM_BIND(CGContextSetLineWidth) TM_BIND(CGContextSetRGBFillColor)
TM_BIND(CGContextSetShouldAntialias) TM_BIND(CGContextSetShouldSmoothFonts)
TM_BIND(CGContextSetShouldSubpixelPositionFonts) TM_BIND(CGContextSetShouldSubpixelQuantizeFonts)
TM_BIND(CGContextSetTextDrawingMode) TM_BIND(CGContextSetTextMatrix) TM_BIND(CGContextSetTextPosition)
TM_BIND(CGContextTranslateCTM) TM_BIND(CGDataConsumerCreate) TM_BIND(CGDataProviderCopyData)
TM_BIND(CGDataProviderCreateWithCFData) TM_BIND(CGDataProviderCreateWithData) TM_BIND(CGDataProviderRelease)
TM_BIND(CGImageCreate) TM_BIND(CGImageCreateCopyWithColorSpace) TM_BIND(CGImageGetAlphaInfo)
TM_BIND(CGImageGetBitmapInfo) TM_BIND(CGImageGetBitsPerComponent) TM_BIND(CGImageGetBitsPerPixel)
TM_BIND(CGImageGetBytesPerRow) TM_BIND(CGImageGetColorSpace) TM_BIND(CGImageGetDataProvider)
TM_BIND(CGImageGetDecode) TM_BIND(CGImageGetHeight) TM_BIND(CGImageGetWidth) TM_BIND(CGImageRelease)
TM_BIND(CGPathAddArc) TM_BIND(CGPathAddCurveToPoint) TM_BIND(CGPathAddLineToPoint) TM_BIND(CGPathAddLines)
TM_BIND(CGPathAddPath) TM_BIND(CGPathAddRect) TM_BIND(CGPathApply) TM_BIND(CGPathApplyWithBlock)
TM_BIND(CGPathCloseSubpath) TM_BIND(CGPathContainsPoint) TM_BIND(CGPathCreateCopyByDashingPath)
TM_BIND(CGPathCreateCopyByStrokingPath)
TM_BIND(CGPathCreateCopyByTransformingPath)
TM_BIND(CGPathCreateMutable) TM_BIND(CGPathCreateMutableCopy)
TM_BIND(CGPathCreateWithEllipseInRect) TM_BIND(CGPathCreateWithRect) TM_BIND(CGPathCreateWithRoundedRect)
TM_BIND(CGPathGetPathBoundingBox) TM_BIND(CGPathIsEmpty) TM_BIND(CGPathMoveToPoint) TM_BIND(CGPathRelease)
TM_BIND(CGPathRetain) TM_BIND(CGRectApplyAffineTransform) TM_BIND(CGRectGetMaxX) TM_BIND(CGRectGetMaxY)
TM_BIND(CGRectGetMinX) TM_BIND(CGRectGetMinY) TM_BIND(CGRectInset) TM_BIND(CGRectIntersection)
TM_BIND(CGRectIsEmpty) TM_BIND(CGRectIsNull) TM_BIND(CGRectOffset) TM_BIND(CGRectStandardize)
TM_BIND(CGRectUnion)
#undef TM_BIND

// Keep the SDK availability check at the guarded macOS 13 call sites.
#define CGPathCreateCopyByIntersectingPath TM_SYMBOL(CoreGraphics, CGPathCreateCopyByIntersectingPath)
#define CGPathCreateCopyByNormalizing TM_SYMBOL(CoreGraphics, CGPathCreateCopyByNormalizing)
#define CGPathCreateCopyBySubtractingPath TM_SYMBOL(CoreGraphics, CGPathCreateCopyBySubtractingPath)
#define CGPathCreateCopyBySymmetricDifferenceOfPath TM_SYMBOL(CoreGraphics, CGPathCreateCopyBySymmetricDifferenceOfPath)
#define CGPathCreateCopyByUnioningPath TM_SYMBOL(CoreGraphics, CGPathCreateCopyByUnioningPath)

} // namespace transmute::win64
