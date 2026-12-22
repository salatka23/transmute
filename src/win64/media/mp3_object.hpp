#pragma once

#include "win64/media/container.hpp"
#include "win64/media/ds.hpp"
#include "win64/media/host_codec.hpp"
#include "win64/media/sound.hpp"

// The MP3 decoder as a DirectX media object. It decodes only what the caller
// has room for and keeps the caller's buffer until all of it is decoded.
namespace transmute::win64::media {

extern const Interface mp3_object_type;
class Mp3MediaObject {
    std::optional<ds::Format> in_, out_;
    Wave from_, to_;
    SoundLayout layout_;
    Ptr buffer_;                // the caller's input
    std::vector<Byte> data_;    // not yet decoded
    std::vector<float> sound_;  // decoded, in the layout of the output
    std::unique_ptr<SoundDecoder> decoder_;
    std::unique_ptr<Resampler> slower_; // for half or a quarter of the rate
    mf::Time base_{};
    Va written_{};              // frames since `base_`

    std::optional<MpegAudioHeader> next_frame(); // drops what comes before it
    void decode(const MpegAudioHeader& h);
    void restart();
    Dword check_input(const ds::Format& f) const, check_output(const ds::Format& f) const;
    Va set_type(Context& x, bool output), current(Context& x, bool output) const, listed(Context& x, bool output) const;
    std::vector<ds::Format> formats(bool output) const;
protected:
    void release_buffer() { buffer_.reset(); }
public:
    virtual ~Mp3MediaObject() = default;
    Va GetStreamCount(Context&), GetInputStreamInfo(Context&), GetOutputStreamInfo(Context&), GetInputType(Context&), GetOutputType(Context&),
        SetInputType(Context&), SetOutputType(Context&), GetInputCurrentType(Context&), GetOutputCurrentType(Context&), GetInputSizeInfo(Context&),
        GetOutputSizeInfo(Context&), GetInputMaxLatency(Context&), SetInputMaxLatency(Context&), Flush(Context&), Discontinuity(Context&),
        AllocateStreamingResources(Context&), FreeStreamingResources(Context&), GetInputStatus(Context&), ProcessInput(Context&), ProcessOutput(Context&),
        Lock(Context&);
};

} // namespace transmute::win64::media
