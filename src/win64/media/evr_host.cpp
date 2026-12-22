#include "win64/media/evr.hpp"

// What joins the mixer and the presenter of a renderer, and the functions of
// evr.dll that make the two.
namespace transmute::win64::media::mf {

namespace {
enum : unsigned { t_set_input = 15, t_message = 23, t_input = 24 };                                                // IMFTransform
enum : unsigned { p_start = 3, p_stop, p_pause, p_restart, p_rate, p_message };                                    // IMFVideoPresenter
enum : Dword { flush = 0, set_manager = 2, begin_streaming = 0x10000000, end_streaming = 0x10000001, end_of_stream = 0x10000002 }; // MFT_MESSAGE_*
constexpr Dword host_poll = 10; // milliseconds; the mixer does not say when it can take a sample
extern const Interface side_lookup_type, side_events_type, side_clock_type;

// The first way that an object has to this interface: as a service, or itself.
Ptr find_service(Context& x, Va object, std::span<const Guid> services, const Guid& interface) {
    const auto provider = x.query(object, iid_get_service);
    const Scratch s(x, 40);
    for (const auto& service : services) {
        if (!provider) break;
        x.memory.write<Va>(s, 0);
        x.memory.write(s + 8, service);
        x.memory.write(s + 24, interface);
        if (!failed(Dword(x.invoke(provider.get(), 3, s + 8, s + 24, s)))) return Ptr::take(x.memory.read<Va>(s));
    }
    return x.query(object, interface);
}
} // namespace

struct HostSide : Object {
    std::weak_ptr<Object> owner; // whose part the host is
    EvrHost* host{};
    bool looking{};
    std::vector<const Interface*> interfaces() const override { return {&side_events_type, &side_clock_type, &side_lookup_type}; }

    Va LookupService(Context& x) {
        const auto keep = owner.lock();
        return keep && host ? look(x, *host) : Va{e_shutdown};
    }
    // (type, index, service, interface, out, count)
    Va look(Context& x, EvrHost& h) {
        if (!looking) return e_not_accepting;
        if (!x.arg(3) || !x.arg(4) || !x.arg(5) || !x.arg(6)) return e_pointer;
        const auto service = x.id(3), interface = x.id(4);
        x.put(5, Va{});
        if (service == service_render) {
            for (const auto* i : interfaces()) if (i->id == interface && i != &side_lookup_type) return query(x, interface, x.arg(5));
            return e_no_interface;
        }
        if (service != service_mixer) return e_service;
        const Guid mixers[]{service_mixer};
        auto found = h.mixer ? find_service(x, h.mixer.get(), mixers, interface) : Ptr{};
        if (!found) return e_no_interface;
        x.put(5, found.detach());
        x.put(6, Dword{1});
        return s_ok;
    }
    Va Notify(Context& x) {
        if (const auto keep = owner.lock(); keep && host) host->host_event(x, x.u32(1), x.arg(2), x.arg(3));
        return s_ok;
    }

    Va GetClockCharacteristics(Context& x) { return x.put(1, Dword{2 | 8}) ? s_ok : e_pointer; } // counts 100 ns, follows the system time
    Va GetCorrelatedTime(Context& x) {
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        const auto keep = owner.lock();
        const auto now = keep && host ? host->host_time(x) : std::nullopt;
        if (!now) return e_no_clock;
        x.put(2, *now), x.put(3, system_time());
        return s_ok;
    }
    Va GetContinuityKey(Context& x) { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va GetState(Context& x) {
        const auto keep = owner.lock();
        return x.put(2, keep && host ? host->host_state() : ClockState::invalid) ? s_ok : e_pointer;
    }
    Va GetProperties(Context& x) {
        if (!x.arg(1)) return e_pointer;
        struct Properties { Va rate; Guid device; Dword flags; Va frequency; Dword tolerance, jitter; }; // MFCLOCK_PROPERTIES
        x.put(1, Properties{0, {}, 0, 10'000'000, 0, 0});
        return s_ok;
    }
};

namespace {
constexpr Method lookup_methods[] = {MEDIA_METHOD(EvrHost, LookupService)};
constexpr Method side_lookup_methods[] = {MEDIA_METHOD(HostSide, LookupService)};
constexpr Interface side_lookup_type{"IMFTopologyServiceLookup.Host", iid_service_lookup, nullptr, side_lookup_methods};
constexpr Method side_events_methods[] = {MEDIA_METHOD(HostSide, Notify)};
constexpr Interface side_events_type{"IMediaEventSink.Host", iid_events, nullptr, side_events_methods};
constexpr Method side_clock_methods[] = {MEDIA_METHOD(HostSide, GetClockCharacteristics), MEDIA_METHOD(HostSide, GetCorrelatedTime), MEDIA_METHOD(HostSide, GetContinuityKey),
                                         MEDIA_METHOD(HostSide, GetState), MEDIA_METHOD(HostSide, GetProperties)};
constexpr Interface side_clock_type{"IMFClock.Host", iid_clock, nullptr, side_clock_methods};
} // namespace
constexpr Interface service_lookup_type{"IMFTopologyServiceLookup", iid_service_lookup, nullptr, lookup_methods};

Ptr look_up(Context& x, Va lookup, const Guid& service, const Guid& interface) {
    const Scratch s(x, 56);
    x.memory.write<Va>(s, 0);
    x.memory.write<Dword>(s + 8, 1);
    x.memory.write(s + 16, service);
    x.memory.write(s + 32, interface);
    if (failed(Dword(x.invoke(lookup, 3, 0, 0, s + 16, s + 32, s, s + 8)))) return {};
    return Ptr::take(x.memory.read<Va>(s));
}

// ---- The host ----------------------------------------------------------

Va EvrHost::LookupService(Context& x) { return side_ ? side_->look(x, *this) : Va{e_not_accepting}; }

Dword EvrHost::join(Context& x, const std::shared_ptr<Object>& self, Va own_mixer, Va own_presenter) {
    leave(x);
    Ptr m, p;
    if (own_mixer) m = x.query(own_mixer, iid_transform);
    else {
        const auto made = make_mixer(x);
        m = x.query(made->block(), iid_transform);
        x.core.release(x, *made);
    }
    if (own_presenter) p = x.query(own_presenter, iid_video_presenter);
    else {
        std::shared_ptr<Object> made;
        if (const auto hr = make_presenter(x, made); failed(hr)) return hr;
        p = x.query(made->block(), iid_video_presenter);
        x.core.release(x, *made);
    }
    if (!m || !p) return e_no_interface;
    // Both have to work with the same kind of device.
    const Scratch ids(x, 32);
    for (int i = 0; i < 2; ++i) {
        const auto device = x.query(i ? p.get() : m.get(), iid_video_device_id);
        if (!device) return e_no_interface;
        if (const auto hr = Dword(x.invoke(device.get(), 3, ids + 16 * i)); failed(hr)) return hr;
    }
    if (x.memory.read<Guid>(ids) != x.memory.read<Guid>(ids + 16)) return e_invalid_arg;

    mixer = std::move(m), presenter = std::move(p);
    const auto side = x.core.make<HostSide>();
    side->owner = self, side->host = this;
    side_ = side;
    const Guid services[]{service_render, service_acceleration};
    if (const auto manager = find_service(x, presenter.get(), services, iid_manager9)) x.invoke(mixer.get(), t_message, set_manager, manager.get());
    side->looking = true;
    Dword hr = s_ok;
    for (const auto* part : {&mixer, &presenter}) {
        const auto client = x.query(part->get(), iid_service_client);
        if (client && !failed(hr)) hr = Dword(x.invoke(client.get(), 3, side->pointer(side_lookup_type)));
    }
    side->looking = false;
    if (failed(hr)) leave(x);
    return hr;
}
void EvrHost::leave(Context& x) {
    const auto p = std::exchange(presenter, {}), m = std::exchange(mixer, {});
    for (const auto* part : {&p, &m})
        if (*part) if (const auto client = x.query(part->get(), iid_service_client)) x.invoke(client.get(), 4);
    if (m) x.invoke(m.get(), t_message, set_manager, 0);
    if (const auto side = std::exchange(side_, {})) {
        side->host = nullptr;
        x.core.release(x, *side);
    }
}
Dword EvrHost::set_type(Context& x, Dword stream, const Items* type) {
    const auto m = Ptr::add(x, mixer.get());
    if (!m) return e_invalid_request;
    if (!type) return Dword(x.invoke(m.get(), t_set_input, stream, 0, 0));
    const auto object = Ptr::take(make_media_type(x, type->copy(x))->pointer(media_type_type));
    if (const auto hr = Dword(x.invoke(m.get(), t_set_input, stream, object.get(), 0)); failed(hr)) return hr;
    return message(x, mfvp_new_type);
}
Dword EvrHost::feed(Context& x, Dword stream, Va sample, const std::function<bool()>& on) {
    const auto m = Ptr::add(x, mixer.get());
    while (m && mixer.get() == m.get() && on()) {
        const auto hr = Dword(x.invoke(m.get(), t_input, stream, sample, 0));
        if (hr == e_not_accepting) {
            x.sleep(host_poll);
            continue;
        }
        if (!failed(hr)) message(x, mfvp_input);
        return hr;
    }
    return s_false;
}
Dword EvrHost::message(Context& x, Dword what, Va data) {
    const auto m = Ptr::add(x, mixer.get()), p = Ptr::add(x, presenter.get());
    if (!m || !p) return e_invalid_request;
    if (what == mfvp_begin) x.invoke(m.get(), t_message, begin_streaming, 0);
    if (what == mfvp_flush) x.invoke(m.get(), t_message, flush, 0);
    if (what == mfvp_end_of_stream) x.invoke(m.get(), t_message, end_of_stream, 0);
    const auto hr = Dword(x.invoke(p.get(), p_message, what, data));
    if (what == mfvp_end) x.invoke(m.get(), t_message, end_streaming, 0);
    return hr;
}
void EvrHost::clock_changed(Context& x, unsigned slot, std::initializer_list<Va> args) {
    for (const auto& part : {Ptr::add(x, mixer.get()), Ptr::add(x, presenter.get())}) {
        const auto sink = part ? x.query(part.get(), iid_clock_sink) : Ptr{};
        if (!sink) continue;
        std::vector<Va> all{sink.get(), Va(system_time())};
        all.insert(all.end(), args);
        x.guest(x.memory.read<Va>(x.memory.read<Va>(sink.get()) + 8 * slot), all);
    }
}
void EvrHost::clock_start(Context& x, Time offset) { clock_changed(x, p_start, {Va(offset)}); }
void EvrHost::clock_stop(Context& x) { clock_changed(x, p_stop, {}); }
void EvrHost::clock_pause(Context& x) { clock_changed(x, p_pause, {}); }
void EvrHost::clock_restart(Context& x) { clock_changed(x, p_restart, {}); }
void EvrHost::clock_rate(Context& x, float rate) {
    for (const auto& part : {Ptr::add(x, mixer.get()), Ptr::add(x, presenter.get())})
        if (const auto sink = part ? x.query(part.get(), iid_clock_sink) : Ptr{})
            x.invoke_fp(sink.get(), p_rate, {Va(system_time()), std::bit_cast<Dword>(rate)}, {{0, 0, 4, 0}, 0});
}
Dword EvrHost::service(Context& x, const Guid& service, const Guid& interface, Va out) {
    x.memory.write<Va>(out, 0);
    if (service != service_mixer && service != service_render && service != service_acceleration) return e_service;
    const auto provider = x.query((service == service_mixer ? mixer : presenter).get(), iid_get_service);
    if (!provider) return e_service;
    const Scratch s(x, 32);
    x.memory.write(s, service);
    x.memory.write(s + 16, interface);
    auto hr = Dword(x.invoke(provider.get(), 3, s, s + 16, out));
    // Presenters know their device manager by the first of these names, or by the second.
    if (hr == e_service && service == service_acceleration) {
        x.memory.write(s, service_render);
        hr = Dword(x.invoke(provider.get(), 3, s, s + 16, out));
    }
    return hr;
}

// ---- evr.dll -----------------------------------------------------------

namespace {

Va create(Context& x, bool mixer, Va outer, const Guid& wanted, Va out) {
    std::shared_ptr<Object> made;
    if (outer && wanted != iid_unknown) return e_no_interface; // as a part it gives its own identity first
    if (mixer) made = make_mixer(x);
    else if (const auto hr = make_presenter(x, made); failed(hr)) return hr;
    if (!outer) return x.give(out, made, wanted);
    made->outer = outer;
    x.memory.write(out, made->block());
    return s_ok;
}
Va create_part(Context& x, bool mixer) {
    if (!x.arg(3)) return e_pointer;
    x.put(3, Va{});
    if (!x.arg(1) || !x.arg(2) || x.id(1) != iid_device9) return e_invalid_arg;
    return create(x, mixer, x.arg(0), x.id(2), x.arg(3));
}
Va create_mixer(Context& x) { return create_part(x, true); }
Va create_presenter(Context& x) { return create_part(x, false); }
Va create_both(Context& x) {
    if (!x.arg(3) || !x.arg(5)) return e_pointer;
    x.put(3, Va{}), x.put(5, Va{});
    if (const auto hr = create(x, true, x.arg(0), x.id(2), x.arg(3)); failed(Dword(hr))) return hr;
    const auto hr = create(x, false, x.arg(1), x.id(4), x.arg(5));
    if (failed(Dword(hr))) {
        Ptr::take(x.memory.read<Va>(x.arg(3)));
        x.put(3, Va{});
    }
    return hr;
}

// evr.dll has names of its own for functions of the platform.
template<std::size_t N> struct Name {
    char text[N];
    constexpr Name(const char (&s)[N]) { std::copy_n(s, N, text); }
};
template<Name Function, unsigned Arguments> Va forward(Context& x) {
    std::array<Va, Arguments> a{};
    for (unsigned i = 0; i < Arguments; ++i) a[i] = x.arg(i);
    return std::apply([&](auto... v) { return x.system("mfplat.dll", Function.text, v...); }, a);
}

constexpr Export exports[] = {
    {"evr.dll", "MFCreateVideoMixer", create_mixer}, {"evr.dll", "MFCreateVideoPresenter", create_presenter}, {"evr.dll", "MFCreateVideoMixerAndPresenter", create_both},
    {"evr.dll", "MFCreateDXSurfaceBuffer", forward<"MFCreateDXSurfaceBuffer", 4>}, {"evr.dll", "MFCalculateImageSize", forward<"MFCalculateImageSize", 4>},
    {"evr.dll", "MFGetPlaneSize", forward<"MFGetPlaneSize", 4>}, {"evr.dll", "MFGetStrideForBitmapInfoHeader", forward<"MFGetStrideForBitmapInfoHeader", 3>},
    {"evr.dll", "MFCreateVideoMediaType", forward<"MFCreateVideoMediaType", 2>}, {"evr.dll", "MFInitVideoFormat_RGB", forward<"MFInitVideoFormat_RGB", 4>},
    {"evr.dll", "MFConvertColorInfoFromDXVA", forward<"MFConvertColorInfoFromDXVA", 2>}, {"evr.dll", "MFConvertColorInfoToDXVA", forward<"MFConvertColorInfoToDXVA", 2>},
    {"evr.dll", "MFAverageTimePerFrameToFrameRate", forward<"MFAverageTimePerFrameToFrameRate", 3>},
    {"evr.dll", "MFFrameRateToAverageTimePerFrame", forward<"MFFrameRateToAverageTimePerFrame", 3>},
};
constexpr Class classes[] = {
    {guid(0xe474e05a, 0xab65, 0x4f6a, {0x82, 0x7c, 0x21, 0x8b, 0x1b, 0xaa, 0xf3, 0x1f}), [](Context& x) { return make_mixer(x); }},
    {guid(0x98455561, 0x5136, 0x4d28, {0xab, 0x08, 0x4c, 0xee, 0x40, 0xea, 0x27, 0x81}), [](Context& x) {
         std::shared_ptr<Object> made;
         make_presenter(x, made);
         return made;
     }},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> evr_host_exports() { return mf::exports; }
std::span<const Class> evr_host_classes() { return mf::classes; }
} // namespace transmute::win64::media
