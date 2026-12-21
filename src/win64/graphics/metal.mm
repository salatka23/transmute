#include "win64/graphics/metal.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace transmute::win64::metal {

class Texture {
public:
    id<MTLTexture> object;
    Format format{};
    bool render_target{};
};

class Function {
public:
    id<MTLFunction> object;
    id<MTLComputePipelineState> compute;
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

// A missing alpha channel defaults to 1, including for an out-of-range
// DXBC ld. Other missing channels default to 0.
std::uint32_t implicit_alpha(const std::array<Image,8>& textures, unsigned loads) {
    std::uint32_t alpha{};
    for (unsigned i = 0; i < textures.size(); ++i) {
        if (!(loads & (1u << i))) continue;
        if (!textures[i]) throw std::invalid_argument("missing Metal texture load binding");
        switch (textures[i]->format) {
        case Format::R8: case Format::Rg8:
        case Format::R16: case Format::Rg16:
        case Format::R16F: case Format::Rg16F:
        case Format::Bc4: case Format::Bc4Signed: case Format::Bc5: case Format::Bc5Signed:
        case Format::R32U: case Format::R32I:
        case Format::R32F: case Format::Rg32F: case Format::Depth32: alpha |= 1u << i; break;
        default: break;
        }
    }
    return alpha;
}

// Shared buffer(0) wire layout with the DXBC lowering. Recompute lengths
// for every submission, as rebinding never recompiles a D3D shader.
using StageInfo = std::array<std::uint32_t,11>;
std::optional<StageInfo> stage_info(const TextureBindings& input, const std::array<Vertices,8>& constants,
                                    bool generated_ids = false) {
    if (!generated_ids && !input.loads &&
        std::none_of(constants.begin(),constants.end(),[](const auto& value) { return bool(value); })) return {};
    StageInfo info{0,0,implicit_alpha(input.textures,input.loads)};
    for (unsigned i = 0; i < constants.size(); ++i)
        if (constants[i]) info[i+3] = static_cast<std::uint32_t>(constants[i]->object.length/16);
    return info;
}

Format storage_family(Format format) {
    switch (format) {
    case Format::R32U: case Format::R32I: return Format::R32F;
    case Format::Rgba8Srgb: return Format::Rgba8;
    case Format::Bgra8Srgb: return Format::Bgra8;
    case Format::R16F: return Format::R16;
    case Format::Rg16F: return Format::Rg16;
    case Format::Rgba16F: return Format::Rgba16;
    case Format::Bc1Srgb: return Format::Bc1;
    case Format::Bc2Srgb: return Format::Bc2;
    case Format::Bc3Srgb: return Format::Bc3;
    case Format::Bc4Signed: return Format::Bc4;
    case Format::Bc5Signed: return Format::Bc5;
    case Format::Bc7Srgb: return Format::Bc7;
    default: return format;
    }
}

bool supports_views(Format format) {
    switch (storage_family(format)) {
    case Format::Rgba8: case Format::Bgra8: case Format::R32F:
    case Format::R16: case Format::Rg16: case Format::Rgba16: return true;
    default: return compressed(format);
    }
}

// Metal blits require matching formats. A view of the source using
// the destination encoding performs a byte copy with no color transfer.
id<MTLTexture> copy_source(const Image& dst, const Image& src) {
    if (src->format == dst->format) return src->object;
    if (storage_family(src->format) != storage_family(dst->format))
        throw std::invalid_argument("incompatible Metal texture encoding");
    auto view = [src->object newTextureViewWithPixelFormat:dst->object.pixelFormat];
    if (!view) throw std::runtime_error("Metal copy view unavailable");
    return view;
}

bool depth_transfer(const Image& dst, const Image& src) {
    return (dst->format == Format::Depth32 && storage_family(src->format) == Format::R32F) ||
           (src->format == Format::Depth32 && storage_family(dst->format) == Format::R32F);
}

// D3D11 permits whole-subresource copies across the R32_TYPELESS
// family. Metal distinguishes color and depth planes. Use GPU-private
// scratch in one blit encoder to preserve the raw bits in both directions.
// A 64 KiB strip fits even the widest allowed 32-bit texture row.
void copy_depth(id<MTLBlitCommandEncoder> blit, const Image& dst, ImageOrigin to,
                const Image& src, ImageOrigin from, NSUInteger width, NSUInteger height) {
    const NSUInteger row = (width*4 + 255) & ~NSUInteger{255};
    const NSUInteger rows = std::min(height, NSUInteger{65536}/row);
    auto scratch = [src->object.device newBufferWithLength:row*rows options:MTLResourceStorageModePrivate];
    if (!scratch) throw std::bad_alloc();
    for (NSUInteger y = 0; y < height; y += rows) {
        const auto size = MTLSizeMake(width,std::min(rows,height-y),1);
        [blit copyFromTexture:src->object sourceSlice:from.layer sourceLevel:from.level
                 sourceOrigin:MTLOriginMake(from.x,from.y+y,0) sourceSize:size
                     toBuffer:scratch destinationOffset:0 destinationBytesPerRow:row
              destinationBytesPerImage:row*size.height];
        [blit copyFromBuffer:scratch sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row*size.height
                  sourceSize:size toTexture:dst->object destinationSlice:to.layer destinationLevel:to.level
            destinationOrigin:MTLOriginMake(to.x,to.y+y,0)];
    }
}

// M1 supports atomic operations on device pointers. Linearize only
// the R32 mip views touched by atomics, retaining their true bounds.
// Both blits and the compute pass execute in one ordered command buffer.
struct AtomicPlane {
    id<MTLBuffer> data;
    NSUInteger pitch{};
};
using AtomicPlanes = std::array<AtomicPlane,8>;
void transfer_planes(id<MTLCommandBuffer> commands, const ComputeResources& resources,
                     const AtomicPlanes& planes, bool to_buffer) {
    auto blit = [commands blitCommandEncoder];
    if (!blit) throw std::runtime_error("Metal atomic texture blit unavailable");
    for (unsigned i = 0; i < planes.size(); ++i) {
        const auto& plane = planes[i];
        if (!plane.data) continue;
        const auto texture = resources.outputs[i]->object;
        const auto size = MTLSizeMake(texture.width,texture.height,1);
        const auto origin = MTLOriginMake(0,0,0);
        if (to_buffer) {
            [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                         toBuffer:plane.data destinationOffset:0 destinationBytesPerRow:plane.pitch
                  destinationBytesPerImage:plane.data.length];
        } else {
            [blit copyFromBuffer:plane.data sourceOffset:0 sourceBytesPerRow:plane.pitch
             sourceBytesPerImage:plane.data.length sourceSize:size toTexture:texture
                destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
        }
    }
    [blit endEncoding];
}

MTLPixelFormat pixel_format(Format format) {
    switch (format) {
    case Format::R8: return MTLPixelFormatR8Unorm;
    case Format::Rg8: return MTLPixelFormatRG8Unorm;
    case Format::Rgba8: return MTLPixelFormatRGBA8Unorm;
    case Format::Bgra8: return MTLPixelFormatBGRA8Unorm;
    case Format::Rgba8Srgb: return MTLPixelFormatRGBA8Unorm_sRGB;
    case Format::Bgra8Srgb: return MTLPixelFormatBGRA8Unorm_sRGB;
    case Format::Rgb10A2: return MTLPixelFormatRGB10A2Unorm;
    case Format::R16: return MTLPixelFormatR16Unorm;
    case Format::Rg16: return MTLPixelFormatRG16Unorm;
    case Format::Rgba16: return MTLPixelFormatRGBA16Unorm;
    case Format::R16F: return MTLPixelFormatR16Float;
    case Format::Rg16F: return MTLPixelFormatRG16Float;
    case Format::Rgba16F: return MTLPixelFormatRGBA16Float;
    case Format::R32F: return MTLPixelFormatR32Float;
    case Format::R32U: return MTLPixelFormatR32Uint;
    case Format::R32I: return MTLPixelFormatR32Sint;
    case Format::Rgba8U: return MTLPixelFormatRGBA8Uint;
    case Format::Rgba8I: return MTLPixelFormatRGBA8Sint;
    case Format::Rg32F: return MTLPixelFormatRG32Float;
    case Format::Rgba32F: return MTLPixelFormatRGBA32Float;
    case Format::Depth32: return MTLPixelFormatDepth32Float;
    case Format::Bc1: return MTLPixelFormatBC1_RGBA;
    case Format::Bc1Srgb: return MTLPixelFormatBC1_RGBA_sRGB;
    case Format::Bc2: return MTLPixelFormatBC2_RGBA;
    case Format::Bc2Srgb: return MTLPixelFormatBC2_RGBA_sRGB;
    case Format::Bc3: return MTLPixelFormatBC3_RGBA;
    case Format::Bc3Srgb: return MTLPixelFormatBC3_RGBA_sRGB;
    case Format::Bc4: return MTLPixelFormatBC4_RUnorm;
    case Format::Bc4Signed: return MTLPixelFormatBC4_RSnorm;
    case Format::Bc5: return MTLPixelFormatBC5_RGUnorm;
    case Format::Bc5Signed: return MTLPixelFormatBC5_RGSnorm;
    case Format::Bc7: return MTLPixelFormatBC7_RGBAUnorm;
    case Format::Bc7Srgb: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
    }
    throw std::invalid_argument("invalid Metal texture format");
}

MTLVertexFormat attribute_format(VertexFormat type) {
    switch (type) {
    case VertexFormat::Float: return MTLVertexFormatFloat;
    case VertexFormat::Float2: return MTLVertexFormatFloat2;
    case VertexFormat::Float3: return MTLVertexFormatFloat3;
    case VertexFormat::Float4: return MTLVertexFormatFloat4;
    case VertexFormat::Half2: return MTLVertexFormatHalf2;
    case VertexFormat::Half4: return MTLVertexFormatHalf4;
    case VertexFormat::UNorm8x4: return MTLVertexFormatUChar4Normalized;
    case VertexFormat::SNorm8x4: return MTLVertexFormatChar4Normalized;
    case VertexFormat::UNorm16x2: return MTLVertexFormatUShort2Normalized;
    case VertexFormat::SNorm16x2: return MTLVertexFormatShort2Normalized;
    case VertexFormat::UNorm16x4: return MTLVertexFormatUShort4Normalized;
    case VertexFormat::SNorm16x4: return MTLVertexFormatShort4Normalized;
    }
    throw std::invalid_argument("invalid Metal vertex format");
}

MTLCompareFunction comparison(Compare op) {
    switch (op) {
    case Compare::Never: return MTLCompareFunctionNever;
    case Compare::Less: return MTLCompareFunctionLess;
    case Compare::Equal: return MTLCompareFunctionEqual;
    case Compare::LessEqual: return MTLCompareFunctionLessEqual;
    case Compare::Greater: return MTLCompareFunctionGreater;
    case Compare::NotEqual: return MTLCompareFunctionNotEqual;
    case Compare::GreaterEqual: return MTLCompareFunctionGreaterEqual;
    case Compare::Always: return MTLCompareFunctionAlways;
    }
    throw std::invalid_argument("invalid Metal depth comparison");
}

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

MTLRegion region(const Image& image, unsigned level, unsigned layer) {
    if (!image || !image->object || level >= image->object.mipmapLevelCount ||
        layer >= image->object.arrayLength || image->object.storageMode != MTLStorageModeShared)
        throw std::invalid_argument("invalid Metal texture subresource");
    return MTLRegionMake2D(0, 0, std::max<NSUInteger>(1,image->object.width >> level),
                                std::max<NSUInteger>(1,image->object.height >> level));
}

MTLRegion transfer(const Image& image, unsigned level, unsigned layer,
                   std::size_t length, std::size_t pitch) {
    auto rect = region(image,level,layer);
    const auto format = image->format;
    const auto stride = element_bytes(format);
    if (pitch < elements(format,rect.size.width)*stride || pitch%stride ||
        elements(format,rect.size.height) > length/pitch)
        throw std::invalid_argument("invalid Metal texture buffer");
    return rect;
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

bool Queue::supports_bc() const { return impl_->device.supportsBCTextureCompression; }

bool Queue::supports_visibility() const {
    // All Apple Silicon Macs implement counting visibility queries.
    return [impl_->device supportsFamily:MTLGPUFamilyApple7] ||
           [impl_->device supportsFamily:MTLGPUFamilyMac2];
}

Image Queue::texture(unsigned width, unsigned height, Format format, bool render_target,
                     unsigned levels, unsigned layers, bool writable) {
    if (!width || !height || width > 16384 || height > 16384 || !levels ||
        levels > unsigned(std::bit_width(std::max(width,height))) || !layers || layers > 2048)
        throw std::invalid_argument("invalid Metal texture size");
    if (compressed(format) && (!supports_bc() || ((width | height) & 3) || writable || render_target))
        throw std::invalid_argument("invalid Metal block-compressed texture");
    @autoreleasepool {
        const auto encoding = pixel_format(format);
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:encoding
                                                                     width:width height:height mipmapped:levels>1];
        desc.textureType = layers == 1 ? MTLTextureType2D : MTLTextureType2DArray;
        desc.mipmapLevelCount = levels;
        desc.arrayLength = layers;
        // Only color textures support CPU transfer. Depth data stays on
        // the GPU across command boundaries, including separate clears.
        if (format == Format::Depth32) {
            desc.storageMode = MTLStorageModePrivate;
            desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        } else {
            desc.storageMode = MTLStorageModeShared;
            desc.usage = render_target ? MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead
                                       : MTLTextureUsageShaderRead;
            if (writable) desc.usage |= MTLTextureUsageShaderWrite;
            if (supports_views(format)) desc.usage |= MTLTextureUsagePixelFormatView;
        }
        auto image = std::make_shared<Texture>();
        image->object = [impl_->device newTextureWithDescriptor:desc];
        if (!image->object) throw std::bad_alloc();
        image->format = format;
        image->render_target = render_target;
        return image;
    }
}

Image Queue::view(const Image& image, unsigned first_level, unsigned levels,
                  unsigned first_layer, unsigned layers, bool array, bool cube, std::optional<Format> format) {
    if (!image || !levels || first_level >= image->object.mipmapLevelCount ||
        levels > image->object.mipmapLevelCount-first_level || !layers ||
        first_layer >= image->object.arrayLength || layers > image->object.arrayLength-first_layer ||
        (!array && layers != (cube ? 6u : 1u)) ||
        (cube && (first_layer%6 || layers%6 || image->object.width != image->object.height)))
        throw std::invalid_argument("invalid Metal texture view");
    const auto encoding = format.value_or(image->format);
    if (storage_family(encoding) != storage_family(image->format))
        throw std::invalid_argument("incompatible Metal texture view");
    // Cube resources retain their 2D array storage so D3D subresource
    // transfers and planar views can address individual faces.
    auto type = cube ? (array ? MTLTextureTypeCubeArray : MTLTextureTypeCube)
                     : (array ? MTLTextureType2DArray : MTLTextureType2D);
    if (levels == image->object.mipmapLevelCount && layers == image->object.arrayLength &&
        type == image->object.textureType && encoding == image->format) return image;
    @autoreleasepool {
        auto result = std::make_shared<Texture>();
        result->object = [image->object newTextureViewWithPixelFormat:pixel_format(encoding)
                                                          textureType:type
                                                               levels:NSMakeRange(first_level,levels)
                                                               slices:NSMakeRange(first_layer,layers)];
        if (!result->object) throw std::runtime_error("Metal texture view unavailable");
        result->format = encoding;
        result->render_target = image->render_target;
        return result;
    }
}

std::uint64_t Queue::generate_mips(const Image& image) {
    if (!image || !image->render_target || image->object.mipmapLevelCount < 2)
        throw std::invalid_argument("invalid Metal mipmap generation");
    @autoreleasepool {
        auto commands = [impl_->commands commandBuffer];
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw std::runtime_error("Metal mipmap encoder unavailable");
        [blit generateMipmapsForTexture:image->object];
        [blit endEncoding];
        return complete(commands);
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

std::uint64_t Queue::clear_depth(const Image& image, float value) {
    if (!image || image->object.pixelFormat != MTLPixelFormatDepth32Float || !(value >= 0 && value <= 1))
        throw std::invalid_argument("invalid Metal depth clear");
    @autoreleasepool {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = image->object;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = value;
        auto commands = [impl_->commands commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) throw std::runtime_error("Metal depth encoder unavailable");
        [encoder endEncoding];
        return complete(commands);
    }
}

std::uint64_t Queue::copy(const Image& dst, const Image& src) {
    if (!src || !dst || src == dst || src->object.width != dst->object.width ||
        src->object.height != dst->object.height ||
        src->object.mipmapLevelCount != dst->object.mipmapLevelCount ||
        src->object.arrayLength != dst->object.arrayLength)
        throw std::invalid_argument("incompatible Metal texture copy");
    @autoreleasepool {
        auto commands = [impl_->commands commandBuffer];
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw std::runtime_error("Metal blit encoder unavailable");
        if (depth_transfer(dst,src)) {
            for (unsigned layer = 0; layer < src->object.arrayLength; ++layer) {
                for (unsigned level = 0; level < src->object.mipmapLevelCount; ++level) {
                    const ImageOrigin origin{level,layer,0,0};
                    copy_depth(blit,dst,origin,src,origin,std::max<NSUInteger>(1,src->object.width >> level),
                               std::max<NSUInteger>(1,src->object.height >> level));
                }
            }
        } else [blit copyFromTexture:copy_source(dst,src) toTexture:dst->object];
        [blit endEncoding];
        return complete(commands);
    }
}

std::uint64_t Queue::copy_region(const Image& dst, ImageOrigin to, const Image& src, ImageOrigin from,
                                 unsigned width, unsigned height) {
    auto fits = [&](const Image& image, ImageOrigin p) {
        if (!image || p.level >= image->object.mipmapLevelCount || p.layer >= image->object.arrayLength)
            return false;
        const auto w = std::max<NSUInteger>(1, image->object.width >> p.level);
        const auto h = std::max<NSUInteger>(1, image->object.height >> p.level);
        return p.x <= w && width <= w-p.x && p.y <= h && height <= h-p.y &&
               aligned(image->format,p.x,p.x+width,w) && aligned(image->format,p.y,p.y+height,h);
    };
    if (!width || !height || !fits(src,from) || !fits(dst,to) ||
        (src == dst && from.layer == to.layer && from.level == to.level))
        throw std::invalid_argument("invalid Metal texture copy region");
    @autoreleasepool {
        auto commands = [impl_->commands commandBuffer];
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw std::runtime_error("Metal blit encoder unavailable");
        if (depth_transfer(dst,src)) copy_depth(blit,dst,to,src,from,width,height);
        else {
            [blit copyFromTexture:copy_source(dst,src) sourceSlice:from.layer sourceLevel:from.level
                     sourceOrigin:MTLOriginMake(from.x,from.y,0) sourceSize:MTLSizeMake(width,height,1)
                        toTexture:dst->object destinationSlice:to.layer destinationLevel:to.level
                destinationOrigin:MTLOriginMake(to.x,to.y,0)];
        }
        [blit endEncoding];
        return complete(commands);
    }
}

std::optional<std::uint64_t> Queue::copy_buffer(const Vertices& dst, unsigned to, const Vertices& src,
                                                 unsigned from, unsigned size) {
    if (!dst || !src || !size || src == dst || from > src->object.length ||
        size > src->object.length-from || to > dst->object.length || size > dst->object.length-to)
        throw std::invalid_argument("invalid Metal buffer copy region");
    if ((from | to | size) & 3) {
        // Metal on macOS requires byte offsets and length divisible by four.
        // All buffers here are shared and prior commands have completed.
        std::memcpy(static_cast<std::byte*>(dst->object.contents) + to,
                    static_cast<const std::byte*>(src->object.contents) + from, size);
        return std::nullopt;
    }
    @autoreleasepool {
        auto commands = [impl_->commands commandBuffer];
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw std::runtime_error("Metal blit encoder unavailable");
        [blit copyFromBuffer:src->object sourceOffset:from toBuffer:dst->object destinationOffset:to size:size];
        [blit endEncoding];
        return complete(commands);
    }
}

Shader Queue::compile(std::string_view source, Stage stage) {
    @autoreleasepool {
        auto* text = [[NSString alloc] initWithBytes:source.data() length:source.size()
                                           encoding:NSUTF8StringEncoding];
        if (!text) throw std::invalid_argument("invalid generated MSL");
        NSError* error = nil;
        // DXBC observes NaNs, signed zero, and separate instructions.
        auto options = [[MTLCompileOptions alloc] init];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
        else
#endif
            options.fastMathEnabled = NO;
        auto library = [impl_->device newLibraryWithSource:text options:options error:&error];
        if (!library) {
            const auto* detail = error.localizedDescription.UTF8String;
            throw std::runtime_error(detail ? detail : "Metal shader compilation failed");
        }
        auto function = std::make_shared<Function>();
        auto* name = stage == Stage::Vertex ? @"tm_vertex" :
                     stage == Stage::Fragment ? @"tm_pixel" : @"tm_compute";
        function->object = [library newFunctionWithName:name];
        if (!function->object) throw std::runtime_error("generated Metal function unavailable");
        if (stage == Stage::Compute) {
            function->compute = [impl_->device newComputePipelineStateWithFunction:function->object error:&error];
            if (!function->compute) {
                const auto* detail = error.localizedDescription.UTF8String;
                throw std::runtime_error(detail ? detail : "Metal compute pipeline unavailable");
            }
        }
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
void Queue::read_buffer(const Vertices& buffer, std::span<std::byte> bytes, unsigned offset) {
    if (!buffer || offset > buffer->object.length || bytes.size() > buffer->object.length-offset)
        throw std::invalid_argument("invalid Metal buffer read range");
    std::memcpy(bytes.data(), static_cast<const std::byte*>(buffer->object.contents) + offset, bytes.size());
}

void Queue::update_buffer(const Vertices& buffer, unsigned offset, std::span<const std::byte> bytes) {
    if (!buffer || offset > buffer->object.length || bytes.size() > buffer->object.length - offset)
        throw std::invalid_argument("invalid Metal buffer write range");
    std::memcpy(static_cast<std::byte*>(buffer->object.contents) + offset, bytes.data(), bytes.size());
}

Sampling Queue::sampler(bool min_linear, bool mag_linear, Address u, Address v, Address w,
                        bool mip_linear, float minimum, float maximum, Compare compare) {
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
        desc.compareFunction = comparison(compare);
        desc.sAddressMode = mode(u);
        desc.tAddressMode = mode(v);
        desc.rAddressMode = mode(w);
        desc.minFilter = min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        desc.magFilter = mag_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        desc.mipFilter = mip_linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
        desc.lodMinClamp = std::max(0.f,minimum);
        desc.lodMaxClamp = std::max(0.f,maximum);
        auto result = std::make_shared<Sampler>();
        result->object = [impl_->device newSamplerStateWithDescriptor:desc];
        if (!result->object) throw std::bad_alloc();
        return result;
    }
}

std::uint64_t Queue::dispatch(const Shader& shader, const ComputeResources& resources) {
    const auto [x,y,z] = resources.threads;
    const auto [gx,gy,gz] = resources.groups;
    const auto limit = impl_->device.maxThreadsPerThreadgroup;
    if (!shader || !shader->compute || !x || !y || !z || x > limit.width ||
        y > limit.height || z > limit.depth || std::uint64_t{x}*y*z > shader->compute.maxTotalThreadsPerThreadgroup ||
        !gx || !gy || !gz || gx > 65535 || gy > 65535 || gz > 65535)
        throw std::invalid_argument("invalid Metal compute dimensions");
    if (resources.indirect) {
        static_assert(sizeof(MTLDispatchThreadgroupsIndirectArguments) == 12);
        const auto offset = resources.indirect_offset;
        const auto args = resources.indirect->object;
        if ((offset & 3) || offset > args.length || args.length-offset < 12 ||
            std::memcmp(static_cast<const std::byte*>(args.contents)+offset,resources.groups.data(),12))
            throw std::invalid_argument("invalid Metal indirect dispatch arguments");
    }
    std::array<std::array<std::uint32_t,4>,16> bounds{};
    bool has_storage = false;
    for (unsigned i = 0; i < resources.storage.size(); ++i) {
        const auto& view = resources.storage[i];
        if (!view.buffer) continue;
        const auto words = std::uint64_t{view.records} * view.words;
        const auto length = view.buffer->object.length/4;
        if (!view.words || view.first > length || words > length-view.first)
            throw std::invalid_argument("invalid Metal storage buffer range");
        bounds[i] = {view.first,view.records,view.words,0};
        has_storage = true;
    }
    @autoreleasepool {
        AtomicPlanes planes{};
        NSUInteger remaining = 512u << 20;
        for (unsigned i = 0; i < planes.size(); ++i) {
            if (!(resources.texture_atomics & (1u << i))) continue;
            const auto& image = resources.outputs[i];
            if (!image || (image->format != Format::R32I && image->format != Format::R32U) ||
                image->object.textureType != MTLTextureType2D || image->object.mipmapLevelCount != 1 ||
                resources.storage[i+8].buffer)
                throw std::invalid_argument("invalid Metal atomic texture view");
            auto& plane = planes[i];
            const auto width = image->object.width, height = image->object.height;
            plane.pitch = (4*width + 255) & ~NSUInteger{255};
            const auto size = height*plane.pitch;
            if (size > remaining || size > impl_->device.maxBufferLength) throw std::bad_alloc();
            remaining -= size;
            plane.data = [impl_->device newBufferWithLength:size options:MTLResourceStorageModePrivate];
            if (!plane.data) throw std::bad_alloc();
            bounds[i+8] = {unsigned(width),unsigned(height),unsigned(plane.pitch/4),0};
            has_storage = true;
        }
        auto commands = [impl_->commands commandBuffer];
        if (resources.texture_atomics) transfer_planes(commands,resources,planes,true);
        auto encoder = [commands computeCommandEncoder];
        if (!encoder) throw std::runtime_error("Metal compute encoder unavailable");
        [encoder setComputePipelineState:shader->compute];
        if (const auto info = stage_info(resources.input,resources.constants))
            [encoder setBytes:info->data() length:sizeof(StageInfo) atIndex:0];
        // SRV and UAV registers use separate Metal texture ranges.
        for (unsigned i = 0; i < resources.input.textures.size(); ++i) {
            if (const auto& texture = resources.input.textures[i]) [encoder setTexture:texture->object atIndex:i];
            if (planes[i].data) [encoder setBuffer:planes[i].data offset:0 atIndex:17+i];
            else if (const auto& output = resources.outputs[i]) [encoder setTexture:output->object atIndex:i+8];
            if (const auto& sampler = resources.input.samplers[i]) [encoder setSamplerState:sampler->object atIndex:i];
            if (const auto& buffer = resources.constants[i]) [encoder setBuffer:buffer->object offset:0 atIndex:i+1];
        }
        if (has_storage) {
            for (unsigned i = 0; i < resources.storage.size(); ++i)
                if (const auto& buffer = resources.storage[i].buffer)
                    [encoder setBuffer:buffer->object offset:0 atIndex:9+i];
            [encoder setBytes:bounds.data() length:sizeof(bounds) atIndex:25];
        }
        const auto threads = MTLSizeMake(x,y,z);
        if (resources.indirect) {
            [encoder dispatchThreadgroupsWithIndirectBuffer:resources.indirect->object
                                      indirectBufferOffset:resources.indirect_offset
                                     threadsPerThreadgroup:threads];
        } else [encoder dispatchThreadgroups:MTLSizeMake(gx,gy,gz) threadsPerThreadgroup:threads];
        [encoder endEncoding];
        if (resources.texture_atomics) transfer_planes(commands,resources,planes,false);
        return complete(commands);
    }
}

std::uint64_t Queue::draw(const Image& image, const Shader& vertex, const Shader& pixel,
                          std::span<const Attribute> attributes, const Viewport& viewport,
                          unsigned first, unsigned count, const DrawResources& resources,
                          std::uint64_t* passed_samples) {
    if (!image || !image->render_target || !vertex || !pixel || !count || !resources.instance_count)
        throw std::invalid_argument("incomplete Metal draw");
    @autoreleasepool {
        auto* inputs = [MTLVertexDescriptor vertexDescriptor];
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
        // The guest and Metal wire layouts match. Keep the actual GPU
        // buffer and byte offset for normal draws. For a non-unit divisor,
        // rebase the input streams below and zero the base instance in a
        // private argument copy, preserving D3D's relative step counter.
        id<MTLBuffer> arguments = nil;
        auto arguments_offset = resources.indirect_offset;
        bool rebase = !resources.indirect;
        if (resources.indirect) {
            static_assert(sizeof(MTLDrawPrimitivesIndirectArguments) == 16 &&
                          sizeof(MTLDrawIndexedPrimitivesIndirectArguments) == 20);
            const auto arg_count = resources.indices ? 5u : 4u;
            std::array<std::uint32_t,5> expected{count,resources.instance_count,first,
                                                 std::uint32_t(resources.base_vertex),0};
            expected[arg_count-1] = resources.first_instance;
            const auto bytes = arg_count * sizeof(std::uint32_t);
            arguments = resources.indirect->object;
            if ((arguments_offset & 3) || arguments_offset > arguments.length ||
                bytes > arguments.length-arguments_offset ||
                std::memcmp(static_cast<const std::byte*>(arguments.contents) + arguments_offset,
                            expected.data(), bytes))
                throw std::invalid_argument("inconsistent Metal indirect arguments");
            rebase = resources.first_instance && std::ranges::any_of(attributes, [](const Attribute& a) {
                return a.per_instance && a.step != 1;
            });
            if (rebase) {
                expected[arg_count-1] = 0;
                arguments = [impl_->device newBufferWithBytes:expected.data() length:bytes
                                                    options:MTLResourceStorageModeShared];
                if (!arguments) throw std::bad_alloc();
                arguments_offset = 0;
            }
        }
        // Logical IA slots run to 31, while Metal shares its argument
        // indices with vertex-stage constants. Only map referenced streams
        // and reserve indices 1..8 for DXBC constant buffers.
        std::array<unsigned,32> slots{};
        std::array<std::uint64_t,32> offsets{};
        unsigned next_slot = 9;
        for (auto attr : attributes) {
            if (attr.index >= 8 || attr.slot >= resources.streams.size())
                throw std::invalid_argument("invalid Metal vertex attribute");
            const auto& stream = resources.streams[attr.slot];
            const auto stride = stream.stride, width = vertex_width(attr.format);
            if (!stream.buffer || stride > 2048 || stride % 4 || stream.offset % 4 ||
                attr.offset % 4 || attr.offset > 2048-width ||
                (stride && attr.offset+width > stride))
                throw std::invalid_argument("invalid Metal vertex stream");
            // StartInstanceLocation is a base record index. The D3D step
            // counter always starts at zero relative to that record, even
            // when the base is not a multiple of the divisor.
            auto offset = std::uint64_t{stream.offset}, last = last_vertex;
            if (attr.per_instance) {
                offset += std::uint64_t{resources.first_instance} * stride;
                last = attr.step ? (resources.instance_count-1)/attr.step : 0;
            }
            if (offset + last*stride + attr.offset + width > stream.buffer->object.length)
                throw std::invalid_argument(attr.per_instance ? "instance fetch outside Metal buffer" :
                                                                 "vertex fetch outside Metal buffer");
            if (!slots[attr.slot]) {
                if (next_slot >= 31) throw std::invalid_argument("too many Metal vertex streams");
                const auto index = slots[attr.slot] = next_slot++;
                offsets[attr.slot] = rebase ? offset : stream.offset;
                auto* layout = inputs.layouts[index];
                layout.stride = stride ? stride : 2048;
                if (!stride || (attr.per_instance && !attr.step)) {
                    layout.stepFunction = MTLVertexStepFunctionConstant;
                    layout.stepRate = 0;
                } else {
                    layout.stepFunction = attr.per_instance ? MTLVertexStepFunctionPerInstance :
                                                              MTLVertexStepFunctionPerVertex;
                    layout.stepRate = attr.per_instance ? attr.step : 1;
                }
            }
            auto* slot = inputs.attributes[attr.index];
            slot.format = attribute_format(attr.format);
            slot.offset = attr.offset;
            slot.bufferIndex = slots[attr.slot];
        }
        auto* desc = [[MTLRenderPipelineDescriptor alloc] init];
        if (!attributes.empty()) desc.vertexDescriptor = inputs;
        desc.vertexFunction = vertex->object;
        desc.fragmentFunction = pixel->object;
        const auto& raster = resources.raster;
        const bool empty = raster.scissor && (!raster.width || !raster.height);
        if (raster.scissor && !empty &&
            (raster.x > image->object.width || raster.width > image->object.width - raster.x ||
             raster.y > image->object.height || raster.height > image->object.height - raster.y))
            throw std::invalid_argument("invalid Metal scissor rectangle");
        // Metal requires a nonempty scissor. The supported shaders have no
        // other side effects, so mask all writes for an empty intersection.
        for (unsigned i = 0; i < resources.colors.size(); ++i) {
            const auto& color = resources.colors[i];
            if (!color) continue;
            if (!color->render_target || color->object.width != image->object.width ||
                color->object.height != image->object.height)
                throw std::invalid_argument("invalid Metal color attachment");
            desc.colorAttachments[i].pixelFormat = color->object.pixelFormat;
            auto blend = resources.blends[i];
            if (empty) blend.write_mask = 0;
            apply(desc.colorAttachments[i],blend);
        }
        id<MTLDepthStencilState> depth_state = nil;
        if (const auto& depth = resources.depth) {
            if (depth->object.pixelFormat != MTLPixelFormatDepth32Float ||
                depth->object.width != image->object.width || depth->object.height != image->object.height)
                throw std::invalid_argument("invalid Metal depth attachment");
            desc.depthAttachmentPixelFormat = depth->object.pixelFormat;
            auto* state = [[MTLDepthStencilDescriptor alloc] init];
            state.depthCompareFunction = comparison(resources.comparison);
            state.depthWriteEnabled = !empty && resources.depth_write;
            depth_state = [impl_->device newDepthStencilStateWithDescriptor:state];
            if (!depth_state) throw std::runtime_error("Metal depth state unavailable");
        }
        NSError* error = nil;
        auto pipeline = [impl_->device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) {
            const auto* detail = error.localizedDescription.UTF8String;
            throw std::runtime_error(detail ? detail : "Metal pipeline compilation failed");
        }
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLBuffer> visibility = nil;
        if (passed_samples && !empty) {
            if (!supports_visibility()) throw std::runtime_error("Metal visibility counting unsupported");
            visibility = [impl_->device newBufferWithLength:sizeof(std::uint64_t)
                                                    options:MTLResourceStorageModeShared];
            if (!visibility) throw std::bad_alloc();
            std::memset(visibility.contents,0,sizeof(std::uint64_t));
            pass.visibilityResultBuffer = visibility;
        }
        for (unsigned i = 0; i < resources.colors.size(); ++i) {
            if (!resources.colors[i]) continue;
            auto* color = pass.colorAttachments[i];
            color.texture = resources.colors[i]->object;
            color.loadAction = MTLLoadActionLoad;
            color.storeAction = MTLStoreActionStore;
        }
        if (resources.depth) {
            pass.depthAttachment.texture = resources.depth->object;
            pass.depthAttachment.loadAction = MTLLoadActionLoad;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
        }
        auto commands = [impl_->commands commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) throw std::runtime_error("Metal draw encoder unavailable");
        [encoder setRenderPipelineState:pipeline];
        if (visibility) [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        const auto& blend = resources.blend_color;
        [encoder setBlendColorRed:blend[0] green:blend[1] blue:blend[2] alpha:blend[3]];
        for (unsigned i = 0; i < slots.size(); ++i)
            if (slots[i]) [encoder setVertexBuffer:resources.streams[i].buffer->object
                                           offset:offsets[i] atIndex:slots[i]];
        [encoder setViewport:MTLViewport{viewport.left, viewport.top, viewport.width, viewport.height,
                                         viewport.near_z, viewport.far_z}];
        if (depth_state) [encoder setDepthStencilState:depth_state];
        [encoder setFrontFacingWinding:raster.counter_clockwise ? MTLWindingCounterClockwise : MTLWindingClockwise];
        [encoder setCullMode:raster.cull == Cull::None ? MTLCullModeNone :
                             raster.cull == Cull::Front ? MTLCullModeFront : MTLCullModeBack];
        [encoder setDepthClipMode:raster.depth_clip ? MTLDepthClipModeClip : MTLDepthClipModeClamp];
        if (raster.scissor && !empty)
            [encoder setScissorRect:MTLScissorRect{raster.x, raster.y, raster.width, raster.height}];
        if (auto info = stage_info(resources.vertex,resources.vertex_constants,resources.generated_ids)) {
            // D3D11 IDs are relative to the draw or raw index. Metal has
            // already added vertexStart/baseVertex and baseInstance.
            (*info)[0] = resources.indices ? std::uint32_t(resources.base_vertex) : first;
            (*info)[1] = rebase ? 0u : resources.first_instance;
            [encoder setVertexBytes:info->data() length:sizeof(StageInfo) atIndex:0];
        }
        if (const auto info = stage_info(resources.pixel,resources.pixel_constants))
            [encoder setFragmentBytes:info->data() length:sizeof(StageInfo) atIndex:0];
        for (unsigned i = 0; i < resources.pixel.textures.size(); ++i) {
            if (const auto& constants = resources.vertex_constants[i])
                [encoder setVertexBuffer:constants->object offset:0 atIndex:i+1];
            if (const auto& constants = resources.pixel_constants[i])
                [encoder setFragmentBuffer:constants->object offset:0 atIndex:i+1];
            if (const auto& tex = resources.vertex.textures[i])
                [encoder setVertexTexture:tex->object atIndex:i];
            if (const auto& sampler = resources.vertex.samplers[i])
                [encoder setVertexSamplerState:sampler->object atIndex:i];
            if (const auto& tex = resources.pixel.textures[i])
                [encoder setFragmentTexture:tex->object atIndex:i];
            if (const auto& sampler = resources.pixel.samplers[i])
                [encoder setFragmentSamplerState:sampler->object atIndex:i];
        }
        if (const auto& indices = resources.indices) {
            const auto type = resources.index_size == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
            if (arguments) {
                // startIndex is already in the argument record.
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:type indexBuffer:indices->object
                             indexBufferOffset:resources.index_offset indirectBuffer:arguments
                          indirectBufferOffset:arguments_offset];
            } else {
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:count indexType:type
                                  indexBuffer:indices->object indexBufferOffset:index_offset
                                instanceCount:resources.instance_count baseVertex:resources.base_vertex baseInstance:0];
            }
        } else if (arguments) {
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:arguments
               indirectBufferOffset:arguments_offset];
        } else {
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first vertexCount:count
                       instanceCount:resources.instance_count];
        }
        [encoder endEncoding];
        const auto elapsed = complete(commands);
        if (passed_samples) {
            *passed_samples = 0;
            if (visibility) std::memcpy(passed_samples,visibility.contents,sizeof(*passed_samples));
        }
        return elapsed;
    }
}

void Queue::read(const Image& image, std::span<std::byte> destination, std::size_t row_pitch,
                 unsigned level, unsigned layer) {
    const auto rect = transfer(image,level,layer,destination.size(),row_pitch);
    @autoreleasepool {
        [image->object getBytes:destination.data() bytesPerRow:row_pitch bytesPerImage:0
                     fromRegion:rect mipmapLevel:level slice:layer];
    }
}

void Queue::read_region(const Image& image, unsigned x, unsigned y, unsigned width, unsigned height,
                        std::span<std::byte> destination, std::size_t row_pitch) {
    const auto rect = region(image,0,0);
    const auto format = image->format;
    const auto stride = element_bytes(format);
    if (!width || !height || x > rect.size.width || width > rect.size.width-x ||
        y > rect.size.height || height > rect.size.height-y ||
        !aligned(format,x,x+width,rect.size.width) || !aligned(format,y,y+height,rect.size.height))
        throw std::invalid_argument("invalid Metal texture read region");
    const auto row = elements(format,width)*stride;
    if (row_pitch < row || row_pitch%stride || destination.size() < row ||
        elements(format,height)-1 > (destination.size()-row)/row_pitch)
        throw std::invalid_argument("invalid Metal texture read region");
    @autoreleasepool {
        [image->object getBytes:destination.data() bytesPerRow:row_pitch bytesPerImage:0
                     fromRegion:MTLRegionMake2D(x,y,width,height) mipmapLevel:0 slice:0];
    }
}

void Queue::rotate(std::span<const Image> buffers) {
    if (buffers.size() < 2) throw std::invalid_argument("incomplete Metal flip chain");
    // All uses of a swap-chain buffer share its single-level, single-layer
    // image. Rotate the storage in place so retained D3D11 views follow it.
    auto first = buffers.front()->object;
    for (std::size_t i = 1; i < buffers.size(); ++i)
        buffers[i-1]->object = buffers[i]->object;
    buffers.back()->object = first;
}

void Queue::upload(const Image& image, std::span<const std::byte> source, std::size_t row_pitch,
                   unsigned level, unsigned layer) {
    const auto rect = transfer(image,level,layer,source.size(),row_pitch);
    @autoreleasepool {
        [image->object replaceRegion:rect mipmapLevel:level slice:layer withBytes:source.data()
                         bytesPerRow:row_pitch bytesPerImage:0];
    }
}

void Queue::upload_region(const Image& image, unsigned x, unsigned y, unsigned width, unsigned height,
                          std::span<const std::byte> source, unsigned level, unsigned layer) {
    const auto rect = region(image,level,layer);
    const auto format = image->format;
    if (!width || !height || x > rect.size.width || width > rect.size.width - x ||
        y > rect.size.height || height > rect.size.height - y ||
        !aligned(format,x,x+width,rect.size.width) || !aligned(format,y,y+height,rect.size.height))
        throw std::invalid_argument("invalid Metal subresource upload");
    const auto row = elements(format,width)*element_bytes(format);
    if (source.size() != std::size_t(row)*elements(format,height))
        throw std::invalid_argument("invalid Metal subresource upload");
    @autoreleasepool {
        [image->object replaceRegion:MTLRegionMake2D(x,y,width,height) mipmapLevel:level slice:layer
                           withBytes:source.data() bytesPerRow:row bytesPerImage:0];
    }
}

} // namespace transmute::win64::metal
