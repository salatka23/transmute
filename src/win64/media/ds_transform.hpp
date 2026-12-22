#pragma once

#include "win64/media/ds.hpp"

#include <deque>

// Filters with one input and one output, such as decoders.
namespace transmute::win64::media::ds {

struct Transform;

struct TransformInput : InputPin {
    explicit TransformInput(std::u16string name) : InputPin(std::move(name), u"In") {}
    Transform& transform() const;
    Va QualityNotify(Context&) override { return s_ok; }
    Dword accept(Context& x, const Format& f) override;
    Dword joined(Context& x) override;
    Dword receive(Context& x, Va sample, SampleInfo& info) override;
    void format_changed(Context& x) override;
    Dword end_of_stream(Context& x) override;
    void begin_flush(Context& x) override;
    void end_flush(Context& x) override;
    void new_segment(Context& x) override;
};

struct TransformOutput : OutputPin, Passing {
    explicit TransformOutput(std::u16string name) : OutputPin(std::move(name), u"Out") {}
    Transform& transform() const;
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &quality_type, &passing_seeking_type, &position_type}; }
    Va passing_pin() override;
    // Upstream, or to whom the input pin was told to send it.
    Va QualityNotify(Context& x) override;
    std::vector<Format> formats(Context& x) override;
    Dword accept(Context& x, const Format& f) override;
    Dword query_accept(Context& x, const Format& f) override;
    void buffers(Properties& wanted) override;
};

struct Transform : Filter {
    std::shared_ptr<TransformInput> in;
    std::shared_ptr<TransformOutput> out;
    void setup(Context& x);
    virtual std::array<std::u16string, 2> pin_names() const { return {u"XForm In", u"XForm Out"}; }

    // S_OK for formats that can be read, and then for those that can be made of the one connected.
    virtual Dword takes(Context& x, const Format& f) = 0;
    virtual Dword makes(Context& x, const Format& f) = 0;
    virtual Dword claims(Context& x, const Format& f) { return makes(x, f); } // what QueryAccept says
    virtual std::vector<Format> proposals(Context& x) = 0;
    virtual void buffers(Properties& wanted) = 0;
    virtual void taken(Context&) {}    // `in` was connected
    // Streaming with both pins connected.
    virtual Dword begin(Context&) { return s_ok; }
    virtual void end(Context&) {}
    virtual Dword receive(Context& x, SampleInfo& info) = 0;
    virtual void drain(Context&) {}    // at the end of the stream
    virtual void flush() {}            // forgets what waits
    virtual bool passes_quality() const { return true; }

    // An empty sample, whose size is returned, and its memory. The consumer
    // may ask for another format with it.
    Dword fresh(Context& x, Ptr& sample, Va& data, Dword& room);
    // Another output format while streaming. S_OK when it was taken.
    virtual Dword change(Context&, const Format&) { return e_type_not_accepted; }

    Dword pausing(Context& x, State from) override;
    void stopping(Context& x) override;
    bool begun{};
    int busy{}; // calls of Receive and EndOfStream inside
};

template<class T> std::shared_ptr<Object> make_transform_filter(Context& x) {
    auto f = x.core.make<T>();
    f->setup(x);
    return f;
}

// Bytes of an elementary stream that come in pieces of any size, and the
// times of what begins in each piece.
struct Gathered {
    std::vector<Byte> data;
    std::deque<std::pair<std::size_t, Time>> times;
    void add(std::span<const Byte> more, std::optional<Time> time);
    // The time for what begins at `at`, once.
    std::optional<Time> take_time(std::size_t at);
    void drop(std::size_t bytes);
    void clear() { data.clear(), times.clear(); }
};

} // namespace transmute::win64::media::ds
