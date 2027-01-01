#include "win64/media/h264.hpp"
#include "win64/media/raster.hpp"
#include "win64/media/transform.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

// Media Foundation transforms for pictures: converters between uncompressed
// formats, and H.264 in both directions.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword e_device = mf_error(0x6d76); // MF_E_UNSUPPORTED_D3D_TYPE
constexpr Guid show_type(Dword first) { return guid(first, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}); }
constexpr Guid four(char a, char b, char c, char d) { return media_guid(fourcc(a, b, c, d)); }

const Guid& converter_list(unsigned i) {
    static const Guid list[] = {
        video_yv12, video_yuy2, video_uyvy, video_ayuv, video_nv12, video_rgb32, video_rgb565, video_i420, video_iyuv, four('Y', 'V', 'Y', 'U'),
        video_rgb24, video_rgb555, show_type(0xe436eb7a), four('V', '2', '1', '6'), four('V', '4', '1', '0'), four('N', 'V', '1', '1'),
        four('Y', '4', '1', 'P'), four('Y', '4', '1', 'T'), four('Y', '4', '2', 'T'), four('Y', 'V', 'U', '9')};
    return list[i];
}
std::vector<TypeInfo> video_types(std::span<const Guid> subtypes) {
    std::vector<TypeInfo> list;
    for (const auto& s : subtypes) list.push_back({major_video, s});
    return list;
}
// What every type of uncompressed video needs.
Dword check_video(const Items& type) {
    if (!type.id(mt_major_type) || !type.id(mt_subtype) || !type.u64(mt_frame_size)) return e_no_attribute;
    if (type.id(mt_major_type) != major_video) return e_media_type;
    const auto [width, height] = halves(*type.u64(mt_frame_size));
    return width && height && width <= 16384 && height <= 16384 ? s_ok : e_media_type;
}
Dword size_of(const Items& type) {
    const auto [width, height] = halves(type.u64(mt_frame_size).value_or(0));
    return picture_size(*type.id(mt_subtype), width, height).value_or(0);
}

// ---- Color converter ---------------------------------------------------

constexpr Method clock_methods[] = {MEDIA_MISSING(RegisterThreads), MEDIA_MISSING(UnregisterThreads), MEDIA_MISSING(SetWorkQueue)};
constexpr Interface realtime_type{"IMFRealTimeClient", guid(0x2347d60b, 0x3fb5, 0x480c, {0x88, 0x03, 0x8d, 0xf3, 0xad, 0xcd, 0x3e, 0xf0}), nullptr, clock_methods};
constexpr Interface realtime_ex_type{"IMFRealTimeClientEx", guid(0x03910848, 0xab16, 0x4611, {0xb1, 0x00, 0x17, 0xb8, 0x8a, 0xe2, 0xf2, 0x48}), nullptr, clock_methods};

struct ColorConverter : ByteTransform, MediaObjectView {
    void setup(Context&) {}
    ByteTransform& transform() override { return *this; }
    std::vector<const Interface*> interfaces() const override { return {&transform_type, &media_object_type, &property_store_type, &realtime_type}; }

    bool lists_early() const override { return true; }
    static std::vector<Items> list(unsigned count) {
        std::vector<Items> out;
        for (unsigned i = 0; i < count; ++i) {
            auto t = typed(major_video, converter_list(i));
            t.set(mt_fixed_size, 1);
            t.set(mt_independent, 1);
            out.push_back(std::move(t));
        }
        return out;
    }
    std::vector<Items> input_types() override { return list(20); }
    std::vector<Items> output_types() override { return list(16); }
    static Dword accept(Items& type, bool target) {
        if (const auto hr = check_video(type)) return hr;
        if (!convertible(*type.id(mt_subtype), target)) return e_media_type;
        const auto plane = *plane_of(type, false);
        if (!type.u32(mt_stride)) type.set(mt_stride, Dword(plane.stride));
        type.set(mt_sample_size, size_of(type));
        type.set(mt_fixed_size, 1);
        type.set(mt_independent, 1);
        if (!type.u64(mt_aspect)) type.set(mt_aspect, Value::u64(ratio(1, 1)));
        return s_ok;
    }
    Dword accept_input(Items& type) override { return accept(type, false); }
    Dword accept_output(Items& type) override { return accept(type, true); }
    void input_changed() override { ByteTransform::input_changed(); flush(); }
    void output_changed() override { flush(); }
    Dword input_info(StreamInfo& i) override { return info(i, in); }
    Dword output_info(StreamInfo& i) override { return info(i, out); }
    Dword info(StreamInfo& i, const std::optional<Items>& type) const {
        if (!in || !out) return e_type_not_set;
        i.size = size_of(*type);
        i.alignment = 1;
        return s_ok;
    }

    Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time> duration) override {
        const auto from = *plane_of(*in, false), to = *plane_of(*out, false);
        Outcome o{std::vector<Byte>(size_of(*out)), time, duration, false};
        if (!convert_picture(from, {0, 0, from.width, from.height}, colors_of(*in), data, to, {0, 0, to.width, to.height}, colors_of(*out), o.data))
            return e_invalid_arg;
        ready.push_back(std::move(o));
        return s_ok;
    }
};

// ---- Video processor ---------------------------------------------------

// The bytes of a picture buffer while it is locked.
class LockedPicture {
    Ptr picture_, buffer_;
    Va data_{};
public:
    std::vector<Byte> bytes;
    std::ptrdiff_t stride{}, top{}; // of a buffer that has its own, else zero
    Dword open(Context& x, Va sample, bool write, Dword size) {
        const Scratch cells(x, 40);
        // One buffer is used where it is; more are joined.
        const Dword got = Dword(x.invoke(sample, 39, cells));
        const auto count = failed(got) ? 0 : x.memory.read<Dword>(cells);
        if (!count) return e_invalid_arg;
        if (count > 1 && !write) return read_sample(x, sample, bytes);
        if (const auto hr = Dword(x.invoke(sample, 40, 0, cells)); failed(hr)) return hr;
        buffer_ = Ptr::take(x.memory.read<Va>(cells));
        if ((picture_ = x.query(buffer_.get(), iid_2d_buffer2))) {
            if (const auto hr = Dword(x.invoke(picture_.get(), 10, write ? 2 : 1, cells, cells + 8, cells + 16, cells + 24)); failed(hr)) return hr;
            data_ = x.memory.read<Va>(cells + 16);
            stride = x.memory.read<Long>(cells + 8);
            top = std::ptrdiff_t(x.memory.read<Va>(cells) - data_);
            bytes = read_array<Byte>(x.memory, data_, x.memory.read<Dword>(cells + 24));
            return s_ok;
        }
        if (const auto hr = Dword(x.invoke(buffer_.get(), 3, cells, cells + 8, cells + 16)); failed(hr)) return hr;
        data_ = x.memory.read<Va>(cells);
        // Not every decoder says how much of a buffer it has filled.
        const auto most = x.memory.read<Dword>(cells + 8), used = x.memory.read<Dword>(cells + 16);
        bytes = read_array<Byte>(x.memory, data_, write ? most : std::max(used, std::min(most, size)));
        return s_ok;
    }
    // Ends the access. `used` is the length of a written picture.
    void close(Context& x, std::optional<Dword> used) {
        if (!data_) return;
        if (used) x.memory.write(data_, bytes.data(), picture_ ? bytes.size() : std::min<std::size_t>(bytes.size(), *used));
        x.invoke(picture_ ? picture_.get() : buffer_.get(), 4);
        if (used) x.invoke(buffer_.get(), 6, *used);
        data_ = 0;
    }
};

struct VideoProcessor;
extern const Interface processor_type;
struct VideoProcessor : Transform {
    Ptr held;
    std::optional<std::array<Long, 4>> source, target; // rectangles
    std::array<float, 4> border{0, 0, 0, 1};
    void setup(Context& x) {
        attributes = x.core.make<PlainAttributes>();
        attributes->items.set(guid(0x093f81b1, 0x4f2e, 0x4631, {0x81, 0x68, 0x79, 0x34, 0x03, 0x2a, 0x01, 0xd3}), 1); // MFT_SUPPORT_3DVIDEO
        attributes->items.set(sa_d3d11_aware, 1);
        output_attributes = x.core.make<PlainAttributes>();
    }
    std::vector<const Interface*> interfaces() const override { return {&transform_type, &processor_type, &realtime_ex_type}; }
    void closing(Context& x) override { held.reset(); Transform::closing(x); }

    bool lists_early() const override { return true; }
    bool keeps_types() const override { return true; }
    std::vector<Items> input_types() override {
        static const Guid subtypes[] = {
            video_iyuv, video_yv12, video_nv12, four('4', '2', '0', 'O'), video_p010, four('P', '0', '1', '6'), video_uyvy, video_yuy2, four('P', '2', '0', '8'),
            four('N', 'V', '1', '1'), video_ayuv, video_argb32, video_abgr32, video_rgb32, video_a2r10g10b10, video_rgb24, video_i420,
            four('Y', 'V', 'Y', 'U'), video_rgb555, video_rgb565, video_rgb8, four('Y', '2', '1', '6'), four('v', '4', '1', '0'), four('Y', '4', '1', 'P')};
        std::vector<Items> list;
        for (const auto& s : subtypes) list.push_back(typed(major_video, s));
        return list;
    }
    static std::span<const Guid> output_subtypes() {
        static const Guid subtypes[] = {video_a2r10g10b10, video_p010, video_yuy2, video_iyuv, video_i420, video_nv12, video_rgb24, video_argb32,
                                        video_rgb32, video_yv12, four('Y', '2', '1', '6'), video_uyvy, four('Y', 'V', 'Y', 'U'), video_ayuv, video_rgb555, video_rgb565};
        return subtypes;
    }
    std::vector<Items> output_types() override {
        std::vector<Items> list;
        if (!in) return list;
        const auto same = *in->id(mt_subtype);
        const auto add = [&](const Guid& subtype) {
            auto t = typed(major_video, subtype);
            for (const auto* key : {&mt_frame_size, &mt_frame_rate, &mt_aspect})
                if (const auto v = in->u64(*key)) t.set(*key, Value::u64(*v));
            list.push_back(std::move(t));
        };
        add(same);
        for (const auto& s : output_subtypes()) if (s != same) add(s);
        return list;
    }
    Dword accept_input(Items& type) override {
        if (const auto hr = check_video(type)) return hr;
        return convertible(*type.id(mt_subtype)) ? s_ok : e_media_type;
    }
    Dword accept_output(Items& type) override {
        if (const auto hr = check_video(type)) return hr;
        return std::ranges::find(output_subtypes(), *type.id(mt_subtype)) != output_subtypes().end() ? s_ok : e_media_type;
    }
    void input_changed() override { held.reset(); }
    Dword input_info(StreamInfo& i) override { return i.size = in ? size_of(*in) : 0, s_ok; }
    Dword output_info(StreamInfo& i) override { return i.size = out ? size_of(*out) : 0, s_ok; }

    bool accepting() override { return !held; }
    bool holding() override { return bool(held); }
    void flush() override { held.reset(); }
    Dword manager(Context&, Va device) override { return device ? e_device : s_ok; }
    Dword feed(Context& x, Va sample) override {
        held = Ptr::add(x, sample);
        return s_ok;
    }
    static Box box(const std::array<Long, 4>& r, Box whole) {
        const auto left = std::clamp<Long>(r[0], 0, Long(whole.width)), top = std::clamp<Long>(r[1], 0, Long(whole.height));
        const auto right = std::clamp<Long>(r[2], left, Long(whole.width)), bottom = std::clamp<Long>(r[3], top, Long(whole.height));
        return {Dword(left), Dword(top), Dword(right - left), Dword(bottom - top)};
    }
    Dword process(Context& x, Va sample, Dword&) override {
        if (!held) return e_need_input;
        if (!sample) return e_invalid_arg;
        const auto time = sample_time(x, held.get());
        if (!time) return e_no_timestamp;
        LockedPicture a, b;
        if (const auto hr = a.open(x, held.get(), false, size_of(*in)); failed(hr)) return hr;
        a.close(x, {});
        if (const auto hr = b.open(x, sample, true, 0); failed(hr)) return hr;
        const auto used = size_of(*out);
        const bool done = draw(a, b);
        b.close(x, done ? std::optional(used) : std::nullopt);
        if (!done) return e_invalid_arg;
        x.invoke(sample, 36, Va(*time));
        if (const auto length = sample_length(x, held.get())) x.invoke(sample, 38, Va(*length));
        Items marks;
        marks.set(sample_clean_point, 1);
        store_items(x, sample, marks);
        held.reset();
        return s_ok;
    }
    bool draw(const LockedPicture& a, LockedPicture& b) {
        auto from = *plane_of(*in, true), to = *plane_of(*out, true);
        if (a.stride) { from.stride = a.stride; from.top = a.top; }
        if (b.stride) { to.stride = b.stride; to.top = b.top; }
        const Box from_whole{0, 0, from.width, from.height}, to_whole{0, 0, to.width, to.height};
        const bool cut = in->blob(mt_minimum_aperture) || in->blob(mt_geometric_aperture), framed = out->blob(mt_minimum_aperture) || out->blob(mt_geometric_aperture);
        auto part = shown_part(*in), place = shown_part(*out);
        // Without an aperture on either side a whole picture of the same size stays as it is.
        if (from.width == to.width && from.height == to.height && !(cut && framed)) { part = from_whole; place = to_whole; }
        if (source) part = box(*source, from_whole);
        if (target) {
            place = box(*target, to_whole);
            if (!clear(to, b.bytes)) return false;
        }
        if (!place.width || !place.height || !part.width || !part.height) return target.has_value();
        return convert_picture(from, part, colors_of(*in), a.bytes, to, place, colors_of(*out), b.bytes);
    }
    bool clear(const Plane& to, std::span<Byte> out_bytes) const {
        std::array<Byte, 4> pixel{};
        for (unsigned i = 0; i < 4; ++i) pixel[i] = Byte(std::lround(std::clamp(border[i == 3 ? 3 : 2 - i], 0.0f, 1.0f) * 255));
        std::vector<Byte> color;
        for (unsigned i = 0; i < 4; ++i) color.insert(color.end(), pixel.begin(), pixel.end());
        return convert_picture({video_argb32, 2, 2, 8, 0}, {0, 0, 2, 2}, {}, color, to, {0, 0, to.width, to.height}, colors_of(*out), out_bytes);
    }

    // IMFVideoProcessorControl
    Va SetBorderColor(Context& x) {
        border = x.arg(1) ? x.memory.read<std::array<float, 4>>(x.arg(1)) : std::array<float, 4>{0, 0, 0, 1};
        return s_ok;
    }
    Va SetSourceRectangle(Context& x) { return set(x, source); }
    Va SetDestinationRectangle(Context& x) { return set(x, target); }
    static Va set(Context& x, std::optional<std::array<Long, 4>>& r) {
        r.reset();
        if (x.arg(1)) r = x.memory.read<std::array<Long, 4>>(x.arg(1));
        return s_ok;
    }
    Va SetMirror(Context& x) { return x.u32(1) ? e_not_impl : s_ok; }
    Va SetRotation(Context& x) { return x.u32(1) > 1 ? e_invalid_arg : s_ok; } // pictures arrive upright
    Va SetConstrictionSize(Context& x) { return x.arg(1) ? e_not_impl : s_ok; }
};
constexpr Method processor_methods[] = {
    MEDIA_METHOD(VideoProcessor, SetBorderColor), MEDIA_METHOD(VideoProcessor, SetSourceRectangle), MEDIA_METHOD(VideoProcessor, SetDestinationRectangle),
    MEDIA_METHOD(VideoProcessor, SetMirror), MEDIA_METHOD(VideoProcessor, SetRotation), MEDIA_METHOD(VideoProcessor, SetConstrictionSize)};
const Interface processor_type{"IMFVideoProcessorControl", guid(0xa3f675d5, 0x6119, 0x4f7f, {0xa1, 0x00, 0x1d, 0x8b, 0x28, 0x0f, 0x0e, 0xfb}), nullptr, processor_methods};

// ---- Codec settings ----------------------------------------------------

constexpr Guid codec_low_latency = guid(0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee});
constexpr Guid codec_rate_mode = guid(0x1c0608e9, 0x370c, 0x4710, {0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23});
constexpr Guid codec_quality = guid(0xfcbf57a3, 0x7ea5, 0x4b0c, {0x96, 0x44, 0x69, 0xb4, 0x0c, 0x39, 0xc3, 0x91});
constexpr Guid codec_mean_rate = guid(0xf7222374, 0x2144, 0x4815, {0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52});
constexpr Guid codec_max_rate = guid(0x9651eae4, 0x39b9, 0x4ebf, {0x85, 0xef, 0xd7, 0xf4, 0x44, 0xec, 0x74, 0x65});
constexpr Guid codec_buffer = guid(0x0db96574, 0xb6a4, 0x4c8b, {0x81, 0x06, 0x37, 0x73, 0xde, 0x03, 0x10, 0xcd});
constexpr Guid codec_gop = guid(0x95f31b26, 0x95a4, 0x41aa, {0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1});
constexpr Guid codec_b_pictures = guid(0x8d390aac, 0xdc5c, 0x4200, {0xb5, 0x7f, 0x81, 0x4d, 0x04, 0xba, 0xba, 0xb2});
constexpr Guid codec_h264_acceleration = guid(0xf7db8a2f, 0x4f48, 0x4ee8, {0xae, 0x31, 0x8b, 0x6e, 0xbe, 0x55, 0x8a, 0xe2});

// ICodecAPI over a list of settings.
struct CodecSettings {
    virtual ~CodecSettings() = default;
    Items settings;
    virtual void setting_changed(const Guid&) {}

    Va IsSupported(Context& x) { return settings.find(x.id(1)) ? s_ok : e_not_impl; }
    Va IsModifiable(Context& x) { return settings.find(x.id(1)) ? s_ok : s_false; }
    Va GetValue(Context& x) {
        const auto* v = settings.find(x.id(1));
        if (!x.arg(2)) return e_pointer;
        if (!v) return e_invalid_arg;
        write_variant(x, x.arg(2), *v);
        return s_ok;
    }
    Va SetValue(Context& x) {
        const auto key = x.id(1);
        const auto* v = settings.find(key);
        if (!x.arg(2)) return e_pointer;
        if (!v) return e_invalid_arg;
        auto given = read_variant(x, x.arg(2));
        constexpr Word vt_bool = 11;
        if (given.type == vt_bool) given = Value(Dword(Word(given.raw[0]) != 0));
        if (given.type != v->type) return e_invalid_arg;
        settings.set(key, std::move(given));
        setting_changed(key);
        return s_ok;
    }
};
constexpr Method codec_methods[] = {
    MEDIA_METHOD(CodecSettings, IsSupported), MEDIA_METHOD(CodecSettings, IsModifiable), MEDIA_MISSING(GetParameterRange), MEDIA_MISSING(GetParameterValues),
    MEDIA_MISSING(GetDefaultValue), MEDIA_METHOD(CodecSettings, GetValue), MEDIA_METHOD(CodecSettings, SetValue), MEDIA_MISSING(RegisterForEvent),
    MEDIA_MISSING(UnregisterForEvent), MEDIA_MISSING(SetAllDefaults), MEDIA_MISSING(SetValueWithNotify), MEDIA_MISSING(SetAllDefaultsWithNotify),
    MEDIA_MISSING(GetAllSettings), MEDIA_MISSING(SetAllSettings), MEDIA_MISSING(SetAllSettingsWithNotify)};
constexpr Interface codec_type{"ICodecAPI", guid(0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}), nullptr, codec_methods};

// ---- H.264 decoder -----------------------------------------------------

struct H264Decoder : Transform, CodecSettings {
    h264::Decoder decoder;
    std::shared_ptr<const h264::Sps> stream; // what the output types describe
    Guid effective{};  // the subtype the program knows to be in effect
    Time next{};       // for pictures without a time
    bool drained{};
    Dword rate{}, scale{};
    void setup(Context& x) {
        attributes = x.core.make<PlainAttributes>();
        attributes->items.set(codec_low_latency, 0); // the same GUID as MF_LOW_LATENCY
        attributes->items.set(sa_d3d_aware, 1);
        attributes->items.set(sa_d3d11_aware, 1);
        attributes->items.set(guid(0xef80833f, 0xf8fa, 0x44d9, {0x80, 0xd8, 0x41, 0xed, 0x62, 0x32, 0x67, 0x0c}), 0); // ..._IN_NATIVE_ORDER
        attributes->items.set(codec_h264_acceleration, 1);
        output_attributes = x.core.make<PlainAttributes>();
        settings.set(codec_low_latency, 0);
        settings.set(codec_h264_acceleration, 1);
    }
    std::vector<const Interface*> interfaces() const override { return {&transform_type, &codec_type}; }
    bool keeps_types() const override { return true; }

    std::vector<Items> input_types() override {
        std::vector<Items> list;
        list.push_back(typed(major_video, video_h264));
        list.push_back(typed(major_video, video_h264_es));
        return list;
    }
    Dword accept_input(Items& type) override {
        if (!type.id(mt_major_type) || !type.id(mt_subtype)) return e_no_attribute;
        if (type.id(mt_major_type) != major_video || (type.id(mt_subtype) != video_h264 && type.id(mt_subtype) != video_h264_es)) return e_media_type;
        type.set(mt_independent, 0);
        type.set(mt_stride, 0);
        type.set(mt_fixed_size, 0);
        type.set(mt_error_rate, 0);
        type.set(mt_compressed, 1);
        return s_ok;
    }
    void input_changed() override {
        out.reset();
        stream.reset();
        flush();
        std::tie(rate, scale) = halves(in ? in->u64(mt_frame_rate).value_or(0) : 0);
        if (!rate || !scale) { rate = 30000; scale = 1001; }
    }
    Va frame_size() const {
        if (stream) return ratio(stream->width, stream->height);
        return in ? in->u64(mt_frame_size).value_or(ratio(1920, 1080)) : ratio(1920, 1088);
    }
    Time frame_length() const { return frame_time(rate, scale); }
    std::vector<Items> output_types() override {
        std::vector<Items> list;
        const auto [width, height] = halves(frame_size());
        for (const auto& subtype : {video_nv12, video_yv12, video_iyuv, video_i420, video_yuy2}) {
            auto t = typed(major_video, subtype);
            t.set(mt_aspect, Value::u64(stream ? ratio(stream->aspect_x, stream->aspect_y) : in->u64(mt_aspect).value_or(ratio(1, 1))));
            t.set(mt_frame_rate, Value::u64((stream && out ? out->u64(mt_frame_rate) : std::nullopt).value_or(ratio(rate, scale))));
            t.set(mt_frame_size, Value::u64(frame_size()));
            t.set(mt_sample_size, picture_size(subtype, width, height).value_or(0));
            t.set(mt_stride, picture_stride(subtype, width).value_or(0));
            t.set(mt_rotation, 0);
            t.set(mt_interlace, 7); // progressive or interlaced, as each picture is
            t.set(mt_fixed_size, 1);
            t.set(mt_independent, 1);
            if (stream) {
                const auto& s = stream->shown;
                std::vector<Byte> area(16);
                const Word x = Word(s.x), y = Word(s.y);
                std::memcpy(area.data() + 2, &x, 2);
                std::memcpy(area.data() + 6, &y, 2);
                std::memcpy(area.data() + 8, &s.width, 4);
                std::memcpy(area.data() + 12, &s.height, 4);
                for (const auto* key : {&mt_minimum_aperture, &mt_geometric_aperture, &mt_pan_scan_aperture}) t.set(*key, Value::bytes(area));
                if (stream->has_matrix) t.set(mt_yuv_matrix, stream->hd_matrix ? 1 : 2);
                if (stream->full_range) t.set(mt_nominal_range, 1);
            }
            list.push_back(std::move(t));
        }
        return list;
    }
    Dword accept_output(Items& type) override {
        if (const auto hr = check_video(type)) return hr;
        constexpr Guid subtypes[] = {video_nv12, video_yv12, video_iyuv, video_i420, video_yuy2};
        if (std::ranges::find(subtypes, *type.id(mt_subtype)) == std::end(subtypes)) return e_media_type;
        if (stream && type.u64(mt_frame_size) != frame_size()) return e_media_type;
        type.set(mt_error_rate, 0);
        type.set(mt_compressed, 0);
        return s_ok;
    }
    Dword input_info(StreamInfo& i) override {
        i.flags = 7;
        i.size = 0x1000;
        return s_ok;
    }
    Dword output_info(StreamInfo& i) override {
        const auto [width, height] = halves(frame_size());
        i.flags = 7;
        i.size = width * height * 2;
        return s_ok;
    }

    // Pictures wait here for a program that does not take them; a player
    // fills the decoder before it asks.
    bool holding() override { return !decoder.ready.empty(); }
    Dword manager(Context&, Va device) override { return device ? e_device : s_ok; }
    Dword feed(Context& x, Va sample) override {
        if (decoder.full()) return e_not_accepting;
        std::vector<Byte> bytes;
        if (const auto hr = read_sample(x, sample, bytes); failed(hr)) return hr;
        decoder.push(std::move(bytes), sample_time(x, sample), sample_length(x, sample));
        return s_ok;
    }
    Dword process(Context& x, Va sample, Dword& status) override {
        if (decoder.ready.empty()) {
            if (std::exchange(drained, false)) next = 0; // another stream begins
            return e_need_input;
        }
        auto& f = decoder.ready.front();
        const auto coded = ratio(f.sps->width, f.sps->height);
        const bool resized = !stream ? out->u64(mt_frame_size) != coded : f.sps->width != stream->width || f.sps->height != stream->height;
        const auto subtype = *out->id(mt_subtype);
        if (!stream) effective = subtype;
        stream = f.sps;
        if (resized || subtype != effective) {
            effective = subtype;
            status = 0x100; // MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE
            return e_stream_change;
        }
        if (!sample) return e_invalid_arg;
        Outcome o;
        o.time = f.time.value_or(next);
        o.duration = f.duration.value_or(0) > 0 ? *f.duration : frame_length();
        o.key = true; // each picture stands for itself now
        // Keep the frame alive across guest buffer calls, even if they
        // reenter the transform. A failed write must leave it retryable.
        const auto picture = f.picture;
        std::span<const Byte> pixels = picture->nv12;
        if (subtype != video_nv12) {
            const Plane from{video_nv12, picture->width, picture->height, std::ptrdiff_t(picture->width), 0};
            const Plane to{subtype, from.width, from.height, std::ptrdiff_t(picture_stride(subtype, from.width).value_or(from.width)), 0};
            const Box whole{0, 0, from.width, from.height};
            o.data.resize(picture_size(subtype, from.width, from.height).value_or(0));
            if (!convert_picture(from, whole, {}, pixels, to, whole, {}, o.data)) return e_fail;
            pixels = o.data;
        }
        if (const auto hr = fill_sample(x, sample, o, pixels); failed(hr)) return hr;
        next = *o.time + *o.duration;
        if (!decoder.ready.empty() && decoder.ready.front().picture == picture) decoder.pop();
        return s_ok;
    }
    void flush() override {
        decoder.reset();
        next = 0;
        drained = false;
    }
    void drain() override {
        decoder.finish();
        drained = true;
    }
};

// ---- H.264 encoder -----------------------------------------------------

struct H264Encoder : ByteTransform, CodecSettings {
    std::unique_ptr<HostVideoEncoder> encoder;
    Time next{};
    void setup(Context& x) {
        attributes = x.core.make<PlainAttributes>();
        attributes->items.set(guid(0x86a355ae, 0x3a77, 0x4ec4, {0x9f, 0x31, 0x01, 0x14, 0x9a, 0x4e, 0x92, 0xde}), 1); // MFT_ENCODER_SUPPORTS_CONFIG_EVENT
        settings.set(codec_rate_mode, 0);
        settings.set(codec_quality, 65);
        settings.set(codec_buffer, 0);
        settings.set(codec_max_rate, 0);
        settings.set(codec_mean_rate, 0);
        settings.set(codec_gop, 0);
        settings.set(codec_b_pictures, 0);
        settings.set(codec_low_latency, 0);
    }
    std::vector<const Interface*> interfaces() const override { return {&transform_type, &codec_type}; }

    bool output_first() const override { return true; }
    std::vector<Items> output_types() override {
        std::vector<Items> list;
        list.push_back(typed(major_video, video_h264));
        return list;
    }
    static constexpr std::array<Guid, 4> input_subtypes{video_iyuv, video_yv12, video_nv12, video_yuy2};
    bool lists_inputs() const override { return out.has_value(); }
    std::vector<Items> input_types() override {
        std::vector<Items> list;
        if (!out) return list;
        for (const auto& s : input_subtypes) {
            auto t = typed(major_video, s);
            t.set(mt_frame_size, Value::u64(*out->u64(mt_frame_size)));
            t.set(mt_frame_rate, Value::u64(*out->u64(mt_frame_rate)));
            t.set(mt_nominal_range, out->u32(mt_nominal_range, 2));
            t.set(mt_interlace, out->u32(mt_interlace, 2));
            t.set(mt_aspect, Value::u64(out->u64(mt_aspect).value_or(ratio(1, 1))));
            list.push_back(std::move(t));
        }
        return list;
    }
    Dword accept_input(Items& type) override {
        if (!out) return e_type_not_set;
        if (const auto hr = check_video(type)) return hr;
        if (std::ranges::find(input_subtypes, *type.id(mt_subtype)) == input_subtypes.end() || !type.u64(mt_frame_rate)) return e_media_type;
        const auto offered = std::move(input_types().front());
        for (const auto* key : {&mt_frame_size, &mt_frame_rate, &mt_aspect})
            if (type.u64(*key) && type.u64(*key) != offered.u64(*key)) return e_media_type;
        for (const auto* key : {&mt_nominal_range, &mt_interlace})
            if (type.u32(*key) && type.u32(*key) != offered.u32(*key)) return e_media_type;
        return s_ok;
    }
    Dword accept_output(Items& type) override {
        if (const auto hr = check_video(type)) return hr;
        const auto [width, height] = halves(*type.u64(mt_frame_size));
        if (type.id(mt_subtype) != video_h264 || (width | height) & 1) return e_media_type;
        return s_ok;
    }
    // Some attributes are missed only when the type is really set.
    Dword take_output(const Items& t) override { return t.u64(mt_frame_rate) && t.u32(mt_bitrate) && t.u32(mt_interlace) ? s_ok : e_media_type; }
    void input_changed() override { flush(); }
    void output_changed() override {
        flush();
        // The same picture may be set out anew: FFmpeg does it after the input.
        if (in && (!out || accept_input(*in))) in.reset();
        if (out) settings.set(codec_mean_rate, out->u32(mt_bitrate, 0));
    }
    void setting_changed(const Guid&) override { if (ready.empty()) encoder.reset(); }
    Dword output_info(StreamInfo& i) override {
        if (!out) return s_ok;
        const auto [width, height] = halves(*out->u64(mt_frame_size));
        i.size = std::max(0x8000u, (width + 15 & ~15u) * (height + 15 & ~15u) * 15 / 8);
        return s_ok;
    }

    bool accepting() override { return !draining && ready.size() < 4; }
    bool keeps_source() const override { return false; }
    Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time> duration) override {
        const auto [width, height] = halves(*out->u64(mt_frame_size));
        const auto [rate, scale] = halves(*out->u64(mt_frame_rate));
        if (!encoder) {
            HostVideoEncoder::Settings s;
            s.width = width;
            s.height = height;
            s.rate = rate;
            s.scale = scale;
            s.bitrate = settings.u32(codec_mean_rate, 0);
            s.profile = out->u32(mt_mpeg2_profile, 77);
            s.keyframes = settings.u32(codec_gop, 0) ? settings.u32(codec_gop, 0) : out->u32(mt_keyframe_spacing, 0);
            encoder = HostVideoEncoder::open(s);
            if (!encoder) return e_fail;
        }
        const auto from = *plane_of(*in, false);
        std::vector<Byte> nv12(std::size_t(width) * height * 3 / 2);
        const Box whole{0, 0, width, height};
        if (!convert_picture(from, whole, {}, data, {video_nv12, width, height, std::ptrdiff_t(width), 0}, whole, {}, nv12)) return e_invalid_arg;
        const auto at = time.value_or(next), length = duration.value_or(0) > 0 ? *duration : frame_time(rate, scale);
        next = at + length;
        std::vector<VideoPacket> packets;
        if (!encoder->encode(nv12, at, length, packets)) return e_fail;
        hand_out(packets);
        return s_ok;
    }
    void hand_out(std::vector<VideoPacket>& packets) {
        for (auto& p : packets) ready.push_back({std::move(p.data), p.time, p.duration, p.key});
        // Sinks look for the parameter sets in the current type.
        if (out && !packets.empty() && encoder && !out->blob(mt_sequence_header))
            if (auto header = encoder->header(); !header.empty()) out->set(mt_sequence_header, Value::bytes(std::move(header)));
    }
    void finish() override {
        if (!encoder) return;
        std::vector<VideoPacket> packets;
        encoder->finish(packets);
        hand_out(packets);
    }
    void restart() override {
        encoder.reset();
        next = 0;
    }
};

} // namespace

std::vector<OwnTransform> picture_transforms() {
    std::vector<OwnTransform> list;
    std::vector<Guid> formats;
    // It is registered with names for RGB that nothing else uses: D3DFORMAT numbers in DirectShow's GUIDs.
    constexpr std::array rgb{video_rgb32, video_rgb24, video_rgb565, video_rgb555};
    for (unsigned i = 0; i < 20; ++i) {
        const auto& subtype = converter_list(i);
        const bool named = std::ranges::find(rgb, subtype) != rgb.end();
        formats.push_back(named ? show_type(subtype[0]) : i == 12 ? show_type(video_rgb8[0]) : subtype);
    }
    list.push_back({{class_color_converter, category_video_effect, u"Color Converter MFT", 1, video_types(formats), video_types(std::span(formats).first(16))},
                    make_transform<ColorConverter>, u"Color Converter DMO"});
    const std::vector<Guid> processed{
        video_iyuv, video_yv12, video_nv12, video_yuy2, video_argb32, video_rgb32, four('N', 'V', '1', '1'), video_ayuv, video_uyvy, four('P', '2', '0', '8'),
        video_rgb24, video_rgb555, video_rgb565, video_rgb8, video_i420, four('Y', '2', '1', '6'), four('v', '4', '1', '0'), four('Y', '4', '1', 'P'),
        four('Y', '4', '1', 'T'), four('Y', '4', '2', 'T'), four('Y', 'V', 'Y', 'U'), four('4', '2', '0', 'O')};
    list.push_back({{class_video_processor, category_video_processor, u"Microsoft Video Processor MFT", 1, video_types(processed),
                     video_types(std::span(processed).first(21))}, make_transform<VideoProcessor>, u""});
    const std::vector<Guid> coded{video_h264, video_h264_es}, decoded{video_nv12, video_yv12, video_iyuv, video_i420, video_yuy2};
    list.push_back({{class_h264_decoder, category_video_decoder, u"Microsoft H264 Video Decoder MFT", 1, video_types(coded), video_types(decoded)},
                    make_transform<H264Decoder>, u""});
    list.push_back({{class_h264_encoder, category_video_encoder, u"H264 Encoder MFT", 1, video_types(std::span(decoded).subspan(0, 0)), video_types(std::span(coded).first(1))},
                    make_transform<H264Encoder>, u""});
    for (const auto& s : H264Encoder::input_subtypes) list.back().info.inputs.push_back({major_video, s});
    return list;
}

} // namespace transmute::win64::media::mf
