#pragma once

#include "win64/media/avi.hpp"
#include "win64/media/dib.hpp"
#include "win64/media/guest_file.hpp"
#include "win64/media/video_codec.hpp"
#include "win64/media/wave.hpp"

// Sound and pictures of a file, for players: MCI and the parts above it.
namespace transmute::win64::media {

// Pictures of a file in order of time.
class Movie {
public:
    std::shared_ptr<GuestFile> file;
    double rate{}; // frames per second

    virtual ~Movie() = default;
    // Of a stream of an AVI file. Null when no decoder knows the format.
    static std::unique_ptr<Movie> open(std::shared_ptr<GuestFile> file, const avi::Stream& stream);
    // Of MPEG-1 video (ISO/IEC 11172-2) without the packets around it.
    static std::unique_ptr<Movie> open_mpeg(std::vector<Byte> video);
    virtual std::int64_t frames() const = 0;
    virtual Long width() const = 0;
    virtual Long height() const = 0;
    // The frame at an index, kept until the next call. Null when the
    // decoder has not produced any.
    virtual const Picture* at(Context& x, std::int64_t index) = 0;
};

struct Clip {
    std::optional<Sound> sound;
    std::unique_ptr<Movie> movie;
    std::vector<Byte> format, data; // of a WAVE file as it is
};
enum class ClipError { none, not_found, invalid, unknown_format };
// WAVE and AVI files and, with `mpeg`, MPEG audio and MPEG-1 video.
ClipError open_clip(Context& x, const std::u16string& path, Clip& out, bool mpeg);

std::optional<Sound> decode_mp3(std::span<const Byte> file);
// MPEG-1 system streams, video and audio of any layer. False for anything else.
bool open_mpeg_clip(const avi::ReadAt& in, std::uint64_t size, Clip& out);

// Paints a picture on a device context.
void paint(Context& x, Va dc, const Picture& picture, Area source, Area target);

} // namespace transmute::win64::media
