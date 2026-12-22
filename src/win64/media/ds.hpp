#pragma once

#include "win64/media/audio_codec.hpp"
#include "win64/media/ds_guids.hpp"

// DirectShow: filters that pass samples from pin to pin, and the graph that
// owns them. Filters here talk to each other through COM like any others, as
// a program can put its own between them.
namespace transmute::win64::media::ds {

using Time = std::int64_t; // in units of 100 ns
constexpr Time second = 10'000'000;
constexpr Time endless = 0x7fffffffffffffff;

constexpr Dword vfw_error(Dword code) { return 0x80040000 | code; }
constexpr Dword e_bad_media_type = vfw_error(0x200), e_need_owner = vfw_error(0x202), e_out_of_sync = vfw_error(0x203),
                e_already_connected = vfw_error(0x204), e_no_types = vfw_error(0x206), e_no_acceptable_types = vfw_error(0x207),
                e_direction = vfw_error(0x208), e_not_connected = vfw_error(0x209), e_no_allocator = vfw_error(0x20a),
                e_runtime = vfw_error(0x20b), e_overflow = vfw_error(0x20d), e_bad_align = vfw_error(0x20e),
                e_committed = vfw_error(0x20f), e_outstanding = vfw_error(0x210), e_not_committed = vfw_error(0x211),
                e_size_not_set = vfw_error(0x212), e_no_clock = vfw_error(0x213), e_no_interface_pin = vfw_error(0x215),
                e_not_found = vfw_error(0x216), e_cannot_connect = vfw_error(0x217), e_cannot_render = vfw_error(0x218),
                e_not_stopped = vfw_error(0x224), e_not_running = vfw_error(0x226), e_wrong_state = vfw_error(0x227),
                e_type_not_accepted = vfw_error(0x22a), e_duplicate_name = vfw_error(0x22d), e_timeout = vfw_error(0x22e),
                e_invalid_format = vfw_error(0x22f), e_circular = vfw_error(0x231), e_unknown_file = vfw_error(0x240),
                e_no_source_filter = vfw_error(0x241), e_no_sample_time = vfw_error(0x249), e_no_media_time = vfw_error(0x251),
                e_no_time_format = vfw_error(0x261), e_unsupported_stream = vfw_error(0x265), e_no_transport = vfw_error(0x266),
                e_no_audio_hardware = vfw_error(0x256), e_not_in_graph = vfw_error(0x25f), e_no_frame_step = vfw_error(0x28e);
constexpr Dword s_duplicate_name = 0x4022d, s_intermediate = 0x40237, s_partial_render = 0x40242, s_cant_cue = 0x40268,
                s_no_stop_time = 0x40270, s_video_not_rendered = 0x40257, s_audio_not_rendered = 0x40258, s_no_more_items = 0x40103,
                s_estimated = 0x40260;

// Events a graph passes to the program.
enum : Dword { ec_complete = 1, ec_user_abort = 2, ec_error_abort = 3, ec_time = 4, ec_repaint = 5, ec_need_restart = 0x14, ec_window_destroyed = 0x15,
               ec_length_changed = 0x1e, ec_clock_unset = 0x51, ec_display_changed = 0x16, ec_clock_changed = 0x0d, ec_paused = 0x0e, ec_video_size = 0x0a,
               ec_quality = 0x0b, ec_step_complete = 0x24, ec_graph_changed = 0x50, ec_activate = 0x13, ec_shutting_down = 0x0c };

// ---- Media types -------------------------------------------------------

struct Format { // AM_MEDIA_TYPE
    static constexpr std::size_t bytes = 88;
    Guid major{}, sub{}, kind{}; // `kind` says what `block` holds
    Dword fixed{1}, temporal{}, sample_size{1};
    std::vector<Byte> block;
    std::array<Dword, 2> gaps{}; // between the fields, kept for programs that compare all bytes

    static Format read(const Memory& m, Va address);
    // Writes the type with a block from CoTaskMemAlloc.
    void write(Context& x, Va address) const;
    Va allocate(Context& x) const; // with the structure too
    // Whether a type that may leave out parts allows this one.
    bool matches(const Format& pattern) const;
    // The pattern leaves nothing out that matters.
    bool complete() const { return major != null_guid && kind != null_guid; }
    bool operator==(const Format& o) const {
        return major == o.major && sub == o.sub && kind == o.kind && fixed == o.fixed && temporal == o.temporal && sample_size == o.sample_size && block == o.block;
    }
};
void free_format(Context& x, Va address, bool structure);

// The picture of a video type: where its BITMAPINFOHEADER is and what comes before it.
struct VideoFormat {
    std::array<Long, 4> source{}, target{}; // left, top, right, bottom
    Dword bit_rate{}, error_rate{};
    Time frame_time{};
    std::optional<std::pair<Dword, Dword>> aspect; // VIDEOINFOHEADER2 only
    Dword interlace{};
    BitmapHeader bitmap;
    std::vector<Byte> tail; // palette, masks or codec data
    static std::optional<VideoFormat> parse(const Format& format);
    // `kind` is FORMAT_VideoInfo or FORMAT_VideoInfo2.
    std::vector<Byte> block(const Guid& kind = format_video) const;
    std::vector<Byte> header() const; // the BITMAPINFOHEADER and what follows
};
Format sound_format(const Wave& wave);
std::optional<Wave> wave_of(const Format& format);
// The subtype of an uncompressed bitmap, or of its FOURCC.
Guid bitmap_subtype(const BitmapHeader& h, std::span<const Byte> tail);

// ---- Samples -----------------------------------------------------------

// What a sample says of itself.
struct SampleInfo {
    Va data{};
    Dword size{};
    std::optional<Time> start, stop, media_start, media_stop;
    bool sync{}, preroll{}, gap{};
    std::optional<Format> format; // when it changes with this sample
};
SampleInfo read_sample(Context& x, Va sample);
// Times and flags, not the data.
void describe_sample(Context& x, Va sample, const SampleInfo& info);

struct Properties { Long count{}, size{}, align{}, prefix{}; };
extern const Interface allocator_type, media_sample_type;
// `chosen` hears of new properties and may refuse them.
using Chosen = std::function<Dword(Context&, const Properties&)>;
std::shared_ptr<Object> make_allocator(Context& x, Chosen chosen = {});
// A sample with memory of its own.
Ptr make_sample(Context& x, std::span<const Byte> data);

// ---- Filters and pins --------------------------------------------------

enum class State : Dword { stopped, paused, running };

struct Filter;
struct Segment { Time start{}, stop{endless}; double rate{1}; };

extern const Interface pin_type, input_type, quality_type, filter_type, persist_bag_type;

struct Pin : Object {
    std::u16string name, id;
    bool output{};
    Ptr peer;     // when connected
    Format format; // of the connection
    Segment segment;
    Va quality{}; // the sink for quality messages, not counted

    Filter& filter() const;
    bool connected() const { return bool(peer); }
    void drop_peer(Context& x);

    // S_OK when a connection may have this format.
    virtual Dword accept(Context&, const Format&) { return s_ok; }
    // The types to propose, best first.
    virtual std::vector<Format> formats(Context&) { return {}; }
    // The connection has a peer and a format. An error undoes it.
    virtual Dword joined(Context&) { return s_ok; }
    virtual void parted(Context&) {}
    // The filter starts and stops streaming.
    virtual Dword activate(Context&) { return s_ok; }
    virtual void deactivate(Context&) {}

    std::vector<const Interface*> interfaces() const override { return {&pin_type}; }
    virtual Va QualityNotify(Context&);
    virtual Dword query_accept(Context& x, const Format& f) { return accept(x, f); }
    Va QualitySetSink(Context&);
    Va Connect(Context&), ReceiveConnection(Context&), Disconnect(Context&), ConnectedTo(Context&), ConnectionMediaType(Context&), QueryPinInfo(Context&),
        QueryDirection(Context&), QueryId(Context&), QueryAccept(Context&);
    virtual Va EnumMediaTypes(Context&);
    virtual Va QueryInternalConnections(Context&) { return e_not_impl; }
    virtual Va EndOfStream(Context&) { return e_unexpected; }
    virtual Va BeginFlush(Context&) { return e_unexpected; }
    virtual Va EndFlush(Context&) { return e_unexpected; }
    virtual Va NewSegment(Context&);
protected:
    virtual Dword connect(Context&, Va, const Format*) { return e_unexpected; }
    virtual Dword receive_connection(Context&, Va, const Format&) { return e_unexpected; }
};

struct InputPin : Pin {
    Ptr allocator;
    bool read_only{}, flushing{}, ended{};

    InputPin(std::u16string n = u"Input", std::u16string i = {}) { name = n; id = i.empty() ? n : i; }
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &input_type, &quality_type}; }

    // A sample arrived while streaming. `format` in it was checked and taken.
    virtual Dword receive(Context&, Va, SampleInfo&) { return s_ok; }
    virtual Dword end_of_stream(Context&) { return s_ok; }
    virtual void begin_flush(Context&) {}
    virtual void end_flush(Context&) {}
    virtual void new_segment(Context&) {}
    virtual bool blocks(Context&) { return true; }
    virtual std::optional<Properties> requirements() { return {}; }
    virtual void format_changed(Context&) {}
    void parted(Context& x) override; // the allocator goes with the connection
    // What Receive answers without a sample to handle, or S_OK.
    virtual Dword ready(Context& x);

    void deactivate(Context& x) override;
    Dword activate(Context& x) override;
    void closing(Context& x) override;
    Va EndOfStream(Context&) override, BeginFlush(Context&) override, EndFlush(Context&) override, NewSegment(Context&) override;
    virtual Va GetAllocator(Context&), NotifyAllocator(Context&), GetAllocatorRequirements(Context&), Receive(Context&), ReceiveMultiple(Context&),
        ReceiveCanBlock(Context&);
protected:
    Dword receive_connection(Context& x, Va peer, const Format& format) override;
};

struct OutputPin : Pin {
    Ptr sink, allocator; // the peer's IMemInputPin and what both agreed on

    OutputPin(std::u16string n = u"Output", std::u16string i = {}) { name = n; id = i.empty() ? n : i; output = true; }
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &quality_type}; }

    // Buffers for the format of the connection, given what the peer wants.
    virtual void buffers(Properties& wanted) = 0;
    virtual Dword agree(Context& x); // on an allocator
    bool own_formats_first{};

    Dword joined(Context& x) override;
    void parted(Context& x) override;
    Dword activate(Context& x) override;
    void deactivate(Context& x) override;

    // An empty sample. Fails when the allocator is decommitted, or with `no_wait` when none is free.
    static constexpr Dword no_wait = 4;
    Dword get_buffer(Context& x, Ptr& sample, Dword flags = 0);
    Dword deliver(Context& x, Va sample);
    // Copies into a new sample, in parts where it does not fit.
    Dword deliver(Context& x, std::span<const Byte> data, SampleInfo info);
    void deliver_end(Context& x), deliver_begin_flush(Context& x), deliver_end_flush(Context& x);
    void deliver_segment(Context& x, const Segment& s);
protected:
    Dword connect(Context& x, Va peer, const Format* format) override;
private:
    Dword attempt(Context& x, Va peer, const Format& format);
};

struct Filter : Object {
    Guid class_id{};
    State state{};
    Time start{}; // stream time zero on the clock
    Ptr clock;
    Va graph{};   // not counted
    std::u16string name;
    std::vector<std::shared_ptr<Pin>> pins;

    template<class T, class... A> std::shared_ptr<T> add_pin(Context& x, A&&... args) {
        auto pin = x.core.part<T>(*this, std::forward<A>(args)...);
        pins.push_back(pin);
        return pin;
    }
    virtual Dword usable(Context&) { return s_ok; } // whether the state can be changed at all
    // Steps between neighbouring states. When `stopping` returns, nothing streams.
    virtual Dword pausing(Context&, State /*from*/) { return s_ok; }
    virtual Dword running(Context&) { return s_ok; }
    virtual void stopping(Context&) {}
    virtual Dword stopped(Context&) { return s_ok; } // what Stop says after that
    // How far the last change of state is.
    virtual Dword settled(Context&, Dword /*milliseconds*/) { return s_ok; }
    virtual void clock_changed(Context&) {}

    void closing(Context& x) override;
    std::optional<Time> stream_time(Context& x); // while running with a clock
    void notify(Context& x, Dword code, Va first = 0, Va second = 0); // the graph

    std::vector<const Interface*> interfaces() const override { return {&filter_type}; }
    Va GetClassID(Context&), Stop(Context&), Pause(Context&), Run(Context&), GetState(Context&), SetSyncSource(Context&), GetSyncSource(Context&),
        QueryFilterInfo(Context&), QueryVendorInfo(Context&);
    virtual Va EnumPins(Context&), FindPin(Context&), JoinFilterGraph(Context&);
    // IPersistPropertyBag, of filters made for one of several devices.
    Va InitNew(Context&) { return s_ok; }
    virtual Va LoadBag(Context&) { return e_not_impl; }
    virtual Va SaveBag(Context&) { return e_not_impl; }
};
inline Filter& Pin::filter() const { return static_cast<Filter&>(*owner); }

// The filters one step along a pin: all of the other direction, unless the pin says otherwise.
std::vector<Ptr> enumerate_pins(Context& x, Va filter);
std::vector<Format> formats_of(Context& x, Va pin); // all it enumerates
bool is_output(Context& x, Va pin);
Dword ask_pin(Context& x, Va pin, const Format& f); // QueryAccept
Ptr connected_to(Context& x, Va pin);

// What QueryPinInfo says.
struct PinInfo { Ptr filter; bool output{}; std::u16string name; };
PinInfo pin_info(Context& x, Va pin);
// Connects an input pin again with another format, through the graph.
Dword reconnect(Context& x, InputPin& pin, const Format& f);
Dword create_object(Context& x, const Guid& id, const Guid& type, Ptr& out);

// The base of the interfaces that scripts can use. They tell of a type
// library, but calling them by name is not supported. Like in the original
// they do not answer for IDispatch.
extern const Interface dispatch_type;

// ---- Seeking -----------------------------------------------------------

enum : Dword { seek_absolute = 1, seek_forwards = 2, seek_backwards = 4, seek_current = 8, seek_stop = 0x10, seek_duration = 0x20,
               seek_play_backwards = 0x40, seek_segments = 0x80, seek_source = 0x100 };
enum : Dword { position_none, position_absolute, position_relative, position_incremental, position_mask = 3, position_key = 4, position_segment = 0x10,
               position_no_flush = 0x20, position_return_time = 8 };

// The methods of IMediaSeeking for a class that has them all.
template<class T> struct SeekingTable {
    static constexpr Method methods[] = {
        MEDIA_METHOD(T, GetCapabilities), MEDIA_METHOD(T, CheckCapabilities), MEDIA_METHOD(T, IsFormatSupported), MEDIA_METHOD(T, QueryPreferredFormat),
        MEDIA_METHOD(T, GetTimeFormat), MEDIA_METHOD(T, IsUsingTimeFormat), MEDIA_METHOD(T, SetTimeFormat), MEDIA_METHOD(T, GetDuration),
        MEDIA_METHOD(T, GetStopPosition), MEDIA_METHOD(T, GetCurrentPosition), MEDIA_METHOD(T, ConvertTimeFormat), MEDIA_METHOD(T, SetPositions),
        MEDIA_METHOD(T, GetPositions), MEDIA_METHOD(T, GetAvailable), MEDIA_METHOD(T, SetRate), MEDIA_METHOD(T, GetRate), MEDIA_METHOD(T, GetPreroll)};
};

// The IMediaSeeking of something with a length, for output pins.
extern const Interface seeking_type;
struct Seeking {
    virtual ~Seeking() = default;
    Dword capabilities{seek_absolute | seek_forwards | seek_backwards | seek_stop | seek_duration};
    Guid time_format = time_media;
    Time duration{}, current{}, stop{}; // in media time whatever the format is
    double rate{1};
    // How many units of 100 ns one of a format is.
    virtual std::optional<double> unit(const Guid& format) const { return format == time_media ? std::optional(1.0) : std::nullopt; }
    // The position or the rate changed.
    virtual Dword seek(Context&, Dword /*flags*/) { return s_ok; }
    virtual Dword rate_changed(Context&) { return s_ok; }

    Va GetCapabilities(Context&), CheckCapabilities(Context&), IsFormatSupported(Context&), QueryPreferredFormat(Context&), GetTimeFormat(Context&),
        IsUsingTimeFormat(Context&), SetTimeFormat(Context&), GetDuration(Context&), GetStopPosition(Context&), GetCurrentPosition(Context&),
        ConvertTimeFormat(Context&), SetPositions(Context&), GetPositions(Context&), GetAvailable(Context&), SetRate(Context&), GetRate(Context&),
        GetPreroll(Context&);
private:
    Time shown(Time t) const;
};

// The IMediaSeeking and IMediaPosition of a renderer: what is connected to a pin answers.
// IMediaPosition works through the IMediaSeeking of the same object, whoever implements it.
extern const Interface passing_seeking_type, position_type;
struct Positioned {
    virtual ~Positioned() = default;
    Va Duration(Context&), SetCurrentPosition(Context&), CurrentPosition(Context&), StopTime(Context&), SetStopTime(Context&), PrerollTime(Context&),
        SetPrerollTime(Context&), SetRate(Context&), Rate(Context&), CanSeekForward(Context&), CanSeekBackward(Context&);
private:
    Va put_time(Context& x, unsigned slot);
};
struct Passing : Positioned {
    virtual Va passing_pin() = 0; // borrowed, or null
    virtual Dword unconnected() const { return e_not_connected; } // what everything answers then

    Va GetCapabilities(Context&), CheckCapabilities(Context&), IsFormatSupported(Context&), QueryPreferredFormat(Context&), GetTimeFormat(Context&),
        IsUsingTimeFormat(Context&), SetTimeFormat(Context&), GetDuration(Context&), GetStopPosition(Context&),
        ConvertTimeFormat(Context&), SetPositions(Context&), GetPositions(Context&), GetAvailable(Context&), SetRate(Context&), GetRate(Context&),
        GetPreroll(Context&);
    virtual Va GetCurrentPosition(Context&);
private:
    Va pass(Context& x, unsigned slot);
    Dword upstream(Context& x, Ptr& out);
};

} // namespace transmute::win64::media::ds
