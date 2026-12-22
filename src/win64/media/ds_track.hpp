#pragma once

#include "win64/media/avi.hpp"
#include "win64/media/ds.hpp"

// The streams of a file as the splitters see them.
namespace transmute::win64::media::ds {

struct Piece {
    std::vector<Byte> data;
    Time start{}, stop{};
    std::int64_t first{}, last{}; // in frames or samples
    bool sync{true}, timed{true};
};

// Where the data of a stream is. Shared by the pin and its thread.
struct Track {
    std::vector<Format> formats;
    Time duration{};
    Dword largest{}; // bytes in a piece
    Dword spare{4};  // buffers beyond the first
    Guid count_format{}; // of time counted in frames or samples
    double count_unit{};
    unsigned code{}; // of the stream in an MPEG file

    virtual ~Track() = default;
    struct Cursor {
        virtual ~Cursor() = default;
        virtual bool next(const avi::ReadAt& in, Piece& out) = 0;
    };
    // From the piece that is needed to show `from`.
    virtual std::unique_ptr<Cursor> from(Time at) const = 0;
};
// With the names of their pins.
using Tracks = std::vector<std::pair<std::u16string, std::shared_ptr<Track>>>;

// An MPEG-1 system stream or MPEG audio.
Tracks open_mpeg(const avi::ReadAt& in, std::uint64_t size);

} // namespace transmute::win64::media::ds
