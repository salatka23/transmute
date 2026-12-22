#pragma once

#include "win64/media/core.hpp"

#include <map>

// Compressed sound and pictures through the public codecs of macOS:
// AudioToolbox and VideoToolbox. Works on host memory.
namespace transmute::win64::media {

enum class SoundFormat { aac, mpeg1, mpeg2, mpeg3, alac };

class SoundDecoder {
    struct State;
    std::unique_ptr<State> s_;
    SoundDecoder();
public:
    ~SoundDecoder();
    // `config` is the AudioSpecificConfig of AAC or the magic cookie of ALAC.
    static std::unique_ptr<SoundDecoder> open(SoundFormat format, Dword rate, Word channels, std::span<const Byte> config);
    Dword rate() const; // of the output, which spectral band replication doubles
    Word channels() const;
    // Appends the interleaved samples of one packet. False for damaged data.
    bool decode(std::span<const Byte> packet, std::vector<float>& out);
    void reset();
};

// AAC-LC without framing.
class SoundEncoder {
    struct State;
    std::unique_ptr<State> s_;
    SoundEncoder();
public:
    ~SoundEncoder();
    static std::unique_ptr<SoundEncoder> open(Dword rate, Word channels, Dword bitrate);
    static constexpr std::size_t frames = 1024; // in a packet
    // Takes interleaved samples; appends whole packets.
    bool encode(std::span<const float> in, std::vector<std::vector<Byte>>& out);
    void finish(std::vector<std::vector<Byte>>& out);
};

// A decoded picture: NV12 with rows as wide as the picture.
struct VideoFrame {
    Dword width{}, height{};
    std::vector<Byte> nv12;
    std::int64_t tag{}; // of the packet it came from
};

class HostVideoDecoder {
    struct State;
    std::unique_ptr<State> s_;
    HostVideoDecoder();
public:
    ~HostVideoDecoder();
    // `codec` is a CMVideoCodecType. The atoms are those of a sample entry, such as avcC.
    static std::unique_ptr<HostVideoDecoder> open(Dword codec, Dword width, Dword height, const std::map<std::string, std::vector<Byte>>& atoms);
    // Goes on with other parameter sets. False when that needs a new decoder.
    bool change(Dword codec, Dword width, Dword height, const std::map<std::string, std::vector<Byte>>& atoms);
    // One access unit. Null when it yields no picture.
    std::optional<VideoFrame> decode(std::span<const Byte> packet, std::int64_t tag);
};

struct VideoPacket {
    std::vector<Byte> data; // Annex B, with parameter sets before key frames
    std::int64_t time{}, duration{}, decode_time{};
    bool key{};
};
class HostVideoEncoder {
    struct State;
    std::unique_ptr<State> s_;
    HostVideoEncoder();
public:
    ~HostVideoEncoder();
    struct Settings {
        Dword width{}, height{}, rate{30}, scale{1}, bitrate{}, profile{77}, keyframes{};
    };
    static std::unique_ptr<HostVideoEncoder> open(const Settings& settings); // H.264
    bool encode(std::span<const Byte> nv12, std::int64_t time, std::int64_t duration, std::vector<VideoPacket>& out);
    void finish(std::vector<VideoPacket>& out);
    // SPS and PPS in Annex B form, known after the first picture.
    std::vector<Byte> header() const;
};

} // namespace transmute::win64::media
