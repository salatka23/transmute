#include "win64/runtime/com_wic.hpp"
#include "wic_sample.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
using namespace transmute::win64::imaging;

unsigned check_bmp() {
    using Bytes=std::vector<std::uint8_t>;
    // Two 24-bit rows, 2 bytes padding per row, positive bottom-up height.
    const Bytes fixture{
        'B','M',70,0,0,0,0,0,0,0,54,0,0,0,
        40,0,0,0,2,0,0,0,2,0,0,0,1,0,24,0,
        0,0,0,0,16,0,0,0,0xa0,15,0,0,0xd0,7,0,0,
        0,0,0,0,0,0,0,0,7,8,9,10,11,12,0,0,1,2,3,4,5,6,0,0};
    Surface output;
    const Bytes pixels{1,2,3,4,5,6,7,8,9,10,11,12};
    if (decode_bmp(fixture,output)!=Decode::Success || output.width!=2 || output.height!=2 ||
        output.layout!=Layout::Bgr24 || output.bytes!=pixels)
        throw std::runtime_error("valid padded BMP failed");
    unsigned rejected{};
    const auto refuse=[&](std::span<const std::uint8_t> data) {
        if (decode_bmp(data,output)==Decode::Success || output.bytes!=pixels || output.layout!=Layout::Bgr24)
            throw std::runtime_error("damaged BMP accepted or output changed");
        ++rejected;
    };
    for (unsigned n=0;n<fixture.size();++n) refuse(std::span(fixture).first(n));
    for (unsigned offset : {2,6,10,14,18,26,28,30,34,46}) {
        auto broken=fixture;
        std::fill_n(broken.begin()+offset,4,0xff);
        refuse(broken);
    }
    // A height of 0xffffffff is valid and means one top-down scanline.
    auto single=fixture;
    std::fill_n(single.begin()+22,4,0xff);
    Surface top_down;
    if (decode_bmp(single,top_down)!=Decode::Success || top_down.height!=1 ||
        top_down.bytes!=Bytes{7,8,9,10,11,12})
        throw std::runtime_error("valid top-down BMP with signed height -1");
    single[22]=single[23]=single[24]=0;
    single[25]=0x80;
    refuse(single);
    // Valid 32-bit BI_BITFIELDS with external masks, RGB565 in the low word.
    auto masked=fixture;
    masked[10]=66;
    masked[18]=masked[22]=1;
    masked[28]=32;
    masked[30]=3;
    masked[34]=4;
    const Bytes tail{0x1f,0,0,0,0xe0,7,0,0,0,0xf8,0,0,0xff,7,0,0};
    std::copy(tail.begin(),tail.end(),masked.begin()+54);
    auto gap=masked;
    gap[54]=0x1d;
    refuse(gap);
    if (decode_bmp(masked,output)!=Decode::Success || output.layout!=Layout::Bgr32 ||
        output.bytes!=Bytes{0,255,255,0})
        throw std::runtime_error("external BMP bitfield scaling");
    const Image image{2,2,{1,2,3,7,4,5,6,8,7,8,9,0,10,11,12,255}};
    Bytes encoded{1,2,3};
    if (encode_bmp(image,-1,96,false,encoded)!=Encode::Invalid ||
        encode_bmp(Image{1,1,{1}},96,96,false,encoded)!=Encode::Invalid ||
        encode_bmp(Image{8192,8192,{}},96,96,false,encoded)!=Encode::TooLarge || encoded!=Bytes{1,2,3})
        throw std::runtime_error("invalid BMP encoder input modified output");
    if (encode_bmp(image,101.6,50.8,false,encoded)!=Encode::Success || encoded!=fixture)
        throw std::runtime_error("24-bit BMP bytes");
    if (encode_bmp(image,101.6,50.8,true,encoded)!=Encode::Success || encoded.size()!=70 || encoded[28]!=32 ||
        Bytes(encoded.begin()+54,encoded.end())!=Bytes{7,8,9,0,10,11,12,0,1,2,3,0,4,5,6,0})
        throw std::runtime_error("32-bit BMP leaked reserved alpha");
    return rejected;
}

unsigned check_jpeg() {
    using Bytes=std::vector<std::uint8_t>;
    // Two grayscale MCUs separated by a restart, DC difference zero,
    // AC end-of-block and six one bits of fill per entropy-coded segment.
    Bytes sample{0xff,0xd8,0xff,0xdb,0,67,0};
    sample.insert(sample.end(),64,1);
    sample.insert(sample.end(),{0xff,0xc0,0,11,8,0,8,0,16,1,1,0x11,0,0xff,0xc4,0,38});
    for (auto type : {0,16}) {
        sample.push_back(std::uint8_t(type));
        sample.push_back(1);
        sample.insert(sample.end(),16,0);
    }
    sample.insert(sample.end(),{0xff,0xdd,0,4,0,1,0xff,0xda,0,8,1,1,0,0,63,0,
                                0x3f,0xff,0xd0,0x3f,0xff,0xd9});
    Surface surface;
    const Bytes neutral(128,128);
    if (decode_jpeg(sample,surface)!=Decode::Success || surface.layout!=Layout::Gray8 ||
        surface.width!=16 || surface.height!=8 || surface.bytes!=neutral)
        throw std::runtime_error("valid restart-coded grayscale JPEG");
    unsigned rejected{};
    const auto refuse=[&](std::span<const std::uint8_t> bytes) {
        if (decode_jpeg(bytes,surface)==Decode::Success || surface.bytes!=neutral || surface.width!=16)
            throw std::runtime_error("damaged JPEG reached the decoder or changed output");
        ++rejected;
    };
    for (unsigned n=0;n<sample.size();++n) refuse(std::span(sample).first(n));
    for (unsigned offset : {6,5,4,3}) {
        auto broken=sample;
        broken[broken.size()-offset]^=1;
        refuse(broken);
    }
    auto excess=sample;
    excess.insert(excess.end()-2,1,0x7f);
    refuse(excess);
    excess=sample;
    excess[7]=0;
    refuse(excess);
    const auto image=Image{8,8,Bytes(256,128)};
    Bytes encoded{1,2};
    if (encode_jpeg(image,65536,96,true,encoded)!=Encode::Invalid ||
        encode_jpeg(Image{8192,8192,{}},96,96,false,encoded)!=Encode::TooLarge || encoded!=Bytes{1,2})
        throw std::runtime_error("invalid JPEG encoding request");
    for (bool gray : {true,false}) {
        const auto count=gray ? 64u : 192u;
        if (encode_jpeg(image,144,72,gray,encoded)!=Encode::Success ||
            decode_jpeg(encoded,surface)!=Decode::Success || surface.bytes!=Bytes(count,128) ||
            surface.width!=8 || surface.height!=8 || surface.dpi_x!=144 || surface.dpi_y!=72)
            throw std::runtime_error("JPEG channel or resolution round trip");
    }
    return rejected;
}

int main() try {
    const auto start=std::chrono::steady_clock::now();
    Image result;
    const std::vector<std::uint8_t> known{
        0,0,255,255,0,255,0,255,255,0,0,255,86,52,18,255,153,102,51,128,55,66,77,0};
    if (decode_png(sample,result)!=Decode::Success || result.width!=3 || result.height!=2 || result.bgra!=known)
        throw std::runtime_error("valid PNG failed");
    unsigned rejected{};
    const auto refuse=[&](std::span<const std::uint8_t> data) {
        if (decode_png(data,result)==Decode::Success || result.width!=3 || result.height!=2 || result.bgra!=known)
            throw std::runtime_error("accepted a corrupted image or changed the output");
        ++rejected;
    };
    for (unsigned n=0;n<sizeof(sample);++n) refuse(std::span(sample,n));
    std::vector<std::uint8_t> bytes(std::begin(sample),std::end(sample));
    for (auto& b : bytes) for (unsigned mask=1;mask<256;mask<<=1) {
        b^=mask;
        refuse(bytes);
        b^=mask;
    }
    refuse(oversize);
    // Private chunks with independent CRCs from zlib.crc32(type + payload).
    const auto insert=[&](std::initializer_list<std::uint8_t> chunk) {
        auto image=bytes;
        image.insert(image.begin()+33,chunk.begin(),chunk.end());
        return image;
    };
    const auto ancillary=insert({0,0,0,0,'q','w','E','R',0xab,0x12,0xed,0xa8});
    if (decode_png(ancillary,result)!=Decode::Success || result.bgra!=known)
        throw std::runtime_error("valid PNG with private ancillary metadata failed");
    const auto critical=insert({0,0,0,0,'Q','w','E','R',0x0b,0x20,0x42,0x96});
    if (decode_png(critical,result)!=Decode::Unsupported)
        throw std::runtime_error("unknown critical chunk reached ImageIO");
    refuse(critical);
    refuse(insert({0,0,0,8,'a','c','T','L',0,0,0,1,0,0,0,0,0xb4,0x2d,0xe9,0xa0}));
    // 8192 x 2048 RGBA16 fits the final 8-bit surface but the intermediate
    // image would exceed the 64 MiB decoder budget.
    constexpr std::uint8_t boundary[]{0,0,0x20,0,0,0,8,0,16,6,0,0,0,0xde,0x68,0x61,0xe1};
    std::copy(std::begin(boundary),std::end(boundary),bytes.begin()+16);
    if (decode_png(bytes,result)!=Decode::TooLarge)
        throw std::runtime_error("RGBA16 intermediate size limit not enforced");
    refuse(bytes);
    bytes.resize(encoded_limit+1);
    refuse(bytes);
    std::vector<std::uint8_t> encoded{1,2,3};
    if (encode_png(result,0,96,encoded)!=Encode::Invalid ||
        encode_png(Image{1,1,{1}},96,96,encoded)!=Encode::Invalid ||
        encode_png(Image{8192,8192,{}},96,96,encoded)!=Encode::TooLarge ||
        encoded!=std::vector<std::uint8_t>{1,2,3})
        throw std::runtime_error("invalid PNG encode inputs changed output");
    Image recovered;
    if (encode_png(result,96,96,encoded)!=Encode::Success || decode_png(encoded,recovered)!=Decode::Success ||
        recovered.width!=3 || recovered.height!=2 || recovered.bgra!=known)
        throw std::runtime_error("straight-alpha round trip failed");
    const auto bmp_rejected=check_bmp();
    const auto jpeg_rejected=check_jpeg();
    std::printf("Pixel oracles and %u rejected PNG / %u BMP / %u JPEG inputs %.3f ms\n",
                rejected,bmp_rejected,jpeg_rejected,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
