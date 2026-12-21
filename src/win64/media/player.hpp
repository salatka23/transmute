#pragma once

#include "win64/media/avi.hpp"
#include "win64/media/dib.hpp"
#include "win64/media/guest_file.hpp"
#include "win64/media/video_codec.hpp"
#include "win64/media/wave.hpp"

// Sound and pictures of a file, for players: MCI and the parts above it.
namespace transmute::win64::media {

// Pictures of an AVI file in order of time.
class Movie {
    avi::Stream stream_;
    std::unique_ptr<VideoDecoder> decoder_;
    Dib format_;
    std::int64_t shown_{-1}; // the frame in the decoder
public:
    std::shared_ptr<GuestFile> file;
    double rate{}; // frames per second

    // Null when no decoder knows the format.
    static std::unique_ptr<Movie> open(std::shared_ptr<GuestFile> file, const avi::Stream& stream);
    std::int64_t frames() const { return std::int64_t(stream_.chunks.size()); }
    Long width() const { return format_.h.width; }
    Long height() const { return Long(rows(format_.h)); }
    // The frame at an index, kept until the next call. Null when the
    // decoder has not produced any.
    const Picture* at(Context& x, std::int64_t index);
};

struct Clip {
    std::optional<Sound> sound;
    std::unique_ptr<Movie> movie;
    std::vector<Byte> format, data; // of a WAVE file as it is
};
enum class ClipError { none, not_found, invalid, unknown_format };
// WAVE and AVI files and, with `mpeg`, MPEG audio.
ClipError open_clip(Context& x, const std::u16string& path, Clip& out, bool mpeg);

std::optional<Sound> decode_mp3(std::span<const Byte> file);

// Paints a picture on a device context.
void paint(Context& x, Va dc, const Picture& picture, Area source, Area target);

} // namespace transmute::win64::media
