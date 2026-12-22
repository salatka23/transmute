#pragma once

#include "win64/media/mf_sink.hpp"

// What the sinks that present samples share: the sample grabber and the
// audio and video renderers.
namespace transmute::win64::media::mf {

constexpr Dword sink_fixed = 1, sink_rateless = 4, sink_needs_clock = 8, sink_prerolls = 0x10; // MEDIASINK_*

extern const Interface renderer_service_type, renderer_rate_type;

// A sink with services and limits for its rate.
struct Renderer : MediaSink {
    double rate{1};
    void rate_changed(Context&, float r) override { rate = r; }

    virtual Dword service(Context& x, const Guid& service, const Guid& interface, Va out);
    // The rates a renderer supports in both directions, or an error.
    virtual Dword rates(bool /*thin*/, float& slowest, float& fastest) {
        slowest = 0;
        fastest = std::numeric_limits<float>::max();
        return s_ok;
    }

    Va GetService(Context&), GetSlowestRate(Context&), GetFastestRate(Context&), IsRateSupported(Context&);
private:
    Va limit(Context& x, bool fastest);
};

// A stream that presents each sample when the clock gets to it. Its work
// is done in order on a queue of its own.
struct TimedStream : StreamSink {
    struct Item {
        Ptr sample;
        Dword marker{};
        Value context;
        std::optional<Time> time;
    };
    std::deque<Item> waiting;
    unsigned depth{1};  // samples it wants to have at hand
    unsigned asked{};   // requests not yet answered
    bool unclocked{};   // samples do not wait for the clock
    bool skips{};       // leaves out a sample when the one after it is due as well
    Time offset{};      // added to the time a sample is due

    // Presents what is due. May take its time.
    virtual void present(Context& x, Va sample) = 0;
    // Whether a marker has to wait for what was presented before it. It is asked again after `wake`.
    virtual bool holds(Context&, Dword /*marker*/) { return false; }
    // The clock's state and rate from the sink, once it is known.
    void wake(Context& x);
    // Drops the samples. Markers are answered with E_ABORT.
    void drop(Context& x);

    unsigned requests_at_start() override;
    void changed(Context& x, ClockState before, Time position) override;
    void closing(Context& x) override;
    Va ProcessSample(Context&) override;
    Va PlaceMarker(Context&) override;
    Va Flush(Context&) override;
private:
    Dword work_{};
    Va alarm_{};
    bool closed_{};
    void run(Context& x);
    bool passed(Context& x, const Renderer& owner) const;
};

// Makes a sink once and lets the program have it as often as it asks.
struct SinkActivate : Activate {
    bool shuts_sink{true}; // ShutdownObject shuts the sink down; it stays available. Otherwise the reverse.
    bool closed{};
    std::vector<const Interface*> interfaces() const override;
    Va ActivateObject(Context&) override;
    Va ShutdownObject(Context&) override;
    Va DetachObject(Context&) override { return e_not_impl; }
};

// How many pictures the video renderer behind a display control has shown.
Dword pictures_shown(Context& x, Va display_control);

} // namespace transmute::win64::media::mf
