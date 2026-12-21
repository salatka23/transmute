#pragma once

#include "win64/media/core.hpp"

// Audio formats and the conversions between them, written from the public
// format descriptions: PCM, Microsoft and IMA ADPCM, G.711, and MPEG layer 3
// and GSM 6.10 decoded by the platform's codecs. They work on host memory;
// acm.cpp gives them their driver interface.
namespace transmute::win64::media {

constexpr Word tag_pcm = 1, tag_adpcm = 2, tag_float = 3, tag_alaw = 6, tag_mulaw = 7, tag_ima = 0x11, tag_gsm = 0x31,
               tag_mp3 = 0x55, tag_extensible = 0xfffe;

struct Wave { // WAVEFORMATEX
    Word tag{}, channels{};
    Dword rate{}, average{};
    Word align{}, bits{};
    std::vector<Byte> extra;

    static Wave read(const Memory& m, Va address);
    static Wave parse(std::span<const Byte> bytes);
    static Wave pcm(Word channels, Dword rate, Word bits);
    std::vector<Byte> bytes() const; // always with cbSize
    // Tag 1 or 3, whichever way it is spelled.
    Word kind() const;
    bool operator==(const Wave&) const = default;
};

class AudioStream {
public:
    virtual ~AudioStream() = default;
    // Forgets what was converted before.
    virtual void reset() {}
    // Converts as much of `in` as makes at most `room` bytes. Without
    // `partial`, only whole blocks. Returns how much of `in` was used.
    virtual std::size_t convert(std::span<const Byte> in, std::size_t room, std::vector<Byte>& out) = 0;
};

struct AudioCodec {
    std::u16string_view name, description;
    Word product, maker;
    Dword support; // ACMDRIVERDETAILS_SUPPORTF_
    struct Tag { Word tag; std::u16string_view name; Dword size; };
    std::span<const Tag> tags;
    std::vector<Wave> (*formats)(Word tag);
    // The best format to convert `from` to, with a given tag if not zero.
    std::optional<Wave> (*suggest)(const Wave& from, Word tag);
    bool (*valid)(const Wave& format);
    std::unique_ptr<AudioStream> (*open)(const Wave& from, const Wave& to);

    const Tag* find(Word tag) const {
        for (const auto& t : tags) if (t.tag == tag) return &t;
        return nullptr;
    }
};
std::span<const AudioCodec> audio_codecs();
// Any conversion between two formats, through 16 bit PCM if needed.
std::unique_ptr<AudioStream> open_audio(const Wave& from, const Wave& to);
std::u16string format_text(const Wave& format);

// 32 bit float samples, interleaved, for mixing.
std::vector<float> to_float(const Wave& format, std::span<const Byte> data);

} // namespace transmute::win64::media
