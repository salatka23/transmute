#include "win64/media/ds_render.hpp"
#include "win64/media/dsound.hpp"

#include <algorithm>
#include <deque>

// The audio renderers. Both play through DirectSound: a thread keeps a
// looping buffer filled some time ahead.
namespace transmute::win64::media::ds {
namespace {

constexpr Guid iid_direct_sound = guid(0x546f4260, 0xd53e, 0x11cf, {0xb3, 0xf0, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5});
constexpr Dword e_rejected_at_end = vfw_error(0x22c);
extern const Interface basic_audio_type, renderer_clock_type, am_sound_type, sound_3d_type;

enum : unsigned { // methods
    sound_create_buffer = 3, sound_set_level = 6,
    buffer_position = 4, buffer_lock = 11, buffer_play, buffer_set_position, buffer_set_volume = 15, buffer_set_pan, buffer_set_frequency, buffer_stop,
    buffer_unlock,
};

struct Piece {
    std::vector<Byte> data;
    std::optional<Time> start;
    std::size_t used{};
};

// What the renderer shares with its thread. Positions count bytes from
// where the buffer was last started from the beginning.
struct Playing {
    Ptr buffer;
    Wave wave;
    double speed{1};
    Dword size{};
    std::deque<Piece> pieces;
    std::size_t waiting{};           // bytes in them
    std::uint64_t played{}, filled{}, data_end{};
    Dword last{};                    // position in the buffer when last asked
    std::optional<Time> origin;      // stream time at position zero
    bool aligned{};                  // the first sample was placed
    bool running{}, sounding{}, ended{}, quit{};
    Va wake{}, room{}, thread{};

    Dword rate() const { return std::max<Dword>(1, Dword(wave.rate * wave.align * speed)); } // bytes in a second
    void reset() {
        pieces.clear();
        waiting = 0;
        played = filled = data_end = 0;
        last = 0;
        origin.reset();
        aligned = sounding = ended = false;
    }
};

struct SoundRenderer : Renderer {
    std::shared_ptr<Playing> play;
    Ptr device, primary, clock_object;
    Guid device_id{};
    Long volume{}, balance{};
    Va focus{};
    bool mixes{};
    explicit SoundRenderer(bool waves) { class_id = waves ? class_wave_renderer : class_dsound_renderer; }

    void setup(Context& x) { Renderer::setup(x, u"Audio Input pin (rendered)", u"Audio Input pin (rendered)"); }
    std::vector<const Interface*> interfaces() const override {
        return {&filter_type, &basic_audio_type, &passing_seeking_type, &position_type, &filter_quality_type, &renderer_clock_type, &persist_bag_type, &am_sound_type, &sound_3d_type};
    }
    void closing(Context& x) override {
        Renderer::closing(x);
        primary.reset();
        device.reset();
        clock_object.reset();
    }

    // ---- Formats ----

    Dword open(Context& x) {
        if (device) return s_ok;
        Scratch cells(x, 32);
        x.memory.write(cells, device_id);
        x.memory.write(cells + 16, Va{});
        if (const auto hr = Dword(x.system("dsound.dll", "DirectSoundCreate8", device_id == null_guid ? Va{} : Va(cells), cells + 16, 0)); failed(hr)) return e_no_audio_hardware;
        device = Ptr::take(x.memory.read<Va>(cells + 16));
        x.invoke(device.get(), sound_set_level, focus ? focus : x.user("GetDesktopWindow"), 2); // DSSCL_PRIORITY
        return s_ok;
    }
    Dword create(Context& x, const Wave& w, Dword bytes, Ptr& out) {
        if (const auto hr = open(x); failed(hr)) return hr;
        const auto format = w.bytes();
        Scratch cells(x, 128 + format.size());
        x.memory.write(cells + 128, format.data(), format.size());
        // Heard whatever window is in front, with an exact position.
        x.memory.write(cells, std::array<Dword, 4>{40, dsound::caps_frequency | dsound::caps_pan | dsound::caps_volume | 0x8000 | 0x10000, bytes, 0});
        x.memory.write(cells + 16, Va(cells + 128));
        x.memory.write(cells + 24, std::array<Va, 2>{});
        x.memory.write(cells + 64, Va{});
        const auto to = Ptr::add(x, device.get());
        const auto hr = Dword(x.invoke(to.get(), sound_create_buffer, cells, cells + 64, 0));
        if (!failed(hr)) out = Ptr::take(x.memory.read<Va>(cells + 64));
        return hr;
    }
    Dword takes(Context& x, const Format& f) override {
        if (f.major != major_audio || f.kind != format_wave) return s_false;
        const auto w = wave_of(f);
        if (!w || !w->align || !w->rate) return s_false;
        Ptr trial;
        return create(x, *w, std::max<Dword>(w->average, 4), trial) == s_ok ? s_ok : s_false;
    }
    std::vector<Format> wants(Context&) override {
        Format f;
        f.major = major_audio;
        return {f};
    }

    // ---- Streaming ----

    Dword begin(Context& x) override {
        play = std::make_shared<Playing>();
        play->wake = x.make_event(false);
        play->room = x.make_event(false);
        if (const auto hr = prepare(x); failed(hr)) return hr;
        // The thread is waited for in `end`, so the renderer is there.
        play->thread = x.spawn([this, p = play](Context& c) {
            while (!p->quit) {
                step(c, *p);
                c.settle();
                if (!p->quit) c.wait(p->wake, p->running ? 15 : infinite);
            }
        });
        return s_ok;
    }
    Dword prepare(Context& x) {
        const auto w = wave_of(in->format);
        if (!w) return e_unexpected;
        play->wave = *w;
        play->size = std::max<Dword>(w->rate, 1) * w->align;
        play->reset();
        if (const auto hr = create(x, *w, play->size, play->buffer); failed(hr)) return hr;
        x.invoke(play->buffer.get(), buffer_set_volume, volume);
        x.invoke(play->buffer.get(), buffer_set_pan, balance);
        play->speed = in->segment.rate > 0 ? in->segment.rate : 1;
        if (play->speed != 1) x.invoke(play->buffer.get(), buffer_set_frequency, Dword(w->rate * play->speed));
        return s_ok;
    }
    Dword taken(Context& x) override {
        if (!begun) return s_ok;
        // What was made for the old format is heard first.
        const auto p = play;
        while (streaming() && state == State::running && p->played < p->data_end) x.sleep(10);
        if (!streaming()) return s_ok;
        const auto stopped = std::move(p->buffer);
        x.invoke(stopped.get(), buffer_stop);
        return prepare(x);
    }
    void run(Context& x) override {
        play->running = true;
        x.set_event(play->wake);
    }
    void halt(Context& x) override {
        play->running = play->sounding = false;
        if (play->buffer) x.invoke(play->buffer.get(), buffer_stop);
    }
    void flush(Context& x) override {
        if (!play) return;
        const auto p = play;
        p->reset();
        if (p->buffer) {
            const auto b = Ptr::add(x, p->buffer.get());
            x.invoke(b.get(), buffer_stop);
            x.invoke(b.get(), buffer_set_position, 0);
        }
        x.set_event(p->room);
    }
    void end(Context& x) override {
        const auto p = std::exchange(play, nullptr);
        p->quit = true;
        x.set_event(p->wake);
        x.wait(p->thread, infinite);
        p->buffer.reset();
        for (const auto handle : {p->thread, p->wake, p->room}) x.close(handle);
    }

    bool commits() const override { return false; }
    Dword after_end() const override { return e_rejected_at_end; }
    Dword receive(Context& x, SampleInfo& info) override {
        const auto p = play;
        if (!p) return e_wrong_state;
        while (streaming() && p->waiting >= p->rate()) x.wait(p->room, 100);
        if (!streaming()) return s_false;
        const auto size = info.size / p->wave.align * p->wave.align;
        Piece piece;
        piece.data = read_array<Byte>(x.memory, info.data, size);
        piece.start = info.start;
        p->waiting += size;
        if (size) p->pieces.push_back(std::move(piece));
        arrive(x);
        x.set_event(p->wake);
        return s_ok;
    }
    void finish(Context& x) override {
        play->ended = true;
        if (play->pieces.empty() && play->played >= play->data_end) return complete(x);
        x.set_event(play->wake);
    }

    void step(Context& x, Playing& p) {
        if (!p.running || !p.buffer) return;
        const auto buffer = Ptr::add(x, p.buffer.get());
        Scratch cells(x, 64);
        if (p.sounding) {
            if (failed(Dword(x.invoke(buffer.get(), buffer_position, cells, 0)))) return;
            // Someone may have stopped it meanwhile.
            if (!p.sounding) return;
            const auto now = x.memory.read<Dword>(cells);
            p.played += (now + p.size - p.last) % p.size;
            p.last = now;
        } else if (!p.origin) {
            const auto now = stream_time(x);
            if (!p.running) return;
            p.origin = now.value_or(0);
        }
        p.filled = std::max(p.filled, p.played);
        const auto start_of_data = p.filled;
        const auto bytes_per_second = p.rate();
        std::vector<Byte> out;
        const auto align = p.wave.align;
        const Byte quiet = p.wave.kind() == tag_pcm && p.wave.bits == 8 ? 0x80 : 0;
        const auto until = p.played + p.size / 2 / align * align;
        const auto at = [&] { return start_of_data + out.size(); };
        const auto silence = [&](std::uint64_t to) { if (to > at()) out.resize(out.size() + std::size_t(to - at()), quiet); };
        while (at() < until && !p.pieces.empty()) {
            auto& piece = p.pieces.front();
            if (piece.start) {
                const auto place = (*piece.start - *p.origin) * std::int64_t(bytes_per_second) / second / align * align;
                const auto off = place - std::int64_t(at());
                if (off > std::int64_t(bytes_per_second / 10) || (!p.aligned && off > 0)) {
                    silence(std::min<std::uint64_t>(std::uint64_t(place), until));
                    if (std::uint64_t(place) >= until) break;
                } else if (!p.aligned && off < -std::int64_t(bytes_per_second / 10)) {
                    // Began in the middle of it. A little late loses nothing.
                    const auto skipped = std::min<std::size_t>(piece.data.size(), std::size_t(-off));
                    p.waiting -= skipped;
                    if (skipped == piece.data.size()) { p.pieces.pop_front(); continue; }
                    piece.used = skipped;
                }
                piece.start.reset();
            }
            p.aligned = true;
            const auto n = std::min<std::size_t>(piece.data.size() - piece.used, std::size_t(until - at()));
            out.insert(out.end(), piece.data.begin() + std::ptrdiff_t(piece.used), piece.data.begin() + std::ptrdiff_t(piece.used + n));
            piece.used += n;
            p.waiting -= n;
            p.data_end = at();
            if (piece.used == piece.data.size()) p.pieces.pop_front();
        }
        // Without more, only as much silence as the next step needs.
        silence(std::min<std::uint64_t>(until, p.played + bytes_per_second / 10 / align * align));
        p.filled = at();
        if (!out.empty()) {
            x.memory.write(cells, std::array<Va, 6>{});
            if (!failed(Dword(x.invoke(buffer.get(), buffer_lock, Dword(start_of_data % p.size), out.size(), cells, cells + 8, cells + 16, cells + 24, 0)))) {
                const auto first = x.memory.read<Va>(cells), rest = x.memory.read<Va>(cells + 16);
                const auto n = std::min<std::size_t>(x.memory.read<Dword>(cells + 8), out.size());
                const auto m = std::min<std::size_t>(x.memory.read<Dword>(cells + 24), out.size() - n);
                x.memory.write(first, out.data(), n);
                if (m) x.memory.write(rest, out.data() + n, m);
                x.invoke(buffer.get(), buffer_unlock, first, n, rest, m);
            }
            x.set_event(p.room);
        }
        if (!p.running) return;
        if (p.ended && p.pieces.empty() && p.played >= p.data_end) return complete(x);
        if (!std::exchange(p.sounding, true)) {
            x.invoke(buffer.get(), buffer_play, 0, 0, 1); // DSBPLAY_LOOPING
            if (!p.running) x.invoke(buffer.get(), buffer_stop);
        }
    }

    // ---- IBasicAudio ----

    Va SetVolume(Context& x) {
        if (x.i32(1) < -10000 || x.i32(1) > 0) return e_invalid_arg;
        volume = x.i32(1);
        if (play && play->buffer) x.invoke(play->buffer.get(), buffer_set_volume, volume);
        return s_ok;
    }
    Va Volume(Context& x) { return x.put(1, volume) ? s_ok : e_pointer; }
    Va SetBalance(Context& x) {
        if (x.i32(1) < -10000 || x.i32(1) > 10000) return e_invalid_arg;
        balance = x.i32(1);
        if (play && play->buffer) x.invoke(play->buffer.get(), buffer_set_pan, balance);
        return s_ok;
    }
    Va Balance(Context& x) { return x.put(1, balance) ? s_ok : e_pointer; }

    // ---- IReferenceClock: the device runs with the system's ----

    Va clock_call(Context& x, unsigned slot) {
        if (!clock_object) {
            Scratch cells(x, 40);
            x.memory.write(cells, class_system_clock);
            x.memory.write(cells + 16, iid_clock);
            if (const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", cells, 0, 1, cells + 16, cells + 32)); failed(hr)) return hr;
            auto made = Ptr::take(x.memory.read<Va>(cells + 32));
            if (!clock_object) clock_object = std::move(made);
        }
        return Dword(x.invoke(clock_object.get(), slot, x.arg(1), x.arg(2), x.arg(3), x.arg(4)));
    }
    Va GetTime(Context& x) { return clock_call(x, 3); }
    Va AdviseTime(Context& x) { return clock_call(x, 4); }
    Va AdvisePeriodic(Context& x) { return clock_call(x, 5); }
    Va Unadvise(Context& x) { return clock_call(x, 6); }

    // ---- IPersistPropertyBag ----

    Va LoadBag(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        Scratch cells(x, 64);
        constexpr std::u16string_view name = u"DSGuid";
        x.memory.write(cells + 32, name.data(), 2 * name.size() + 2);
        x.memory.write(cells, std::array<Va, 3>{8, 0, 0}); // VT_BSTR
        if (const auto hr = Dword(x.invoke(x.arg(1), 3, cells + 32, cells, x.arg(2))); failed(hr)) return hr == 0x80070002 ? Dword(s_ok) : hr;
        if (x.memory.read<Word>(cells) == 8) {
            const auto hr = Dword(x.system("ole32.dll", "CLSIDFromString", x.memory.read<Va>(cells + 8), cells + 32));
            if (!failed(hr)) device_id = x.memory.read<Guid>(cells + 32), device.reset();
            x.system("oleaut32.dll", "VariantClear", cells);
            if (failed(hr)) return hr;
        }
        return s_ok;
    }

    // ---- IAMDirectSound ----

    Va lend(Context& x, Va what) {
        if (!x.put(1, what)) return e_pointer;
        if (!what) return e_not_connected;
        x.add_ref(what);
        return s_ok;
    }
    Va GetDirectSoundInterface(Context& x) { return failed(open(x)) ? Va{e_no_audio_hardware} : lend(x, device.get()); }
    Va GetPrimaryBufferInterface(Context& x) {
        if (!primary && !failed(open(x))) {
            Scratch cells(x, 64);
            x.memory.write(cells, std::array<Va, 6>{40 | Va(dsound::caps_primary) << 32});
            if (!failed(Dword(x.invoke(device.get(), sound_create_buffer, cells, cells + 48, 0)))) primary = Ptr::take(x.memory.read<Va>(cells + 48));
        }
        return lend(x, primary.get());
    }
    Va GetSecondaryBufferInterface(Context& x) { return lend(x, play ? play->buffer.get() : 0); }
    Va give_back(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.release(x.arg(1));
        return s_ok;
    }
    Va SetFocusWindow(Context& x) {
        focus = x.arg(1), mixes = x.u32(2);
        if (device) x.invoke(device.get(), sound_set_level, focus ? focus : x.user("GetDesktopWindow"), 2);
        return s_ok;
    }
    Va GetFocusWindow(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(1, focus);
        x.put(2, Dword(mixes));
        return s_ok;
    }

    // IDirectSound3DBuffer: the buffer is panned instead.
    Va NoControl(Context&) { return in->connected() ? dsound::ds_no_control : e_not_connected; }
};

constexpr Method basic_audio_methods[] = {{"put_Volume", bound<SoundRenderer, &SoundRenderer::SetVolume>}, {"get_Volume", bound<SoundRenderer, &SoundRenderer::Volume>},
                                          {"put_Balance", bound<SoundRenderer, &SoundRenderer::SetBalance>}, {"get_Balance", bound<SoundRenderer, &SoundRenderer::Balance>}};
constexpr Interface basic_audio_type{"RendererBasicAudio", iid_basic_audio, &dispatch_type, basic_audio_methods};
constexpr Method clock_methods[] = {MEDIA_METHOD(SoundRenderer, GetTime), MEDIA_METHOD(SoundRenderer, AdviseTime), MEDIA_METHOD(SoundRenderer, AdvisePeriodic),
                                    MEDIA_METHOD(SoundRenderer, Unadvise)};
constexpr Interface renderer_clock_type{"RendererReferenceClock", iid_clock, nullptr, clock_methods};
constexpr Method am_sound_methods[] = {
    MEDIA_METHOD(SoundRenderer, GetDirectSoundInterface), MEDIA_METHOD(SoundRenderer, GetPrimaryBufferInterface), MEDIA_METHOD(SoundRenderer, GetSecondaryBufferInterface),
    {"ReleaseDirectSoundInterface", bound<SoundRenderer, &SoundRenderer::give_back>}, {"ReleasePrimaryBufferInterface", bound<SoundRenderer, &SoundRenderer::give_back>},
    {"ReleaseSecondaryBufferInterface", bound<SoundRenderer, &SoundRenderer::give_back>}, MEDIA_METHOD(SoundRenderer, SetFocusWindow), MEDIA_METHOD(SoundRenderer, GetFocusWindow)};
constexpr Interface am_sound_type{"IAMDirectSound", iid_direct_sound, nullptr, am_sound_methods};

#define NO_CONTROL(name) Method{#name, bound<SoundRenderer, &SoundRenderer::NoControl>}
constexpr Method sound_3d_methods[] = {
    NO_CONTROL(GetAllParameters), NO_CONTROL(GetConeAngles), NO_CONTROL(GetConeOrientation), NO_CONTROL(GetConeOutsideVolume), NO_CONTROL(GetMaxDistance),
    NO_CONTROL(GetMinDistance), NO_CONTROL(GetMode), NO_CONTROL(GetPosition), NO_CONTROL(GetVelocity), NO_CONTROL(SetAllParameters), NO_CONTROL(SetConeAngles),
    NO_CONTROL(SetConeOrientation), NO_CONTROL(SetConeOutsideVolume), NO_CONTROL(SetMaxDistance), NO_CONTROL(SetMinDistance), NO_CONTROL(SetMode),
    NO_CONTROL(SetPosition), NO_CONTROL(SetVelocity)};
#undef NO_CONTROL
constexpr Interface sound_3d_type{"RendererDirectSound3DBuffer", guid(0x279afa86, 0x4981, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}), nullptr,
                                  sound_3d_methods};

} // namespace

std::span<const Class> ds_sound_renderer_classes() {
    static constexpr Class classes[] = {{class_dsound_renderer, [](Context& x) { return make_renderer<SoundRenderer>(x, false); }},
                                        {class_wave_renderer, [](Context& x) { return make_renderer<SoundRenderer>(x, true); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
