#pragma once

#include "win64/media/dib.hpp"

// The software video codecs that Windows installs: Microsoft RLE, Microsoft
// Video 1, Cinepak and packed or planar YUV, written from the public format
// descriptions. They work on host memory; vfw.cpp gives them their driver
// interface.
namespace transmute::win64::media {

class VideoDecoder {
public:
    virtual ~VideoDecoder() = default;
    // Decodes one compressed picture into `frame`, which keeps the previous
    // picture for formats that store differences. False for damaged data.
    virtual bool decode(std::span<const Byte> data) = 0;
    Picture frame;
};

struct VideoEncoder {
    Dword compression;
    unsigned bits;
    bool (*takes)(const Dib& input); // which uncompressed pictures
    Dword (*limit)(const BitmapHeader& input); // for the size of the result
    // Encodes `next`; with `previous`, in the same format, only what differs
    // from it. `quality` is 0 to 10000. A `size` other than zero is a limit
    // to aim at by giving up quality.
    std::vector<Byte> (*encode)(const Dib& input, std::span<const Byte> next, std::span<const Byte> previous, Dword quality,
                                Dword size);
};

struct VideoCodec {
    Dword handler;             // as registered, in lower case
    Dword identity;            // as reported by ICM_GETINFO
    std::u16string_view name, description, driver;
    Dword flags;               // VIDCF_
    // Whether this compressed format can be decoded.
    bool (*reads)(const Dib& input);
    // Bit depth the decoder offers first.
    unsigned (*native_bits)(const Dib& input);
    std::unique_ptr<VideoDecoder> (*open)(const Dib& input);
    Long grid;                 // pictures are cut to multiples of this size
    bool accepts_top_down;     // for the output
    const VideoEncoder* encoder{};
};

// In the order they are asked for a format. The first is the default.
std::span<const VideoCodec> video_codecs();
const VideoCodec* find_codec(Dword handler);
// A decoder for a format in a file, without going through a driver.
std::unique_ptr<VideoDecoder> open_decoder(const Dib& input);

} // namespace transmute::win64::media
