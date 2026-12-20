#include "win64/graphics/metal.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <chrono>
#include <stdexcept>

namespace transmute::win64::metal {

class Texture {
public:
    id<MTLTexture> object;
    bool render_target{};
};

struct Queue::Impl {
    id<MTLDevice> device;
    id<MTLCommandQueue> commands;
};

namespace {

std::uint64_t complete(id<MTLCommandBuffer> commands) {
    const auto start = std::chrono::steady_clock::now();
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) {
        const auto* message = commands.error.localizedDescription.UTF8String;
        throw std::runtime_error(message ? message : "Metal command buffer did not complete");
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
}

MTLRegion region(const Image& image, std::size_t length, std::size_t pitch) {
    if (!image || !image->object || pitch < image->object.width * 4 ||
        pitch % 4 || image->object.height > length / pitch)
        throw std::invalid_argument("invalid Metal texture buffer");
    return MTLRegionMake2D(0, 0, image->object.width, image->object.height);
}

} // namespace

Queue::Queue() : impl_(std::make_unique<Impl>()) {
    @autoreleasepool {
        impl_->device = MTLCreateSystemDefaultDevice();
        if (!impl_->device) throw std::runtime_error("macOS did not provide a Metal device");
        if (!impl_->device.hasUnifiedMemory) throw std::runtime_error("Metal device lacks unified memory");
        impl_->commands = [impl_->device newCommandQueue];
        if (!impl_->commands) throw std::runtime_error("Metal command queue unavailable");
    }
}
Queue::~Queue() = default;

std::string Queue::device_name() const {
    @autoreleasepool { return impl_->device.name.UTF8String; }
}

Image Queue::texture(unsigned width, unsigned height, Format format, bool render_target) {
    if (!width || !height || width > 16384 || height > 16384)
        throw std::invalid_argument("invalid Metal texture size");
    @autoreleasepool {
        auto encoding = format == Format::Rgba8 ? MTLPixelFormatRGBA8Unorm : MTLPixelFormatBGRA8Unorm;
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:encoding
                                                                     width:width height:height mipmapped:NO];
        // Shared storage supports host upload and readback after explicit
        // command completion. Rendering and copies still happen on the GPU.
        desc.storageMode = MTLStorageModeShared;
        desc.usage = render_target ? MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead
                                   : MTLTextureUsageShaderRead;
        auto image = std::make_shared<Texture>();
        image->object = [impl_->device newTextureWithDescriptor:desc];
        if (!image->object) throw std::bad_alloc();
        image->render_target = render_target;
        return image;
    }
}

std::uint64_t Queue::clear(const Image& image, const std::array<float, 4>& rgba) {
    if (!image || !image->render_target) throw std::invalid_argument("not a render target");
    @autoreleasepool {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto* color = pass.colorAttachments[0];
        color.texture = image->object;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionStore;
        color.clearColor = MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);
        auto commands = [impl_->commands commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) throw std::runtime_error("Metal render encoder unavailable");
        [encoder endEncoding];
        return complete(commands);
    }
}

std::uint64_t Queue::copy(const Image& dst, const Image& src) {
    if (!src || !dst || src == dst || src->object.width != dst->object.width ||
        src->object.height != dst->object.height || src->object.pixelFormat != dst->object.pixelFormat)
        throw std::invalid_argument("incompatible Metal texture copy");
    @autoreleasepool {
        auto commands = [impl_->commands commandBuffer];
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw std::runtime_error("Metal blit encoder unavailable");
        [blit copyFromTexture:src->object toTexture:dst->object];
        [blit endEncoding];
        return complete(commands);
    }
}

void Queue::read(const Image& image, std::span<std::byte> destination, std::size_t row_pitch) {
    const auto rect = region(image, destination.size(), row_pitch);
    @autoreleasepool {
        [image->object getBytes:destination.data() bytesPerRow:row_pitch fromRegion:rect mipmapLevel:0];
    }
}

void Queue::upload(const Image& image, std::span<const std::byte> source, std::size_t row_pitch) {
    const auto rect = region(image, source.size(), row_pitch);
    @autoreleasepool {
        [image->object replaceRegion:rect mipmapLevel:0 withBytes:source.data() bytesPerRow:row_pitch];
    }
}

} // namespace transmute::win64::metal
