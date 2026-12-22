#pragma once

#include "win64/media/mf.hpp"
#include "win64/media/muxer.hpp"

// What media sinks have in common.
namespace transmute::win64::media::mf {

struct StreamSink;
extern const Interface media_sink_type, clock_sink_type, stream_sink_type, sink_handler_type;

// IMFMediaSink and IMFClockStateSink.
struct MediaSink : Object, Events {
    std::vector<std::shared_ptr<StreamSink>> streams; // each with a reference
    Ptr clock;                                        // an IMFPresentationClock
    ClockState state{};

    virtual Dword characteristics() const = 0;
    // The streams tell of a clock's changes after this.
    virtual void changed(Context&, ClockState /*before*/, Time /*position*/) {}
    virtual void rate_changed(Context&, float) {}
    virtual Dword add_stream(Context&, Dword /*id*/, Va /*type*/, std::shared_ptr<StreamSink>&) { return e_sinks_fixed; }
    virtual Dword remove_stream(Context&, Dword /*id*/) { return e_sinks_fixed; }
    virtual void shutting(Context&) {}
    // Whether a change of the clock is possible in this state.
    virtual Dword permits(ClockState /*next*/) const { return s_ok; }
    // Sinks differ in what they look at first after their shutdown.
    virtual bool pointer_first() const { return false; }
    virtual Dword clock_set(Context&) { return s_ok; }
    void closing(Context& x) override;
    void append(const std::shared_ptr<StreamSink>& stream, Dword id, Ptr type);
    StreamSink* stream(Dword id) const;

    Va GetCharacteristics(Context&), AddStreamSink(Context&), RemoveStreamSink(Context&), GetStreamSinkCount(Context&), GetStreamSinkByIndex(Context&),
        GetStreamSinkById(Context&), SetPresentationClock(Context&), GetPresentationClock(Context&), Shutdown(Context&);
    Va OnClockStart(Context&), OnClockStop(Context&), OnClockPause(Context&), OnClockRestart(Context&), OnClockSetRate(Context&);
private:
    Va move(Context& x, ClockState next, Dword event, Time position);
};

// IMFStreamSink and the IMFMediaTypeHandler that belongs to it.
struct StreamSink : Object, Events {
    std::weak_ptr<MediaSink> sink;
    Dword id{};
    Ptr type; // the current one
    bool removed{}, outlives_sink{}; // outlives: it answers after the sink was shut down
    std::vector<const Interface*> interfaces() const override { return {&stream_sink_type, &sink_handler_type}; }
    void closing(Context& x) override { type.reset(); dispose(x); }

    // How many samples it asks for when the clock starts.
    virtual unsigned requests_at_start() { return 1; }
    Dword down_error() const override { return removed ? e_sink_removed : e_shutdown; }
    virtual void changed(Context&, ClockState /*before*/, Time /*position*/) {}
    virtual Dword accepts(Context& x, Va media_type);
    virtual Dword type_set(Context&) { return s_ok; }

    Va GetMediaSink(Context&), GetIdentifier(Context&), GetMediaTypeHandler(Context&);
    virtual Va ProcessSample(Context&) = 0;
    virtual Va PlaceMarker(Context&) = 0;
    virtual Va Flush(Context&) = 0;

    virtual Va IsMediaTypeSupported(Context&);
    virtual Va GetMediaTypeCount(Context&);
    virtual Va GetMediaTypeByIndex(Context&);
    virtual Va SetCurrentMediaType(Context&);
    virtual Va GetCurrentMediaType(Context&);
    virtual Va GetMajorType(Context&);
    // What every method answers when the stream is gone.
    Dword gone() const { return removed ? e_sink_removed : Dword(s_ok); }
};

// A sink that writes a file. Its streams have the numbers 1 and on.
struct SinkStream { Dword id; Va type; };
Dword make_file_sink(Context& x, FileKind kind, Va byte_stream, std::span<const SinkStream> streams, Ptr& out);

} // namespace transmute::win64::media::mf
