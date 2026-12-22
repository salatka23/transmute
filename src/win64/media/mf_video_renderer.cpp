#include "win64/media/mf_chain.hpp"
#include "win64/media/mf_display.hpp"
#include "win64/media/mf_renderer.hpp"

#include <cstring>

// The enhanced video renderer: pictures are converted to RGB and drawn into
// a window with GDI when their time comes. The sink is its own mixer. Mixers and presenters of the
// program and further streams are refused.
namespace transmute::win64::media::mf {
namespace {

constexpr Guid iid_device_manager = guid(0xa0cade0f, 0x06d5, 0x4cf4, {0xa1, 0xc7, 0xf3, 0xcd, 0xd7, 0x25, 0xaa, 0x75});
constexpr Guid service_acceleration = guid(0xefef5175, 0x5c7d, 0x4ce2, {0xbb, 0xbd, 0x34, 0xff, 0x8b, 0xca, 0x65, 0x54});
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
        return s_ok;
    }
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

struct VideoSink : Renderer, Attributes, Display {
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
    void rate_changed(Context& x, float r) override {
        rate = r;
        if (!streams.empty()) only().wake(x);
    }
    Dword service(Context& x, const Guid& service, const Guid& interface, Va out) override {
        if (service == service_acceleration) return interface == iid_device_manager ? accelerate(x, interface, out) : Dword(e_no_interface);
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
        if (interface == iid_device_manager) {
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
        return x.arg(1) || x.arg(2) ? e_not_impl : s_ok;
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
Va create_activate(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto activate = x.core.make<SinkActivate>();
    activate->items.set(activate_window, Value::u64(x.arg(0)));
    activate->create = [](Context& x, Activate& a, Ptr& out) -> Dword {
        const auto sink = make_renderer(x);
        sink->window = a.items.u64(activate_window).value_or(0);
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
