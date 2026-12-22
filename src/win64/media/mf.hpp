#pragma once

#include "win64/media/mf_guids.hpp"

#include <bit>
#include <deque>
#include <limits>
#include <optional>
#include <utility>

// The parts of Media Foundation: mfplat, rtworkq, mf, mfreadwrite, mfplay.
namespace transmute::win64::media::mf {

// ---- Results -----------------------------------------------------------

constexpr Dword mf_error(Dword code) { return 0xc00d0000 | code; }
constexpr Dword e_platform = mf_error(0x36b0), e_buffer_small = mf_error(0x36b1), e_invalid_request = mf_error(0x36b2),
                e_stream_number = mf_error(0x36b3), e_media_type = mf_error(0x36b4), e_not_accepting = mf_error(0x36b5),
                e_not_initialized = mf_error(0x36b6), e_representation = mf_error(0x36b7), e_no_more_types = mf_error(0x36b9),
                e_service = mf_error(0x36ba), e_mf_unexpected = mf_error(0x36bb), e_value_type = mf_error(0x36bd),
                e_file_format = mf_error(0x36be), e_index = mf_error(0x36bf), e_scheme = mf_error(0x36c3),
                e_byte_stream_type = mf_error(0x36c4), e_time_format = mf_error(0x36c5), e_no_timestamp = mf_error(0x36c8),
                e_no_duration = mf_error(0x36c9), e_stream_data = mf_error(0x36cb), e_rate = mf_error(0x36d0),
                e_thinning = mf_error(0x36d1), e_reverse = mf_error(0x36d2), e_not_found = mf_error(0x36d5),
                e_not_available = mf_error(0x36d6), e_no_clock = mf_error(0x36d7), e_multiple_begin = mf_error(0x36d9),
                e_multiple_subscribers = mf_error(0x36da), e_state_transition = mf_error(0x3e82),
                e_startup_version = mf_error(0x36e3), e_position = mf_error(0x36e5), e_no_attribute = mf_error(0x36e6),
                e_work_queue = mf_error(0x36ff), e_no_events = mf_error(0x3e80), e_end_of_stream = mf_error(0x3e84),
                e_shutdown = mf_error(0x3e85), e_not_started = mf_error(0x3e91), e_sink_removed = mf_error(0x4a38),
                e_sinks_fixed = mf_error(0x4a3b), e_sink_exists = mf_error(0x4a3c), e_allocator_empty = mf_error(0x4a3e),
                e_type_not_set = mf_error(0x6d60), e_stream_change = mf_error(0x6d61),
                e_need_input = mf_error(0x6d72), e_no_time_source = mf_error(0x9c41), e_clock_state = mf_error(0x9c42);
constexpr Dword s_multiple_begin = 0x000d36d8, s_clock_stopped = 0x000d9c44;
constexpr Dword insufficient_buffer = 0x8007007a;

using Time = std::int64_t; // in units of 100 ns

// ---- Attributes --------------------------------------------------------

// Variant types that attributes may have, and those of events and properties.
enum : Word { vt_empty = 0, vt_i4 = 3, vt_r8 = 5, vt_unknown = 13, vt_ui4 = 19, vt_i8 = 20, vt_ui8 = 21, vt_string = 31, vt_clsid = 72, vt_blob = 0x1011 };

struct Value {
    Word type{};
    std::array<Va, 2> raw{}; // the union of a PROPVARIANT, for types without a member below
    Guid guid{};
    std::u16string text;
    std::vector<Byte> blob;
    Ptr unknown;

    Value() = default;
    Value(Dword v) : type(vt_ui4), raw{v} {}
    static Value u64(Va v) { Value r; r.type = vt_ui8; r.raw[0] = v; return r; }
    static Value i64(std::int64_t v) { Value r; r.type = vt_i8; r.raw[0] = Va(v); return r; }
    static Value real(double v) { Value r; r.type = vt_r8; r.raw[0] = std::bit_cast<Va>(v); return r; }
    static Value id(const Guid& v) { Value r; r.type = vt_clsid; r.guid = v; return r; }
    static Value string(std::u16string v) { Value r; r.type = vt_string; r.text = std::move(v); return r; }
    static Value bytes(std::vector<Byte> v) { Value r; r.type = vt_blob; r.blob = std::move(v); return r; }
    static Value object(Ptr v) { Value r; r.type = vt_unknown; r.unknown = std::move(v); return r; }

    Value copy(Context& x) const;
    bool operator==(const Value& o) const;
};
// PROPVARIANTs in guest memory. Writing allocates as PropVariantCopy does.
Value read_variant(Context& x, Va address);
void write_variant(Context& x, Va address, const Value& value);

struct Items {
    std::vector<std::pair<Guid, Value>> list;

    const Value* find(const Guid& key) const;
    void set(const Guid& key, Value value);
    bool erase(const Guid& key);

    std::optional<Dword> u32(const Guid& key) const;
    std::optional<Va> u64(const Guid& key) const;
    std::optional<Guid> id(const Guid& key) const;
    const std::vector<Byte>* blob(const Guid& key) const;
    Dword u32(const Guid& key, Dword other) const { return u32(key).value_or(other); }
    Items copy(Context& x) const;
};
// The items of any IMFAttributes, ours or not.
Items read_items(Context& x, Va attributes);
void store_items(Context& x, Va attributes, const Items& items);

extern const Interface attributes_type;
// The IMFAttributes methods of an object.
struct Attributes {
    virtual ~Attributes() = default;
    Items items;
    // Rejects changes, as a selected media type does.
    virtual void changed() {}

    Va GetItem(Context&), GetItemType(Context&), CompareItem(Context&), Compare(Context&), GetUINT32(Context&), GetUINT64(Context&),
        GetDouble(Context&), GetGUID(Context&), GetStringLength(Context&), GetString(Context&), GetAllocatedString(Context&),
        GetBlobSize(Context&), GetBlob(Context&), GetAllocatedBlob(Context&), GetUnknown(Context&), SetItem(Context&),
        DeleteItem(Context&), DeleteAllItems(Context&), SetUINT32(Context&), SetUINT64(Context&), SetDouble(Context&), SetGUID(Context&),
        SetString(Context&), SetBlob(Context&), SetUnknown(Context&), LockStore(Context&), UnlockStore(Context&), GetCount(Context&),
        GetItemByIndex(Context&), CopyAllItems(Context&);
};
struct PlainAttributes : Object, Attributes {
    std::vector<const Interface*> interfaces() const override { return {&attributes_type}; }
};

// Properties by key, as MFCreatePropertyStore keeps them.
extern const Interface plain_store_type;
struct PropertyStore : Object {
    using Key = std::array<Byte, 20>; // PROPERTYKEY
    std::vector<std::pair<Key, Value>> values;
    std::vector<const Interface*> interfaces() const override { return {&plain_store_type}; }
    Va GetCount(Context&), GetAt(Context&), GetValue(Context&), SetValue(Context&);
};

Ptr make_collection(Context& x, std::vector<Ptr> elements);

// An object that makes another when that is wanted.
extern const Interface activate_type;
struct Activate : Object, Attributes {
    std::function<Dword(Context&, Activate&, Ptr&)> create;
    Ptr object;
    std::vector<const Interface*> interfaces() const override { return {&activate_type}; }
    virtual Va ActivateObject(Context&), ShutdownObject(Context&), DetachObject(Context&);
};

// ---- Media types -------------------------------------------------------

extern const Interface media_type_type;
struct MediaType : Object, Attributes {
    std::vector<const Interface*> interfaces() const override;
    bool offers(const Interface& type) const override;
    void closing(Context& x) override;

    Va GetMajorType(Context&), IsCompressedFormat(Context&), IsEqual(Context&), GetRepresentation(Context&), FreeRepresentation(Context&);
    Va GetVideoFormat(Context&), GetVideoRepresentation(Context&), GetAudioFormat(Context&);
private:
    std::optional<Scratch> format_; // what GetVideoFormat and GetAudioFormat return
};
std::shared_ptr<MediaType> make_media_type(Context& x, Items items = {});
// How two types relate, as IMFMediaType::IsEqual reports it.
Dword compare_types(const Items& a, const Items& b);

// WAVEFORMATEX and its tail for an audio type, and back.
std::vector<Byte> wave_format(const Items& type, bool extensible = false);
Items audio_type(std::span<const Byte> wave_format);
// The same for video, from a VIDEOINFOHEADER with what follows it.
Dword video_type(Context& x, std::vector<Byte> video_info, Items& items);
// How the pictures of an uncompressed format lie in memory.
struct PictureLayout {
    enum Kind {
        rgb,    // rows end on four bytes, the bottom row comes first by default
        packed, // YUV in one plane
        semi,   // the second plane has half the rows, as NV12 has
        half,   // the chroma rows have half the stride, as I420 has
        twice,  // the chroma rows have the stride of the first plane, as IMC1 has
    } kind;
    Dword bits; // of a pixel in the first plane
};
std::optional<PictureLayout> picture_layout(const Guid& subtype);
std::optional<Dword> picture_size(const Guid& subtype, Dword width, Dword height);
// Bytes from one row of the first plane to the next, without a sign.
std::optional<Dword> picture_stride(const Guid& subtype, Dword width);
// The numerator and denominator of a ratio attribute, and back.
constexpr std::pair<Dword, Dword> halves(Va v) { return {Dword(v >> 32), Dword(v)}; }
constexpr Va ratio(Dword a, Dword b) { return Va(a) << 32 | b; }
// 100 ns units of a frame, and the usual rate for them.
Time frame_time(Dword numerator, Dword denominator);
Va frame_rate(Time time);

// The two kinds of Direct3D format numbers.
Dword dxgi_from_d3d9(Dword format);
Dword d3d9_from_dxgi(Dword format);

// ---- Buffers and samples -----------------------------------------------

extern const Interface media_buffer_type;
struct MemoryBuffer : Object {
    std::optional<Scratch> memory;
    Va data{};
    Dword limit{}, used{};
    std::vector<const Interface*> interfaces() const override { return {&media_buffer_type}; }
    Va Lock(Context&), Unlock(Context&), GetCurrentLength(Context&), SetCurrentLength(Context&), GetMaxLength(Context&);
};
std::shared_ptr<MemoryBuffer> make_buffer(Context& x, Dword size, Dword alignment = 0);

extern const Interface sample_type, tracked_type;
struct Sample : Object, Attributes {
    Dword flags{};
    std::optional<Time> time, duration;
    std::vector<Ptr> buffers;
    std::vector<const Interface*> interfaces() const override { return {&sample_type}; }

    Va GetSampleFlags(Context&), SetSampleFlags(Context&), GetSampleTime(Context&), SetSampleTime(Context&), GetSampleDuration(Context&),
        SetSampleDuration(Context&), GetBufferCount(Context&), GetBufferByIndex(Context&), ConvertToContiguousBuffer(Context&),
        AddBuffer(Context&), RemoveBufferByIndex(Context&), RemoveAllBuffers(Context&), GetTotalLength(Context&), CopyToBuffer(Context&);
};
// Tells its allocator when the last reference is gone.
struct TrackedSample : Sample {
    Ptr callback, state;
    std::function<void(Context&, TrackedSample&)> retired; // for allocators here
    std::vector<const Interface*> interfaces() const override;
    bool reclaimed(Context& x) override;
    Va SetAllocator(Context&);
};
// One that a presenter can ask for the picture of a certain time.
struct DesiredSample : TrackedSample {
    std::optional<std::pair<Time, Time>> desired; // time and duration
    std::vector<const Interface*> interfaces() const override;
    Va GetDesiredSampleTimeAndDuration(Context&), SetDesiredSampleTimeAndDuration(Context&), Clear(Context&);
};
// A sample with one buffer that holds `data`.
std::shared_ptr<Sample> make_sample(Context& x, std::span<const Byte> data, std::optional<Time> time = {}, std::optional<Time> duration = {});
// The bytes of any IMFMediaBuffer or IMFSample.
Dword read_buffer(Context& x, Va buffer, std::vector<Byte>& out);
Dword read_sample(Context& x, Va sample, std::vector<Byte>& out);
Dword write_buffer(Context& x, Va buffer, std::span<const Byte> data);

// A picture with a pitch of its own, in system memory.
Dword make_picture_buffer(Context& x, const Guid& subtype, Dword width, Dword height, bool bottom_up, Ptr& out);
// One that fits a media type, whatever its major type.
Dword make_buffer_for(Context& x, const Items& type, Time duration, Dword least, Dword alignment, Ptr& out);

extern const Interface get_service_type;

// ---- Asynchronous work -------------------------------------------------

extern const Interface async_result_type;
// Its guest part is the public MFASYNCRESULT.
struct AsyncResult : Object {
    enum : Dword { callback_at = 0x28, status_at = 0x30, event_at = 0x38 }; // from the interface pointer
    Ptr object, state;
    // What the operation that owns the result keeps in it.
    std::shared_ptr<void> payload;
    Value value;
    std::vector<const Interface*> interfaces() const override { return {&async_result_type}; }
    std::size_t data_size() const override { return 0x38; }
    void closing(Context& x) override;

    Va GetState(Context&), GetStatus(Context&), SetStatus(Context&), GetObject(Context&), GetStateNoAddRef(Context&);
    Dword status(Context& x) const;
    void status(Context& x, Dword hr);
};
// IMFAsyncCallback for operations started here.
struct Callback : Object {
    std::function<void(Context&, Va result)> invoked;
    Dword queue{};
    std::vector<const Interface*> interfaces() const override;
    Va GetParameters(Context&), Invoke(Context&);
};
Ptr make_callback(Context& x, std::function<void(Context&, Va result)> invoked, Dword queue = 1);
// All arguments are borrowed. The caller owns the result.
std::shared_ptr<AsyncResult> make_result(Context& x, Va object, Va callback, Va state);
inline Va pointer(const AsyncResult& r) { return r.pointer(async_result_type); }

constexpr Dword standard_queue = 1, timer_queue = 4, multithreaded_queue = 5;
// Queues the callback of a result, which stays borrowed.
Dword put_item(Context& x, Dword queue, Va result, Long priority = 0);
// Completes an operation: its callback runs on the standard queue.
void complete(Context& x, const std::shared_ptr<AsyncResult>& result, Dword status);
// Runs `job` on a queue, in order with other work of it.
void run_later(Context& x, Dword queue, std::function<void(Context&)> job);
// Runs `job` after a delay. The key cancels it.
Va run_after(Context& x, Dword milliseconds, std::function<void(Context&)> job);
bool cancel_job(Context& x, Va key);
Dword allocate_queue(Context& x, Dword& id);
void free_queue(Context& x, Dword id);
bool platform_running(Context& x);
void count_result(Context& x, int change); // the platform lock count follows the results

// ---- Events ------------------------------------------------------------

struct EventData {
    Dword type{};
    Guid extended{};
    Dword status{};
    Value value;
};
Ptr make_event(Context& x, EventData event, Items items = {});

// IMFMediaEventGenerator for sources, streams, sinks and sessions, and what
// IMFMediaEventQueue is made of.
struct Events {
    virtual ~Events() = default;
    Dword queue(Context& x, Ptr event);
    Dword queue(Context& x, Dword type, Dword status = 0, Value value = {}, Items items = {}) {
        return queue(x, make_event(x, {type, {}, status, std::move(value)}, std::move(items)));
    }
    // `told`: a subscriber that waits learns of it.
    void shut_down(Context& x, bool told = true);
    bool down() const { return down_; }
    virtual Dword down_error() const { return e_shutdown; }
    void dispose(Context& x); // from closing()

    Va GetEvent(Context&), BeginGetEvent(Context&), EndGetEvent(Context&), QueueEvent(Context&);
private:
    std::deque<Ptr> waiting_;
    std::shared_ptr<AsyncResult> subscriber_;
    Va signal_{};
    bool down_{}, told_{}; // told: the callback of the subscriber was started
    void tell(Context& x);
};
extern const Interface event_generator_type;

// Event numbers (MediaEventType).
enum : Dword {
    me_error = 1, me_session_topology_set = 101, me_session_topologies_cleared, me_session_started, me_session_paused, me_session_stopped,
    me_session_closed, me_session_ended, me_session_rate_changed, me_session_scrub, me_session_capabilities, me_session_topology_status,
    me_session_notify_presentation = 112, me_new_presentation, me_end_of_presentation_segment,
    me_source_started = 201, me_stream_started, me_source_seeked, me_stream_seeked, me_new_stream, me_updated_stream, me_source_stopped,
    me_stream_stopped, me_source_paused, me_stream_paused, me_end_of_presentation, me_end_of_stream, me_media_sample, me_stream_tick,
    me_stream_thin_mode, me_source_rate_changed = 217,
    me_sink_started = 301, me_sink_stopped, me_sink_paused, me_sink_rate_changed, me_sink_request, me_sink_marker, me_sink_prerolled,
};

// ---- Byte streams ------------------------------------------------------

extern const Interface byte_stream_type;
// Reads through any IMFByteStream, ours or not, at places of its choice.
class StreamReader {
    Ptr stream_;
    Va size_{};
    bool distant_{};
    Va start_{}; // of the bytes kept from the last read
    std::vector<Byte> kept_;
    std::size_t fetch(Context& x, Va at, std::span<Byte> out);
public:
    StreamReader(Context& x, Va stream);
    Va stream() const { return stream_.get(); }
    // More than any file has when nobody knows the size, as in a transmission.
    Va size() const { return size_; }
    static constexpr Va unknown_size = Va{1} << 62;
    // Whether what lies ahead still has to come from a network.
    bool distant() const { return distant_; }
    // Less than asked for at the end.
    std::vector<Byte> bytes(Context& x, Va at, std::size_t count);
};
// Opens a file as MFCreateFile does.
Dword open_file_stream(Context& x, Dword access, Dword mode, Dword flags, const std::u16string& path, Ptr& out);
// The path in a file URL, or nothing for others.
std::optional<std::u16string> url_path(Context& x, const std::u16string& url);

// ---- Presentations -----------------------------------------------------

Ptr make_stream_descriptor(Context& x, Dword id, std::vector<Ptr> types, Items items = {});
Ptr make_presentation(Context& x, std::vector<Ptr> streams, Items items = {}); // with no stream selected

// ---- Clocks ------------------------------------------------------------

Time system_time();
constexpr Time current_position = std::numeric_limits<Time>::max(); // PRESENTATION_CURRENT_POSITION
enum class ClockState : Dword { invalid, running, stopped, paused };
// How a clock follows the system time through its state changes.
class Timeline {
    Time base_{};  // position at system time zero, or the position while paused
    double rate_{1};
public:
    ClockState state{};
    double rate() const { return rate_; }
    Time at(Time system) const;
    void start(Time system, Time position);
    void stop() { state = ClockState::stopped; base_ = 0; }
    void pause(Time system);
    void restart(Time system);
    void set_rate(Time system, double rate);
};

// ---- Sources -----------------------------------------------------------

// A source for the file in a byte stream.
Dword create_source(Context& x, Va byte_stream, Ptr& out);
// A source or, without one, a byte stream for a URL or path. Waits for it.
Dword resolve_url(Context& x, const std::u16string& url, Dword flags, Va properties, Dword& type, Ptr& out);
Dword resolve_stream(Context& x, Va byte_stream, const std::u16string& url, Dword flags, Va properties, Dword& type, Ptr& out);
enum : Dword { resolve_source = 1, resolve_bytes = 2, resolve_any_content = 0x10, resolve_keep_stream = 0x20, resolve_no_local = 0x40 };

// ---- Transforms --------------------------------------------------------

using TypeInfo = std::array<Guid, 2>; // MFT_REGISTER_TYPE_INFO: major type and subtype
struct TransformInfo {
    Guid id, category;
    std::u16string name;
    Dword flags{1}; // MFT_ENUM_FLAG_SYNCMFT
    std::vector<TypeInfo> inputs, outputs;
};
// The transforms that come with the system.
std::span<const TransformInfo> own_transforms();
// All transforms of a category that take and make these types, best first.
std::vector<std::shared_ptr<Activate>> find_transforms(Context& x, const Guid& category, Dword flags, const TypeInfo* input, const TypeInfo* output);
Dword create_transform(Context& x, const Guid& id, Ptr& out);

} // namespace transmute::win64::media::mf
