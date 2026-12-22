#pragma once

#include "win64/media/ds.hpp"

// Sources that read files, and output pins that stream on a thread of their own.
namespace transmute::win64::media::ds {

struct FileKind {
    Guid major = major_stream, sub{};
    std::optional<Guid> source; // the filter registered to read it
};
// By the registry's patterns and extensions. Empty with `hr` set when the file cannot be read.
std::optional<FileKind> file_kind(Context& x, const std::u16string& path, Dword& hr);

// An output pin that sends a stream from `current` to `stop` whenever the
// filter leaves the stopped state, and again after each seek.
struct StreamingPin : OutputPin, Seeking, Positioned {
    struct Run { bool cancelled{}; };
    using OutputPin::OutputPin;
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &quality_type, &seeking_type, &position_type}; }

    // Sends samples until the end or until `run` is cancelled.
    virtual void stream(Context& x, const Run& run) = 0;

    Dword activate(Context& x) override;
    void deactivate(Context& x) override;
    Dword seek(Context& x, Dword flags) override;
    Dword rate_changed(Context& x) override;
    // The time of a moment of the stream for samples.
    Time sample_time(Time t) const { return Time(double(t - segment.start) / segment.rate); }
private:
    std::shared_ptr<Run> run_;
    Va thread_{};
    void launch(Context& x);
    void halt(Context& x);
};

} // namespace transmute::win64::media::ds
