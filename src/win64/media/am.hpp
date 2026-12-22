#pragma once

#include "win64/media/ds.hpp"

#include <deque>

// Multimedia streaming (amstream.dll): a program opens a file, asks for its
// pictures and sound as streams and has each brought up to date into buffers
// of its own, a DirectDraw surface or plain memory. Behind that is a graph
// whose last filter has one pin for each stream.
namespace transmute::win64::media::am {

using namespace ds;
using State = ds::State;

constexpr Dword ms_pending = 0x40001, ms_no_update = 0x40002, ms_end_of_stream = 0x40003;
constexpr Dword ms_error(Dword code) { return 0x80040400 | code; }
constexpr Dword e_sample_alloc = ms_error(1), e_purpose = ms_error(2), e_no_stream = ms_error(3), e_busy = ms_error(6), e_not_init = ms_error(7),
                e_not_streaming = ms_error(10);

enum : Dword { type_read, type_write, type_transform }; // STREAM_TYPE
enum : Dword { update_async = 1, update_continuous = 2 };
enum : Dword { status_no_update_ok = 1, status_wait = 2, status_abort = 4 };

// As published in mmstream.h, amstream.h, austream.h and ddstream.h.
constexpr Guid stream_guid(Dword first, Word second) { return guid(first, second, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}); }
constexpr Guid data_guid(Dword first, Word second) { return guid(first, second, 0x11d0, {0x82, 0x12, 0x00, 0xc0, 0x4f, 0xc3, 0x2c, 0x45}); }
constexpr Guid iid_multimedia = stream_guid(0xb502d1bc, 0x9a57), iid_stream_base = stream_guid(0xb502d1bd, 0x9a57), iid_stream_sample = stream_guid(0xb502d1be, 0x9a57);
constexpr Guid iid_am_multimedia = stream_guid(0xbebe595c, 0x9a6f), iid_am_stream = stream_guid(0xbebe595d, 0x9a6f), iid_stream_filter = stream_guid(0xbebe595e, 0x9a6f);
constexpr Guid iid_draw_stream = stream_guid(0xf4104fce, 0x9a70), iid_draw_sample = stream_guid(0xf4104fcf, 0x9a70);
constexpr Guid iid_audio_stream = data_guid(0xf7537560, 0xa3be), iid_audio_sample = data_guid(0x345fee00, 0xaba5), iid_memory_data = data_guid(0x327fc560, 0xaf60),
               iid_audio_data = data_guid(0x54c719c0, 0xaf60);
constexpr Guid class_multimedia = data_guid(0x49c47ce5, 0x9ba4), class_draw_stream = data_guid(0x49c47ce4, 0x9ba4), class_stream_filter = data_guid(0x49c47ce0, 0x9ba4),
               class_audio_stream = data_guid(0x8496e040, 0xaf4c), class_audio_data = data_guid(0xf2468580, 0xaf8a);
constexpr Guid purpose_guid(Dword first) { return guid(first, 0x9fda, 0x11d0, {0x8f, 0xdf, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}); }
constexpr Guid primary_video = purpose_guid(0xa35ff56a), primary_audio = purpose_guid(0xa35ff56b);

extern const Interface stream_filter_type, stream_base_type, media_stream_type, stream_sample_type;

struct Stream;

// The filter at the end of the graph.
struct StreamFilter : Filter, Passing {
    std::vector<Ptr> streams; // IAMMediaStream, some of them the program's own
    Va seekable{};            // the stream that answers for IMediaSeeking
    Va finished{};            // an event of the object that made this
    int ends{};               // how many streams have ended

    StreamFilter() { class_id = class_stream_filter; }
    std::vector<const Interface*> interfaces() const override { return {&stream_filter_type, &passing_seeking_type}; }
    bool offers(const Interface& i) const override { return &i != &passing_seeking_type || seekable; }

    // What the streams ask of it.
    void end_of_stream(Context& x);
    void flush(Context& x, bool ended_before);
    Dword wait_until(Context& x, Time t); // S_FALSE when a flush or a stop came first
    Dword now(Context& x, Va out);        // into what `out` points to

    Dword pausing(Context& x, State from) override;
    Dword running(Context& x) override;
    void stopping(Context& x) override;
    void closing(Context& x) override;
    Va passing_pin() override { return pin_.get(); }
    Dword unconnected() const override { return e_not_impl; }

    Va EnumPins(Context&) override, FindPin(Context&) override, JoinFilterGraph(Context&) override;
    Va AddMediaStream(Context&), GetMediaStream(Context&), EnumMediaStreams(Context&), SupportSeeking(Context&), ReferenceTimeToStreamTime(Context&),
        GetCurrentStreamTime(Context&), WaitUntil(Context&), Flush(Context&), EndOfStream(Context&);
private:
    struct Wait { Va clock{}, event{}, cookie{}; bool advised{}, cancelled{}, busy{}; };
    std::vector<std::shared_ptr<Wait>> waits_;
    Ptr pin_; // of `seekable`
    void cancel_waits(Context& x);
    void tell_streams(Context& x, State s);
    void check_ends(Context& x);
};

// A buffer that a stream fills with what comes next.
struct Sample : Object {
    std::shared_ptr<Stream> stream;
    Ptr held; // the reference on it
    Time start{}, stop{};
    Dword status{s_ok};
    bool continuous{}, updated{}, touched{}; // the last when something may have been written since Update

    std::vector<const Interface*> interfaces() const override = 0;
    // Whether the buffer can be filled.
    virtual Dword prepare(Context&) { return s_ok; }
    void closing(Context& x) override;
    // Called by the stream, which has taken it out of the queue.
    void complete(Context& x, Dword result);

    Va GetMediaStream(Context&), GetSampleTimes(Context&), Update(Context&), CompletionStatus(Context&);
private:
    Va done_{}; // set while no update is pending
    Va event_{}, routine_{}, routine_data_{}, thread_{};
    void settle_status(Context& x, Dword result);
};

struct Stream : Object {
    Guid purpose{};
    Dword type{};
    Va parent{}, filter{}, graph{}; // not counted
    State state{};
    Ptr peer; // when connected
    Format format;
    Segment segment;
    Ptr allocator;
    bool flushing{}, ended{};
    std::deque<std::shared_ptr<Sample>> waiting; // to be updated

    std::shared_ptr<StreamFilter> own_filter(Context& x) const { return x.core.as<StreamFilter>(filter); }
    Va face() const { return pointer(media_stream_type); }

    virtual Format proposed() = 0;
    virtual Dword accept(Context& x, const Format& f) = 0; // of a connection
    virtual void joined(Context&) {}
    virtual void parted(Context&) {}
    // There may be something for the waiting samples.
    virtual void serve(Context&) = 0;
    // Forgets data that was received.
    virtual void drop_data(Context&) {}
    virtual bool has_data() const { return false; }
    void disconnect(Context& x);
    void leave(const Sample& s) { std::erase_if(waiting, [&](const auto& w) { return w.get() == &s; }); }
    void closing(Context& x) override;

    // IAMMediaStream
    Va GetMultiMediaStream(Context&), GetInformation(Context&);
    virtual Va AllocateSample(Context&) { return e_not_impl; }
    virtual Va Initialize(Context&);
    Va SetState(Context&), JoinAMMultiMediaStream(Context&), JoinFilter(Context&), JoinFilterGraph(Context&);
    // IPin
    Va Connect(Context&) { return e_unexpected; }
    Va ReceiveConnection(Context&), Disconnect(Context&), ConnectedTo(Context&), ConnectionMediaType(Context&), QueryPinInfo(Context&), QueryDirection(Context&),
        QueryId(Context&);
    virtual Va QueryAccept(Context&) = 0;
    Va EnumMediaTypes(Context&), EndOfStream(Context&), BeginFlush(Context&), EndFlush(Context&), NewSegment(Context&);
    // IMemInputPin
    virtual Va GetAllocator(Context&);
    virtual Va NotifyAllocator(Context&);
    Va ReceiveMultiple(Context&), ReceiveCanBlock(Context&);
    virtual Va Receive(Context&) = 0;
    virtual bool blocks() const { return false; }
};
extern const Interface stream_pin_type, stream_input_type;

std::shared_ptr<Stream> make_audio_stream(Context& x);
std::shared_ptr<Stream> make_draw_stream(Context& x);
std::shared_ptr<Object> make_audio_data(Context& x);

} // namespace transmute::win64::media::am
