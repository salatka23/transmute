#include "win64/runtime/com_wic.hpp"

#include "win64/runtime/core_foundation.hpp"
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "win64/gui/core_graphics.hpp"
#include "win64/gui/image_io.hpp"

namespace transmute::win64::imaging {
namespace {
using Byte=std::uint8_t;
using Word=std::uint32_t;
using Bytes=std::span<const Byte>;
template<class T> struct Owned {
    T value;
    ~Owned() { if (value) CFRelease(value); }
};

Word big(const Byte* p) { return Word(p[0])<<24 | Word(p[1])<<16 | Word(p[2])<<8 | p[3]; }

// PNG section 5.5. Reject corrupt or truncated data before handing it to a
// platform decoder that might otherwise recover a partial image.
constexpr auto crc_table=[] {
    std::array<Word,256> result{};
    for (Word i=0;i<result.size();++i) {
        auto n=i;
        for (unsigned bit=0;bit<8;++bit) n=(n>>1)^((n&1) ? 0xedb88320u : 0u);
        result[i]=n;
    }
    return result;
}();
Word checksum(Bytes bytes) {
    Word crc=UINT32_MAX;
    for (const auto b : bytes) crc=(crc>>8)^crc_table[(crc^b)&255];
    return ~crc;
}

// https://www.w3.org/TR/png-3/#5Chunk-naming-conventions
// Pass only pixel-bearing chunks to ImageIO. Text, embedded profiles and other
// optional metadata may expand to sizes unrelated to the bounded pixel grid.
Decode validate(Bytes data,unsigned& width,unsigned& height,std::vector<Byte>& image) {
    constexpr Byte signature[]{137,80,78,71,13,10,26,10};
    if (data.size()>encoded_limit) return Decode::TooLarge;
    if (data.size()<8 || std::memcmp(data.data(),signature,8)) return Decode::Unknown;
    if (data.size()<33 || big(data.data()+8)!=13 || std::memcmp(data.data()+12,"IHDR",4))
        return Decode::Malformed;
    width=big(data.data()+16);
    height=big(data.data()+20);
    if (!width || !height) return Decode::Malformed;
    const unsigned max_bytes=data[24]==16 ? 8 : 4;
    if (width>dimension_limit || height>dimension_limit || width>pixel_limit/max_bytes/height) return Decode::TooLarge;
    if (data[24]!=1 && data[24]!=2 && data[24]!=4 && data[24]!=8 && data[24]!=16) return Decode::Malformed;
    image.assign(std::begin(signature),std::end(signature));
    bool pixels=false,ended=false,palette=false,alpha=false;
    for (std::size_t i=8;i+12<=data.size();) {
        const auto length=big(data.data()+i);
        if (length>data.size()-i-12 || checksum(data.subspan(i+4,4+length))!=big(data.data()+i+8+length))
            return Decode::Malformed;
        const auto type=big(data.data()+i+4);
        const auto chunk=data.subspan(i,12+length);
        i+=chunk.size();
        if (pixels && type!=0x49444154) ended=true;
        switch (type) {
        case 0x49484452: // IHDR
            if (i!=33) return Decode::Malformed;
            break;
        case 0x504c5445: // PLTE
            if (palette || alpha || pixels || !length || length%3 || length>768) return Decode::Malformed;
            palette=true;
            break;
        case 0x74524e53: // tRNS
            if (alpha || pixels || length>256) return Decode::Malformed;
            alpha=true;
            break;
        case 0x49444154: // IDAT
            if (ended) return Decode::Malformed;
            pixels=true;
            break;
        case 0x49454e44: // IEND
            if (!pixels || length) return Decode::Malformed;
            break;
        case 0x6163544c: return Decode::Unsupported; // animated PNG
        default:
            if (!(type&0x20000000)) return Decode::Unsupported; // unknown critical chunk
            continue;
        }
        image.insert(image.end(),chunk.begin(),chunk.end());
        if (type==0x49454e44) return Decode::Success;
    }
    return Decode::Malformed;
}

// Preserve hidden RGB at alpha zero and exact straight-alpha values when
// ImageIO supplies an 8-bit RGB(A) provider. Premultiplication loses both.
bool straight(CGImageRef image,Image& output) {
    const auto space=CGImageGetColorSpace(image);
    const auto bits=CGImageGetBitsPerPixel(image);
    if (space && CGColorSpaceGetModel(space)==kCGColorSpaceModelMonochrome && bits==8 &&
        CGImageGetBitsPerComponent(image)==8) {
        const auto pitch=CGImageGetBytesPerRow(image);
        const auto provider=CGImageGetDataProvider(image);
        if (!provider || pitch<output.width || pitch>pixel_limit/output.height) return false;
        Owned bytes{CGDataProviderCopyData(provider)};
        if (!bytes.value || std::size_t(CFDataGetLength(bytes.value))<pitch*output.height) return false;
        const auto source=CFDataGetBytePtr(bytes.value);
        for (unsigned y=0;y<output.height;++y) for (unsigned x=0;x<output.width;++x) {
            const auto dest=output.bgra.data()+4*(y*output.width+x);
            dest[0]=dest[1]=dest[2]=source[y*pitch+x];
            dest[3]=255;
        }
        return true;
    }
    if (!space || CGColorSpaceGetModel(space)!=kCGColorSpaceModelRGB || CGImageGetBitsPerComponent(image)!=8 ||
        (bits!=32 && bits!=24)) return false;
    const auto alpha=CGImageGetAlphaInfo(image);
    const bool first=alpha==kCGImageAlphaFirst || alpha==kCGImageAlphaNoneSkipFirst;
    const bool last=alpha==kCGImageAlphaLast || alpha==kCGImageAlphaNoneSkipLast;
    if (bits==32 && !first && !last) return false;
    const bool opaque=bits==24 || alpha==kCGImageAlphaNoneSkipFirst || alpha==kCGImageAlphaNoneSkipLast;
    const auto step=bits/8;
    const auto pitch=CGImageGetBytesPerRow(image);
    if (pitch<step*output.width || pitch>pixel_limit/output.height) return false;
    const auto provider=CGImageGetDataProvider(image);
    if (!provider) return false;
    Owned bytes{CGDataProviderCopyData(provider)};
    if (!bytes.value || std::size_t(CFDataGetLength(bytes.value))<pitch*output.height) return false;
    const bool reverse=bits==32 && (CGImageGetBitmapInfo(image)&kCGBitmapByteOrderMask)==kCGBitmapByteOrder32Little;
    const auto source=CFDataGetBytePtr(bytes.value);
    for (unsigned y=0;y<output.height;++y) for (unsigned x=0;x<output.width;++x) {
        const auto p=source+y*pitch+x*step;
        const auto byte=[&](unsigned channel) { return p[reverse ? 3-channel : channel]; };
        const auto dest=output.bgra.data()+4*(y*output.width+x);
        const auto rgb=bits==32 && first ? 1u : 0u;
        dest[0]=byte(rgb+2);
        dest[1]=byte(rgb+1);
        dest[2]=byte(rgb);
        dest[3]=opaque ? 255 : byte(first ? 0 : 3);
    }
    return true;
}

Decode render(Bytes pixels,CFStringRef identifier,Image& image) {
    Owned data{CFDataCreateWithBytesNoCopy(kCFAllocatorDefault,pixels.data(),pixels.size(),kCFAllocatorNull)};
    if (!data.value) return Decode::Malformed;
    Owned source{CGImageSourceCreateWithData(data.value,nullptr)};
    if (!source.value || CGImageSourceGetStatus(source.value)!=kCGImageStatusComplete ||
        CGImageSourceGetCount(source.value)!=1 || !CGImageSourceGetType(source.value) ||
        !CFEqual(CGImageSourceGetType(source.value),identifier)) return Decode::Malformed;
    Owned bitmap{CGImageSourceCreateImageAtIndex(source.value,0,nullptr)};
    if (!bitmap.value || CGImageGetWidth(bitmap.value)!=image.width ||
        CGImageGetHeight(bitmap.value)!=image.height) return Decode::Malformed;
    image.bgra.resize(4*image.width*image.height);
    if (!straight(bitmap.value,image)) {
        // Indexed, grayscale and high-precision inputs use a bounded offscreen
        // CoreGraphics surface. No NSApplication or desktop surface is used.
        Owned space{CGColorSpaceCreateWithName(kCGColorSpaceSRGB)};
        if (!space.value) return Decode::Unsupported;
        const auto flags=CGBitmapInfo(kCGBitmapByteOrder32Little)|CGBitmapInfo(kCGImageAlphaPremultipliedFirst);
        Owned context{CGBitmapContextCreate(image.bgra.data(),image.width,image.height,8,4*image.width,space.value,flags)};
        if (!context.value) return Decode::Unsupported;
        CGContextSetBlendMode(context.value,kCGBlendModeCopy);
        CGContextDrawImage(context.value,CGRectMake(0,0,image.width,image.height),bitmap.value);
        for (std::size_t i=0;i<image.bgra.size();i+=4) {
            const unsigned a=image.bgra[i+3];
            if (a && a<255) for (unsigned c=0;c<3;++c)
                image.bgra[i+c]=Byte(std::min(255u,(image.bgra[i+c]*255+a/2)/a));
        }
    }
    return Decode::Success;
}

// https://developer.apple.com/documentation/imageio/cgimagedestinationcreatewithdataconsumer(_:_:_:_:)
// A bounded consumer receives the entire image before a single guest Write.
// Never let allocation exceptions propagate through the native C callback.
Encode encode(const Image& image,double dpi_x,double dpi_y,bool jpeg,bool gray,std::vector<Byte>& output) {
    const auto width=image.width,height=image.height;
    if (!width || !height || !std::isfinite(dpi_x) || !std::isfinite(dpi_y) || dpi_x<=0 || dpi_y<=0)
        return Encode::Invalid;
    if (width>dimension_limit || height>dimension_limit || width>pixel_limit/4/height) return Encode::TooLarge;
    if (image.bgra.size()!=4*width*height) return Encode::Invalid;
    struct Sink {
        std::vector<Byte> bytes;
        Encode status{Encode::Success};
    } sink;
    const CGDataConsumerCallbacks callbacks{
        [](void* context,const void* source,std::size_t count) noexcept -> std::size_t {
            auto& target=*static_cast<Sink*>(context);
            if (target.status!=Encode::Success) return 0;
            if (count>encoded_limit-target.bytes.size()) {
                target.status=Encode::TooLarge;
                return 0;
            }
            const auto bytes=static_cast<const Byte*>(source);
            try { if (count) target.bytes.insert(target.bytes.end(),bytes,bytes+count); }
            catch (...) { target.status=Encode::Failure; return 0; }
            return count;
        },nullptr
    };
    std::vector<Byte> monochrome;
    if (gray) {
        monochrome.resize(width*height);
        for (unsigned i=0;i<width*height;++i) {
            const auto p=image.bgra.data()+4*i;
            monochrome[i]=Byte((299*p[2]+587*p[1]+114*p[0]+500)/1000);
        }
    }
    const auto& bytes=gray ? monochrome : image.bgra;
    Owned consumer{CGDataConsumerCreate(&sink,&callbacks)};
    Owned space{gray ? CGColorSpaceCreateDeviceGray() : CGColorSpaceCreateWithName(kCGColorSpaceSRGB)};
    Owned source{CGDataProviderCreateWithData(nullptr,bytes.data(),bytes.size(),nullptr)};
    if (!consumer.value || !space.value || !source.value) return Encode::Failure;
    const auto flags=gray ? CGBitmapInfo(kCGImageAlphaNone) :
        CGBitmapInfo(kCGBitmapByteOrder32Little)|CGBitmapInfo(jpeg ? kCGImageAlphaNoneSkipFirst : kCGImageAlphaFirst);
    Owned bitmap{CGImageCreate(width,height,8,gray ? 8 : 32,gray ? width : width*4,space.value,flags,source.value,nullptr,false,
                               kCGRenderingIntentDefault)};
    const auto identifier=jpeg ? CFSTR("public.jpeg") : CFSTR("public.png");
    Owned destination{CGImageDestinationCreateWithDataConsumer(consumer.value,identifier,1,nullptr)};
    Owned x{CFNumberCreate(nullptr,kCFNumberDoubleType,&dpi_x)};
    Owned y{CFNumberCreate(nullptr,kCFNumberDoubleType,&dpi_y)};
    if (!bitmap.value || !destination.value || !x.value || !y.value) return Encode::Failure;
    constexpr double quality=0.9;
    Owned compression{jpeg ? CFNumberCreate(nullptr,kCFNumberDoubleType,&quality) : nullptr};
    if (jpeg && !compression.value) return Encode::Failure;
    const void* keys[]{kCGImagePropertyDPIWidth,kCGImagePropertyDPIHeight,kCGImageDestinationLossyCompressionQuality};
    const void* values[]{x.value,y.value,compression.value};
    Owned options{CFDictionaryCreate(nullptr,keys,values,jpeg ? 3 : 2,&kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks)};
    if (!options.value) return Encode::Failure;
    CGImageDestinationAddImage(destination.value,bitmap.value,options.value);
    const auto ok=CGImageDestinationFinalize(destination.value);
    if (sink.status!=Encode::Success) return sink.status;
    if (!ok || sink.bytes.empty()) return Encode::Failure;
    output=std::move(sink.bytes);
    return Encode::Success;
}
} // namespace

Decode decode_png(Bytes encoded,Image& output) {
    Image image;
    std::vector<Byte> pixels;
    auto status=validate(encoded,image.width,image.height,pixels);
    if (status!=Decode::Success) return status;
    status=render(pixels,CFSTR("public.png"),image);
    if (status==Decode::Success) output=std::move(image);
    return status;
}

Decode decode_jpeg(Bytes encoded,Surface& output) {
    Jpeg jpeg;
    auto status=validate_jpeg(encoded,jpeg);
    if (status!=Decode::Success) return status;
    Image image{jpeg.width,jpeg.height,{}};
    status=render(jpeg.bytes,CFSTR("public.jpeg"),image);
    if (status!=Decode::Success) return status;
    Surface surface;
    surface.layout=jpeg.components==1 ? Layout::Gray8 : Layout::Bgr24;
    surface.width=jpeg.width;
    surface.height=jpeg.height;
    surface.dpi_x=jpeg.dpi_x;
    surface.dpi_y=jpeg.dpi_y;
    surface.bytes.resize(jpeg.width*jpeg.height*jpeg.components);
    for (unsigned i=0;i<jpeg.width*jpeg.height;++i)
        std::copy_n(image.bgra.data()+4*i,jpeg.components,surface.bytes.data()+jpeg.components*i);
    output=std::move(surface);
    return Decode::Success;
}

Encode encode_png(const Image& image,double dpi_x,double dpi_y,std::vector<Byte>& output) {
    return encode(image,dpi_x,dpi_y,false,false,output);
}

Encode encode_jpeg(const Image& image,double dpi_x,double dpi_y,bool gray,std::vector<Byte>& output) {
    if (dpi_x>65535 || dpi_y>65535) return Encode::Invalid;
    std::vector<Byte> bytes;
    const auto status=encode(image,dpi_x,dpi_y,true,gray,bytes);
    if (status!=Encode::Success) return status;
    // Keep platform metadata and profiles out of the guest stream. Check
    // the encoded entropy and attach only the requested JFIF pixel density.
    Jpeg jpeg;
    if (validate_jpeg(bytes,jpeg)!=Decode::Success || jpeg.width!=image.width ||
        jpeg.height!=image.height || jpeg.components!=(gray ? 1u : 3u)) return Encode::Failure;
    const auto x=std::max(1l,std::lround(dpi_x)),y=std::max(1l,std::lround(dpi_y));
    jpeg.bytes[13]=1;
    jpeg.bytes[14]=Byte(x>>8);
    jpeg.bytes[15]=Byte(x);
    jpeg.bytes[16]=Byte(y>>8);
    jpeg.bytes[17]=Byte(y);
    output=std::move(jpeg.bytes);
    return Encode::Success;
}

} // namespace transmute::win64::imaging
