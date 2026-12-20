#include "win64/runtime/com_wic.hpp"
#include "wic_sample.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
using namespace transmute::win64::imaging;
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
    std::printf("ImageIO pixel oracle and %u rejected PNG inputs %.3f ms\n",
                rejected,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
