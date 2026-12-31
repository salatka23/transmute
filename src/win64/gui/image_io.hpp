#pragma once

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64 {

#define kCGImageDestinationLossyCompressionQuality TM_SYMBOL(ImageIO, kCGImageDestinationLossyCompressionQuality)
#define kCGImagePropertyDPIHeight TM_SYMBOL(ImageIO, kCGImagePropertyDPIHeight)
#define kCGImagePropertyDPIWidth TM_SYMBOL(ImageIO, kCGImagePropertyDPIWidth)
#define TM_BIND(name) TM_FUNCTION(ImageIO, name);
TM_BIND(CGImageDestinationAddImage) TM_BIND(CGImageDestinationCreateWithData)
TM_BIND(CGImageDestinationCreateWithDataConsumer) TM_BIND(CGImageDestinationFinalize)
TM_BIND(CGImageSourceCreateImageAtIndex) TM_BIND(CGImageSourceCreateWithData) TM_BIND(CGImageSourceGetCount)
TM_BIND(CGImageSourceGetStatus) TM_BIND(CGImageSourceGetType)
#undef TM_BIND

} // namespace transmute::win64
