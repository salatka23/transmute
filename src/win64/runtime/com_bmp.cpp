#include "win64/runtime/com_wic.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace transmute::win64::imaging {
namespace {
using Byte=std::uint8_t;
using Bytes=std::span<const Byte>;
using Word=std::uint32_t;
using Wide=std::uint64_t;
constexpr unsigned file_header=14,info_header=40,pixel_offset=file_header+info_header;

Word little16(Bytes data,std::size_t offset) {
    return Word(data[offset])|(Word(data[offset+1])<<8);
}
Word little32(Bytes data,std::size_t offset) {
    return little16(data,offset)|(little16(data,offset+2)<<16);
}
void store(std::vector<Byte>& data,std::size_t offset,Word value) {
    for (unsigned i=0;i<4;++i) data[offset+i]=Byte(value>>(8*i));
}
struct Channel {
    Word mask{},max{};
    unsigned shift{};
    bool bind(Word value,Word& used) {
        if (!value || (value&used)) return false;
        used|=mask=value;
        shift=std::countr_zero(value);
        max=value>>shift;
        return !(max&(max+1));
    }
    Byte operator()(Word pixel) const {
        return Byte((Wide((pixel&mask)>>shift)*255+max/2)/max);
    }
};
double density(Word value) {
    return value && value<=INT32_MAX ? value*0.0254 : 96.0;
}
} // namespace

// https://learn.microsoft.com/windows/win32/api/wingdi/ns-wingdi-bitmapinfoheader
// https://learn.microsoft.com/windows/win32/wic/bmp-format-overview
// Only uncompressed true-color DIBs. All offsets are from the file start;
// no embedded color profile, URL or auxiliary file is ever dereferenced.
Decode decode_bmp(Bytes data,Surface& output) {
    if (data.size()<2 || data[0]!='B' || data[1]!='M') return Decode::Unknown;
    if (data.size()>encoded_limit) return Decode::TooLarge;
    if (data.size()<pixel_offset) return Decode::Malformed;
    const auto size=little32(data,2),offset=little32(data,10),header=little32(data,file_header);
    if (little32(data,6) || size>data.size() || size<pixel_offset || offset>size) return Decode::Malformed;
    if (header!=40 && header!=108 && header!=124) return Decode::Unsupported;
    if (offset<file_header+header) return Decode::Malformed;
    const auto width=little32(data,18),signed_height=little32(data,22);
    const bool top_down=signed_height>INT32_MAX;
    const auto height=top_down ? 0u-signed_height : signed_height;
    if (!width || width>INT32_MAX || !height || little16(data,26)!=1) return Decode::Malformed;
    if (width>dimension_limit || height>dimension_limit || width>pixel_limit/4/height) return Decode::TooLarge;
    const auto depth=little16(data,28),compression=little32(data,30);
    if (depth!=24 && depth!=32) return Decode::Unsupported;
    const bool fields=compression==3;
    if (compression && !(fields && depth==32)) return Decode::Unsupported;
    const auto masks=fields && header==40 ? 12u : 0u;
    if (file_header+header+masks+Wide(little32(data,46))*4>offset) return Decode::Malformed;
    const auto row=width*(depth/8),pitch=(row+3u)&~3u;
    const auto available=size-offset,image_size=little32(data,34);
    if (pitch>available/height || (image_size && (image_size<pitch*height || image_size>available)))
        return Decode::Malformed;

    Channel b,g,r,a;
    bool use_alpha=false;
    if (fields) {
        Word used{};
        if (!r.bind(little32(data,54),used) || !g.bind(little32(data,58),used) ||
            !b.bind(little32(data,62),used)) return Decode::Malformed;
        // The extra byte in legacy BGRX is reserved, even when nonzero.
        if (header>=108 && little32(data,66)) {
            if (!a.bind(little32(data,66),used)) return Decode::Malformed;
            use_alpha=header==124;
        }
    }

    Surface result;
    result.width=width;
    result.height=height;
    result.dpi_x=density(little32(data,38));
    result.dpi_y=density(little32(data,42));
    result.layout=depth==24 ? Layout::Bgr24 : use_alpha ? Layout::Bgra32 : Layout::Bgr32;
    result.bytes.resize(row*height);
    for (Word y=0;y<height;++y) {
        auto* line=result.bytes.data()+y*row;
        const auto start=offset+(top_down ? y : height-1-y)*pitch;
        if (fields) {
            for (Word x=0;x<row;x+=4) {
                const auto color=little32(data,start+x);
                line[x]=b(color);
                line[x+1]=g(color);
                line[x+2]=r(color);
                line[x+3]=use_alpha ? a(color) : 0;
            }
        } else {
            std::copy_n(data.data()+start,row,line);
            if (depth==32) for (Word x=3;x<row;x+=4) line[x]=0;
        }
    }
    output=std::move(result);
    return Decode::Success;
}

Encode encode_bmp(const Image& image,double dpi_x,double dpi_y,bool bgr32,std::vector<Byte>& output) {
    const auto width=image.width,height=image.height;
    constexpr double limit=INT32_MAX*0.0254;
    if (!width || !height || !(dpi_x>0 && dpi_x<=limit && dpi_y>0 && dpi_y<=limit)) return Encode::Invalid;
    if (width>dimension_limit || height>dimension_limit || width>pixel_limit/4/height) return Encode::TooLarge;
    if (image.bgra.size()!=4*width*height) return Encode::Invalid;
    const auto bytes=bgr32 ? 4u : 3u,pitch=(width*bytes+3u)&~3u;
    if (pitch>(encoded_limit-pixel_offset)/height) return Encode::TooLarge;
    std::vector<Byte> data(pixel_offset+pitch*height);
    data[0]='B';
    data[1]='M';
    store(data,2,Word(data.size()));
    store(data,10,pixel_offset);
    store(data,14,info_header);
    store(data,18,width);
    store(data,22,height);
    data[26]=1;
    data[28]=Byte(bytes*8);
    store(data,34,pitch*height);
    store(data,38,Word(std::lround(dpi_x/0.0254)));
    store(data,42,Word(std::lround(dpi_y/0.0254)));
    for (Word y=0;y<height;++y) {
        const auto* source=image.bgra.data()+4*y*width;
        auto* line=data.data()+pixel_offset+(height-1-y)*pitch;
        for (Word x=0;x<width;++x) std::copy_n(source+4*x,3,line+bytes*x);
    }
    output=std::move(data);
    return Encode::Success;
}

} // namespace transmute::win64::imaging
