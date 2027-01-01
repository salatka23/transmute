#pragma once

#include "win64/media/mf.hpp"

// What the Media Foundation transforms here share: one input stream, one
// output stream, media types that are checked before they are taken, and the
// rules of ProcessInput and ProcessOutput.
namespace transmute::win64::media::mf {

// GUIDs of the transforms' classes.
constexpr Guid class_aac_decoder = guid(0x32d186a7, 0x218f, 0x4c75, {0x88, 0x76, 0xdd, 0x77, 0x27, 0x3a, 0x89, 0x99});
constexpr Guid class_mp3_decoder = guid(0xbbeea841, 0x0a63, 0x4f52, {0xa7, 0xab, 0xa9, 0xb3, 0xa8, 0x4e, 0xd3, 0x8a});
constexpr Guid class_resampler = guid(0xf447b69e, 0x1884, 0x4a7e, {0x80, 0x55, 0x34, 0x6f, 0x74, 0xd6, 0xed, 0xb3});
constexpr Guid class_h264_decoder = guid(0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d});
constexpr Guid class_color_converter = guid(0x98230571, 0x0087, 0x4204, {0xb0, 0x20, 0x32, 0x82, 0x53, 0x8e, 0x57, 0xd3});
constexpr Guid class_video_processor = guid(0x88753b26, 0x5b24, 0x49bd, {0xb2, 0xe7, 0x0c, 0x44, 0x5c, 0x78, 0xc9, 0x82});
constexpr Guid class_aac_encoder = guid(0x93af0c51, 0x2275, 0x45d2, {0xa3, 0x5b, 0xf2, 0xba, 0x21, 0xca, 0xed, 0x00});
constexpr Guid class_h264_encoder = guid(0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35});

// Attributes and subtypes only the transforms use.
constexpr Guid audio_raw_aac = media_guid(0xff), audio_adts = media_guid(0x1600);
constexpr Guid video_h264_es = guid(0x3f40f4f0, 0x5622, 0x4ff8, {0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e});

struct StreamInfo { Dword flags{}, size{}, lookahead{}, alignment{}; Time latency{}; };

// What ProcessOutput hands out.
struct Outcome {
    std::vector<Byte> data;
    std::optional<Time> time, duration;
    std::optional<bool> key;
    Dword status{}; // of the stream
};

struct Transform : Object {
    std::optional<Items> in, out; // the current types
    std::shared_ptr<PlainAttributes> attributes, output_attributes;
    Ptr in_kept, out_kept;
    void closing(Context& x) override;

    // ---- What a transform is made of.
    virtual std::vector<Items> input_types() { return {}; }
    virtual std::vector<Items> output_types() { return {}; } // for the current input type
    // Checks a type and completes it as the transform reports it later.
    virtual Dword accept_input(Items& type) = 0;
    virtual Dword accept_output(Items& type) = 0;
    virtual bool output_first() const { return false; } // the output type may come before the input type
    virtual bool lists_early() const { return output_first(); } // the output types do not depend on the input type
    virtual bool lists_inputs() const { return true; }       // there are input types to choose from
    virtual Dword take_output(const Items&) { return s_ok; } // the last check of an accepted type that is really set
    virtual void input_changed() { out.reset(); }
    virtual void output_changed() {}
    virtual Dword input_info(StreamInfo&) { return s_ok; }
    virtual Dword output_info(StreamInfo&) { return s_ok; }

    virtual bool accepting() { return true; }
    virtual bool holding() { return false; } // there is output to take
    virtual Dword feed(Context& x, Va sample) = 0;
    // The caller's sample, or null where the output is not a sample of the caller's.
    virtual Dword process(Context& x, Va sample, Dword& status) = 0;
    virtual void flush() {}
    virtual void drain() {}
    virtual bool keeps_types() const { return false; } // the program's own objects
    virtual Dword manager(Context&, Va device) { return device ? e_not_impl : s_ok; }

    Va GetStreamLimits(Context&), GetStreamCount(Context&), GetInputStreamInfo(Context&), GetOutputStreamInfo(Context&), GetAttributes(Context&),
        GetOutputStreamAttributes(Context&), GetInputAvailableType(Context&), GetOutputAvailableType(Context&), SetInputType(Context&),
        SetOutputType(Context&), GetInputCurrentType(Context&), GetOutputCurrentType(Context&), GetInputStatus(Context&), GetOutputStatus(Context&),
        ProcessMessage(Context&), ProcessInput(Context&), ProcessOutput(Context&);
    // The parts of ProcessMessage and ProcessInput that other interfaces use too.
    Dword put_sample(Context& x, Va sample);
};
extern const Interface transform_type;

// Puts an outcome into a caller's sample. E_FAIL when its buffer is too small.
Dword fill_sample(Context& x, Va sample, const Outcome& o, std::span<const Byte> data);
inline Dword fill_sample(Context& x, Va sample, const Outcome& o) { return fill_sample(x, sample, o, o.data); }
std::optional<Time> sample_time(Context& x, Va sample), sample_length(Context& x, Va sample);
Dword buffer_room(Context& x, Va sample); // the size of its first buffer

// Transforms that turn bytes into bytes: input is taken at once, output waits here.
struct ByteTransform : Transform {
    std::deque<Outcome> ready;
    bool draining{};
    Ptr source; // the sample all of `ready` came from
    bool accepting() override { return !draining && ready.empty(); }
    bool holding() override { return !ready.empty(); }
    Dword feed(Context& x, Va sample) override;
    Dword process(Context& x, Va sample, Dword& status) override;
    void flush() override;
    void drain() override;
    // The next output of at most `room` bytes.
    Dword next(Dword room, Outcome& o);

    virtual Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time> duration) = 0;
    virtual void finish() {}
    virtual void restart() {}
    // Sound may be handed out in parts: the bytes of a frame, and of a second.
    struct Parts { Dword frame{}, second{}; };
    virtual Parts parts() const { return {}; }
    virtual Dword empty_status() const { return 0; }
    virtual bool keeps_source() const { return true; }
};

// The time a number of frames takes.
constexpr Time frames_time(Va frames, Dword rate) { return Time((frames * 10'000'000 + rate / 2) / rate); }

// Helpers for lists of types.
bool same_id(const Items& type, const Guid& key, const Guid& wanted);
Items typed(const Guid& major, const Guid& subtype);
Items pcm_type(const Guid& subtype, Dword channels, Dword rate, Dword bits);
// The speakers of the usual arrangements, or zero.
Dword usual_speakers(Dword channels);

// IMediaObject for transforms that are DirectX media objects too.
extern const Interface media_object_type, property_store_type, property_bag_type;
struct MediaObjectView {
    virtual ~MediaObjectView() = default;
    virtual ByteTransform& transform() = 0;
    Va DmoGetStreamCount(Context&), DmoGetInputStreamInfo(Context&), DmoGetOutputStreamInfo(Context&), DmoGetInputType(Context&),
        DmoGetOutputType(Context&), DmoSetInputType(Context&), DmoSetOutputType(Context&), DmoGetInputCurrentType(Context&),
        DmoGetOutputCurrentType(Context&), DmoGetInputSizeInfo(Context&), DmoGetOutputSizeInfo(Context&), DmoGetInputMaxLatency(Context&),
        DmoSetInputMaxLatency(Context&), DmoFlush(Context&), DmoDiscontinuity(Context&), DmoAllocateStreamingResources(Context&),
        DmoFreeStreamingResources(Context&), DmoGetInputStatus(Context&), DmoProcessInput(Context&), DmoProcessOutput(Context&), DmoLock(Context&);
    // IPropertyStore and IPropertyBag, for settings by property key or name.
    std::vector<std::pair<std::array<Byte, 20>, Value>> properties;
    Va PropGetCount(Context&), PropGetAt(Context&), PropGetValue(Context&), PropSetValue(Context&), PropCommit(Context&);
    Va BagRead(Context&), BagWrite(Context&);
private:
    Va set_type(Context& x, bool output), current_type(Context& x, bool output), available(Context& x, bool output);
};

template<class T> std::shared_ptr<Object> make_transform(Context& x) {
    auto t = x.core.make<T>();
    t->setup(x);
    return t;
}
// The transforms of each file.
struct OwnTransform {
    TransformInfo info;
    std::shared_ptr<Object> (*create)(Context&);
    std::u16string dmo_name; // empty: not registered as a DirectX media object
};
std::vector<OwnTransform> sound_transforms(), picture_transforms();
const std::vector<OwnTransform>& all_transforms();

} // namespace transmute::win64::media::mf
