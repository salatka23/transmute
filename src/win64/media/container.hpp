#pragma once

#include "win64/media/mf.hpp"

// Files with sound and pictures, taken apart into packets: WAVE, AVI, MPEG
// audio, AAC, ASF and the MPEG-4 and QuickTime family. Written from the public
// descriptions of the formats. Media types are those of Media Foundation,
// which has conversions to every other kind.
namespace transmute::win64::media {

struct Packet {
    std::vector<Byte> data;
    mf::Time time{}, duration{};
    std::optional<mf::Time> decode_time;
    bool key{};
};

class Container {
public:
    struct Track {
        Dword id{};
        mf::Items type, about; // the media type, and attributes of the stream
        mf::Time duration{};
    };
    std::vector<Track> tracks;
    mf::Time duration{};
    std::u16string_view mime;

    virtual ~Container() = default;
    // The next packet of a track. False at its end.
    virtual bool read(Context& x, std::size_t track, Packet& out) = 0;
    // Moves every track to the last packet at or before a time that can be decoded on its own.
    virtual void seek(Context& x, mf::Time time) = 0;
};

// What the bytes say decides, not the name of the file.
std::unique_ptr<Container> open_container(Context& x, Va byte_stream);
std::unique_ptr<Container> open_mp4(Context& x, mf::StreamReader in);
std::unique_ptr<Container> open_asf(Context& x, mf::StreamReader in);

// Big endian fields of MPEG formats.
constexpr Dword be16(const Byte* p) { return Dword(p[0]) << 8 | p[1]; }
constexpr Dword be24(const Byte* p) { return Dword(p[0]) << 16 | Dword(p[1]) << 8 | p[2]; }
constexpr Dword be32(const Byte* p) { return Dword(p[0]) << 24 | Dword(p[1]) << 16 | Dword(p[2]) << 8 | p[3]; }
constexpr Va be64(const Byte* p) { return Va(be32(p)) << 32 | be32(p + 4); }

// A frame of MPEG audio, of any version and layer.
struct MpegAudioHeader {
    unsigned version{}, layer{}; // 1, 2 or 25 for 2.5; 1 to 3
    Dword rate{}, bitrate{}, size{}, samples{};
    Word channels{};
    static std::optional<MpegAudioHeader> parse(std::span<const Byte> at);
};
// MPEG-4 AudioSpecificConfig.
struct AacConfig {
    unsigned object_type{}, channels{};
    Dword rate{};
    static std::optional<AacConfig> parse(std::span<const Byte> bytes);
};
// The media type for AAC with its AudioSpecificConfig.
mf::Items aac_type(std::span<const Byte> config, const AacConfig& parsed, Dword bitrate);

} // namespace transmute::win64::media
