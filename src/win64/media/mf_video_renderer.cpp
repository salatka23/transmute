#include "win64/media/mf_chain.hpp"
#include "win64/media/evr.hpp"
#include "win64/media/mf_renderer.hpp"

#include <cstring>

// The enhanced video renderer: pictures are converted to RGB and drawn into
// a window with GDI when their time comes. The sink is its own mixer and
// presenter unless the program brings one of them. Further streams are refused.
namespace transmute::win64::media::mf {
namespace {

// For a part of the program: its class, an object that makes it, and whether the renderer goes on without it.
struct PartKeys { Guid type, activate, flags; };
constexpr Guid part_key(Dword n) { return guid(0xba491360 + n, 0xbe50, 0x451e, {0x95, 0xab, 0x6d, 0x4a, 0xcc, 0xc7, 0xda, 0xd8}); }
constexpr PartKeys mixer_keys{part_key(0), part_key(1), part_key(2)}, presenter_keys{part_key(4), part_key(5), part_key(6)};
constexpr Guid activate_window = guid(0x9a2dbbdd, 0xf57e, 0x4162, {0x82, 0xb9, 0x68, 0x31, 0x37, 0x76, 0x82, 0xd3});
constexpr Guid force_bob = guid(0xe447df01, 0x10ca, 0x4d17, {0xb1, 0x7e, 0x6a, 0x84, 0x0f, 0x8a, 0x3a, 0x4c});
constexpr Guid required_samples = guid(0x18802c61, 0x324b, 0x4952, {0xab, 0xd0, 0x17, 0x6f, 0xf5, 0xc6, 0x96, 0xff});

constexpr Guid iid_quality_advise = guid(0xec15e2e9, 0xe36b, 0x4f7c, {0x87, 0x58, 0x77, 0xd4, 0x52, 0xef, 0x4c, 0xe7});
constexpr Dword e_no_drop_mode = mf_error(0xa028), e_no_quality_level = mf_error(0xa029), e_no_drop_time = mf_error(0xa02a);

extern const Interface preroll_type, advise_type, renderer_type, picture_service_type;
struct VideoSink;

struct VideoStream : TimedStream, Attributes {
    Chain chain; // to RGB
    Dword width{}, height{};
    Ptr allocator, manager;
    bool prerolls{}; // tells when it has the next sample
    bool ending{}, ended{}; // the presenter knows of the end; it has shown all before it
    std::vector<const Interface*> interfaces() const override {
        return {&stream_sink_type, &sink_handler_type, &picture_service_type, &attributes_type};
    }
    void closing(Context& x) override {
        chain.stages.clear();
        allocator.reset();
        manager.reset();
        TimedStream::closing(x);
    }
    void present(Context& x, Va sample) override;
    bool holds(Context& x, Dword marker) override;
    Va Flush(Context& x) override;

    Dword accepts(Context& x, Va media_type) override {
        const auto items = read_items(x, media_type);
        const auto subtype = items.id(mt_subtype);
        const bool good = items.id(mt_major_type) == major_video && subtype && picture_layout(*subtype) && items.u64(mt_frame_size) && items.u32(mt_independent, 0);
        return good ? Dword(s_ok) : e_media_type;
    }
    Dword type_set(Context& x) override {
        const auto items = read_items(x, type.get());
        std::tie(width, height) = halves(*items.u64(mt_frame_size));
        Items wanted;
        wanted.set(mt_major_type, Value::id(major_video));
        wanted.set(mt_subtype, Value::id(video_rgb32));
        wanted.set(mt_frame_size, Value::u64(ratio(width, height)));
        wanted.set(mt_stride, width * 4);
        auto stage = make_converter(x, items, wanted, true);
        if (!stage) return e_media_type;
        chain.stages.clear();
        chain.stages.push_back(std::move(*stage));
        return describe(x, items);
    }
    Dword describe(Context& x, const Items& items); // to the mixer
    Va GetMediaTypeCount(Context& x) override { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va GetMediaTypeByIndex(Context&) override { return e_no_more_types; }
    Va GetCurrentMediaType(Context& x) override {
        if (x.arg(1) && !removed && !type) return e_type_not_set;
        return TimedStream::GetCurrentMediaType(x);
    }
    Va GetMajorType(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        if (removed) return e_sink_removed;
        x.put(1, major_video);
        return s_ok;
    }
    Va ProcessSample(Context& x) override {
        const auto hr = TimedStream::ProcessSample(x);
        if (!failed(Dword(hr)) && std::exchange(prerolls, false)) queue(x, me_sink_prerolled);
        return hr;
    }
    Va GetService(Context& x);
};
constexpr Method picture_service_methods[] = {MEDIA_METHOD(VideoStream, GetService)};
constexpr Interface picture_service_type{"IMFGetService.VideoStream", iid_get_service, nullptr, picture_service_methods};

struct VideoSink : Renderer, Attributes, Display, EvrHost {
    std::vector<const Interface*> interfaces() const override {
        return {&media_sink_type, &clock_sink_type, &event_generator_type, &renderer_service_type, &renderer_rate_type, &attributes_type, &renderer_type, &preroll_type, &advise_type,
                &display_type, &processor_type, &mixer_bitmap_type, &mixer_control_type, &position_mapper_type};
    }
    bool offers(const Interface& i) const override { return !hidden(i); } // those are services
    bool closed() const override { return down(); }
    bool typed() const override { return !streams.empty() && only().type; }
    VideoStream& only() const { return static_cast<VideoStream&>(*streams[0]); }
    Dword characteristics() const override { return sink_prerolls | sink_needs_clock; }
    Dword add_stream(Context&, Dword, Va, std::shared_ptr<StreamSink>&) override { return e_invalid_arg; }
    Dword remove_stream(Context&, Dword id) override { return id ? e_stream_number : e_invalid_arg; }
    Dword rates(bool, float& slowest, float& fastest) override {
        slowest = 0;
        fastest = std::numeric_limits<float>::max();
        return !streams.empty() && only().type ? Dword(s_ok) : e_invalid_request;
    }
    using Attributes::changed;
    void rate_changed(Context& x, float r) override {
        rate = r;
        if (joined()) clock_rate(x, r);
        if (!streams.empty()) only().wake(x);
    }
    void changed(Context& x, ClockState before, Time position) override {
        if (streams.empty()) return;
        if (state == ClockState::stopped) only().ending = only().ended = false;
        if (!joined()) return;
        if (state == ClockState::running) {
            if (before != ClockState::running && before != ClockState::paused) message(x, mfvp_begin);
            if (before == ClockState::paused && position == current_position) clock_restart(x);
            else clock_start(x, position);
        } else if (state == ClockState::paused) {
            clock_pause(x);
        } else {
            clock_stop(x);
            message(x, mfvp_flush);
            message(x, mfvp_end);
        }
    }
    void shutting(Context& x) override { leave(x); }
    void host_event(Context& x, Dword code, Va, Va) override {
        if (code != ec_complete || streams.empty()) return;
        only().ended = true;
        only().wake(x);
    }
    std::optional<Time> host_time(Context& x) override {
        const auto from = Ptr::add(x, clock.get());
        const Scratch s(x, 8);
        if (!from || failed(Dword(x.invoke(from.get(), 10, s)))) return {}; // GetTime
        return x.memory.read<Time>(s);
    }
    ClockState host_state() const override { return state; }
    // Takes a mixer and a presenter of the program, or the picture path of the sink for none.
    Dword use(Context& x, Va mixer, Va presenter) {
        leave(x);
        only().unclocked = mixer || presenter;
        if (!mixer && !presenter) return s_ok;
        const auto hr = join(x, shared_from_this(), mixer, presenter);
        if (failed(hr)) return only().unclocked = false, hr;
        return only().type ? only().describe(x, read_items(x, only().type.get())) : Dword(s_ok);
    }
    Dword service(Context& x, const Guid& service, const Guid& interface, Va out) override {
        if (joined()) {
            const auto hr = EvrHost::service(x, service, interface, out);
            return hr == e_service && service != service_acceleration ? Renderer::service(x, service, interface, out) : hr;
        }
        if (service == service_acceleration) return interface == iid_manager9 ? accelerate(x, interface, out) : Dword(e_no_interface);
        if (faces(service).empty()) return Renderer::service(x, service, interface, out);
        const auto* f = face(service, interface);
        if (!f) return e_no_interface;
        add_ref();
        x.memory.write(out, Object::pointer(*f));
        return s_ok;
    }
    // Memory for pictures. The device manager has no device: decoders fall
    // back to their software.
    Dword accelerate(Context& x, const Guid& interface, Va out) {
        if (streams.empty()) return e_shutdown;
        auto& s = only();
        const Scratch cells(x, 32);
        if (interface == iid_manager9) {
            if (joined()) return EvrHost::service(x, service_acceleration, interface, out);
            if (!s.manager) {
                if (const auto hr = Dword(x.system("dxva2.dll", "DXVA2CreateDirect3DDeviceManager9", cells, cells + 8)); failed(hr)) return hr;
                s.manager = Ptr::take(x.memory.read<Va>(cells + 8));
            }
            x.memory.write(cells, interface);
            return Dword(x.invoke(s.manager.get(), 0, Va(cells), out));
        }
        if (interface != iid_sample_allocator && interface != iid_sample_allocator_callback) return e_no_interface;
        if (!s.allocator) {
            x.memory.write(cells, iid_sample_allocator_ex);
            if (const auto hr = Dword(x.system("mfplat.dll", "MFCreateVideoSampleAllocatorEx", cells, cells + 16)); failed(hr)) return hr;
            s.allocator = Ptr::take(x.memory.read<Va>(cells + 16));
        }
        x.memory.write(cells, interface);
        return Dword(x.invoke(s.allocator.get(), 0, Va(cells), out));
    }

    Va InitializeRenderer(Context& x) {
        if (down()) return e_shutdown;
        return use(x, x.arg(1), x.arg(2));
    }

    Va NotifyPreroll(Context& x) {
        if (down()) return e_shutdown;
        auto& s = only();
        if (!s.type) return e_not_initialized;
        if (!s.waiting.empty()) return s.queue(x, me_sink_prerolled);
        s.prerolls = true;
        for (auto n = s.requests_at_start(); n--;) s.queue(x, me_sink_request);
        return s_ok;
    }

    // Late pictures are left out as it is; there is no more to give up.
    Va SetDropMode(Context& x) { return x.u32(1) ? e_no_drop_mode : Dword(s_ok); }
    Va SetQualityLevel(Context& x) { return x.u32(1) ? e_no_quality_level : Dword(s_ok); }
    Va GetDropMode(Context& x) { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va GetQualityLevel(Context& x) { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va DropTime(Context&) { return e_no_drop_time; }

    std::pair<Dword, Dword> native(Context& x) const override {
        if (streams.empty() || !only().type) return {};
        const auto& s = only();
        auto [w, h] = std::pair{Va(s.width), Va(s.height)};
        const auto [a, b] = halves(read_items(x, s.type.get()).u64(mt_aspect).value_or(ratio(1, 1)));
        if (a > b && b) w = w * a / b;
        else if (a && b > a) h = h * b / a;
        return {Dword(w), Dword(h)};
    }
};

void VideoStream::present(Context& x, Va sample) {
    const auto owner = std::static_pointer_cast<VideoSink>(sink.lock());
    if (!owner || chain.stages.empty()) return;
    if (owner->joined()) {
        owner->feed(x, 0, sample, [&] { return !removed && !owner->down() && owner->state == ClockState::running && owner->joined(); });
        return;
    }
    const Scratch cell(x, 8);
    const bool timed = !failed(Dword(x.invoke(sample, 35, cell)));
    const auto time = timed ? x.memory.read<Time>(cell) : Time{};
    const auto w = width, h = height;
    std::deque<Ptr> made;
    if (failed(chain.push(x, sample, made)) || made.empty()) return;
    std::vector<Byte> data;
    if (failed(read_sample(x, made.back().get(), data)) || data.size() < std::size_t{w} * h * 4) return;
    Picture picture{Long(w), Long(h)};
    std::memcpy(picture.pixels.data(), data.data(), std::size_t{w} * h * 4);
    owner->show(x, std::move(picture), time);
}
Dword VideoStream::describe(Context& x, const Items& items) {
    const auto owner = std::static_pointer_cast<VideoSink>(sink.lock());
    return owner && owner->joined() ? owner->set_type(x, 0, &items) : Dword(s_ok);
}
bool VideoStream::holds(Context& x, Dword marker) {
    const auto owner = std::static_pointer_cast<VideoSink>(sink.lock());
    if (marker != 1 || !owner || !owner->joined()) return false; // MFSTREAMSINK_MARKER_ENDOFSEGMENT
    if (!std::exchange(ending, true)) owner->message(x, mfvp_end_of_stream);
    if (!ended) return true;
    ending = ended = false;
    return false;
}
Va VideoStream::Flush(Context& x) {
    const auto hr = TimedStream::Flush(x);
    ending = ended = false;
    if (const auto owner = std::static_pointer_cast<VideoSink>(sink.lock()); owner && owner->joined()) owner->message(x, mfvp_flush);
    return hr;
}
Va VideoStream::GetService(Context& x) {
    const auto s = sink.lock();
    if (removed || !s) return e_sink_removed;
    auto& owner = static_cast<VideoSink&>(*s);
    // Only the stream has the allocator.
    if (x.arg(1) && x.arg(2) && x.arg(3) && x.id(1) == service_acceleration) return owner.accelerate(x, x.id(2), x.arg(3));
    return owner.GetService(x);
}

constexpr Method renderer_methods[] = {MEDIA_METHOD(VideoSink, InitializeRenderer)};
constexpr Interface renderer_type{"IMFVideoRenderer", iid_video_renderer, nullptr, renderer_methods};
constexpr Method preroll_methods[] = {MEDIA_METHOD(VideoSink, NotifyPreroll)};
constexpr Interface preroll_type{"IMFMediaSinkPreroll.Video", iid_sink_preroll, nullptr, preroll_methods};
constexpr Method advise_methods[] = {
    MEDIA_METHOD(VideoSink, SetDropMode), MEDIA_METHOD(VideoSink, SetQualityLevel), MEDIA_METHOD(VideoSink, GetDropMode),
    MEDIA_METHOD(VideoSink, GetQualityLevel), MEDIA_METHOD(VideoSink, DropTime),
};
constexpr Interface advise_type{"IMFQualityAdvise", iid_quality_advise, nullptr, advise_methods};

std::shared_ptr<VideoSink> make_renderer(Context& x) {
    const auto sink = x.core.make<VideoSink>();
    sink->Attributes::items.set(force_bob, 0);
    const auto stream = x.core.make<VideoStream>();
    stream->items.set(required_samples, 1);
    stream->items.set(sa_d3d_aware, 1);
    stream->depth = 3;
    stream->skips = true;
    sink->append(stream, 0, {});
    return sink;
}

Va create_renderer(Context& x) {
    if (!x.arg(1)) return e_pointer;
    return x.give(x.arg(1), make_renderer(x), x.id(0));
}
// A part that an activation object names. Null when it names none, or when it may fail and does.
Dword make_part(Context& x, const Items& items, const PartKeys& keys, const Guid& interface, Ptr& out) {
    const Scratch s(x, 40);
    x.memory.write<Va>(s, 0);
    x.memory.write(s + 8, interface);
    Dword hr = s_ok;
    const auto* activate = items.find(keys.activate);
    if (activate && activate->unknown) {
        const auto maker = x.query(activate->unknown.get(), iid_activate);
        hr = maker ? Dword(x.invoke(maker.get(), 33, s + 8, s)) : Dword(e_no_interface); // ActivateObject
    } else if (const auto type = items.id(keys.type)) {
        x.memory.write(s + 24, *type);
        hr = Dword(x.system("ole32.dll", "CoCreateInstance", s + 24, 0, 1, s + 8, s));
    }
    if (!failed(hr)) out = Ptr::take(x.memory.read<Va>(s));
    return failed(hr) && !(items.u32(keys.flags, 0) & 1) ? hr : Dword(s_ok);
}
Va create_activate(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto activate = x.core.make<SinkActivate>();
    activate->items.set(activate_window, Value::u64(x.arg(0)));
    activate->create = [](Context& x, Activate& a, Ptr& out) -> Dword {
        const auto sink = make_renderer(x);
        Ptr mixer, presenter;
        auto hr = make_part(x, a.items, mixer_keys, iid_transform, mixer);
        if (!failed(hr)) hr = make_part(x, a.items, presenter_keys, iid_video_presenter, presenter);
        if (!failed(hr) && (mixer || presenter)) hr = sink->use(x, mixer.get(), presenter.get());
        if (failed(hr)) {
            x.core.release(x, *sink);
            return hr;
        }
        const auto window = a.items.u64(activate_window).value_or(0);
        sink->window = window;
        if (window && sink->joined()) {
            const Scratch s(x, 8);
            if (!failed(sink->service(x, service_render, display_type.id, s))) x.invoke(Ptr::take(x.memory.read<Va>(s)).get(), 9, window); // SetVideoWindow
        }
        out = Ptr::take(sink->pointer(media_sink_type));
        return s_ok;
    };
    return x.give(x.arg(1), activate, activate_type);
}

constexpr Export exports[] = {
    {"mf.dll", "MFCreateVideoRenderer", create_renderer}, {"mf.dll", "MFCreateVideoRendererActivate", create_activate},
    {"evr.dll", "MFCreateVideoRenderer", create_renderer},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media::mf {
Dword pictures_shown(Context& x, Va display_control) {
    const auto sink = x.core.as<VideoSink>(display_control);
    return sink ? sink->pictures : 0;
}
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_video_renderer_exports() { return mf::exports; }
} // namespace transmute::win64::media
