#include "win64/media/mf_chain.hpp"
#include "win64/media/mf_renderer.hpp"
#include "win64/media/wasapi.hpp"

#include <algorithm>
#include <cmath>

// The streaming audio renderer. It feeds a stream of the audio engine
// directly, and its clock is what that stream has played.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword e_no_device = mf_error(0x4e84); // MF_E_NO_AUDIO_PLAYBACK_DEVICE

constexpr Guid service_volume = guid(0x1abaa2ac, 0x9d3b, 0x47c6, {0xab, 0x48, 0xc5, 0x95, 0x06, 0xde, 0x78, 0x4d});
constexpr Guid service_stream_volume = guid(0xf8b5fa2f, 0x32ef, 0x46f5, {0xb1, 0x72, 0x13, 0x21, 0x21, 0x2f, 0xb2, 0xc4});
constexpr Guid service_policy = guid(0x911fd737, 0x6775, 0x4ab0, {0xa6, 0x14, 0x29, 0x78, 0x62, 0xfd, 0xac, 0x88});
constexpr Guid renderer_endpoint = guid(0xb10aaec3, 0xef71, 0x4cc3, {0xb8, 0x73, 0x05, 0xa9, 0xa0, 0x8b, 0x9f, 0x8e});
constexpr Guid renderer_role = guid(0x6ba644ff, 0x27c5, 0x4d02, {0x98, 0x87, 0xc2, 0x86, 0x19, 0xfd, 0xb9, 0x1b});
constexpr Guid renderer_session = guid(0xede4b5e3, 0xf805, 0x4d6c, {0x99, 0xb3, 0xdb, 0x01, 0xbf, 0x95, 0xdf, 0xab});

constexpr double wanted_ahead = 0.5; // seconds of sound at hand
constexpr double longest_wait = 1;   // for sound before the clock goes on without it

extern const Interface volume_type, stream_volume_type, policy_type, preroll_type, sound_clock_type, stream_service_type;

struct SoundSink;
struct SoundStream : StreamSink {
    std::shared_ptr<wasapi::Stream> sound; // with a type
    std::vector<Ptr> types;
    unsigned asked{};

    // The clock: a position and when it was right.
    double position{}, moment{};
    double head{};    // where the sound written so far ends
    bool started{};   // `head` is known
    bool ended{};     // nothing more comes, and the clock goes on
    double starved{}; // for how long
    struct Marker { double at; Value context; };
    std::deque<Marker> markers;

    std::vector<const Interface*> interfaces() const override { return {&stream_sink_type, &sink_handler_type, &stream_service_type}; }
    void closing(Context& x) override {
        silence(x);
        types.clear();
        StreamSink::closing(x);
    }
    void silence(Context& x) {
        if (!sound) return;
        sound->played = {};
        sound->running = false;
        std::erase(x.core.state<wasapi::Engine>().streams, sound);
        std::erase_if(sound->session->streams, [&](const auto& s) { return s.lock() == sound; });
        wasapi::state_changed(x, sound->session);
        sound.reset();
    }
    SoundSink& owner() const;

    double ahead() const { return sound ? sound->queued() / double(sound->format.rate) : 0; }
    unsigned requests_at_start() override {
        const auto n = asked < 2 ? 2 - asked : 0;
        asked += n;
        return n;
    }
    void ask(Context& x) {
        while (asked < 2 && ahead() < wanted_ahead && !ended) {
            ++asked;
            queue(x, me_sink_request);
        }
    }
    // After each period of the engine.
    void played(Context& x, std::uint32_t frames);
    double now() const {
        const bool runs = sound && sound->running && !starved;
        return position + (runs ? std::clamp(now_seconds() - moment, 0.0, 1.0 / wasapi::passes_per_second) * rate() : 0);
    }
    double rate() const;
    void reach(Context& x) {
        while (!markers.empty() && (markers.front().at <= position + 1e-6 || !ahead())) {
            auto m = std::move(markers.front());
            markers.pop_front();
            queue(x, me_sink_marker, s_ok, std::move(m.context));
        }
    }
    void drop(Context& x) {
        if (sound) {
            sound->queue.clear();
            sound->ready.clear();
            sound->resampler.reset();
        }
        for (auto& m : std::exchange(markers, {})) queue(x, me_sink_marker, e_abort, std::move(m.context));
        started = ended = false;
        starved = 0;
    }

    Dword accepts(Context& x, Va media_type) override {
        const auto items = read_items(x, media_type);
        const auto major = items.id(mt_major_type);
        if (!major) return e_no_attribute;
        if (*major != major_audio || !sound_layout(items)) return e_media_type;
        for (const auto* key : {&mt_channels, &mt_rate, &mt_bits, &mt_block_align, &mt_average_bytes})
            if (!items.u32(*key)) return e_media_type;
        return s_ok;
    }
    Dword type_set(Context& x) override;
    Va GetMediaTypeCount(Context& x) override { return x.put(1, Dword(types.size())) ? s_ok : e_pointer; }
    Va GetMediaTypeByIndex(Context& x) override {
        if (!x.arg(2)) return e_pointer;
        if (removed) return e_sink_removed;
        if (x.u32(1) >= types.size()) return e_no_more_types;
        x.add_ref(types[x.u32(1)].get());
        x.put(2, types[x.u32(1)].get());
        return s_ok;
    }
    Va GetMajorType(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        if (removed) return e_sink_removed;
        x.put(1, major_audio);
        return s_ok;
    }
    Va GetService(Context& x);

    Va ProcessSample(Context& x) override {
        if (removed) return e_sink_removed;
        if (!x.arg(1)) return e_pointer;
        if (!sound) return e_not_initialized;
        std::vector<Byte> data;
        if (const auto hr = read_sample(x, x.arg(1), data); failed(hr)) return hr;
        const Scratch cell(x, 8);
        const bool timed = !failed(Dword(x.invoke(x.arg(1), 35, cell)));
        const auto time = double(x.memory.read<Time>(cell)) / 1e7;
        if (asked) --asked;
        if (!sound) return e_not_initialized;
        const auto align = std::size_t{sound->format.align}, second = std::size_t{sound->format.rate};
        const std::size_t given = data.size() / align;
        std::size_t skip{};
        if (!started) head = position;
        // What is long before or after its place moves there.
        if (timed && std::abs(time - head) > (started ? 0.05 : 0.0005)) {
            if (time > head) {
                const auto gap = std::size_t(std::llround(std::min(time - head, 60.0) * double(second)));
                sound->queue.resize(sound->queue.size() + gap * align, sound->layout.bits == 8 && !sound->layout.real ? 0x80 : 0);
                head = time;
            } else if (!started) skip = std::min(given, std::size_t(std::llround((head - time) * double(second))));
        }
        started = true;
        ended = false;
        starved = 0;
        sound->queue.insert(sound->queue.end(), data.begin() + std::ptrdiff_t(skip * align), data.begin() + std::ptrdiff_t(given * align));
        head += double(given - skip) / double(second);
        if (sound->running) ask(x);
        return s_ok;
    }
    Va PlaceMarker(Context& x) override {
        if (removed) return e_sink_removed;
        markers.push_back({started ? head : position, x.arg(3) ? read_variant(x, x.arg(3)) : Value{}});
        if (x.u32(1) == 1) ended = true; // MFSTREAMSINK_MARKER_ENDOFSEGMENT
        reach(x);
        return s_ok;
    }
    Va Flush(Context& x) override {
        if (removed) return e_sink_removed;
        drop(x);
        return s_ok;
    }
};
constexpr Method stream_service_methods[] = {MEDIA_METHOD(SoundStream, GetService)};
constexpr Interface stream_service_type{"IMFGetService.SoundStream", iid_get_service, nullptr, stream_service_methods};

struct SoundSink : Renderer {
    std::shared_ptr<wasapi::Session> session;
    std::shared_ptr<Object> control; // its IAudioSessionControl and volume
    std::vector<float> levels{1, 1}; // of the stream's channels

    std::vector<const Interface*> interfaces() const override {
        return {&media_sink_type, &clock_sink_type, &event_generator_type, &renderer_service_type, &renderer_rate_type,
                &preroll_type, &sound_clock_type, &volume_type, &stream_volume_type, &policy_type};
    }
    // The volumes are services.
    bool offers(const Interface& i) const override { return &i != &volume_type && &i != &stream_volume_type && &i != &policy_type; }
    SoundStream& only() const { return static_cast<SoundStream&>(*streams[0]); }
    bool ready() const { return !streams.empty() && only().sound; }

    Dword characteristics() const override { return sink_fixed | sink_prerolls; }
    bool pointer_first() const override { return true; }
    Dword permits(ClockState next) const override {
        if (next == ClockState::paused) return state == ClockState::running || state == ClockState::paused ? Dword(s_ok) : e_state_transition;
        return ready() ? Dword(s_ok) : e_not_initialized;
    }
    void changed(Context& x, ClockState before, Time position) override {
        auto& s = only();
        auto& engine = x.core.state<wasapi::Engine>();
        s.moment = now_seconds();
        switch (state) {
        case ClockState::running:
            if (position != current_position) {
                // Sound that was written for this position before stays.
                const auto at = double(position) / 1e7;
                if (s.started && std::abs(s.position - at) > 1e-6) s.drop(x);
                s.position = at;
            } else if (before != ClockState::paused && before != ClockState::running) s.position = 0;
            s.starved = 0;
            s.sound->running = s.sound->begun = true;
            s.sound->time = s.moment;
            engine.wake(x);
            break;
        case ClockState::stopped:
            s.sound->running = false;
            s.drop(x);
            s.asked = 0;
            s.position = 0;
            break;
        default:
            s.position = s.now();
            s.sound->running = false;
        }
        wasapi::state_changed(x, session);
    }
    void rate_changed(Context&, float r) override {
        if (!ready()) return;
        auto& s = only();
        s.position = s.now();
        s.moment = now_seconds();
        rate = r;
        s.sound->rate = std::max(1.0, s.sound->format.rate * std::abs(double(r)));
        s.sound->resampler.reset();
    }
    Dword clock_set(Context& x) override {
        if (!clock) return s_ok;
        const Scratch cell(x, 8);
        const auto hr = Dword(x.invoke(clock.get(), 9, cell)); // GetTimeSource
        if (failed(hr)) return hr;
        Ptr::take(x.memory.read<Va>(cell));
        return s_ok;
    }
    void shutting(Context& x) override {
        if (!streams.empty()) only().silence(x);
        if (control) x.core.release(x, *std::exchange(control, nullptr));
    }
    Dword rates(bool, float& slowest, float& fastest) override {
        if (!ready()) return e_not_initialized;
        slowest = 0;
        fastest = 8;
        return s_ok;
    }
    Dword service(Context& x, const Guid& service, const Guid& interface, Va out) override {
        const Interface* type = service == service_volume ? &volume_type : service == service_stream_volume ? &stream_volume_type
                              : service == service_policy ? &policy_type : nullptr;
        if (!type) return Renderer::service(x, service, interface, out);
        if (interface != type->id) return e_no_interface;
        add_ref();
        x.memory.write(out, pointer(*type));
        return s_ok;
    }

    Va NotifyPreroll(Context& x) {
        if (down()) return e_shutdown;
        if (!ready()) return e_not_initialized;
        for (auto n = only().requests_at_start(); n--;) only().queue(x, me_sink_request);
        only().queue(x, me_sink_prerolled);
        return s_ok;
    }

    // ---- IMFPresentationTimeSource -------------------------------------

    Va GetClockCharacteristics(Context& x) { return x.put(1, Dword(2)) ? s_ok : e_pointer; } // FREQUENCY_10MHZ
    Va GetCorrelatedTime(Context& x) {
        if (down()) return e_shutdown;
        x.put(2, streams.empty() ? Time{} : Time(std::llround(only().now() * 1e7)));
        x.put(3, system_time());
        return s_ok;
    }
    Va GetContinuityKey(Context& x) { return x.put(1, Dword(0)) ? s_ok : e_pointer; }
    Va GetState(Context& x) { return x.put(2, state) ? s_ok : e_pointer; }
    Va GetProperties(Context& x) {
        // MFCLOCK_PROPERTIES: the rate, an id, flags, the frequency, tolerance and jitter.
        if (!x.arg(1)) return e_pointer;
        x.memory.write(x.arg(1), std::array<Va, 6>{0, 0, 0, 0, 10'000'000, Va{1} << 32 | 50'000});
        return s_ok;
    }
    Va GetUnderlyingClock(Context& x) { return x.arg(1) ? e_no_clock : e_pointer; }

    // ---- Volumes -------------------------------------------------------

    // The session's own ISimpleAudioVolume tells those who listen.
    Va simple(Context& x, unsigned slot) {
        if (down() || !control) return e_shutdown;
        const auto own = x.query(control->unknown(), wasapi::iid_simple_volume);
        if (slot == 3) return Dword(x.invoke_fp(own.get(), slot, {std::bit_cast<Dword>(x.call.fp<float>(1)), 0}, {{0, 4, 0, 0}, 0}));
        return Dword(slot == 5 ? x.invoke(own.get(), slot, x.arg(1), 0) : x.invoke(own.get(), slot, x.arg(1)));
    }
    Va SetMasterVolume(Context& x) { return simple(x, 3); }
    Va GetMasterVolume(Context& x) { return x.arg(1) ? simple(x, 4) : e_pointer; }
    Va SetMute(Context& x) { return simple(x, 5); }
    Va GetMute(Context& x) { return x.arg(1) ? simple(x, 6) : e_pointer; }

    void apply() { if (ready()) only().sound->levels = levels; }
    Va GetChannelCount(Context& x) { return x.put(1, Dword(levels.size())) ? s_ok : e_pointer; }
    Va SetChannelVolume(Context& x) {
        const auto v = x.call.fp<float>(2);
        if (x.u32(1) >= levels.size() || !(v >= 0 && v <= 1)) return e_invalid_arg;
        levels[x.u32(1)] = v;
        apply();
        return s_ok;
    }
    Va GetChannelVolume(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) >= levels.size()) return e_invalid_arg;
        x.put(2, levels[x.u32(1)]);
        return s_ok;
    }
    Va SetAllVolumes(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) != levels.size()) return e_invalid_arg;
        const auto v = read_array<float>(x.memory, x.arg(2), levels.size());
        if (!std::ranges::all_of(v, [](float f) { return f >= 0 && f <= 1; })) return e_invalid_arg;
        levels = v;
        apply();
        return s_ok;
    }
    Va GetAllVolumes(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) != levels.size()) return e_invalid_arg;
        x.memory.write(x.arg(2), levels.data(), 4 * levels.size());
        return s_ok;
    }

    // ---- IMFAudioPolicy ------------------------------------------------

    Va SetGroupingParam(Context& x) { return x.arg(1) ? (session->grouping = x.id(1), s_ok) : e_pointer; }
    Va GetGroupingParam(Context& x) { return x.put(1, session->grouping) ? s_ok : e_pointer; }
    Va SetDisplayName(Context& x) { return x.arg(1) ? (session->name = x.text(x.arg(1), true), s_ok) : e_pointer; }
    Va GetDisplayName(Context& x) { return x.arg(1) ? (x.put(1, x.task_string(session->name)), s_ok) : e_pointer; }
    Va SetIconPath(Context& x) { return x.arg(1) ? (session->icon = x.text(x.arg(1), true), s_ok) : e_pointer; }
    Va GetIconPath(Context& x) { return x.arg(1) ? (x.put(1, x.task_string(session->icon)), s_ok) : e_pointer; }
};

SoundSink& SoundStream::owner() const { return static_cast<SoundSink&>(*sink.lock()); }
double SoundStream::rate() const {
    const auto s = sink.lock();
    return s ? std::abs(static_cast<SoundSink&>(*s).rate) : 1;
}
void SoundStream::played(Context& x, std::uint32_t frames) {
    constexpr auto period = 1.0 / wasapi::passes_per_second;
    moment = now_seconds();
    if (frames) {
        starved = 0;
        position += double(frames) / sound->format.rate;
    } else if (ended || starved >= longest_wait) {
        // Pictures may go on for longer than the sound.
        position += period * rate();
        if (started && !ended) started = false; // what comes late is cut to its place
    } else starved += period;
    reach(x);
    ask(x);
}
Dword SoundStream::type_set(Context& x) {
    if (sink.expired()) return e_sink_removed;
    silence(x);
    auto& sound_sink = owner();
    const auto items = read_items(x, type.get());
    const auto layout = sound_layout(items);
    auto s = std::make_shared<wasapi::Stream>();
    s->layout = *layout;
    s->format.tag = layout->real ? 3 : 1;
    s->format.channels = Word(layout->channels);
    s->format.rate = layout->rate;
    s->format.bits = Word(layout->bits);
    s->format.align = Word(layout->frame());
    s->rate = std::max(1.0, layout->rate * std::abs(sound_sink.rate));
    s->capacity = layout->rate;
    s->levels.assign(layout->channels, 1.0f);
    if (sound_sink.levels.size() != layout->channels) sound_sink.levels.assign(layout->channels, 1.0f);
    else s->levels = sound_sink.levels;
    s->session = sound_sink.session;
    s->session->streams.push_back(s);
    s->played = [self = std::weak_ptr(std::static_pointer_cast<SoundStream>(shared_from_this()))](Context& x, wasapi::Stream&, std::uint32_t frames) {
        if (const auto own = self.lock(); own && own->sound) own->played(x, frames);
    };
    x.core.state<wasapi::Engine>().streams.push_back(s);
    sound = std::move(s);
    started = false;
    return s_ok;
}
Va SoundStream::GetService(Context& x) {
    const auto s = sink.lock();
    if (removed || !s) return e_sink_removed;
    return static_cast<SoundSink&>(*s).GetService(x);
}

constexpr Method preroll_methods[] = {MEDIA_METHOD(SoundSink, NotifyPreroll)};
constexpr Interface preroll_type{"IMFMediaSinkPreroll", iid_sink_preroll, nullptr, preroll_methods};
constexpr Method sound_clock_methods[] = {
    MEDIA_METHOD(SoundSink, GetClockCharacteristics), MEDIA_METHOD(SoundSink, GetCorrelatedTime), MEDIA_METHOD(SoundSink, GetContinuityKey),
    MEDIA_METHOD(SoundSink, GetState), MEDIA_METHOD(SoundSink, GetProperties),
};
constexpr Interface sound_clock_base{"IMFClock.Sound", iid_clock, nullptr, sound_clock_methods};
constexpr Method time_source_methods[] = {MEDIA_METHOD(SoundSink, GetUnderlyingClock)};
constexpr Interface sound_clock_type{"IMFPresentationTimeSource.Sound", iid_time_source, &sound_clock_base, time_source_methods};
constexpr Method volume_methods[] = {
    MEDIA_METHOD(SoundSink, SetMasterVolume), MEDIA_METHOD(SoundSink, GetMasterVolume), MEDIA_METHOD(SoundSink, SetMute), MEDIA_METHOD(SoundSink, GetMute),
};
constexpr Interface volume_type{"IMFSimpleAudioVolume", iid_simple_volume, nullptr, volume_methods};
constexpr Method stream_volume_methods[] = {
    MEDIA_METHOD(SoundSink, GetChannelCount), MEDIA_METHOD(SoundSink, SetChannelVolume), MEDIA_METHOD(SoundSink, GetChannelVolume),
    MEDIA_METHOD(SoundSink, SetAllVolumes), MEDIA_METHOD(SoundSink, GetAllVolumes),
};
constexpr Interface stream_volume_type{"IMFAudioStreamVolume", iid_stream_volume, nullptr, stream_volume_methods};
constexpr Method policy_methods[] = {
    MEDIA_METHOD(SoundSink, SetGroupingParam), MEDIA_METHOD(SoundSink, GetGroupingParam), MEDIA_METHOD(SoundSink, SetDisplayName),
    MEDIA_METHOD(SoundSink, GetDisplayName), MEDIA_METHOD(SoundSink, SetIconPath), MEDIA_METHOD(SoundSink, GetIconPath),
};
constexpr Interface policy_type{"IMFAudioPolicy", iid_audio_policy, nullptr, policy_methods};

Items sound_type(bool real, Dword channels, Dword rate, Dword bits) {
    Items t;
    t.set(mt_major_type, Value::id(major_audio));
    t.set(mt_subtype, Value::id(real ? audio_float : audio_pcm));
    t.set(mt_channels, channels);
    t.set(mt_rate, rate);
    t.set(mt_block_align, channels * bits / 8);
    t.set(mt_average_bytes, rate * channels * bits / 8);
    t.set(mt_bits, bits);
    t.set(mt_independent, 1);
    return t;
}

Dword make_renderer(Context& x, const Items& options, Ptr& out) {
    const auto* endpoint = options.find(renderer_endpoint);
    if (endpoint && options.u32(renderer_role)) return e_invalid_arg;
    if (endpoint && endpoint->type == vt_string && !endpoint->text.empty() && endpoint->text != wasapi::endpoint_id) return e_no_device;
    const auto sink = x.core.make<SoundSink>();
    const auto stream = x.core.make<SoundStream>();
    for (const bool real : {true, false})
        for (const Dword rate : {wasapi::mix_rate, Dword{48000}})
            stream->types.push_back(make_type(x, sound_type(real, 2, rate, real ? 32 : 16)));
    sink->append(stream, 0, {});
    sink->session = wasapi::find_session(x, options.id(renderer_session).value_or(null_guid));
    sink->control = wasapi::make_session_control(x, sink->session, nullptr);
    out = Ptr::take(sink->pointer(media_sink_type));
    return s_ok;
}

Va create_renderer(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, Va{});
    Ptr made;
    if (const auto hr = make_renderer(x, x.arg(0) ? read_items(x, x.arg(0)) : Items{}, made); failed(hr)) return hr;
    x.put(1, made.detach());
    return s_ok;
}
Va create_activate(Context& x) {
    if (!x.arg(0)) return e_pointer;
    const auto activate = x.core.make<SinkActivate>();
    activate->create = [](Context& x, Activate& a, Ptr& out) { return make_renderer(x, a.items, out); };
    return x.give(x.arg(0), activate, activate_type);
}

constexpr Export exports[] = {
    {"mf.dll", "MFCreateAudioRenderer", create_renderer}, {"mf.dll", "MFCreateAudioRendererActivate", create_activate},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_audio_renderer_exports() { return mf::exports; }
} // namespace transmute::win64::media
