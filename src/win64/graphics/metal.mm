#include "win64/graphics/metal.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace transmute::win64::metal {

class Texture {
public:
    id<MTLTexture> object;
    bool render_target{};
};

class Function {
public:
    id<MTLFunction> object;
};

class Sampler {
public:
    id<MTLSamplerState> object;
};

class Buffer {
public:
    id<MTLBuffer> object;
};

struct Queue::Impl {
    id<MTLDevice> device;
    id<MTLCommandQueue> commands;
};

namespace {

MTLBlendFactor factor(Factor f, bool alpha) {
    switch (f) {
    case Factor::Zero: return MTLBlendFactorZero;
    case Factor::One: return MTLBlendFactorOne;
    case Factor::SourceColor: return MTLBlendFactorSourceColor;
    case Factor::InverseSourceColor: return MTLBlendFactorOneMinusSourceColor;
    case Factor::SourceAlpha: return MTLBlendFactorSourceAlpha;
    case Factor::InverseSourceAlpha: return MTLBlendFactorOneMinusSourceAlpha;
    case Factor::DestinationAlpha: return MTLBlendFactorDestinationAlpha;
    case Factor::InverseDestinationAlpha: return MTLBlendFactorOneMinusDestinationAlpha;
    case Factor::DestinationColor: return MTLBlendFactorDestinationColor;
    case Factor::InverseDestinationColor: return MTLBlendFactorOneMinusDestinationColor;
    case Factor::SaturatedSourceAlpha: return alpha ? MTLBlendFactorOne : MTLBlendFactorSourceAlphaSaturated;
    case Factor::Constant: return alpha ? MTLBlendFactorBlendAlpha : MTLBlendFactorBlendColor;
    case Factor::InverseConstant:
        return alpha ? MTLBlendFactorOneMinusBlendAlpha : MTLBlendFactorOneMinusBlendColor;
    }
    throw std::invalid_argument("invalid Metal blend factor");
}

MTLBlendOperation operation(Combine op) {
    switch (op) {
    case Combine::Add: return MTLBlendOperationAdd;
    case Combine::Subtract: return MTLBlendOperationSubtract;
    case Combine::ReverseSubtract: return MTLBlendOperationReverseSubtract;
    case Combine::Minimum: return MTLBlendOperationMin;
    case Combine::Maximum: return MTLBlendOperationMax;
    }
    throw std::invalid_argument("invalid Metal blend operation");
}

void apply(MTLRenderPipelineColorAttachmentDescriptor* target, const Blend& b) {
    MTLColorWriteMask mask = MTLColorWriteMaskNone;
    if (b.write_mask & 1) mask |= MTLColorWriteMaskRed;
    if (b.write_mask & 2) mask |= MTLColorWriteMaskGreen;
    if (b.write_mask & 4) mask |= MTLColorWriteMaskBlue;
    if (b.write_mask & 8) mask |= MTLColorWriteMaskAlpha;
    target.writeMask = mask;
    if (!b.enabled) return;
    target.blendingEnabled = YES;
    target.sourceRGBBlendFactor = factor(b.source, false);
    target.destinationRGBBlendFactor = factor(b.destination, false);
    target.rgbBlendOperation = operation(b.color_op);
    target.sourceAlphaBlendFactor = factor(b.source_alpha, true);
    target.destinationAlphaBlendFactor = factor(b.destination_alpha, true);
    target.alphaBlendOperation = operation(b.alpha_op);
}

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

Shader Queue::compile(std::string_view source, bool vertex) {
    @autoreleasepool {
        auto* text = [[NSString alloc] initWithBytes:source.data() length:source.size()
                                           encoding:NSUTF8StringEncoding];
        if (!text) throw std::invalid_argument("invalid generated MSL");
        NSError* error = nil;
        auto library = [impl_->device newLibraryWithSource:text options:nil error:&error];
        if (!library) {
            const auto* detail = error.localizedDescription.UTF8String;
            throw std::runtime_error(detail ? detail : "Metal shader compilation failed");
        }
        auto function = std::make_shared<Function>();
        function->object = [library newFunctionWithName:vertex ? @"tm_vertex" : @"tm_pixel"];
        if (!function->object) throw std::runtime_error("generated Metal function unavailable");
        return function;
    }
}

Vertices Queue::vertices(std::span<const std::byte> bytes) {
    if (bytes.empty()) throw std::invalid_argument("empty Metal vertex buffer");
    @autoreleasepool {
        auto buffer = std::make_shared<Buffer>();
        buffer->object = [impl_->device newBufferWithBytes:bytes.data() length:bytes.size()
                                                   options:MTLResourceStorageModeShared];
        if (!buffer->object) throw std::bad_alloc();
        return buffer;
    }
}

// Every command completes before returning to the guest. The process owns
// the only mappings and copies through guest memory, never Metal pointers.
void Queue::read_buffer(const Vertices& buffer, std::span<std::byte> bytes) {
    if (!buffer || bytes.size() != buffer->object.length)
        throw std::invalid_argument("invalid Metal buffer read size");
    std::memcpy(bytes.data(), buffer->object.contents, bytes.size());
}

void Queue::update_buffer(const Vertices& buffer, unsigned offset, std::span<const std::byte> bytes) {
    if (!buffer || offset > buffer->object.length || bytes.size() > buffer->object.length - offset)
        throw std::invalid_argument("invalid Metal buffer write range");
    std::memcpy(static_cast<std::byte*>(buffer->object.contents) + offset, bytes.data(), bytes.size());
}

Sampling Queue::sampler(bool min_linear, bool mag_linear, Address u, Address v, Address w) {
    auto mode = [](Address address) {
        switch (address) {
        case Address::Repeat: return MTLSamplerAddressModeRepeat;
        case Address::Mirror: return MTLSamplerAddressModeMirrorRepeat;
        case Address::Clamp: return MTLSamplerAddressModeClampToEdge;
        }
        throw std::invalid_argument("invalid texture address mode");
    };
    @autoreleasepool {
        auto* desc = [[MTLSamplerDescriptor alloc] init];
        desc.normalizedCoordinates = YES;
        desc.sAddressMode = mode(u);
        desc.tAddressMode = mode(v);
        desc.rAddressMode = mode(w);
        desc.minFilter = min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        desc.magFilter = mag_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        desc.mipFilter = MTLSamplerMipFilterNotMipmapped;
        auto result = std::make_shared<Sampler>();
        result->object = [impl_->device newSamplerStateWithDescriptor:desc];
        if (!result->object) throw std::bad_alloc();
        return result;
    }
}

std::uint64_t Queue::draw(const Image& image, const Shader& vertex, const Shader& pixel,
                          const Vertices& buffer, std::span<const Attribute> attributes,
                          const Viewport& viewport, unsigned stride, unsigned offset,
                          unsigned first, unsigned count, const DrawResources& resources) {
    if (!image || !image->render_target || !vertex || !pixel || !buffer || !count ||
        attributes.empty() || !stride || stride > 2048 || stride % 4 || offset % 4)
        throw std::invalid_argument("incomplete Metal draw");
    @autoreleasepool {
        auto* inputs = [MTLVertexDescriptor vertexDescriptor];
        inputs.layouts[0].stride = stride;
        inputs.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        inputs.layouts[0].stepRate = 1;
        std::uint64_t last_vertex = std::uint64_t{first} + count - 1;
        std::uint64_t index_offset{};
        if (const auto& indices = resources.indices) {
            const auto size = resources.index_size;
            index_offset = resources.index_offset + std::uint64_t{first} * size;
            if ((size != 2 && size != 4) || index_offset % size ||
                index_offset + std::uint64_t{count} * size > indices->object.length)
                throw std::invalid_argument("index fetch outside Metal buffer");
            // Submitted work is synchronous and the caller serializes buffer
            // writes. Validate every signed base-vertex sum before submission.
            const auto* values = static_cast<const std::byte*>(indices->object.contents) + index_offset;
            last_vertex = 0;
            for (std::uint64_t i = 0; i < count; ++i) {
                std::uint32_t value{};
                std::memcpy(&value, values + i*size, size);
                const auto vertex_id = std::int64_t{value} + resources.base_vertex;
                if (vertex_id < 0 || vertex_id > UINT32_MAX)
                    throw std::invalid_argument("indexed vertex out of range");
                last_vertex = std::max(last_vertex, std::uint64_t(vertex_id));
            }
        }
        const auto last = last_vertex * stride + offset;
        for (auto attr : attributes) {
            if (attr.index >= 8 || attr.offset > stride || stride - attr.offset < 16 ||
                last + attr.offset + 16 > buffer->object.length)
                throw std::invalid_argument("vertex fetch outside Metal buffer");
            auto* slot = inputs.attributes[attr.index];
            slot.format = MTLVertexFormatFloat4;
            slot.offset = attr.offset;
            slot.bufferIndex = 0;
        }
        auto* desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexDescriptor = inputs;
        desc.vertexFunction = vertex->object;
        desc.fragmentFunction = pixel->object;
        desc.colorAttachments[0].pixelFormat = image->object.pixelFormat;
        apply(desc.colorAttachments[0], resources.blend);
        NSError* error = nil;
        auto pipeline = [impl_->device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) {
            const auto* detail = error.localizedDescription.UTF8String;
            throw std::runtime_error(detail ? detail : "Metal pipeline compilation failed");
        }
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto* color = pass.colorAttachments[0];
        color.texture = image->object;
        color.loadAction = MTLLoadActionLoad;
        color.storeAction = MTLStoreActionStore;
        auto commands = [impl_->commands commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) throw std::runtime_error("Metal draw encoder unavailable");
        [encoder setRenderPipelineState:pipeline];
        const auto& blend = resources.blend_color;
        [encoder setBlendColorRed:blend[0] green:blend[1] blue:blend[2] alpha:blend[3]];
        [encoder setVertexBuffer:buffer->object offset:offset atIndex:0];
        [encoder setViewport:MTLViewport{viewport.left, viewport.top, viewport.width, viewport.height,
                                         viewport.near_z, viewport.far_z}];
        [encoder setFrontFacingWinding:MTLWindingClockwise];
        [encoder setCullMode:MTLCullModeBack];
        for (unsigned i = 0; i < resources.textures.size(); ++i) {
            if (const auto& constants = resources.vertex_constants[i])
                [encoder setVertexBuffer:constants->object offset:0 atIndex:i+1];
            if (const auto& constants = resources.pixel_constants[i])
                [encoder setFragmentBuffer:constants->object offset:0 atIndex:i+1];
            if (const auto& tex = resources.textures[i])
                [encoder setFragmentTexture:tex->object atIndex:i];
            if (const auto& sampler = resources.samplers[i])
                [encoder setFragmentSamplerState:sampler->object atIndex:i];
        }
        if (const auto& indices = resources.indices) {
            const auto type = resources.index_size == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
            [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:count indexType:type
                              indexBuffer:indices->object indexBufferOffset:index_offset
                            instanceCount:1 baseVertex:resources.base_vertex baseInstance:0];
        } else [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first vertexCount:count];
        [encoder endEncoding];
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

void Queue::upload_region(const Image& image, unsigned x, unsigned y, unsigned width, unsigned height,
                          std::span<const std::byte> source) {
    if (!image || !width || !height || x > image->object.width || width > image->object.width - x ||
        y > image->object.height || height > image->object.height - y ||
        source.size() != std::size_t(width)*height*4)
        throw std::invalid_argument("invalid Metal subresource upload");
    @autoreleasepool {
        [image->object replaceRegion:MTLRegionMake2D(x,y,width,height) mipmapLevel:0
                           withBytes:source.data() bytesPerRow:width*4];
    }
}

} // namespace transmute::win64::metal
