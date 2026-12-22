#pragma once

#include "win64/media/ds.hpp"

// Filters at the end of a stream.
namespace transmute::win64::media::ds {

struct Renderer;

struct RendererInput : InputPin {
    using InputPin::InputPin;
    Renderer& renderer() const;
    Dword accept(Context& x, const Format& f) override;
    std::vector<Format> formats(Context& x) override;
    Dword joined(Context& x) override;
    void parted(Context& x) override;
    Dword receive(Context& x, Va sample, SampleInfo& info) override;
    Dword end_of_stream(Context& x) override;
    void begin_flush(Context& x) override;
    void end_flush(Context& x) override;
    void format_changed(Context& x) override;
    Va Receive(Context& x) override;
    Dword activate(Context& x) override;
    void deactivate(Context& x) override;
};

struct Renderer : Filter, Passing {
    std::shared_ptr<RendererInput> in;
    Va passing_pin() override { return in ? in->Object::pointer(pin_type) : 0; }
    Va filter_quality{};

    virtual Dword takes(Context& x, const Format& f) = 0;
    virtual std::vector<Format> wants(Context&) { return {}; }
    virtual Dword taken(Context&) { return s_ok; } // the connection or its format changed
    virtual void lost(Context&) {}
    // A sample while streaming. `arrive` is to be called when it can be seen or heard.
    virtual Dword receive(Context& x, SampleInfo& info) = 0;
    // What the pin says to samples it does not take in this state.
    virtual Dword refused(Dword hr) const { return hr; }
    virtual Dword after_end() const = 0;
    // The end of the stream, while running: calls `complete` when all before it was rendered.
    virtual void finish(Context& x) = 0;
    // Streaming begins, runs, stops running and ends. Then nothing is left of the samples.
    virtual Dword begin(Context&) { return s_ok; }
    virtual void run(Context&) {}
    virtual void halt(Context&) {}
    virtual void end(Context&) {}
    // Forgets the samples it has. Whoever waits in `receive` leaves.
    virtual void flush(Context&) = 0;
    virtual bool waits_after_flush() const { return false; }
    virtual bool commits() const { return true; } // the allocator while it streams

    void setup(Context& x, std::u16string pin_name, std::u16string pin_id);
    void arrive(Context& x);
    void leave_ready(Context& x); // there is no sample any more
    void complete(Context& x);
    bool streaming() const { return state != State::stopped && !in->flushing; }

    Dword pausing(Context& x, State from) override;
    Dword running(Context& x) override;
    void stopping(Context& x) override;
    Dword settled(Context& x, Dword milliseconds) override;
    void closing(Context& x) override;

    // IQualityControl of the filter: where the messages of its pin go.
    Va QualityNotify(Context&) { return s_ok; }
    Va QualitySetSink(Context& x) { return filter_quality = x.arg(1), s_ok; }

    bool arrived{}, completed{}, begun{};
    Va arrival{}; // an event for the first
    int busy{};
};

// A renderer that has one sample at a time and keeps it until its time has come.
struct TimedRenderer : Renderer {
    std::optional<Time> position, last_stop; // of the last sample
    unsigned generation{}, runs{}; // of samples; of the state of running
    Va change{}; // an event for either

    // A sample arrived, and its time came. One that is late needs no work.
    virtual Dword arrived_sample(Context&, SampleInfo&) { return s_ok; }
    virtual void due(Context&, SampleInfo&, std::optional<Time> /*late*/) {}
    virtual void forget() { position.reset(), last_stop.reset(); }

    void setup(Context& x, std::u16string pin_name, std::u16string pin_id);
    void closing(Context& x) override;
    Dword begin(Context&) override { return forget(), s_ok; }
    void run(Context& x) override;
    void halt(Context& x) override;
    void flush(Context& x) override;
    bool waits_after_flush() const override { return true; }
    Dword refused(Dword hr) const override { return hr == e_wrong_state || hr == s_false ? Dword(e_fail) : hr; }
    Dword after_end() const override { return e_unexpected; }
    Dword receive(Context& x, SampleInfo& info) override;
    void finish(Context& x) override;
    // The sample that is shown tells the position better than those who are ahead.
    Va GetCurrentPosition(Context& x) override;
};
extern const Interface filter_quality_type;

template<class T, class... A> std::shared_ptr<Object> make_renderer(Context& x, A... args) {
    auto f = x.core.make<T>(args...);
    f->setup(x);
    return f;
}

} // namespace transmute::win64::media::ds
