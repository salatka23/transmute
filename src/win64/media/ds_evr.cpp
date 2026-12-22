#include "win64/media/ds_video_renderer.hpp"
#include "win64/media/evr.hpp"
#include <atomic>

// The enhanced video renderer as a filter. Its window belongs to the program,
// which reaches the controls as services. A mixer or presenter of the program
// does the work when there is one. Further streams are refused, as by the
// media sink of the same name.
namespace transmute::win64::media::ds {
namespace {

extern const Interface evr_flags_type, evr_config_type, evr_service_type, evr_renderer_type, evr_events_type;

struct EvrInput : RendererInput {
    using RendererInput::RendererInput;
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &input_type, &quality_type}; }
};

struct Evr : TimedRenderer, mf::Display, mf::EvrHost {
    std::optional<PictureReader> reader;
    std::optional<VideoFormat> video;
    Picture waiting;
    bool still{}, drawn{}, clocked{}; // clocked: the parts of the program were told of a start
    std::atomic<bool> playing{}; // and nothing has halted them since
    std::atomic<unsigned> told{}; // the run in which they learned of the end of the stream
    Dword last_drawn{};

    std::vector<const Interface*> interfaces() const override {
        return {&filter_type, &evr_flags_type, &evr_config_type, &evr_service_type, &evr_renderer_type, &evr_events_type, &passing_seeking_type, &position_type, &filter_quality_type,
                &mf::display_type, &mf::processor_type, &mf::mixer_bitmap_type, &mf::mixer_control_type, &mf::position_mapper_type, &mf::service_lookup_type};
    }
    bool offers(const Interface& i) const override { return !hidden(i); }
    void setup(Context& x) {
        class_id = class_evr;
        in = add_pin<EvrInput>(x, u"EVR Input0");
        arrival = x.make_event(true);
        change = x.make_event(false);
    }

    Dword takes(Context&, const Format& f) override { return (f.kind == format_video || f.kind == format_video2) && open_kind(f) ? s_ok : s_false; }
    Dword taken(Context& x) override {
        reader = open_kind(in->format);
        const auto before = std::exchange(video, VideoFormat::parse(in->format));
        if (!reader || !video) return e_type_not_accepted;
        if (joined()) return describe(x);
        if (before && before->bitmap.width == video->bitmap.width && rows(before->bitmap) == rows(video->bitmap)) return s_ok;
        shown = {};
        if (state != State::stopped) notify(x, ec_video_size, Dword(video->bitmap.width) | rows(video->bitmap) << 16, 0);
        return s_ok;
    }
    void lost(Context& x) override {
        video.reset(), reader.reset(), waiting = {}, shown = {};
        if (joined()) set_type(x, 0, nullptr);
    }
    void closing(Context& x) override {
        TimedRenderer::closing(x);
        leave(x);
    }
    Dword refused(Dword hr) const override { return hr; }

    Dword arrived_sample(Context& x, SampleInfo& info) override {
        waiting = reader->read(read_array<Byte>(x.memory, info.data, info.size));
        still = state == State::paused;
        drawn = false;
        if (still) present(x, info);
        return s_ok;
    }
    void due(Context& x, SampleInfo& info, std::optional<Time> late) override {
        // Pictures that come too late are left out, but not many in a row.
        if (late && *late > second / 10 && now_ms() - last_drawn < 200) return;
        if (!drawn) present(x, info);
        last_drawn = now_ms();
    }
    void present(Context& x, const SampleInfo& info) {
        drawn = true;
        if (waiting.width) show(x, waiting, info.start.value_or(0));
    }

    // ---- With a mixer and a presenter ----

    // Tells the mixer the type of the pictures.
    Dword describe(Context& x) {
        const Scratch am(x, Format::bytes);
        in->format.write(x, am);
        const auto type = mf::make_media_type(x);
        auto hr = Dword(x.system("mfplat.dll", "MFInitMediaTypeFromAMMediaType", type->pointer(mf::media_type_type), am));
        free_format(x, am, false);
        if (!failed(hr)) hr = set_type(x, 0, &type->items);
        x.core.release(x, *type);
        return failed(hr) ? e_type_not_accepted : Dword(s_ok);
    }
    void host_event(Context& x, Dword code, Va first, Va second) override {
        if (code == mf::ec_complete) return void(state == State::running ? TimedRenderer::finish(x) : void());
        if (code != mf::ec_sample_needed) notify(x, code, first, second);
    }
    std::optional<mf::Time> host_time(Context& x) override { return stream_time(x); }
    mf::ClockState host_state() const override {
        return state == State::running ? mf::ClockState::running : state == State::paused ? mf::ClockState::paused : mf::ClockState::stopped;
    }
    Dword begin(Context& x) override {
        if (joined()) message(x, mf::mfvp_begin);
        return TimedRenderer::begin(x);
    }
    void run(Context& x) override {
        TimedRenderer::run(x);
        if (!joined()) return;
        if (std::exchange(clocked, true)) clock_restart(x);
        else clock_start(x, 0);
        playing = true;
    }
    void halt(Context& x) override {
        TimedRenderer::halt(x);
        playing = false;
        if (joined()) clock_pause(x);
    }
    void flush(Context& x) override {
        TimedRenderer::flush(x);
        if (joined()) message(x, mf::mfvp_flush);
    }
    void end(Context& x) override {
        TimedRenderer::end(x);
        playing = false;
        if (std::exchange(clocked, false) && joined()) clock_stop(x);
        if (joined()) message(x, mf::mfvp_end);
    }
    Dword receive(Context& x, SampleInfo& info) override {
        if (!joined()) return TimedRenderer::receive(x, info);
        const auto mine = generation;
        const auto length = info.start && info.stop ? std::optional(*info.stop - *info.start) : std::nullopt;
        const auto sample = mf::make_sample(x, read_array<Byte>(x.memory, info.data, info.size), info.start, length);
        const auto hr = feed(x, 0, sample->pointer(mf::sample_type), [&] { return mine == generation && state != State::stopped; });
        x.core.release(x, *sample);
        if (failed(hr) || mine != generation) return failed(hr) ? hr : Dword(s_ok);
        last_stop = info.stop;
        arrive(x);
        return s_ok;
    }
    // The presenter says when it has shown the last picture.
    void finish(Context& x) override {
        if (!joined()) return TimedRenderer::finish(x);
        // Not before it knows that the clock runs: run() comes here again then.
        if (playing && told.exchange(runs) != runs) message(x, mf::mfvp_end_of_stream);
    }

    bool typed() const override { return video.has_value(); }
    std::pair<Dword, Dword> native(Context&) const override {
        if (!video) return {};
        const auto width = Dword(video->bitmap.width), height = Dword(rows(video->bitmap));
        const auto [a, b] = video->aspect.value_or(std::pair{0u, 0u});
        if (!a || !b) return {width, height};
        // Of the two sizes with this ratio the one that does not lose lines or columns.
        const auto wide = Dword(Va(height) * a / b);
        return wide >= width ? std::pair{wide, height} : std::pair{width, Dword(Va(width) * b / a)};
    }

    Va GetMiscFlags(Context&) { return 1; } // AM_FILTER_MISC_FLAGS_IS_RENDERER
    Va SetNumberOfStreams(Context& x) { return x.u32(1) == 1 ? s_ok : x.u32(1) && x.u32(1) <= 16 ? e_not_impl : e_invalid_arg; }
    Va GetNumberOfStreams(Context& x) { return x.put(1, Dword{1}) ? s_ok : e_pointer; }
    Va InitializeRenderer(Context& x) {
        if (state != State::stopped) return e_wrong_state;
        if (!x.arg(1) && !x.arg(2)) return leave(x), s_ok;
        if (const auto hr = join(x, shared_from_this(), x.arg(1), x.arg(2)); failed(hr)) return hr;
        return video ? describe(x) : Dword(s_ok);
    }
    Va Notify(Context& x) { return notify(x, x.u32(1), x.arg(2), x.arg(3)), s_ok; }
    Va GetService(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        x.put(3, Va{});
        if (joined()) return service(x, x.id(1), x.id(2), x.arg(3));
        const auto* f = face(x.id(1), x.id(2));
        if (!f) return faces(x.id(1)).empty() ? unsupported_service : e_no_interface;
        x.put(3, Object::pointer(*f));
        x.add_ref(Object::pointer(*f));
        return s_ok;
    }
    static constexpr Dword unsupported_service = 0xc00d36ba;
};

constexpr Method flags_methods[] = {MEDIA_METHOD(Evr, GetMiscFlags)};
constexpr Interface evr_flags_type{"EvrMiscFlags", iid_misc_flags, nullptr, flags_methods};
constexpr Method config_methods[] = {MEDIA_METHOD(Evr, SetNumberOfStreams), MEDIA_METHOD(Evr, GetNumberOfStreams)};
constexpr Interface evr_config_type{"IEVRFilterConfig", guid(0x83e91e85, 0x82c1, 0x4ea7, {0x80, 0x1d, 0x85, 0xdc, 0x50, 0xb7, 0x50, 0x86}), nullptr, config_methods};
constexpr Method service_methods[] = {MEDIA_METHOD(Evr, GetService)};
constexpr Interface evr_service_type{"EvrGetService", guid(0xfa993888, 0x4383, 0x415a, {0xa9, 0x30, 0xdd, 0x47, 0x2a, 0x8c, 0xf6, 0xf7}), nullptr, service_methods};
constexpr Method renderer_methods[] = {MEDIA_METHOD(Evr, InitializeRenderer)};
constexpr Interface evr_renderer_type{"EvrVideoRenderer", mf::iid_video_renderer, nullptr, renderer_methods};
constexpr Method events_methods[] = {MEDIA_METHOD(Evr, Notify)};
constexpr Interface evr_events_type{"EvrEventSink", iid_event_sink, nullptr, events_methods};

} // namespace

std::span<const Class> ds_evr_classes() {
    static constexpr Class classes[] = {{class_evr, [](Context& x) { return make_renderer<Evr>(x); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
