#include "win64/media/evr.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

// The video presenter: takes the pictures of a mixer, keeps a few of them
// until the clock gets to their times, and draws them into the window of the
// program. It also owns the Direct3D 9 device that the parts of the renderer
// and decoders share.
namespace transmute::win64::media::mf {
namespace {

constexpr Guid iid_quality_advise = guid(0xec15e2e9, 0xe36b, 0x4f7c, {0x87, 0x58, 0x77, 0xd4, 0x52, 0xef, 0x4c, 0xe7});
constexpr Guid iid_advise_limits = guid(0xdfcd8e4d, 0x30b5, 0x4567, {0xac, 0xaa, 0x8e, 0xb5, 0xb7, 0x85, 0x3d, 0xc9});
constexpr Guid iid_qual_prop = guid(0x1bd0ecb0, 0xf8e2, 0x11ce, {0xaa, 0xc6, 0x00, 0x20, 0xaf, 0x0b, 0x99, 0xa3});
constexpr Guid iid_video_media_type = guid(0xb99f381f, 0xa8f9, 0x47a2, {0xa5, 0xaf, 0xca, 0x3a, 0x22, 0x5a, 0x38, 0x90});
constexpr std::size_t most_ready = 3;
enum : unsigned { t_attributes = 8, t_available = 14, t_set_output = 16, t_input_type = 17, t_output = 25 }; // IMFTransform

extern const Interface presenter_type, presenter_client_type, presenter_display_type, presenter_rate_type, presenter_service_type, presenter_device_type, presenter_quality_type,
    presenter_limits_type, presenter_counts_type, presenter_mapper_type, presenter_manager_type;

struct Presenter : Object, Display {
    struct Ready { Picture picture; std::optional<Time> time; };
    enum class Run { stopped, running, paused };

    Ptr manager, device, target_sample; // the last is what other mixers draw on
    Ptr mixer, host, clock, type;
    Dword token{};
    Shown native_{};             // of the leading stream when types were negotiated
    Share zoom;
    Dword width{}, height{};     // of the pictures that are mixed
    std::deque<Ready> ready;
    Run run{Run::stopped};
    double rate{1};
    bool down{}, streaming{}, ended{}, first{true}; // first: nothing shown since the last flush
    Dword steps{}, serial{};     // serial: of what is ready; a flush makes the rest old
    bool working{}, again{};
    Va alarm{};

    std::vector<const Interface*> interfaces() const override {
        return {&presenter_type, &presenter_client_type, &presenter_display_type, &presenter_rate_type, &presenter_service_type, &presenter_device_type, &presenter_quality_type,
                &presenter_limits_type, &presenter_counts_type, &presenter_mapper_type, &presenter_manager_type};
    }

    Dword setup(Context& x) {
        const auto desktop = x.user("GetDesktopWindow");
        const auto d3d = Ptr::take(x.system("d3d9.dll", "Direct3DCreate9", 32));
        if (!d3d) return e_fail;
        struct Parameters { Dword width, height, format, count, samples, quality, effect, pad; Va window; Dword windowed, depth, depth_format, flags, refresh, interval; }; // D3DPRESENT_PARAMETERS
        static_assert(sizeof(Parameters) == 64);
        const Scratch s(x, sizeof(Parameters) + 16);
        x.memory.write(s + 16, Parameters{16, 16, 22, 1, 0, 0, 3, 0, desktop, 1, 0, 0, 0x10, 0, 0x80000000}); // copied, for video, at once
        const Dword flags = 0x20 | 4 | 2 | 0x800; // software vertex processing, multithreaded, the FPU and the windows as they are
        if (const auto hr = Dword(x.invoke(d3d.get(), 16, 0, 1, desktop, flags, s + 16, s)); failed(hr)) return hr;
        device = Ptr::take(x.memory.read<Va>(s));
        if (const auto hr = Dword(x.system("dxva2.dll", "DXVA2CreateDirect3DDeviceManager9", s, s + 8)); failed(hr)) return hr;
        token = x.memory.read<Dword>(s);
        manager = Ptr::take(x.memory.read<Va>(s + 8));
        return Dword(x.invoke(manager.get(), 3, device.get(), token)); // ResetDevice
    }
    void closing(Context& x) override {
        down = true;
        release_host(x);
        manager.reset(), device.reset();
    }
    void release_host(Context& x) {
        flush(x);
        streaming = false;
        mixer.reset(), host.reset(), clock.reset(), type.reset(), target_sample.reset();
    }

    // ---- The mixer ----

    void set_zoom(Context& x) {
        const auto m = Ptr::add(x, mixer.get());
        const Scratch s(x, 48);
        x.memory.write<Va>(s, 0);
        if (!m || failed(Dword(x.invoke(m.get(), t_attributes, s)))) return;
        const auto settings = Ptr::take(x.memory.read<Va>(s));
        if (!settings) return;
        x.memory.write(s + 8, zoom_rect);
        x.memory.write(s + 24, zoom);
        x.invoke(settings.get(), 26, s + 8, s + 24, 16); // SetBlob
    }
    void read_native(Context& x) {
        const Scratch s(x, 8);
        native_ = {};
        const auto m = Ptr::add(x, mixer.get());
        if (!m || failed(Dword(x.invoke(m.get(), t_input_type, 0, s)))) return;
        const auto t = Ptr::take(x.memory.read<Va>(s));
        native_ = shown_of(read_items(x, t.get()));
    }
    // Agrees with the mixer on a type, for pictures as large as they are shown.
    Dword negotiate(Context& x) {
        if (!mixer) return e_invalid_request;
        const auto m = Ptr::add(x, mixer.get());
        read_native(x);
        type.reset(), target_sample.reset();
        const Scratch s(x, 8);
        Dword hr = e_no_more_types;
        for (Dword i = 0; i < 64; ++i) {
            x.memory.write<Va>(s, 0);
            if (const auto r = Dword(x.invoke(m.get(), t_available, 0, i, s)); failed(r)) {
                if (!i) hr = r;
                break;
            }
            const auto offered = Ptr::take(x.memory.read<Va>(s));
            auto items = read_items(x, offered.get());
            const auto subtype = items.id(mt_subtype);
            if (!subtype || (*subtype != video_rgb32 && *subtype != video_argb32)) continue;
            auto [w, h] = halves(items.u64(mt_frame_size).value_or(0));
            const auto to = target.value_or(Rect{});
            if (window && to.right > to.left && to.bottom > to.top) {
                w = Dword(to.right - to.left), h = Dword(to.bottom - to.top);
                items.set(mt_frame_size, Value::u64(ratio(w, h)));
                struct { Dword x{}, y{}; Dword width, height; } area{0, 0, w, h};
                std::vector<Byte> bytes(sizeof area);
                std::memcpy(bytes.data(), &area, sizeof area);
                items.erase(mt_minimum_aperture);
                items.set(mt_geometric_aperture, Value::bytes(std::move(bytes)));
                items.set(mt_sample_size, w * h * 4);
                // The mixer keeps the proportions of the video. When they are of no interest, the
                // pixels of this type have the shape that makes the picture fill it.
                auto a = Va(1), b = Va(1);
                if (!(aspect_mode & 1) && native_.across && native_.down) {
                    a = Va(native_.across) * h, b = Va(native_.down) * w;
                    const auto d = std::gcd(a, b);
                    a /= d, b /= d;
                    while (a >> 31 || b >> 31) a = std::max<Va>(a >> 1, 1), b = std::max<Va>(b >> 1, 1);
                }
                items.set(mt_aspect, Value::u64(ratio(Dword(a), Dword(b))));
            }
            if (!w || !h) continue;
            const auto wanted = make_media_type(x, std::move(items));
            auto object = Ptr::take(wanted->pointer(media_type_type));
            if (hr = Dword(x.invoke(m.get(), t_set_output, 0, object.get(), 0)); failed(hr)) continue;
            type = std::move(object);
            width = w, height = h;
            return s_ok;
        }
        return hr;
    }
    // Another picture of the mixer, or with `repeat` the last one once more.
    Dword mix(Context& x, bool repeat, Picture& out, std::optional<Time>& time) {
        if (!mixer) return e_invalid_request;
        if (!type) if (const auto hr = negotiate(x); failed(hr)) return hr;
        const auto m = Ptr::add(x, mixer.get());
        if (is_own_mixer(x, m.get())) return mix_picture(x, m.get(), repeat, Long(width), Long(height), out, time);
        const Scratch s(x, 64);
        if (!target_sample) {
            if (const auto hr = Dword(x.invoke(device.get(), 28, width, height, 21, 0, 0, 1, s, 0)); failed(hr)) return hr; // CreateRenderTarget
            const auto surface = Ptr::take(x.memory.read<Va>(s));
            target_sample = make_surface_sample(x, surface.get());
        }
        const auto sample = Ptr::add(x, target_sample.get());
        const auto desired = x.query(sample.get(), iid_desired_sample);
        if (repeat) x.invoke(desired.get(), 4, Va(shown_at), 0);
        else x.invoke(desired.get(), 5);
        x.memory.write(s, std::array<Va, 4>{0, sample.get(), 0, 0}); // MFT_OUTPUT_DATA_BUFFER
        if (const auto hr = Dword(x.invoke(m.get(), t_output, 0, 1, s, s + 32)); failed(hr)) return hr;
        Ptr::take(x.memory.read<Va>(s + 24)); // events that came with it
        if (!failed(Dword(x.invoke(sample.get(), 35, s)))) time = x.memory.read<Time>(s);
        Surface pixels;
        if (const auto hr = load_surface(x, surface_of(x, sample.get()).get(), pixels); failed(hr)) return hr;
        out = Picture(Long(pixels.plane.width), Long(pixels.plane.height));
        for (Dword y = 0; y < pixels.plane.height; ++y)
            std::memcpy(out.pixels.data() + std::size_t(y) * pixels.plane.width, pixels.bytes.data() + pixels.plane.stride * std::ptrdiff_t(y), std::size_t(pixels.plane.width) * 4);
        return s_ok;
    }
    // Makes the last picture again, after a change of how it is to look.
    void remix(Context& x) {
        if (down || shown.pixels.empty()) return;
        Picture p;
        std::optional<Time> time;
        if (failed(mix(x, true, p, time))) return draw(x);
        shown = std::move(p);
        draw(x);
    }

    // ---- On time ----

    void notify(Context& x, Dword code, Va first_value = 0, Va second = 0) {
        if (const auto h = Ptr::add(x, host.get())) x.invoke(h.get(), 3, code, first_value, second);
    }
    void flush(Context& x) {
        ready.clear();
        ++serial;
        first = true, ended = false, steps = 0;
        if (alarm) cancel_job(x, std::exchange(alarm, 0));
    }
    // How long the picture has to wait, in milliseconds, or nothing if that depends on the clock.
    std::optional<Dword> wait_for(Context& x, const Ready& r) {
        if (steps) return 0;
        const auto c = Ptr::add(x, clock.get());
        // Without the clock running, the first picture is all there is to see.
        if (run == Run::paused || (run == Run::stopped && c)) return first ? std::optional(0u) : std::nullopt;
        if (!c || !r.time) return 0;
        const auto due = *r.time;
        const Scratch s(x, 16);
        if (failed(Dword(x.invoke(c.get(), 4, 0, s, s + 8)))) return 0; // GetCorrelatedTime
        const auto now = x.memory.read<Time>(s);
        if (rate == 0) return first ? std::optional(0u) : std::nullopt;
        const auto left = rate < 0 ? now - due : due - now;
        return left <= 0 ? 0 : Dword(std::clamp(std::ceil(double(left) / std::abs(rate) / 10'000), 1., 1000.));
    }
    void wake(Context& x) {
        if (std::exchange(again, true) || working) return;
        if (!clock) return work(x); // each picture is shown as it comes
        run_later(x, multithreaded_queue, [self = std::static_pointer_cast<Presenter>(shared_from_this())](Context& x) { self->work(x); });
    }
    void work(Context& x) {
        if (working) return;
        working = true;
        while (std::exchange(again, false) && !down) {
            for (bool moved = true; moved && !down;) {
                moved = false;
                while (!down && streaming && ready.size() < most_ready) {
                    Ready r;
                    const auto mine = serial;
                    const auto hr = mix(x, false, r.picture, r.time);
                    if (hr == e_stream_change || hr == e_type_not_set) {
                        if (failed(negotiate(x))) break;
                        continue;
                    }
                    if (failed(hr)) break;
                    if (mine != serial) continue;
                    ready.push_back(std::move(r));
                    moved = true;
                }
                if (ready.empty()) {
                    if (std::exchange(ended, false)) notify(x, ec_complete, s_ok);
                    break;
                }
                const auto mine = serial;
                const auto wait = wait_for(x, ready.front());
                if (mine != serial || ready.empty()) {
                    moved = true;
                    continue;
                }
                if (!wait) break;
                if (*wait) {
                    if (alarm) cancel_job(x, std::exchange(alarm, 0));
                    alarm = run_after(x, *wait, [weak = weak_from_this()](Context& x) {
                        if (const auto p = std::static_pointer_cast<Presenter>(weak.lock())) p->alarm = 0, p->wake(x);
                    });
                    break;
                }
                auto r = std::move(ready.front());
                ready.pop_front();
                moved = true;
                // One that the next has overtaken is left out.
                if (!steps && !first && clock && run == Run::running && !ready.empty() && wait_for(x, ready.front()) == 0u) continue;
                if (mine != serial) continue;
                if (steps && --steps) continue;
                const bool stepped = std::exchange(first, false) ? false : run == Run::paused;
                show(x, std::move(r.picture), r.time.value_or(0));
                if (stepped) notify(x, ec_step_complete, 0);
                x.settle();
            }
        }
        working = false;
    }

    // ---- IMFVideoPresenter ----

    Va ProcessMessage(Context& x) {
        const auto what = x.u32(1);
        if (down) return what == mfvp_end ? s_ok : e_shutdown;
        switch (what) {
        case mfvp_flush: flush(x); return s_ok;
        case mfvp_new_type: return negotiate(x);
        case mfvp_begin:
            streaming = true;
            wake(x);
            return s_ok;
        case mfvp_input:
            if (!mixer) return e_invalid_request;
            wake(x);
            return s_ok;
        case mfvp_end:
            streaming = false;
            flush(x);
            return s_ok;
        case mfvp_end_of_stream:
            ended = true;
            wake(x);
            return s_ok;
        case mfvp_step:
            steps = std::max(x.u32(2), 1u);
            wake(x);
            return s_ok;
        case mfvp_cancel_step: steps = 0; return s_ok;
        default: return e_invalid_arg;
        }
    }
    Va GetCurrentMediaType(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (down) return e_shutdown;
        if (!type) return e_not_initialized;
        const auto t = x.query(type.get(), iid_video_media_type);
        if (!t) return e_no_interface;
        x.put(1, Ptr::add(x, t.get()).detach());
        return s_ok;
    }
    Va moved(Context& x, Run next) {
        if (down) return e_shutdown;
        run = next;
        if (next == Run::stopped) flush(x);
        wake(x);
        return s_ok;
    }
    Va OnClockStart(Context& x) {
        if (!down && Time(x.arg(2)) != current_position && run != Run::stopped) flush(x); // a jump
        return moved(x, Run::running);
    }
    Va OnClockStop(Context& x) { return moved(x, Run::stopped); }
    Va OnClockPause(Context& x) { return moved(x, Run::paused); }
    Va OnClockRestart(Context& x) { return moved(x, Run::running); }
    Va OnClockSetRate(Context& x) {
        if (down) return e_shutdown;
        rate = x.call.fp<float>(2);
        wake(x);
        return s_ok;
    }
    Va InitServicePointers(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto lookup = Ptr::add(x, x.arg(1));
        release_host(x);
        down = false;
        clock = look_up(x, lookup.get(), service_render, iid_clock);
        host = look_up(x, lookup.get(), service_render, iid_events);
        mixer = look_up(x, lookup.get(), service_mixer, iid_transform);
        if (!mixer) return e_invalid_request;
        set_zoom(x);
        read_native(x);
        return s_ok;
    }
    Va ReleaseServicePointers(Context& x) {
        release_host(x);
        down = true;
        return s_ok;
    }

    // ---- IMFVideoDisplayControl ----

    bool closed() const override { return down; }
    bool typed() const override { return bool(type); }
    std::pair<Dword, Dword> native(Context&) const override { return {native_.across, native_.down}; }
    void repaint(Context& x) override { remix(x); }
    // The picture has its zoom, its overlay and, in a given place, its borders from the mixer.
    void draw(Context& x) override {
        if (!window || shown.pixels.empty() || !Dword(x.user("IsWindow", window))) return;
        const auto to = area(x);
        if (to.right <= to.left || to.bottom <= to.top) return;
        const bool exact = target && Dword(shown.width) == width && Dword(shown.height) == height;
        paint(x, to, !exact && aspect_mode & 1 && native_.across && native_.down ? fitted(to, native_.across, native_.down) : to, shown, Share{});
    }
    Va GetNativeVideoSize(Context& x) {
        if (!x.arg(1) && !x.arg(2)) return e_pointer;
        if (down) return e_shutdown;
        x.put(1, std::array{native_.part.width, native_.part.height});
        x.put(2, std::array{native_.across, native_.down});
        return s_ok;
    }
    Va SetVideoPosition(Context& x) {
        if (!x.arg(1) && !x.arg(2)) return e_pointer;
        if (!window) return e_pointer; // as Windows says it
        auto z = zoom;
        auto to = target;
        if (x.arg(1)) {
            z = x.memory.read<Share>(x.arg(1));
            if (!z.valid() || z.left >= z.right || z.top >= z.bottom) return e_invalid_arg;
        }
        if (x.arg(2)) {
            to = x.memory.read<Rect>(x.arg(2));
            if (to->left > to->right || to->top > to->bottom) return e_invalid_arg;
        }
        zoom = z, target = to;
        if (x.arg(1)) set_zoom(x);
        if (x.arg(2) && type) negotiate(x);
        remix(x);
        return s_ok;
    }
    Va GetVideoPosition(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(1, zoom);
        x.put(2, target.value_or(Rect{}));
        return s_ok;
    }
    Va SetAspectRatioMode(Context& x) {
        if (x.u32(1) & ~0xfu) return e_invalid_arg;
        aspect_mode = x.u32(1);
        if (type) negotiate(x);
        remix(x);
        return s_ok;
    }
    Va RepaintVideo(Context& x) {
        if (down) return e_shutdown;
        draw(x);
        return s_ok;
    }

    // ---- Services and the rest ----

    Va GetService(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        x.put(3, Va{});
        if (x.id(1) == service_render) return query(x, x.id(2), x.arg(3));
        if (x.id(1) == service_acceleration) return x.id(2) == iid_manager9 ? query(x, x.id(2), x.arg(3)) : e_no_interface;
        return e_service;
    }
    template<unsigned Slot, unsigned Arguments> Va Manage(Context& x) {
        std::array<Va, Arguments + 1> args{manager.get()};
        for (unsigned i = 1; i <= Arguments; ++i) args[i] = x.arg(i);
        const auto keep = Ptr::add(x, manager.get());
        return x.guest(x.memory.read<Va>(x.memory.read<Va>(keep.get()) + 8 * Slot), std::span<const Va>(args));
    }
    Va GetDeviceID(Context& x) { return x.put(1, iid_device9) ? s_ok : e_pointer; }
    Va GetSlowestRate(Context& x) { return down ? e_shutdown : x.put(3, 0.f) ? s_ok : e_pointer; }
    Va GetFastestRate(Context& x) {
        if (down) return e_shutdown;
        if (!x.arg(3)) return e_pointer;
        if (!type) return e_invalid_request;
        x.put(3, x.u32(1) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max());
        return s_ok;
    }
    Va IsRateSupported(Context& x) {
        if (down) return e_shutdown;
        x.put(3, x.call.fp<float>(2));
        return s_ok;
    }
    Va SetDropMode(Context& x) { return x.u32(1) ? mf_error(0xa028) : Dword(s_ok); }
    Va SetQualityLevel(Context& x) { return x.u32(1) ? mf_error(0xa029) : Dword(s_ok); }
    Va GetZero(Context& x) { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va DropTime(Context&) { return mf_error(0xa02a); }
    // From the place in the output to that in the video, and from there to the stream.
    Va MapOutputCoordinateToInputStream(Context& x) {
        if (!x.arg(5) || !x.arg(6)) return e_pointer;
        const auto mapper = mixer ? x.query(mixer.get(), iid_position_mapper) : Ptr{};
        const auto across = zoom.left + x.call.fp<float>(1) * (zoom.right - zoom.left), down_ = zoom.top + x.call.fp<float>(2) * (zoom.bottom - zoom.top);
        if (!mapper) return e_invalid_request;
        return x.invoke_fp(mapper.get(), 3, {std::bit_cast<Dword>(across), std::bit_cast<Dword>(down_), x.arg(3), x.arg(4), x.arg(5), x.arg(6)}, {{0, 4, 4, 0}, 0});
    }
};

constexpr Method presenter_methods[] = {
    MEDIA_METHOD(Presenter, OnClockStart), MEDIA_METHOD(Presenter, OnClockStop), MEDIA_METHOD(Presenter, OnClockPause), MEDIA_METHOD(Presenter, OnClockRestart),
    MEDIA_METHOD(Presenter, OnClockSetRate),
};
constexpr Interface presenter_clock_type{"IMFClockStateSink.Presenter", iid_clock_sink, nullptr, presenter_methods};
constexpr Method message_methods[] = {MEDIA_METHOD(Presenter, ProcessMessage), MEDIA_METHOD(Presenter, GetCurrentMediaType)};
constexpr Interface presenter_type{"IMFVideoPresenter", iid_video_presenter, &presenter_clock_type, message_methods};
constexpr Method client_methods[] = {MEDIA_METHOD(Presenter, InitServicePointers), MEDIA_METHOD(Presenter, ReleaseServicePointers)};
constexpr Interface presenter_client_type{"IMFTopologyServiceLookupClient.Presenter", iid_service_client, nullptr, client_methods};
constexpr Method display_methods[] = {
    MEDIA_METHOD(Presenter, GetNativeVideoSize), MEDIA_METHOD(Display, GetIdealVideoSize), MEDIA_METHOD(Presenter, SetVideoPosition), MEDIA_METHOD(Presenter, GetVideoPosition),
    MEDIA_METHOD(Presenter, SetAspectRatioMode), MEDIA_METHOD(Display, GetAspectRatioMode), MEDIA_METHOD(Display, SetVideoWindow), MEDIA_METHOD(Display, GetVideoWindow),
    MEDIA_METHOD(Presenter, RepaintVideo), MEDIA_METHOD(Display, GetCurrentImage), MEDIA_METHOD(Display, SetBorderColor), MEDIA_METHOD(Display, GetBorderColor),
    MEDIA_METHOD(Display, SetRenderingPrefs), MEDIA_METHOD(Display, GetRenderingPrefs), MEDIA_METHOD(Display, SetFullscreen), MEDIA_METHOD(Display, GetFullscreen),
};
constexpr Interface presenter_display_type{"IMFVideoDisplayControl.Presenter", guid(0xa490b1e4, 0xab84, 0x4d31, {0xa1, 0xb2, 0x18, 0x1e, 0x03, 0xb1, 0x07, 0x7a}), nullptr, display_methods};
constexpr Method rate_methods[] = {MEDIA_METHOD(Presenter, GetSlowestRate), MEDIA_METHOD(Presenter, GetFastestRate), MEDIA_METHOD(Presenter, IsRateSupported)};
constexpr Interface presenter_rate_type{"IMFRateSupport.Presenter", iid_rate_support, nullptr, rate_methods};
constexpr Method service_methods[] = {MEDIA_METHOD(Presenter, GetService)};
constexpr Interface presenter_service_type{"IMFGetService.Presenter", iid_get_service, nullptr, service_methods};
constexpr Method device_methods[] = {MEDIA_METHOD(Presenter, GetDeviceID)};
constexpr Interface presenter_device_type{"IMFVideoDeviceID.Presenter", iid_video_device_id, nullptr, device_methods};
constexpr Method quality_methods[] = {MEDIA_METHOD(Presenter, SetDropMode), MEDIA_METHOD(Presenter, SetQualityLevel), {"GetDropMode", bound<Presenter, &Presenter::GetZero>},
                                      {"GetQualityLevel", bound<Presenter, &Presenter::GetZero>}, MEDIA_METHOD(Presenter, DropTime)};
constexpr Interface presenter_quality_type{"IMFQualityAdvise.Presenter", iid_quality_advise, nullptr, quality_methods};
constexpr Method limit_methods[] = {{"GetMaximumDropMode", bound<Presenter, &Presenter::GetZero>}, {"GetMinimumQualityLevel", bound<Presenter, &Presenter::GetZero>}};
constexpr Interface presenter_limits_type{"IMFQualityAdviseLimits", iid_advise_limits, nullptr, limit_methods};
constexpr Method count_methods[] = {MEDIA_MISSING(get_FramesDroppedInRenderer), MEDIA_MISSING(get_FramesDrawn), MEDIA_MISSING(get_AvgFrameRate), MEDIA_MISSING(get_Jitter),
                                    MEDIA_MISSING(get_AvgSyncOffset), MEDIA_MISSING(get_DevSyncOffset)};
constexpr Interface presenter_counts_type{"IQualProp.Presenter", iid_qual_prop, nullptr, count_methods};
constexpr Method mapper_methods[] = {MEDIA_METHOD(Presenter, MapOutputCoordinateToInputStream)};
constexpr Interface presenter_mapper_type{"IMFVideoPositionMapper.Presenter", iid_position_mapper, nullptr, mapper_methods};
constexpr Method manager_methods[] = {
    {"ResetDevice", bound<Presenter, &Presenter::Manage<3, 2>>}, {"OpenDeviceHandle", bound<Presenter, &Presenter::Manage<4, 1>>},
    {"CloseDeviceHandle", bound<Presenter, &Presenter::Manage<5, 1>>}, {"TestDevice", bound<Presenter, &Presenter::Manage<6, 1>>},
    {"LockDevice", bound<Presenter, &Presenter::Manage<7, 3>>}, {"UnlockDevice", bound<Presenter, &Presenter::Manage<8, 2>>},
    {"GetVideoService", bound<Presenter, &Presenter::Manage<9, 3>>},
};
constexpr Interface presenter_manager_type{"IDirect3DDeviceManager9.Presenter", iid_manager9, nullptr, manager_methods};

} // namespace

Dword make_presenter(Context& x, std::shared_ptr<Object>& out) {
    const auto p = x.core.make<Presenter>();
    p->aspect_mode = 3; // the proportions of the picture and of the pixels
    if (const auto hr = p->setup(x); failed(hr)) {
        x.core.release(x, *p);
        return hr;
    }
    out = p;
    return s_ok;
}

} // namespace transmute::win64::media::mf
