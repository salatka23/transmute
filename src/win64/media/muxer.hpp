#pragma once

#include "win64/media/avi.hpp"
#include "win64/media/container.hpp"

// Files put together from packets: the counterpart of container.hpp.
namespace transmute::win64::media {

enum class FileKind { wave, avi, mp3, adts, mp4, mp4_mobile, mp4_fragments };

class Muxer {
public:
    using WriteAt = avi::WriteAt;
    virtual ~Muxer() = default;
    // The streams, before the first packet.
    virtual void open(std::vector<mf::Items> types) = 0;
    // Packets come in the order of decoding within their stream. False when writing fails.
    virtual bool add(const WriteAt& out, std::size_t track, Packet packet) = 0;
    // Completes the file.
    virtual bool finish(const WriteAt& out) = 0;
};
std::unique_ptr<Muxer> make_muxer(FileKind kind);
// Whether a file of this kind can hold such a stream.
bool can_hold(FileKind kind, const mf::Items& type);

std::unique_ptr<Muxer> make_mp4_muxer(FileKind kind);

} // namespace transmute::win64::media
