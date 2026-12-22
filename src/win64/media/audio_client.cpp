#include "win64/media/wasapi.hpp"

#include <algorithm>
#include <cmath>

// Shared mode streams. A thread of the program runs a period every ten
// milliseconds: it takes the sound of the streams that play, mixes it into
// the offline output and sets their events. A stream in exclusive mode takes
// the same way, but alone: it ends the shared streams of the program, and its
// format is one that a usual sound card plays.
namespace transmute::win64::media {
namespace wasapi {
namespace {

std::int16_t rounded(float v) { return std::int16_t(std::lrint(std::clamp(double(v) * 32768, -32768.0, 32767.0))); }

// What a stream adds to a period: up to `period_frames` frames of stereo.
std::vector<float> take(Stream& s) {
    s.part += s.rate / passes_per_second;
    const auto wanted = std::uint32_t(s.part);
    s.part -= wanted;
    const auto frames = std::min(wanted, s.queued());
    if (frames) {
        const auto bytes = std::size_t{frames} * s.format.align;
        std::vector<float> sound;
        load_sound(std::span(s.queue).first(bytes), s.layout, sound);
        s.queue.erase(s.queue.begin(), s.queue.begin() + std::ptrdiff_t(bytes));
        s.taken += frames;
        const auto channels = s.layout.channels;
        if (!s.exclusive) for (std::size_t i = 0; i < sound.size(); ++i) sound[i] *= s.levels[i % channels];
        if (channels != mix_channels) sound = mix_sound(sound, channels, mix_channels, usual_mix(channels, mix_channels));
        const auto rate = Dword(std::lrint(s.rate));
        if (rate == mix_rate && !s.resampler) s.ready.insert(s.ready.end(), sound.begin(), sound.end());
        else {
            if (!s.resampler) s.resampler = std::make_unique<Resampler>(rate, mix_rate, mix_channels);
            s.resampler->push(sound, s.ready);
        }
        s.draining = false;
    }
    if (frames < wanted && !s.draining) {
        // The program did not write enough: what is on its way comes out.
        if (s.resampler) s.resampler->finish(s.ready);
        s.draining = true;
    }
    const auto size = std::size_t{period_frames} * mix_channels;
    if (s.ready.size() < size && !s.draining) return {};
    const auto now = std::ptrdiff_t(std::min(size, s.ready.size()));
    std::vector<float> out(s.ready.begin(), s.ready.begin() + now);
    s.ready.erase(s.ready.begin(), s.ready.begin() + now);
    if (s.exclusive) return out;
    if (const auto& session = *s.session; session.mute) std::ranges::fill(out, 0.0f);
    else for (std::size_t i = 0; i < out.size(); ++i) out[i] *= session.volume * session.levels[i % mix_channels];
    return out;
}

// Whether to tell a stream with two buffers that one is empty: once, and
// again when it does nothing about it for as long as a buffer lasts.
bool empty(Stream& s) {
    if (!s.running || s.queued() > s.capacity) return false;
    if (std::exchange(s.asked, true) && ++s.waited * s.rate / passes_per_second < s.capacity) return false;
    s.waited = 0;
    return true;
}

// Gives a stream that records what the device plays its copy.
void record(Stream& s, std::span<const float> sound) {
    std::vector<float> own;
    const auto rate = Dword(std::lrint(s.rate));
    if (rate == mix_rate) own.assign(sound.begin(), sound.end());
    else {
        if (!s.resampler) s.resampler = std::make_unique<Resampler>(mix_rate, rate, mix_channels);
        s.resampler->push(sound, own);
    }
    const auto frames = std::uint32_t(own.size() / mix_channels);
    if (!frames) return;
    if (s.layout.channels != mix_channels) own = mix_sound(own, mix_channels, s.layout.channels, usual_mix(mix_channels, s.layout.channels));
    s.packets.push_back({store_sound(own, s.layout), frames, s.captured, std::exchange(s.gap, false), s.time});
    s.captured += frames;
    while (s.queued() > s.capacity && s.packets.size() > 1) {
        s.packets.pop_front();
        s.packets.front().gap = true;
    }
}

} // namespace

void Engine::pass(Context& x) {
    std::vector<float> mix;
    std::vector<std::pair<std::shared_ptr<Stream>, std::uint32_t>> told;
    std::ranges::fill(peaks, 0.0f);
    std::vector<Session*> seen;
    const auto now = now_seconds();
    for (const auto& s : streams) {
        if (!s->running || s->loopback()) continue;
        const auto before = s->taken;
        const auto part = take(*s);
        s->time = now;
        s->recent = std::uint32_t(s->taken - before);
        if (s->played) told.emplace_back(s, std::uint32_t(s->taken - before));
        if (part.size() > mix.size()) mix.resize(part.size());
        auto& session = *s->session;
        if (std::ranges::find(seen, &session) == seen.end()) {
            seen.push_back(&session);
            std::ranges::fill(session.peaks, 0.0f);
        }
        for (std::size_t i = 0; i < part.size(); ++i) {
            mix[i] += part[i];
            auto& peak = session.peaks[i % mix_channels];
            peak = std::max(peak, std::min(1.0f, std::abs(part[i])));
        }
    }
    if (!mix.empty()) {
        std::vector<Frame> pcm(mix.size() / mix_channels);
        for (std::size_t i = 0; i < pcm.size(); ++i) {
            pcm[i] = {rounded(mix[2 * i]), rounded(mix[2 * i + 1])};
            for (Dword c = 0; c < mix_channels; ++c) peaks[c] = std::max(peaks[c], std::min(1.0f, std::abs(mix[2 * i + c])));
        }
        x.core.state<AudioOutput>().play(pcm);
        for (const auto& s : streams)
            if (s->running && s->loopback()) s->time = now, record(*s, mix);
    }
    for (const auto& [s, frames] : told) if (s->played) s->played(x, *s, frames);
    std::vector<Va> events;
    for (const auto& s : streams) if (s->event && (s->alternates() ? empty(*s) : s->begun)) events.push_back(s->event);
    for (const auto e : events) x.set_event(e);
}

void Engine::loop(Context& x) {
    auto origin = now_seconds();
    std::uint64_t passes{};
    // Lingers for a while, as programs open one stream after another.
    for (unsigned idle = 0; idle < 2 * passes_per_second;) {
        while (!tasks.empty()) {
            const auto task = std::move(tasks.front());
            tasks.pop_front();
            task(x);
            x.settle();
        }
        const auto due = std::uint64_t(std::max(0.0, (now_seconds() - origin) * passes_per_second));
        if (due <= passes) {
            const auto wait = origin + double(passes + 1) / passes_per_second - now_seconds();
            x.sleep(Dword(std::clamp(std::ceil(wait * 1000), 1.0, 10.0)));
            continue;
        }
        // What was missed in a long stop of the whole process is not made up.
        if (due - passes > passes_per_second / 4) origin += double(due - passes) / passes_per_second;
        else ++passes;
        pass(x);
        x.settle();
        idle = std::ranges::any_of(streams, &Stream::begun) ? 0 : idle + 1;
    }
    running = false;
}

void Engine::wake(Context& x) {
    if (std::exchange(running, true)) return;
    const auto t = x.spawn([this](Context& x) { loop(x); });
    if (!t) running = false;
    else x.kernel("SetThreadPriority", t, 15);
    x.close(t);
}

} // namespace wasapi

namespace {
using namespace wasapi;

constexpr Dword share_shared = 0, share_exclusive = 1;
constexpr Dword flag_loopback = 0x20000, flag_event = 0x40000, flag_rate = 0x100000, flag_quality = 0x08000000, flag_convert = 0x80000000,
                known_flags = 0xf81f0000;
constexpr Va period = 100000; // of 100 ns; no stream has a shorter one
constexpr std::int64_t longest_period = 5'000'000, longest_buffer = 20'000'000;
constexpr Dword silent_data = 2;

// The clock of IAudioClock: the performance counter in units of 100 ns.
Va moment(Context& x) {
    const Scratch s(x, 16);
    x.kernel("QueryPerformanceCounter", s + 0);
    x.kernel("QueryPerformanceFrequency", s + 8);
    return Va(static_cast<unsigned __int128>(x.memory.read<Va>(s)) * 10'000'000 / x.memory.read<Va>(s + 8));
}
Va moment(Context& x, double at) { return moment(x) - Va(std::max(0.0, now_seconds() - at) * 1e7); }

std::optional<SoundLayout> layout_of(const Wave& w) {
    const auto kind = w.kind();
    if (kind != tag_pcm && kind != tag_float) return {};
    SoundLayout l{kind == tag_float, w.bits, w.channels, w.rate};
    if (l.real ? l.bits != 32 && l.bits != 64 : l.bits != 8 && l.bits != 16 && l.bits != 24 && l.bits != 32) return {};
    if (!l.channels || l.channels > 32 || l.rate < 1000 || l.rate > 768000 || w.align != l.frame()) return {};
    return l;
}
// What the device plays without the help of the audio engine.
bool device_format(const Wave& w) {
    constexpr Dword rates[] = {44100, 48000, 88200, 96000, 176400, 192000};
    const auto l = layout_of(w);
    return l && !l->real && l->bits >= 16 && l->channels == mix_channels && std::ranges::find(rates, l->rate) != std::end(rates);
}
bool plain_many(const Wave& w) { return w.channels > 2 && w.tag != tag_extensible; }

extern const Interface client_type, client2_type, client3_type, adjustment_type, render_type, capture_type, clock_type, clock2_type, stream_volume_type;

constexpr Guid iid_render = guid(0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}),
               iid_capture = guid(0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}),
               iid_clock = guid(0xcd63314f, 0x3fba, 0x4a1b, {0x81, 0x2c, 0xef, 0x96, 0x35, 0x87, 0x28, 0xe7}),
               iid_adjustment = guid(0xf6e4c0a0, 0x46d9, 0x4fb8, {0xbe, 0x21, 0x57, 0xa3, 0xef, 0x2b, 0x62, 0x6c}),
               iid_stream_volume = guid(0x93014887, 0x242d, 0x4068, {0x8a, 0x15, 0xcf, 0x5e, 0x93, 0xb9, 0x0f, 0xe3});

struct Client : Object {
    std::shared_ptr<Stream> stream; // null until it is initialized
    std::map<Guid, std::weak_ptr<Object>> services;
    std::unique_ptr<Scratch> area;  // what GetBuffer returns
    std::uint32_t pending{};        // frames the program holds

    std::vector<const Interface*> interfaces() const override { return {&client3_type, &adjustment_type}; }
    void closing(Context& x) override {
        if (!stream) return;
        std::erase(x.core.state<Engine>().streams, stream);
        const auto session = stream->session;
        std::erase_if(session->streams, [&](const auto& s) { return s.lock() == stream; });
        stream.reset();
        state_changed(x, session);
    }

    // ---- IAudioClient --------------------------------------------------

    Va start_with(Context& x, Dword flags, std::uint32_t capacity, const Wave& format, Va session, std::uint32_t exclusive_period = 0) {
        if (stream) return au_already_initialized;
        const auto layout = layout_of(format);
        if (plain_many(format)) return e_invalid_arg;
        if (!layout) return au_unsupported_format;
        const bool converts = flags & flag_convert;
        const auto& others = x.core.state<Engine>().streams;
        if (std::ranges::any_of(others, &Stream::exclusive)) return au_in_use;
        if (!exclusive_period && !converts && (layout->channels != mix_channels || (!(flags & flag_rate) && layout->rate != mix_rate))) return au_unsupported_format;
        auto s = std::make_shared<Stream>();
        s->format = format;
        s->layout = *layout;
        s->rate = layout->rate;
        s->flags = flags;
        s->capacity = capacity;
        s->levels.assign(layout->channels, 1.0f);
        s->exclusive = exclusive_period;
        s->period = exclusive_period;
        if (s->exclusive) take_device(x);
        area = std::make_unique<Scratch>(x, std::size_t{capacity} * format.align);
        s->session = find_session(x, session ? x.memory.read<Guid>(session) : null_guid);
        s->session->streams.push_back(s);
        x.core.state<Engine>().streams.push_back(s);
        stream = std::move(s);
        return s_ok;
    }
    // The shared streams of the program end. Those that other parts of
    // Windows play for it go on.
    static void take_device(Context& x) {
        std::vector<std::shared_ptr<Session>> sessions;
        for (const auto& s : x.core.state<Engine>().streams) {
            if (s->played) continue;
            s->lost = true;
            s->running = s->begun = false;
            if (std::ranges::find(sessions, s->session) == sessions.end()) sessions.push_back(s->session);
        }
        for (const auto& s : sessions) state_changed(x, s), overridden(x, s);
    }
    Va initialize_exclusive(Context& x, Dword flags, const Wave& format) {
        if (flags & (flag_convert | flag_loopback)) return e_invalid_arg;
        if (plain_many(format)) return e_invalid_arg;
        if (!device_format(format)) return au_unsupported_format;
        auto length = std::int64_t(x.arg(3)), step = std::int64_t(x.arg(4));
        if (length < 0 || step < 0) return e_invalid_arg;
        const bool events = flags & flag_event;
        if (events && length != step) return au_periods_differ;
        if (length > (events ? longest_period : longest_buffer)) return au_buffer_size;
        step = step ? std::clamp(step, std::int64_t(period), longest_period) : std::int64_t(period);
        const auto frames = [&](std::int64_t time) { return std::llround(double(time) * 1e-7 * format.rate); };
        // Whole periods make up the buffer.
        const auto part = frames(step);
        return start_with(x, flags, std::uint32_t(events ? part : std::max(2LL, frames(length) / part) * part), format, x.arg(6), std::uint32_t(part));
    }
    Va Initialize(Context& x) {
        const auto mode = x.u32(1), flags = x.u32(2);
        if (!x.arg(5)) return e_pointer;
        if (mode != share_shared && mode != share_exclusive) return e_invalid_arg;
        if (stream) return au_already_initialized;
        if (flags & ~known_flags) return au_invalid_flag;
        const auto format = Wave::read(x.memory, x.arg(5));
        if (mode == share_exclusive) return initialize_exclusive(x, flags, format);
        const auto duration = std::int64_t(x.arg(3));
        if (duration < 0) return e_invalid_arg;
        const auto frames = std::llround(std::min(duration, std::int64_t{20'000'000}) * 1e-7 * format.rate);
        return start_with(x, flags, std::uint32_t(std::max<std::int64_t>(frames, 2 * std::int64_t{format.rate} / passes_per_second)), format, x.arg(6));
    }
    Va GetBufferSize(Context& x) { return !stream ? au_not_initialized : x.put(1, stream->capacity) ? s_ok : e_pointer; }
    Va GetStreamLatency(Context& x) {
        if (!stream) return au_not_initialized;
        const auto time = stream->exclusive ? Va(std::ceil(stream->period * 1e7 / stream->layout.rate)) : period;
        return x.put(1, time) ? s_ok : e_pointer;
    }
    Va GetCurrentPadding(Context& x) {
        if (!stream) return au_not_initialized;
        if (stream->lost) return au_invalidated;
        const auto frames = stream->queued();
        return x.put(1, stream->alternates() ? std::min(frames, stream->capacity) : frames) ? s_ok : e_pointer;
    }
    Va IsFormatSupported(Context& x) {
        const auto mode = x.u32(1);
        if (x.arg(3)) x.memory.write(x.arg(3), Va{0});
        if (!x.arg(2) || (mode == share_shared && !x.arg(3))) return e_pointer;
        if (mode != share_shared && mode != share_exclusive) return e_invalid_arg;
        const auto format = Wave::read(x.memory, x.arg(2));
        if (mode == share_exclusive) return device_format(format) ? s_ok : au_unsupported_format;
        if (plain_many(format)) return au_unsupported_format;
        if (layout_of(format) && format.rate == mix_rate && format.channels == mix_channels) return s_ok;
        write_mix(x, x.arg(3));
        return s_false;
    }
    static void write_mix(Context& x, Va out) {
        const auto bytes = stereo_format(true);
        const auto p = x.task_alloc(bytes.size());
        x.memory.write(p, bytes.data(), bytes.size());
        x.memory.write(out, p);
    }
    Va GetMixFormat(Context& x) { return x.arg(1) ? (write_mix(x, x.arg(1)), s_ok) : e_pointer; }
    Va GetDevicePeriod(Context& x) {
        if (!x.arg(1) && !x.arg(2)) return e_pointer;
        x.put(1, period);
        x.put(2, period);
        return s_ok;
    }
    Va Start(Context& x) {
        if (!stream) return au_not_initialized;
        if (stream->lost) return au_invalidated;
        if (stream->running) return au_not_stopped;
        if (stream->flags & flag_event && !stream->event) return au_event_not_set;
        stream->running = stream->begun = true;
        stream->recent = 0;
        stream->time = now_seconds();
        x.core.state<Engine>().wake(x);
        state_changed(x, stream->session);
        return s_ok;
    }
    Va Stop(Context& x) {
        if (!stream) return au_not_initialized;
        if (!std::exchange(stream->running, false)) return s_false;
        state_changed(x, stream->session);
        return s_ok;
    }
    Va Reset(Context&) {
        if (!stream) return au_not_initialized;
        if (stream->running) return au_not_stopped;
        if (pending) return au_operation_pending;
        stream->queue.clear();
        stream->ready.clear();
        stream->packets.clear();
        stream->resampler.reset();
        stream->taken = stream->captured = 0;
        stream->recent = 0;
        stream->part = 0;
        stream->asked = false;
        return s_ok;
    }
    Va SetEventHandle(Context& x) {
        if (!stream) return au_not_initialized;
        if (!x.arg(1)) return e_invalid_arg;
        if (!(stream->flags & flag_event)) return au_event_not_expected;
        if (stream->event) return hresult(123); // ERROR_INVALID_NAME, as Windows answers
        stream->event = x.arg(1);
        return s_ok;
    }
    Va GetService(Context& x);

    // ---- IAudioClient2 and 3 -------------------------------------------

    static bool category(Dword c) { return c <= 13; }
    Va IsOffloadCapable(Context& x) {
        if (!category(x.u32(1)) || !x.arg(2)) return e_invalid_arg;
        x.put(2, Dword{0});
        return s_ok;
    }
    Va SetClientProperties(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto size = x.memory.read<Dword>(x.arg(1));
        if (size != 12 && size != 16) return e_invalid_arg; // with and without Options
        if (x.memory.read<Dword>(x.arg(1) + 4)) return au_not_offload;
        if (!category(x.memory.read<Dword>(x.arg(1) + 8))) return e_invalid_arg;
        return stream ? au_already_initialized : s_ok;
    }
    Va GetBufferSizeLimits(Context& x) { return x.arg(1) && x.arg(3) && x.arg(4) ? au_offload_only : e_pointer; }
    Va GetSharedModeEnginePeriod(Context& x) {
        for (unsigned i = 1; i <= 5; ++i) if (!x.arg(i)) return e_pointer;
        const auto format = Wave::read(x.memory, x.arg(1));
        if (!layout_of(format) || format.rate != mix_rate || format.channels != mix_channels) return au_unsupported_format;
        for (unsigned i = 2; i <= 5; ++i) x.put(i, period_frames);
        return s_ok;
    }
    Va GetCurrentSharedModeEnginePeriod(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        write_mix(x, x.arg(1));
        x.put(2, period_frames);
        return s_ok;
    }
    Va InitializeSharedAudioStream(Context& x) {
        if (!x.arg(3)) return e_pointer;
        if (stream) return au_already_initialized;
        if (x.u32(1) & ~(flag_event | flag_convert | flag_quality)) return au_invalid_flag;
        if (x.u32(2) != period_frames) return au_invalid_period;
        const auto format = Wave::read(x.memory, x.arg(3));
        return start_with(x, x.u32(1), std::max<Dword>(2 * format.rate / passes_per_second, 1), format, x.arg(4));
    }

    // ---- IAudioClockAdjustment -----------------------------------------

    Va SetSampleRate(Context& x) {
        if (!stream) return au_not_initialized;
        const auto rate = x.call.fp<float>(1);
        if (!(stream->flags & flag_rate) || !(rate >= 1000 && rate <= 768000)) return e_invalid_arg;
        if (stream->resampler && !stream->loopback()) stream->resampler->finish(stream->ready);
        stream->resampler.reset();
        stream->rate = rate;
        return s_ok;
    }
};

// The objects GetService returns keep a reference on their client.
struct Service : Object {
    std::shared_ptr<Client> client;
    explicit Service(std::shared_ptr<Client> c) : client(std::move(c)) { client->add_ref(); }
    void closing(Context& x) override { x.core.release(x, *client); }
    Stream& stream() const { return *client->stream; }
};

struct RenderClient : Service {
    using Service::Service;
    std::vector<const Interface*> interfaces() const override { return {&render_type}; }

    Va GetBuffer(Context& x) {
        const auto frames = x.u32(1);
        if (!x.arg(2)) return e_pointer;
        x.put(2, Va{0});
        auto& s = stream();
        if (client->pending) return au_out_of_order;
        if (s.lost) return au_invalidated;
        if (s.alternates()) {
            // A late program may be asked once more than there is room for.
            if (frames && frames != s.capacity) return au_buffer_size;
            if (s.queued() > 2 * s.capacity) return au_too_large;
        } else if (frames > s.capacity - s.queued()) return au_too_large;
        if (!frames) return s_ok;
        const std::vector<Byte> silence(std::size_t{frames} * s.format.align, s.layout.bits == 8 ? 0x80 : 0);
        x.memory.write(*client->area, silence.data(), silence.size());
        x.put(2, Va(*client->area));
        client->pending = frames;
        return s_ok;
    }
    Va ReleaseBuffer(Context& x) {
        const auto frames = x.u32(1), flags = x.u32(2);
        if (!frames) return client->pending = 0, s_ok;
        if (!client->pending) return au_out_of_order;
        if (frames > client->pending) return au_invalid_size;
        if (flags & ~silent_data) return e_invalid_arg;
        auto& s = stream();
        const auto old = s.queue.size(), bytes = std::size_t{frames} * s.format.align;
        s.queue.resize(old + bytes, s.layout.bits == 8 ? 0x80 : 0);
        if (!flags) x.memory.read(*client->area, s.queue.data() + old, bytes);
        s.asked = false;
        client->pending = 0;
        return s_ok;
    }
};

struct CaptureClient : Service {
    using Service::Service;
    std::vector<const Interface*> interfaces() const override { return {&capture_type}; }

    Va GetBuffer(Context& x) {
        x.put(1, Va{0});
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        if (client->pending) return au_out_of_order;
        x.put(2, Dword{0});
        auto& s = stream();
        if (s.packets.empty()) return au_buffer_empty;
        const auto& p = s.packets.front();
        x.memory.write(*client->area, p.data.data(), std::min(p.data.size(), std::size_t{s.capacity} * s.format.align));
        x.put(1, Va(*client->area));
        x.put(2, p.frames);
        x.put(3, Dword{p.gap});
        x.put(4, p.position);
        if (x.arg(5)) x.put(5, moment(x, p.time));
        client->pending = p.frames;
        return s_ok;
    }
    Va ReleaseBuffer(Context& x) {
        const auto frames = x.u32(1);
        if (!frames) return client->pending = 0, s_ok;
        if (!client->pending) return au_out_of_order;
        if (frames != client->pending) return au_invalid_size;
        auto& packets = stream().packets;
        if (!packets.empty()) packets.pop_front();
        client->pending = 0;
        return s_ok;
    }
    Va GetNextPacketSize(Context& x) {
        const auto& packets = stream().packets;
        return x.put(1, packets.empty() ? Dword{0} : packets.front().frames) ? s_ok : e_pointer;
    }
};

struct AudioClock : Service {
    using Service::Service;
    std::vector<const Interface*> interfaces() const override { return {&clock_type, &clock2_type}; }

    // What was heard by now: the last frames taken are on their way.
    std::uint64_t frames() const {
        const auto& s = stream();
        if (s.loopback()) return s.captured;
        if (!s.running) return s.taken;
        const auto heard = std::uint64_t(std::max(0.0, now_seconds() - s.time) * s.rate);
        return s.taken - s.recent + std::min<std::uint64_t>(heard, s.recent);
    }
    // Positions count bytes, or frames where the device is not shared.
    Va unit() const { return stream().exclusive ? 1 : stream().format.align; }
    // What is recorded came at the start of the period.
    void when(Context& x, unsigned argument) const {
        if (x.arg(argument)) x.put(argument, stream().loopback() && stream().running ? moment(x, stream().time) : moment(x));
    }
    Va GetFrequency(Context& x) { return x.put(1, Va{stream().layout.rate} * unit()) ? s_ok : e_pointer; }
    Va GetPosition(Context& x) {
        if (stream().lost) return au_invalidated;
        if (!x.put(1, frames() * unit())) return e_pointer;
        when(x, 2);
        return s_ok;
    }
    Va GetCharacteristics(Context& x) { return x.put(1, Dword{1}) ? s_ok : e_pointer; } // AUDIOCLOCK_CHARACTERISTIC_FIXED_FREQ
    Va GetDevicePosition(Context& x) {
        if (!x.put(1, frames())) return e_pointer;
        when(x, 2);
        return s_ok;
    }
};

struct StreamVolume : Service {
    using Service::Service;
    std::vector<const Interface*> interfaces() const override { return {&stream_volume_type}; }

    std::vector<float>& levels() const { return stream().levels; }
    static bool valid(float v) { return v >= 0 && v <= 1; }
    Va GetChannelCount(Context& x) { return x.put(1, Dword(levels().size())) ? s_ok : e_pointer; }
    Va SetChannelVolume(Context& x) {
        const auto v = x.call.fp<float>(2);
        if (x.u32(1) >= levels().size() || !valid(v)) return e_invalid_arg;
        levels()[x.u32(1)] = v;
        return s_ok;
    }
    Va GetChannelVolume(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) >= levels().size()) return e_invalid_arg;
        x.put(2, levels()[x.u32(1)]);
        return s_ok;
    }
    Va SetAllVolumes(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) != levels().size()) return e_invalid_arg;
        const auto all = read_array<float>(x.memory, x.arg(2), levels().size());
        if (!std::ranges::all_of(all, valid)) return e_invalid_arg;
        levels() = all;
        return s_ok;
    }
    Va GetAllVolumes(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) != levels().size()) return e_invalid_arg;
        x.memory.write(x.arg(2), levels().data(), 4 * levels().size());
        return s_ok;
    }
};

Va Client::GetService(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    x.put(2, Va{0});
    if (!stream) return au_not_initialized;
    const auto id = x.id(1);
    if (id == iid_adjustment) return stream->flags & flag_rate ? Va(query(x, id, x.arg(2))) : e_invalid_arg;
    const auto self = std::static_pointer_cast<Client>(shared_from_this());
    const bool control = id == iid_session_control || id == iid_simple_volume || id == iid_channel_volume;
    if ((id == iid_render && stream->loopback()) || (id == iid_capture && !stream->loopback())) return au_wrong_endpoint;
    auto& kept = services[control ? iid_session_control : id];
    if (const auto old = kept.lock(); old && old->references()) return old->query(x, id, x.arg(2));
    std::shared_ptr<Object> made;
    if (id == iid_render) made = x.core.make<RenderClient>(self);
    else if (id == iid_capture) made = x.core.make<CaptureClient>(self);
    else if (id == iid_clock) made = x.core.make<AudioClock>(self);
    else if (id == iid_stream_volume) made = x.core.make<StreamVolume>(self);
    else if (control) made = make_session_control(x, stream->session, self);
    else return e_no_interface;
    kept = made;
    return x.give(x.arg(2), made, id);
}

constexpr Method client_methods[] = {
    MEDIA_METHOD(Client, Initialize), MEDIA_METHOD(Client, GetBufferSize), MEDIA_METHOD(Client, GetStreamLatency),
    MEDIA_METHOD(Client, GetCurrentPadding), MEDIA_METHOD(Client, IsFormatSupported), MEDIA_METHOD(Client, GetMixFormat),
    MEDIA_METHOD(Client, GetDevicePeriod), MEDIA_METHOD(Client, Start), MEDIA_METHOD(Client, Stop), MEDIA_METHOD(Client, Reset),
    MEDIA_METHOD(Client, SetEventHandle), MEDIA_METHOD(Client, GetService),
};
constexpr Method client2_methods[] = {
    MEDIA_METHOD(Client, IsOffloadCapable), MEDIA_METHOD(Client, SetClientProperties), MEDIA_METHOD(Client, GetBufferSizeLimits),
};
constexpr Method client3_methods[] = {
    MEDIA_METHOD(Client, GetSharedModeEnginePeriod), MEDIA_METHOD(Client, GetCurrentSharedModeEnginePeriod),
    MEDIA_METHOD(Client, InitializeSharedAudioStream),
};
constexpr Method adjustment_methods[] = {MEDIA_METHOD(Client, SetSampleRate)};
constexpr Method render_methods[] = {MEDIA_METHOD(RenderClient, GetBuffer), MEDIA_METHOD(RenderClient, ReleaseBuffer)};
constexpr Method capture_methods[] = {
    MEDIA_METHOD(CaptureClient, GetBuffer), MEDIA_METHOD(CaptureClient, ReleaseBuffer), MEDIA_METHOD(CaptureClient, GetNextPacketSize),
};
constexpr Method clock_methods[] = {
    MEDIA_METHOD(AudioClock, GetFrequency), MEDIA_METHOD(AudioClock, GetPosition), MEDIA_METHOD(AudioClock, GetCharacteristics),
};
constexpr Method clock2_methods[] = {MEDIA_METHOD(AudioClock, GetDevicePosition)};
constexpr Method stream_volume_methods[] = {
    MEDIA_METHOD(StreamVolume, GetChannelCount), MEDIA_METHOD(StreamVolume, SetChannelVolume), MEDIA_METHOD(StreamVolume, GetChannelVolume),
    MEDIA_METHOD(StreamVolume, SetAllVolumes), MEDIA_METHOD(StreamVolume, GetAllVolumes),
};
constexpr Interface client_type{"IAudioClient", iid_audio_client, nullptr, client_methods};
constexpr Interface client2_type{"IAudioClient2", iid_audio_client2, &client_type, client2_methods};
constexpr Interface client3_type{"IAudioClient3", iid_audio_client3, &client2_type, client3_methods};
constexpr Interface adjustment_type{"IAudioClockAdjustment", iid_adjustment, nullptr, adjustment_methods};
constexpr Interface render_type{"IAudioRenderClient", iid_render, nullptr, render_methods};
constexpr Interface capture_type{"IAudioCaptureClient", iid_capture, nullptr, capture_methods};
constexpr Interface clock_type{"IAudioClock", iid_clock, nullptr, clock_methods};
constexpr Interface clock2_type{"IAudioClock2", guid(0x6f49ff73, 0x6727, 0x49ac, {0xa0, 0x08, 0xd9, 0x8c, 0xf5, 0xe7, 0x00, 0x48}), nullptr, clock2_methods};
constexpr Interface stream_volume_type{"IAudioStreamVolume", iid_stream_volume, nullptr, stream_volume_methods};

} // namespace

std::shared_ptr<Object> wasapi::make_audio_client(Context& x) { return x.core.make<Client>(); }

} // namespace transmute::win64::media
