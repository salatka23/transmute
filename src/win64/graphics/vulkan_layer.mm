// A CAMetalLayer per VK_KHR_win32_surface. Guest windows are offscreen
// bitmaps with no host layer, so the layer stands alone: it is never added
// to a view or window, and nothing is shown on the desktop. Presented
// frames reach the guest window through a copy (see vulkan.cpp).
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64::vulkan_metal {

void* create_layer(unsigned width, unsigned height) {
    @autoreleasepool {
        CAMetalLayer* layer = [TM_CLASS(QuartzCore, CAMetalLayer) layer];
        if (!layer) return nullptr;
        layer.device = TM_SYMBOL(Metal, MTLCreateSystemDefaultDevice)();
        layer.contentsScale = 1.0;
        layer.bounds = CGRectMake(0, 0, width, height);
        layer.drawableSize = CGSizeMake(width, height);
        layer.opaque = YES;
        return (__bridge_retained void*)layer;
    }
}

void resize_layer(void* object, unsigned width, unsigned height) {
    if (!object) return;
    @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)object;
        [TM_CLASS(QuartzCore, CATransaction) begin];
        [TM_CLASS(QuartzCore, CATransaction) setDisableActions:YES];
        layer.bounds = CGRectMake(0, 0, width, height);
        layer.drawableSize = CGSizeMake(width, height);
        [TM_CLASS(QuartzCore, CATransaction) commit];
    }
}

void release_layer(void* object) {
    if (!object) return;
    @autoreleasepool {
        CAMetalLayer* layer = (__bridge_transfer CAMetalLayer*)object;
        (void)layer;
    }
}

} // namespace transmute::win64::vulkan_metal
