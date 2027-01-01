#include "win64/media/midi_synth.hpp"
#include "win64/media/player.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <cmath>

// The Media Control Interface: command messages, command strings, and the
// waveaudio, sequencer, avivideo and mpegvideo devices. Sound goes to the
// offline output, pictures to a window. There is no CD drive and no input
// device.
namespace transmute::win64::media {
namespace {

enum Error : Dword {
    bad_id = 257, bad_keyword = 259, bad_command = 261, hardware = 262, bad_name = 263, out_of_memory = 264, device_open = 265,
    cannot_load = 266, no_command = 267, overflow = 268, no_string = 269, bad_integer = 270, missing_parameter = 273, unsupported = 274,
    file_not_found = 275, internal = 277, cannot_use_all = 279, multiple = 280, no_extension = 281, out_of_range = 282,
    not_compatible = 284, not_saved = 286, type_required = 287, duplicate_alias = 289, bad_constant = 290, missing_name = 292,
    bad_time_format = 293, no_quote = 294, duplicate_flags = 295, invalid_file = 296, null_block = 297, new_requires_alias = 299,
    notify_auto_open = 300, not_applicable = 302, filename_required = 304, inputs_unsuitable = 328, no_midi = 343, no_window = 346,
};
enum Message : Dword {
    m_open = 0x803, m_close, m_escape, m_play, m_seek, m_stop, m_pause, m_info, m_caps, m_spin, m_set, m_step, m_record, m_sysinfo, m_break,
    m_sound, m_save, m_status, m_cue = 0x830, m_realize = 0x840, m_window, m_put, m_where, m_freeze, m_unfreeze, m_load = 0x850, m_cut,
    m_copy, m_paste, m_update, m_resume, m_delete, m_setaudio = 0x873, m_setvideo = 0x876,
};
constexpr Dword f_notify = 1, f_wait = 2, f_from = 4, f_to = 8, f_track = 0x10;
constexpr Dword all_devices = 0xffffffff;
constexpr Dword mode_stop = 525, mode_play = 526, mode_pause = 529;
constexpr Dword fmt_ms = 0, fmt_hms = 1, fmt_msf = 2, fmt_frames = 3, fmt_smpte = 4, fmt_smpte_last = 7, fmt_bytes = 8, fmt_samples = 9,
                fmt_song = 0x4001;

enum Kind : unsigned { wave = 1, avi_video = 2, mpeg = 4, cd = 8, midi = 16, video = avi_video | mpeg, any = 31 };
struct Type { std::u16string_view name; Kind kind; Dword id; std::u16string_view group, driver, product, version; };
constexpr Type types[]{
    {u"waveaudio", wave, 522, u"waveaudio", u"mciwave.dll", u"Wave Audio", u"1.0"},
    {u"mpegvideo", mpeg, 520, u"digitalvideo", u"mciqtz32.dll", u"Digital Video", u"1.0"},
    {u"sequencer", midi, 523, u"sequencer", u"mciseq.dll", u"MIDI Sequencer", u"1.0"},
    {u"cdaudio", cd, 516, u"cdaudio", u"mcicda.dll", u"CD Audio", u"1.0"},
    {u"avivideo", avi_video, 520, u"digitalvideo", u"mciavi32.dll", u"Video for Windows", u"1.1"},
};
constexpr std::pair<std::u16string_view, Dword> device_types[]{
    {u"vcr", 513}, {u"videodisc", 514}, {u"overlay", 515}, {u"cdaudio", 516}, {u"dat", 517}, {u"scanner", 518}, {u"animation", 519},
    {u"digitalvideo", 520}, {u"other", 521}, {u"waveaudio", 522}, {u"sequencer", 523},
};
constexpr std::pair<std::u16string_view, std::u16string_view> extensions[]{
    {u"wav", u"waveaudio"}, {u"avi", u"avivideo"}, {u"cda", u"cdaudio"}, {u"mid", u"sequencer"}, {u"midi", u"sequencer"}, {u"rmi", u"sequencer"},
    {u"mp3", u"mpegvideo"}, {u"mp2", u"mpegvideo"}, {u"mpa", u"mpegvideo"}, {u"mpg", u"mpegvideo"}, {u"mpeg", u"mpegvideo"},
    {u"m1v", u"mpegvideo"}, {u"mpv", u"mpegvideo"}, {u"aif", u"mpegvideo"}, {u"aiff", u"mpegvideo"}, {u"aifc", u"mpegvideo"},
    {u"au", u"mpegvideo"}, {u"snd", u"mpegvideo"}, {u"wma", u"mpegvideo"}, {u"wmv", u"mpegvideo"}, {u"asf", u"mpegvideo"}, {u"wm", u"mpegvideo"},
};

std::u16string lower(std::u16string_view s) {
    std::u16string out(s);
    for (auto& c : out) if (c >= u'A' && c <= u'Z') c += 32;
    return out;
}
const Type* find_type(std::u16string_view name) {
    const auto wanted = lower(name);
    for (const auto& t : types) if (t.name == wanted) return &t;
    return nullptr;
}

struct Rect { Long left, top, right, bottom; };

struct Device {
    Dword id{};
    const Type* type{};
    std::u16string alias, element, path;
    Va thread{};             // command strings of other threads do not see it
    bool auto_opened{}, closed{};
    // What is played, on a time line of `rate` ticks per second: samples or frames.
    Clip clip;
    bool loaded{};
    Wave format;             // waveaudio
    std::unique_ptr<ScorePlayer> music; // sequencer
    double rate{1000};
    std::int64_t length{}, base{}, target{}, start{}, sent{}; // `sent`: how far the sound went to the output
    PlayClock clock;
    Dword mode{mode_stop}, time_format{};
    bool cued{}, repeat{}, muted{};
    Dword volume{1000};
    std::array<Dword, 2> sides{1000, 1000};
    // The notification a command still owes.
    Va owed{};
    bool owes{};
    Va wake{}, done{};       // events: something changed; nothing is playing
    bool running{};          // has its thread
    Va window{}, own_window{}, user_window{};
    bool follows_window{};   // the picture fills the window
    Rect source{}, target_rect{};
    std::int64_t drawn{-1};
    Va yield{}, yield_data{}, driver_data{};

    std::int64_t position() const {
        if (mode != mode_play) return base;
        return std::min(target, base + std::int64_t(clock.seconds() * rate));
    }
};
using Handle = std::shared_ptr<Device>;
struct Devices : State {
    std::map<Dword, Handle> open;
    std::map<Va, std::weak_ptr<Device>> windows;
    bool registered{};
    std::u16string class_name;
};

Va thread_id(Context& x) { return Dword(x.kernel("GetCurrentThreadId")); }

void post(Context& x, Va window, Dword result, Dword id) {
    if (window) x.user("PostMessageW", window, 0x3b9, result, id); // MM_MCINOTIFY
}
constexpr Dword successful = 1, superseded = 2, aborted = 4;
void settle(Context& x, Device& d, Dword result) {
    if (std::exchange(d.owes, false)) post(x, std::exchange(d.owed, 0), result, d.id);
}

// ---- Time --------------------------------------------------------------

constexpr double smpte_rates[]{24, 25, 30, 30 / 1.001};
std::optional<std::int64_t> ticks(const Device& d, Dword t) {
    if (d.time_format >= fmt_smpte && d.time_format <= fmt_smpte_last)
        return std::llround(((t & 0xff) * 3600.0 + (t >> 8 & 0xff) * 60.0 + (t >> 16 & 0xff) + (t >> 24) / smpte_rates[d.time_format - fmt_smpte]) * d.rate);
    switch (d.time_format) {
    case fmt_song: { // sixteenth notes
        const auto& s = d.music->score();
        return std::llround(s.seconds(std::uint64_t(t) * s.quarter / 4) * d.rate);
    }
    case fmt_ms: return std::llround(t * d.rate / 1000);
    case fmt_hms: return std::llround(((t & 0xff) * 3600.0 + (t >> 8 & 0xff) * 60.0 + (t >> 16 & 0xff)) * d.rate);
    case fmt_msf: return std::llround(((t & 0xff) * 60.0 + (t >> 8 & 0xff) + (t >> 16 & 0xff) / 75.0) * d.rate);
    case fmt_frames: return d.clip.movie ? t : std::llround(t * d.rate / 1000);
    case fmt_bytes: return d.format.align ? std::llround(double(t) * d.rate / std::max<Dword>(d.format.average, 1)) : 0;
    case fmt_samples: return t;
    }
    return {};
}
Dword time_of(const Device& d, std::int64_t at) {
    const auto seconds = at / d.rate;
    if (d.time_format >= fmt_smpte && d.time_format <= fmt_smpte_last) {
        const auto s = std::int64_t(seconds);
        return Dword(s / 3600 % 24 | s / 60 % 60 << 8 | s % 60 << 16 | std::int64_t((seconds - s) * smpte_rates[d.time_format - fmt_smpte]) << 24);
    }
    switch (d.time_format) {
    case fmt_song: return Dword(d.music->score().tick(seconds) * 4 / d.music->score().quarter + 1e-6);
    case fmt_hms: { const auto s = std::int64_t(seconds); return Dword(s / 3600 % 256 | s / 60 % 60 << 8 | s % 60 << 16); }
    case fmt_msf: { const auto s = std::int64_t(seconds); return Dword(s / 60 % 256 | s % 60 << 8 | std::int64_t((seconds - s) * 75) << 16); }
    case fmt_frames: if (d.clip.movie) return Dword(at); break;
    case fmt_bytes: return Dword(std::llround(seconds * d.format.average));
    case fmt_samples: return Dword(at);
    }
    return Dword(std::llround(seconds * 1000));
}

// ---- Playing -----------------------------------------------------------

void send_sound(Context& x, Device& d, std::int64_t to) {
    if (d.music && to > d.sent) {
        const auto volume = midi_volume(x);
        d.music->play(x.core.state<AudioOutput>(), std::exchange(d.sent, to), to, (volume & 0xffff) / 65535.0, (volume >> 16) / 65535.0);
        return;
    }
    if (!d.clip.sound || to <= d.sent) return;
    const auto& s = *d.clip.sound;
    const auto index = [&](std::int64_t t) { return std::size_t(std::clamp<double>(std::round(t / d.rate * s.rate), 0, double(s.pcm.size()))); };
    const auto first = index(d.sent), last = index(to);
    d.sent = to;
    if (first >= last) return;
    auto& output = x.core.state<AudioOutput>();
    auto pcm = std::span(s.pcm).subspan(first, last - first);
    if (!d.muted && d.volume == 1000 && d.sides[0] == 1000 && d.sides[1] == 1000) return output.play(pcm);
    const auto left = d.muted ? 0 : d.volume * d.sides[0] / 1000, right = d.muted ? 0 : d.volume * d.sides[1] / 1000;
    std::array<Frame,1024> scaled;
    while (!pcm.empty()) {
        const auto count = std::min(pcm.size(), scaled.size());
        for (std::size_t i = 0; i < count; ++i) {
            scaled[i].left = std::int16_t(pcm[i].left * int(left) / 1000);
            scaled[i].right = std::int16_t(pcm[i].right * int(right) / 1000);
        }
        output.play(std::span(scaled).first(count));
        pcm = pcm.subspan(count);
    }
}

Rect placed(Context& x, const Device& d) {
    if (!d.follows_window || !d.window) return d.target_rect;
    Scratch cell(x, 16);
    x.user("GetClientRect", d.window, cell);
    return x.memory.read<Rect>(cell);
}
void draw(Context& x, Device& d, Va dc) {
    if (!d.clip.movie) return;
    const auto at = d.position();
    const auto to = placed(x, d);
    const auto* picture = d.clip.movie->at(x, at);
    if (!picture) return;
    d.drawn = at;
    const auto copy = *picture; // the decoder can move on while the guest draws
    const auto s = d.source;
    paint(x, dc, copy, {s.left, s.top, s.right - s.left, s.bottom - s.top}, {to.left, to.top, to.right - to.left, to.bottom - to.top});
}
void refresh(Context& x, Device& d) {
    if (!d.clip.movie || !d.window || !Dword(x.user("IsWindowVisible", d.window))) return;
    const auto dc = x.user("GetDC", d.window);
    if (!dc) return;
    draw(x, d, dc);
    x.user("ReleaseDC", d.window, dc);
}

void close_device(Context& x, const Handle& d);

// The end of what was asked to play. The device may be closed when this returns.
void finish(Context& x, const Handle& d) {
    send_sound(x, *d, d->target);
    d->base = d->target;
    d->clock.pause();
    d->clock.set(0);
    d->mode = mode_stop;
    x.set_event(d->done);
    settle(x, *d, successful);
    if (d->auto_opened && !d->closed) close_device(x, d);
}
void halt(Context& x, Device& d) {
    if (d.mode == mode_stop) return;
    const auto at = d.position();
    send_sound(x, d, at);
    d.base = at;
    d.clock.pause();
    d.clock.set(0);
    d.mode = mode_stop;
    x.set_event(d.done);
    if (d.wake) x.set_event(d.wake);
}

// The thread of a device that has played something.
void perform(Context& x, const Handle& d) {
    while (!d->closed && !x.call.stopping()) {
        if (d->mode != mode_play) {
            x.wait(d->wake, infinite);
            continue;
        }
        const auto at = d->position();
        send_sound(x, *d, at);
        if (d->clip.movie && at != d->drawn) {
            refresh(x, *d);
            d->drawn = at;
        }
        if (d->mode != mode_play || d->closed) continue;
        if (d->position() >= d->target) {
            if (d->repeat) {
                send_sound(x, *d, d->target);
                d->base = d->sent = d->start;
                d->clock.set(0);
                continue;
            }
            finish(x, d);
            continue;
        }
        const auto next = d->clip.movie ? d->position() + 1 : d->target;
        const auto left = (next - d->base) / d->rate - d->clock.seconds();
        x.wait(d->wake, Dword(std::clamp(std::ceil(left * 1000), 1.0, 100.0)));
    }
    x.close(std::exchange(d->wake, 0));
    x.close(std::exchange(d->done, 0));
}

void begin(Context& x, const Handle& d) {
    d->mode = mode_play;
    d->clock.set(0);
    d->clock.run();
    if (x.core.instant_audio) {
        refresh(x, *d);
        if (!d->repeat) finish(x, d);
        return;
    }
    x.reset_event(d->done);
    if (!std::exchange(d->running, true)) x.close(x.spawn([d](Context& c) { perform(c, d); }));
    else x.set_event(d->wake);
}

// Waits as MCI does, giving the program its yield procedure.
void wait_done(Context& x, const Handle& d) {
    Scratch message(x, 48);
    while (!d->closed && d->mode == mode_play && !x.call.stopping()) {
        const auto yield = d->yield;
        if (yield && x.guest(yield, {d->id, d->yield_data})) break;
        if (d->own_window) {
            while (Dword(x.user("PeekMessageW", message, d->own_window, 0, 0, 1))) {
                x.user("TranslateMessage", message);
                x.user("DispatchMessageW", message);
            }
        }
        x.wait(d->done, yield || d->own_window ? 20 : 1000);
    }
}

// ---- Windows -----------------------------------------------------------

Va window_procedure(Context& x) {
    const auto window = x.arg(0);
    const auto message = x.u32(1);
    auto& s = x.core.state<Devices>();
    const auto it = s.windows.find(window);
    const auto d = it == s.windows.end() ? nullptr : it->second.lock();
    if (d) {
        switch (message) {
        case 0x000f: { // WM_PAINT
            Scratch paint(x, 80);
            const auto dc = x.user("BeginPaint", window, paint);
            if (dc && d->window == window) draw(x, *d, dc);
            x.user("EndPaint", window, paint);
            return 0;
        }
        case 0x0014: // WM_ERASEBKGND
            if (d->clip.movie && d->follows_window) return 1;
            break;
        case 0x0010: // WM_CLOSE
            halt(x, *d);
            settle(x, *d, aborted);
            x.user("ShowWindow", window, 0);
            return 0;
        case 0x0002: // WM_DESTROY
            s.windows.erase(window);
            if (d->own_window == window) d->own_window = 0;
            if (d->window == window) d->window = d->own_window;
            break;
        }
    }
    return x.user("DefWindowProcW", window, message, x.arg(2), x.arg(3));
}

const std::u16string& window_class(Context& x) {
    auto& s = x.core.state<Devices>();
    if (s.registered) return s.class_name;
    s.registered = true;
    s.class_name = u"MCIVideoWindow";
    Scratch c(x, 72 + 64);
    x.memory.write(c + 72, s.class_name.c_str(), 2 * s.class_name.size() + 2);
    x.memory.write<Dword>(c, 8);                                        // CS_DBLCLKS
    x.memory.write<Va>(c + 8, x.core.service("media", "MciWindow"));
    x.memory.write<Va>(c + 24, x.kernel("GetModuleHandleW", 0));
    x.memory.write<Va>(c + 40, x.user("LoadCursorW", 0, 32512));
    x.memory.write<Va>(c + 48, x.gdi("GetStockObject", 4));             // BLACK_BRUSH
    x.memory.write<Va>(c + 64, c + 72);
    x.user("RegisterClassW", c);
    return s.class_name;
}
Va make_window(Context& x, const Handle& d, const std::u16string& title, Dword style, Rect at, Va parent) {
    const auto name = window_class(x);
    Scratch text(x, 2 * (name.size() + title.size() + 2));
    x.memory.write(text, name.c_str(), 2 * name.size() + 2);
    const Va caption = text + 2 * name.size() + 2;
    x.memory.write(caption, title.c_str(), 2 * title.size() + 2);
    const auto window = x.user("CreateWindowExW", 0, text, caption, style, at.left, at.top, at.right, at.bottom, parent, 0,
                               x.kernel("GetModuleHandleW", 0), 0);
    if (window) x.core.state<Devices>().windows[window] = d;
    return window;
}

Rect natural(const Device& d) { return {0, 0, d.clip.movie->width(), d.clip.movie->height()}; }

Dword open_window(Context& x, const Handle& d, Dword flags, Dword style, Va parent) {
    constexpr Dword child = 0x40000000, popup = 0x80000000, visible = 0x10000000;
    if (!(flags & 0x10000)) style = 0x02ce0000 | 0x04000000; // OVERLAPPEDWINDOW without MAXIMIZEBOX, CLIPCHILDREN, CLIPSIBLINGS
    if (!(flags & 0x20000)) parent = 0;
    if (style & child && !parent) return no_window;
    Scratch cell(x, 16);
    x.memory.write(cell, natural(*d));
    x.user("AdjustWindowRect", cell, 0x00cf0000, 0);
    const auto r = x.memory.read<Rect>(cell);
    const Long width = std::max(r.right - r.left, Long(x.user("GetSystemMetrics", 28))); // SM_CXMIN
    const Long place = style & (child | popup) ? 0 : Long(0x80000000);
    d->own_window = make_window(x, d, d->path.substr(d->path.find_last_of(u"\\/") + 1), style & ~visible, {place, style & (child | popup) ? 0 : place, width, r.bottom - r.top}, parent);
    if (!d->own_window) return no_window;
    d->window = d->own_window;
    d->follows_window = !(style & (child | popup));
    d->source = d->target_rect = natural(*d);
    return 0;
}

// Pictures go to a child of the program's window, or back to our own.
Dword use_window(Context& x, const Handle& d, Va window) {
    if (window && !Dword(x.user("IsWindow", window))) return no_window;
    if (!d->clip.movie) return internal;
    if (window == d->user_window) return 0;
    if (d->user_window && d->window != d->own_window) x.user("DestroyWindow", d->window);
    d->user_window = window;
    d->source = d->target_rect = natural(*d);
    d->follows_window = false;
    if (!window) {
        d->window = d->own_window;
        if (d->window) x.user("ShowWindow", d->window, 8); // SW_SHOWNA
        return 0;
    }
    if (d->own_window) x.user("ShowWindow", d->own_window, 0);
    Scratch cell(x, 16);
    x.user("GetClientRect", window, cell);
    const auto r = x.memory.read<Rect>(cell);
    d->window = make_window(x, d, u"", 0x50000000, {0, 0, r.right, r.bottom}, window);
    return d->window ? 0 : no_window;
}
void show(Context& x, Device& d) {
    if (!d.clip.movie) return;
    const auto window = d.user_window ? d.user_window : d.own_window;
    if (window && !Dword(x.user("IsWindowVisible", window))) x.user("ShowWindow", window, 8);
}

// ---- Commands ----------------------------------------------------------

void close_device(Context& x, const Handle& d) {
    if (std::exchange(d->closed, true)) return;
    auto& s = x.core.state<Devices>();
    halt(x, *d);
    settle(x, *d, aborted);
    s.open.erase(d->id);
    const auto window = d->window, own = d->own_window;
    d->window = d->own_window = 0;
    if (window && window != own) x.user("DestroyWindow", window);
    if (own) x.user("DestroyWindow", own);
    if (d->clip.movie) d->clip.movie->file->close(x);
    if (d->running) {
        x.set_event(d->wake); // the thread closes the events
    } else {
        x.close(std::exchange(d->wake, 0));
        x.close(std::exchange(d->done, 0));
    }
}

Handle by_alias(Context& x, std::u16string_view name) {
    const auto wanted = lower(name);
    const auto self = thread_id(x);
    for (const auto& [id, d] : x.core.state<Devices>().open)
        if (d->thread == self && lower(d->alias) == wanted) return d;
    return nullptr;
}

std::u16string extension_of(std::u16string_view name) {
    const auto dot = name.find_last_of(u".\\/:");
    return dot == name.npos || name[dot] != u'.' ? std::u16string{} : lower(name.substr(dot + 1));
}

struct OpenRequest {
    std::optional<std::u16string> type, element, alias;
    Dword flags{}, style{};
    Va parent{};
    bool auto_open{};
};

Dword load(Context& x, Device& d) {
    Scratch full(x, 2 * 1024 + 2 * d.element.size() + 2);
    x.memory.write(full + 2048, d.element.c_str(), 2 * d.element.size() + 2);
    x.kernel("GetFullPathNameW", full + 2048, 1000, full, 0);
    d.path = x.text(full, true);
    if (d.type->kind == midi) {
        GuestFile file;
        if (!file.open(x, d.path, GuestFile::read, 1, GuestFile::open_existing)) return file_not_found;
        const auto score = Score::read(file.bytes(x, 0, std::min<std::uint64_t>(file.size(x), 64 << 20)));
        file.close(x);
        if (!score) return invalid_file;
        d.rate = Synth::rate;
        d.length = std::llround(score->seconds(score->ticks) * d.rate);
        d.time_format = score->quarter ? fmt_song : score->rate == 24 ? 4 : score->rate == 25 ? 5 : score->rate == 30 ? 6 : 7;
        d.music = std::make_unique<ScorePlayer>(std::make_shared<const Score>(*score));
        d.loaded = true;
        return 0;
    }
    Clip clip;
    switch (open_clip(x, d.path, clip, d.type->kind == mpeg)) {
    case ClipError::none: break;
    case ClipError::not_found: return file_not_found;
    case ClipError::invalid: return invalid_file;
    case ClipError::unknown_format: return d.type->kind == wave ? 326 : invalid_file; // MCIERR_WAVE_OUTPUTSUNSUITABLE
    }
    if ((d.type->kind == wave && clip.format.empty()) || (d.type->kind == avi_video && !clip.movie)) {
        if (clip.movie) clip.movie->file->close(x);
        return invalid_file;
    }
    d.clip = std::move(clip);
    if (!d.clip.format.empty()) d.format = Wave::parse(d.clip.format);
    if (d.clip.movie) {
        d.rate = d.clip.movie->rate;
        d.length = d.clip.movie->frames();
    } else {
        d.rate = d.clip.sound->rate;
        d.length = std::int64_t(d.clip.sound->pcm.size());
    }
    d.loaded = true;
    return 0;
}

Dword open(Context& x, const OpenRequest& r, Handle& out) {
    auto& s = x.core.state<Devices>();
    auto type_name = r.type;
    auto element = r.element;
    if (!type_name) {
        if (!element) return missing_name;
        if (const auto mark = element->find(u'!'); mark != element->npos) {
            type_name = element->substr(0, mark);
            element = element->substr(mark + 1);
        } else {
            const auto e = extension_of(*element);
            if (e.empty()) return bad_name;
            for (const auto& [extension, name] : extensions) if (extension == e) type_name = name;
            if (!type_name) return no_extension;
        }
    }
    const auto* type = find_type(*type_name);
    if (!type) return bad_name;
    const auto alias = r.alias ? *r.alias : element && !element->empty() ? *element : std::u16string(type->name);
    if (by_alias(x, alias)) return r.alias ? duplicate_alias : device_open;
    if (type->kind == cd) return cannot_load;
    if (type->kind == midi && !Synth::available()) return no_midi;
    auto d = std::make_shared<Device>();
    d->type = type;
    d->alias = alias;
    d->thread = thread_id(x);
    d->auto_opened = r.auto_open;
    d->time_format = type->kind == avi_video ? fmt_frames : fmt_ms;
    d->format = Wave::pcm(1, 11025, 8);
    if (type->kind == wave) d->rate = d->format.rate;
    if (element && !element->empty()) {
        d->element = *element;
        if (const auto e = load(x, *d)) return e;
        if (d->clip.movie)
            if (const auto e = open_window(x, d, r.flags, r.style, r.parent)) {
                d->clip.movie->file->close(x);
                return e;
            }
    } else if (element && r.flags & 0x100 && type->kind == wave) { // a new sound cannot be shared
        return unsupported;
    }
    d->wake = x.make_event(false);
    d->done = x.make_event(true, true);
    for (d->id = 1; s.open.contains(d->id);) ++d->id;
    s.open[d->id] = d;
    out = d;
    return 0;
}

Va field(Context& x, Va block, unsigned at) { return x.memory.read<Va>(block + at); }
Dword number(Context& x, Va block, unsigned at) { return x.memory.read<Dword>(block + at); }

// Playing needs a range on the time line.
Dword play(Context& x, const Handle& d, Dword flags, Va block) {
    if (!d->loaded) return d->type->kind == wave && !d->length && !(flags & (f_from | f_to)) ? 0 : unsupported;
    auto from = d->position(), to = d->length;
    if (flags & f_from) from = ticks(*d, number(x, block, 8)).value_or(-1);
    if (flags & f_to) to = ticks(*d, number(x, block, 12)).value_or(-1);
    else if (d->type->kind != wave && !(flags & f_from) && from >= to) from = 0;
    // One millisecond is the precision of a request.
    const auto slack = std::int64_t(d->rate / 1000) + 1;
    if (to > d->length && to <= d->length + slack) to = d->length;
    if (from < 0 || to < 0 || from > d->length || to > d->length || from > to) return out_of_range;
    halt(x, *d);
    settle(x, *d, aborted);
    if (d->closed) return 0;
    d->cued = false;
    d->base = d->sent = d->start = from;
    d->target = to;
    d->drawn = -1;
    d->repeat = flags & 0x10000 && d->type->kind != wave; // MCI_DGV_PLAY_REPEAT
    if (flags & f_notify) { d->owes = true; d->owed = field(x, block, 0); }
    show(x, *d);
    begin(x, d);
    return 0;
}

Dword wave_set(Context& x, Device& d, Dword flags, Va block) {
    if (flags & 0x3f0000) {
        if (!d.clip.data.empty()) return not_applicable;
        auto w = d.format;
        if (flags & 0x010000) w.tag = x.memory.read<Word>(block + 24);
        if (flags & 0x020000) w.channels = x.memory.read<Word>(block + 28);
        if (flags & 0x040000) w.rate = number(x, block, 32);
        if (flags & 0x200000) w.bits = x.memory.read<Word>(block + 44);
        w.align = flags & 0x100000 ? x.memory.read<Word>(block + 40) : Word(w.channels * w.bits / 8);
        w.average = flags & 0x080000 ? number(x, block, 36) : w.rate * w.align;
        if (!renderable(w) || w.average != w.rate * w.align) return out_of_range;
        d.format = w;
        d.rate = w.rate;
    }
    if (flags & 0x800000 && number(x, block, 20) != 0) return out_of_range; // the output device
    if (flags & 0x400000) return out_of_range;                              // an input device
    return 0;
}

constexpr Dword seq_file = 0x4002, seq_none = 65533, seq_mapper = 65535;
Dword set(Context& x, Device& d, Dword flags, Va block) {
    if (flags & 0x300) return unsupported; // doors
    const bool sees = d.type->kind & video;
    if (flags & 0x400) {
        const auto f = number(x, block, 8);
        const bool known = f == fmt_ms || (d.type->kind == midi ? (f == fmt_song && d.music && d.music->score().quarter) || (f >= fmt_smpte && f <= fmt_smpte_last) : d.type->kind == wave ? f == fmt_bytes || f == fmt_samples : f == fmt_frames || f == fmt_hms || f == fmt_msf);
        if (!known) return d.type->kind == wave && f > 10 ? out_of_range : bad_time_format;
        d.time_format = f;
    }
    if (flags & 0x1800) { // audio, video
        if (!sees) return unsupported;
        if (!(flags & 0x6000)) return missing_parameter;
        const bool off = flags & 0x4000;
        if (flags & 0x800) {
            const auto which = number(x, block, 12);
            if (which > 2) return out_of_range;
            if (!which) d.muted = off;
            else d.sides[which - 1] = off ? 0 : 1000;
        }
    }
    if (d.type->kind == wave) return wave_set(x, d, flags, block);
    if (d.type->kind == midi) {
        if (flags & 0x01000000 || flags & 0x10000) return unsupported; // an SMPTE offset, another tempo
        const auto refused = [&](Dword flag, unsigned at, std::initializer_list<Dword> values) {
            return flags & flag && std::ranges::find(values, number(x, block, at)) == values.end();
        };
        // The one synthesizer, no synchronization with anything else.
        if (refused(0x20000, 20, {0, 0xffff, 0xffffffff})) return out_of_range;
        if (refused(0x40000, 24, {seq_file, seq_none}) || refused(0x80000, 28, {seq_none})) return unsupported;
        return flags & 0xe0400 ? 0 : missing_parameter;
    }
    if (flags & 0x20000 && number(x, block, 20) != 1000) return unsupported; // another speed
    return flags & 0x31c00 ? 0 : missing_parameter;
}

constexpr Dword item_tempo = 0x4002, item_port = 0x4003, item_slave = 0x4007, item_master = 0x4008, item_offset = 0x4009, item_division = 0x400a;
constexpr Dword item_volume = 0x4019, item_window = 0x4001, item_rate = 0x400e;
Dword status(Context& x, Device& d, Dword flags, Va block) {
    if (!(flags & 0x100)) return d.type->kind == wave ? missing_parameter : d.loaded ? missing_parameter : unsupported;
    const auto item = number(x, block, 16);
    if (flags & f_track && item <= 2 && number(x, block, 20) != 1) return out_of_range;
    Va value = 0;
    switch (item) {
    case 1: value = time_of(d, d.length); break;
    case 2: value = flags & (0x200 | f_track) ? 0 : time_of(d, d.position()); break;
    case 3: case 8: value = 1; break;
    case 4: value = d.cued ? mode_pause : d.mode; break;
    case 5: value = d.type->kind == wave || d.loaded; break;
    case 6: value = d.time_format; break;
    case 7: value = 1; break;
    default:
        if (d.type->kind == wave) {
            switch (item) {
            case 0x4001: value = d.format.tag; break;
            case 0x4002: value = d.format.channels; break;
            case 0x4003: value = d.format.rate; break;
            case 0x4004: value = d.format.average; break;
            case 0x4005: value = d.format.align; break;
            case 0x4006: value = d.format.bits; break;
            case 0x4007: value = 0; break;
            case 0: return 325;          // the input: MCIERR_WAVE_INPUTUNSPECIFIED
            default: return unsupported;
            }
        } else if (d.type->kind == midi) {
            if (!d.music) return unsupported;
            const auto& s = d.music->score();
            switch (item) {
            case item_tempo: // quarter notes per minute, or frames per second
                if (s.quarter) {
                    const auto now = s.tick(d.position() / d.rate);
                    auto step = s.tempos[0].step;
                    for (const auto& t : s.tempos) if (double(t.tick) <= now) step = t.step;
                    value = Va(std::llround(60 / (step * s.quarter)));
                } else {
                    value = s.rate;
                }
                break;
            case item_port: value = seq_mapper; break;
            case item_slave: value = seq_file; break;
            case item_master: value = seq_none; break;
            case item_offset: value = 0; break;
            case item_division: value = s.quarter ? 1216 : s.rate == 24 ? 1217 : s.rate == 25 ? 1218 : s.rate == 29 ? 1219 : 1220; break;
            default: return unsupported;
            }
        } else {
            switch (item) {
            case item_window: value = d.user_window ? d.user_window : d.own_window; break;
            case item_volume: value = d.volume; break;
            case item_rate: value = d.clip.movie ? Va(std::llround(d.rate * 1000)) : 0; break;
            default: return unsupported;
            }
        }
    }
    x.memory.write(block + 8, value);
    return 0;
}

Dword capability(Context& x, const Device& d, Dword flags, Va block) {
    if (!(flags & 0x100)) return missing_parameter;
    const bool sees = d.type->kind & video;
    Dword value;
    switch (number(x, block, 12)) {
    case 1: value = d.type->kind == wave; break; // the driver can record; there is no input
    case 2: value = 1; break;
    case 3: value = sees; break;
    case 4: value = d.type->id; break;
    case 5: value = 1; break;
    case 6: value = 1; break;
    case 7: value = 0; break;
    case 8: value = 1; break;
    case 9: value = d.type->kind == wave; break;
    case 0x4001: case 0x4002: // stretch, freeze; wave: inputs, outputs
        if (d.type->kind == midi) return unsupported;
        value = sees == (number(x, block, 12) == 0x4001);
        break;
    default: return unsupported;
    }
    x.memory.write(block + 8, value);
    return 0;
}

Dword info(Context& x, const Device& d, Dword flags, Va block, bool wide) {
    std::u16string text;
    if (flags & 0x100) text = d.type->product;
    else if (flags & 0x200) {
        if (d.path.empty()) return not_applicable;
        text = d.path;
    } else if (flags & 0x400 && d.type->kind & video) {
        text = d.type->version;
    } else {
        return flags & ~3u ? bad_keyword : missing_parameter;
    }
    const auto out = field(x, block, 8);
    const auto size = number(x, block, 16);
    if (!out || !size) return overflow;
    put_text(x.memory, out, size, text, wide);
    return 0;
}

Dword sysinfo(Context& x, Dword id, Dword flags, Va block, bool wide) {
    const auto& open = x.core.state<Devices>().open;
    const auto type = id == all_devices ? 0 : number(x, block, 24);
    const auto out = field(x, block, 8);
    const auto size = number(x, block, 16);
    const auto answer = [&](std::u16string_view text) -> Dword {
        if (!out || size < text.size() + 1) return overflow;
        put_text(x.memory, out, size, text, wide);
        return 0;
    };
    if (flags & 0x800) { // INSTALLNAME
        if (id == all_devices) return cannot_use_all;
        const auto it = open.find(id);
        return it == open.end() ? bad_name : answer(it->second->type->driver);
    }
    std::vector<std::u16string> names;
    if (flags & 0x200) {
        for (const auto& [n, d] : open) if (!type || d->type->id == type) names.push_back(d->alias);
    } else {
        for (const auto& t : types) if (!type || (t.id == type && t.name == t.group)) names.emplace_back(t.name);
    }
    if (flags & 0x100) { // QUANTITY
        if (!out || size < 4) return overflow;
        x.memory.write<Dword>(out, Dword(names.size()));
        return 0;
    }
    if (flags & 0x400) { // NAME
        const auto n = number(x, block, 20);
        return n < 1 || n > names.size() ? Dword(out_of_range) : answer(names[n - 1]);
    }
    return missing_parameter;
}

Dword window_command(Context& x, const Handle& d, Dword flags, Va block, bool wide) {
    if (flags & 0x10000) {
        const auto window = field(x, block, 8);
        if (window && window == x.user("GetDesktopWindow")) return internal;
        if (const auto e = use_window(x, d, window)) return e;
    }
    const auto window = d->user_window ? d->user_window : d->own_window;
    if (flags & 0xc0000 && !window) return no_window;
    if (flags & 0x40000) x.user("ShowWindow", window, number(x, block, 16));
    if (flags & 0x80000) x.user(wide ? "SetWindowTextW" : "SetWindowTextA", window, field(x, block, 20));
    return 0;
}

Dword put(Context& x, const Handle& d, Dword flags, Va block) {
    if (!d->clip.movie) return no_window;
    const auto given = x.memory.read<Rect>(block + 8); // origin and size
    const Rect r{given.left, given.top, given.left + given.right, given.top + given.bottom};
    const bool sized = flags & 0x10000;
    if (flags & 0x40000) { // DESTINATION
        d->target_rect = sized ? r : natural(*d);
        d->follows_window = false;
    }
    if (flags & 0x20000) { // SOURCE
        const auto all = natural(*d);
        if (sized && (r.left < 0 || r.top < 0 || r.right > all.right || r.bottom > all.bottom || r.left >= r.right || r.top >= r.bottom)) return out_of_range;
        d->source = sized ? r : all;
    }
    if (flags & 0x600000) { // WINDOW, CLIENT
        const auto window = d->user_window ? d->user_window : d->own_window;
        if (!window) return no_window;
        auto w = r;
        if (!sized || flags & 0x400000) {
            Scratch cell(x, 16);
            x.memory.write(cell, sized ? r : natural(*d));
            x.user("AdjustWindowRect", cell, Dword(x.user("GetWindowLongW", window, std::int64_t(-16))), 0);
            w = x.memory.read<Rect>(cell);
        }
        x.user("SetWindowPos", window, 0, w.left, w.top, w.right - w.left, w.bottom - w.top, sized ? 0x14 : 0x16); // NOZORDER|NOACTIVATE
    }
    if (!(flags & 0x660000)) return missing_parameter;
    if (d->window) x.user("InvalidateRect", d->window, 0, 1);
    return 0;
}
Dword where(Context& x, const Handle& d, Dword flags, Va block) {
    if (!d->clip.movie) return no_window;
    Rect r;
    if (flags & 0x20000) r = d->source;
    else if (flags & 0x40000) r = placed(x, *d);
    else if (flags & 0x200000) {
        const auto window = d->user_window ? d->user_window : d->own_window;
        if (!window) return no_window;
        Scratch cell(x, 16);
        x.user("GetWindowRect", window, cell);
        r = x.memory.read<Rect>(cell);
    } else {
        return missing_parameter;
    }
    x.memory.write(block + 8, Rect{r.left, r.top, r.right - r.left, r.bottom - r.top});
    return 0;
}

Dword save(Context& x, Device& d, Va name, bool wide) {
    if (d.type->kind != wave) return unsupported;
    if (!name) return filename_required;
    GuestFile file;
    Scratch full(x, 2048);
    const auto given = x.text(name, wide);
    Scratch text(x, 2 * given.size() + 2);
    x.memory.write(text, given.c_str(), 2 * given.size() + 2);
    x.kernel("GetFullPathNameW", text, 1000, full, 0);
    const auto path = x.text(full, true);
    if (!file.open(x, path, GuestFile::read | GuestFile::write, 0, GuestFile::create_always)) return not_saved;
    avi::Stream s;
    s.format = d.clip.format.empty() ? d.format.bytes() : d.clip.format;
    const auto out = [&](std::uint64_t at, std::span<const Byte> data) { return file.write_at(x, at, data); };
    const bool ok = avi::write_wave(out, s, d.clip.data.size()) && file.write_at(x, avi::wave_data(s), d.clip.data);
    file.close(x);
    if (!ok) return not_saved;
    d.path = path;
    return 0;
}

Dword erase(Context& x, Device& d, Dword flags, Va block) {
    if (d.type->kind != wave || d.clip.data.empty() || !renderable(d.format)) return unsupported;
    const auto from = flags & f_from ? ticks(d, number(x, block, 8)).value_or(-1) : d.position();
    const auto to = flags & f_to ? ticks(d, number(x, block, 12)).value_or(-1) : d.length;
    if (from < 0 || to < from || to > d.length) return out_of_range;
    halt(x, d);
    auto& data = d.clip.data;
    data.erase(data.begin() + from * d.format.align, data.begin() + to * d.format.align);
    d.clip.sound = decode_sound(d.format, data);
    d.length = std::int64_t(d.clip.sound->pcm.size());
    d.base = d.sent = std::min(from, d.length);
    return 0;
}

Dword act(Context& x, const Handle& d, Dword message, Dword flags, Va block, bool wide) {
    const auto kind = d->type->kind;
    const bool needs_block = message == m_status || message == m_caps || message == m_info || message == m_set || message == m_save ||
                             message == m_where || (flags & (f_from | f_to));
    if (needs_block && !block) return null_block;
    switch (message) {
    case m_play: return play(x, d, flags, block);
    case m_status: return status(x, *d, flags, block);
    case m_caps: return capability(x, *d, flags, block);
    case m_info: return info(x, *d, flags, block, wide);
    case m_set: return set(x, *d, flags, block);
    case m_stop:
        if (!d->loaded && kind != wave) return unsupported;
        halt(x, *d);
        d->cued = false;
        settle(x, *d, aborted);
        return 0;
    case m_pause:
        if (!d->loaded && kind != wave) return unsupported;
        if (d->mode == mode_pause && !d->cued) return 0;
        if (d->mode != mode_play) return kind == wave ? not_applicable : 0;
        send_sound(x, *d, d->position());
        d->base = d->position();
        d->clock.pause();
        d->clock.set(0);
        d->mode = mode_pause;
        x.set_event(d->done);
        x.set_event(d->wake);
        return 0;
    case m_resume:
        if (!d->loaded && kind != wave) return unsupported;
        if (d->mode == mode_play) return 0;
        if (d->mode != mode_pause) return not_applicable;
        begin(x, d);
        return 0;
    case m_seek: {
        if (!d->loaded && kind != wave) return unsupported;
        const auto targets = !!(flags & f_to) + !!(flags & 0x100) + !!(flags & 0x200);
        if (targets != 1) return targets ? not_compatible : missing_parameter;
        const auto to = flags & f_to ? ticks(*d, number(x, block, 8)).value_or(-1) : flags & 0x100 ? 0 : d->length;
        if (to < 0 || to > d->length) return out_of_range;
        halt(x, *d);
        d->cued = false;
        settle(x, *d, aborted);
        d->base = d->sent = to;
        d->drawn = -1;
        refresh(x, *d);
        return 0;
    }
    case m_cue:
        if (!d->loaded && kind != wave) return unsupported;
        if (flags & 0x400000) return kind == wave ? inputs_unsuitable : unsupported;
        if (d->mode != mode_stop) return not_applicable;
        if (kind == wave) d->cued = true;
        return 0;
    case m_record: return kind == wave ? inputs_unsuitable : unsupported;
    case m_save: return save(x, *d, field(x, block, 8), wide);
    case m_delete: return erase(x, *d, flags, block);
    case m_load: return unsupported;
    case m_window: return kind & video ? block ? window_command(x, d, flags, block, wide) : Dword(null_block) : Dword(bad_command);
    case m_put: return kind & video ? block ? put(x, d, flags, block) : Dword(null_block) : Dword(bad_command);
    case m_where: return kind & video ? where(x, d, flags, block) : Dword(bad_command);
    case m_realize: return kind & video ? 0 : Dword(bad_command);
    case m_update:
        if (!(kind & video)) return bad_command;
        if (!block) return null_block;
        if (flags & 0x20000) draw(x, *d, field(x, block, 24));
        else if (d->window) x.user("InvalidateRect", d->window, 0, 0);
        return 0;
    case m_step: {
        if (!(kind & video)) return bad_command;
        if (!d->clip.movie) return unsupported;
        const auto n = flags & 0x10000 && block ? std::int64_t(number(x, block, 8)) : 1;
        halt(x, *d);
        const auto to = d->base + (flags & 0x20000 ? -n : n);
        if (to < 0 || to > d->length) return out_of_range;
        d->base = d->sent = to;
        refresh(x, *d);
        return 0;
    }
    case m_setaudio: {
        if (!(kind & video)) return bad_command;
        if (flags & 0x6000) d->muted = flags & 0x4000;
        if (!(flags & 0x800000)) return flags & 0x6000 ? 0 : missing_parameter;
        if (!block) return null_block;
        if (number(x, block, 8) != 0x4002) return unsupported; // VOLUME
        const auto value = number(x, block, 12);
        if (value > 1000) return out_of_range;
        if (flags & 0x200000) d->sides[0] = value;             // SETAUDIO_LEFT, _RIGHT
        else if (flags & 0x400000) d->sides[1] = value;
        else d->volume = value;
        return 0;
    }
    default: return bad_command;
    }
}

// Carries out a command and sends its notification.
Dword command_on(Context& x, const Handle& d, Dword message, Dword flags, Va block, bool wide) {
    const auto window = flags & f_notify && block ? field(x, block, 0) : 0;
    if (message == m_close) {
        close_device(x, d);
        if (flags & f_notify) post(x, window, successful, d->id);
        return 0;
    }
    if (const auto e = act(x, d, message, flags, block, wide)) return e;
    if (flags & f_notify && message != m_play) {
        settle(x, *d, superseded);
        if (message == m_cue) {
            d->owes = true;
            d->owed = window;
        } else {
            post(x, window, successful, d->id);
        }
    }
    if (flags & f_wait && message == m_play) wait_done(x, d);
    return 0;
}

Dword sound(Context& x, Dword flags, Va block, bool wide) {
    const auto name = block ? field(x, block, 8) : 0;
    if (!name) return no_string;
    if (!Dword(x.system("winmm.dll", wide ? "PlaySoundW" : "PlaySoundA", name, 0, flags & f_wait ? 0 : 1))) return hardware;
    if (flags & f_notify) post(x, field(x, block, 0), successful, 0);
    return 0;
}

Dword send_command(Context& x, Dword id, Dword message, Dword flags, Va block, bool wide) {
    auto& s = x.core.state<Devices>();
    switch (message) {
    case m_open: {
        if (!block) return null_block;
        OpenRequest r;
        r.flags = flags;
        if (flags & 0x2000) {
            const auto type = field(x, block, 12);
            if (flags & 0x1000) {
                for (const auto& [name, n] : device_types) if (n == Word(type)) r.type = std::u16string(name);
                if (!r.type) return bad_name;
            } else {
                if (!type) return missing_name;
                r.type = x.text(type, wide);
            }
        }
        if (flags & 0x200 && !(flags & 0x800)) {
            const auto element = field(x, block, 20);
            r.element = element ? x.text(element, wide) : std::u16string{};
        }
        if (flags & 0x400) r.alias = x.text(field(x, block, 28), wide);
        // MCI_WAVE_OPEN_BUFFER shares the bit of MCI_DGV_OPEN_WS.
        if (flags & 0x10000) r.style = number(x, block, 36);
        if (flags & 0x20000) r.parent = field(x, block, 40);
        Handle d;
        if (const auto e = open(x, r, d)) return e;
        x.memory.write(block + 8, d->id);
        if (flags & f_notify) post(x, field(x, block, 0), successful, d->id);
        return 0;
    }
    case m_sysinfo: {
        if (!block) return null_block;
        const auto e = sysinfo(x, id, flags, block, wide);
        if (!e && flags & f_notify) post(x, field(x, block, 0), successful, id);
        return e;
    }
    case m_sound: return sound(x, flags, block, wide);
    case m_break: return 0; // no key ends a wait
    }
    if (id == all_devices) {
        if (message != m_close && message != m_play && message != m_pause && message != m_stop && message != m_resume && message != m_seek && message != m_set)
            return cannot_use_all;
        std::vector<Handle> devices;
        for (const auto& [n, d] : s.open) devices.push_back(d);
        std::optional<Dword> result;
        for (const auto& d : devices) {
            if (d->closed) continue;
            const auto e = command_on(x, d, message, flags, block, wide);
            result = !result || *result == e ? e : Dword(multiple);
        }
        return result.value_or(0);
    }
    const auto it = s.open.find(id);
    if (it == s.open.end()) return bad_id;
    const auto d = it->second; // stays alive if the command closes it
    return command_on(x, d, message, flags, block, wide);
}

template<bool Wide> Va mciSendCommand(Context& x) {
    try { return send_command(x, x.u32(0), x.u32(1), x.u32(2), x.arg(3), Wide); }
    catch (const MemoryFault&) { return null_block; }
}

// ---- Command strings ---------------------------------------------------

enum class Takes { flag, number, handle, text, rect, constant, item };
using Names = std::span<const std::pair<std::u16string_view, Dword>>;
struct Keyword {
    std::u16string_view text;
    Takes takes;
    Dword flag;
    unsigned at{};
    Dword value{};
    Names names{};
    unsigned who{any};
};
constexpr std::pair<std::u16string_view, Dword> time_formats[]{
    {u"milliseconds", 0}, {u"ms", 0}, {u"hms", 1}, {u"msf", 2}, {u"frames", 3}, {u"smpte 24", 4}, {u"smpte 25", 5}, {u"smpte 30 drop", 7},
    {u"smpte 30", 6}, {u"bytes", 8}, {u"samples", 9}, {u"tmsf", 10}, {u"song pointer", fmt_song}};
constexpr std::pair<std::u16string_view, Dword> seq_names[]{{u"mapper", seq_mapper}, {u"none", seq_none}, {u"file", seq_file}, {u"midi", 0x4003}, {u"smpte", 0x4004}};
constexpr std::pair<std::u16string_view, Dword> format_tags[]{{u"pcm", 1}};
constexpr std::pair<std::u16string_view, Dword> channels_named[]{{u"all", 0}, {u"left", 1}, {u"right", 2}};
constexpr std::pair<std::u16string_view, Dword> styles[]{{u"overlapped", 0x00cf0000}, {u"popup", 0x80000000}, {u"child", 0x40000000}};
constexpr std::pair<std::u16string_view, Dword> states[]{
    {u"hide", 0}, {u"iconic", 6}, {u"minimized", 2}, {u"minimize", 6}, {u"maximized", 3}, {u"no activate", 4}, {u"normal", 1}, {u"no action", 8}, {u"show", 5}, {u"restore", 9}};

constexpr Keyword open_words[]{
    {u"type", Takes::text, 0x2000, 12}, {u"alias", Takes::text, 0x400, 28}, {u"shareable", Takes::flag, 0x100},
    {u"buffer", Takes::number, 0x10000, 36, 0, {}, wave}, {u"style", Takes::constant, 0x10000, 36, 0, styles, video}, {u"parent", Takes::handle, 0x20000, 40, 0, {}, video}};
constexpr Keyword play_words[]{
    {u"from", Takes::number, f_from, 8}, {u"to", Takes::number, f_to, 12}, {u"repeat", Takes::flag, 0x10000, 0, 0, {}, video},
    {u"fullscreen", Takes::flag, 0x02000000, 0, 0, {}, video}, {u"window", Takes::flag, 0x01000000, 0, 0, {}, video}};
constexpr Keyword seek_words[]{{u"to start", Takes::flag, 0x100}, {u"to end", Takes::flag, 0x200}, {u"to", Takes::number, f_to, 8}};
constexpr Keyword status_words[]{
    {u"length", Takes::item, 0x100, 16, 1}, {u"position", Takes::item, 0x100, 16, 2}, {u"number of tracks", Takes::item, 0x100, 16, 3},
    {u"mode", Takes::item, 0x100, 16, 4}, {u"media present", Takes::item, 0x100, 16, 5}, {u"time format", Takes::item, 0x100, 16, 6},
    {u"ready", Takes::item, 0x100, 16, 7}, {u"current track", Takes::item, 0x100, 16, 8}, {u"start", Takes::flag, 0x200},
    {u"track", Takes::number, f_track, 20}, {u"format tag", Takes::item, 0x100, 16, 0x4001, {}, wave}, {u"channels", Takes::item, 0x100, 16, 0x4002, {}, wave},
    {u"samplespersec", Takes::item, 0x100, 16, 0x4003, {}, wave}, {u"bytespersec", Takes::item, 0x100, 16, 0x4004, {}, wave},
    {u"alignment", Takes::item, 0x100, 16, 0x4005, {}, wave}, {u"bitspersample", Takes::item, 0x100, 16, 0x4006, {}, wave},
    {u"level", Takes::item, 0x100, 16, 0x4007, {}, wave}, {u"window handle", Takes::item, 0x100, 16, item_window, {}, video},
    {u"volume", Takes::item, 0x100, 16, item_volume, {}, video}, {u"nominal frame rate", Takes::item, 0x100, 16, item_rate, {}, video},
    {u"tempo", Takes::item, 0x100, 16, item_tempo, {}, midi}, {u"port", Takes::item, 0x100, 16, item_port, {}, midi},
    {u"slave", Takes::item, 0x100, 16, item_slave, {}, midi}, {u"master", Takes::item, 0x100, 16, item_master, {}, midi},
    {u"offset", Takes::item, 0x100, 16, item_offset, {}, midi}, {u"division type", Takes::item, 0x100, 16, item_division, {}, midi}};
constexpr Keyword caps_words[]{
    {u"can record", Takes::item, 0x100, 12, 1}, {u"has audio", Takes::item, 0x100, 12, 2}, {u"has video", Takes::item, 0x100, 12, 3},
    {u"device type", Takes::item, 0x100, 12, 4}, {u"uses files", Takes::item, 0x100, 12, 5}, {u"compound device", Takes::item, 0x100, 12, 6},
    {u"can eject", Takes::item, 0x100, 12, 7}, {u"can play", Takes::item, 0x100, 12, 8}, {u"can save", Takes::item, 0x100, 12, 9},
    {u"inputs", Takes::item, 0x100, 12, 0x4001, {}, wave}, {u"outputs", Takes::item, 0x100, 12, 0x4002, {}, wave},
    {u"can stretch", Takes::item, 0x100, 12, 0x4001, {}, video}, {u"can freeze", Takes::item, 0x100, 12, 0x4002, {}, video}};
constexpr Keyword info_words[]{{u"product", Takes::flag, 0x100}, {u"file", Takes::flag, 0x200}, {u"version", Takes::flag, 0x400, 0, 0, {}, video}};
constexpr Keyword set_words[]{
    {u"time format", Takes::constant, 0x400, 8, 0, time_formats}, {u"door open", Takes::flag, 0x100}, {u"door closed", Takes::flag, 0x200},
    {u"audio", Takes::constant, 0x800, 12, 0, channels_named}, {u"video", Takes::flag, 0x1000}, {u"on", Takes::flag, 0x2000}, {u"off", Takes::flag, 0x4000},
    {u"format tag", Takes::constant, 0x10000, 24, 0, format_tags, wave}, {u"channels", Takes::number, 0x20000, 28, 0, {}, wave},
    {u"samplespersec", Takes::number, 0x40000, 32, 0, {}, wave}, {u"bytespersec", Takes::number, 0x80000, 36, 0, {}, wave},
    {u"alignment", Takes::number, 0x100000, 40, 0, {}, wave}, {u"bitspersample", Takes::number, 0x200000, 44, 0, {}, wave},
    {u"any input", Takes::flag, 0x4000000, 0, 0, {}, wave}, {u"any output", Takes::flag, 0x8000000, 0, 0, {}, wave},
    {u"input", Takes::number, 0x400000, 16, 0, {}, wave}, {u"output", Takes::number, 0x800000, 20, 0, {}, wave},
    {u"speed", Takes::number, 0x20000, 20, 0, {}, video}, {u"seek exactly", Takes::flag, 0x10000, 0, 0, {}, video},
    {u"tempo", Takes::number, 0x10000, 16, 0, {}, midi}, {u"port", Takes::constant, 0x20000, 20, 0, seq_names, midi},
    {u"slave", Takes::constant, 0x40000, 24, 0, seq_names, midi}, {u"master", Takes::constant, 0x80000, 28, 0, seq_names, midi},
    {u"offset", Takes::number, 0x1000000, 32, 0, {}, midi}};
constexpr Keyword sysinfo_words[]{
    {u"quantity", Takes::flag, 0x100}, {u"open", Takes::flag, 0x200}, {u"name", Takes::number, 0x400, 20}, {u"installname", Takes::flag, 0x800}};
constexpr Keyword record_words[]{
    {u"from", Takes::number, f_from, 8}, {u"to", Takes::number, f_to, 12}, {u"insert", Takes::flag, 0x100}, {u"overwrite", Takes::flag, 0x200}};
constexpr Keyword cue_words[]{{u"input", Takes::flag, 0x400000}, {u"output", Takes::flag, 0x800000}};
constexpr Keyword delete_words[]{{u"from", Takes::number, f_from, 8}, {u"to", Takes::number, f_to, 12}};
constexpr Keyword window_words[]{
    {u"handle default", Takes::flag, 0x10000}, {u"handle", Takes::handle, 0x10000, 8}, {u"state", Takes::constant, 0x40000, 16, 0, states}, {u"text", Takes::text, 0x80000, 20}};
constexpr Keyword put_words[]{
    {u"source", Takes::flag, 0x20000}, {u"destination", Takes::flag, 0x40000}, {u"window", Takes::flag, 0x200000}, {u"client", Takes::flag, 0x400000},
    {u"at", Takes::rect, 0x10000, 8}};
constexpr Keyword where_words[]{{u"source", Takes::flag, 0x20000}, {u"destination", Takes::flag, 0x40000}, {u"window", Takes::flag, 0x200000}};
constexpr Keyword step_words[]{{u"by", Takes::number, 0x10000, 8}, {u"reverse", Takes::flag, 0x20000}};
constexpr Keyword audio_words[]{
    {u"volume to", Takes::number, 0x1800000, 12, 0x4002}, {u"left volume to", Takes::number, 0x1a00000, 12, 0x4002},
    {u"right volume to", Takes::number, 0x1c00000, 12, 0x4002}, {u"on", Takes::flag, 0x2000}, {u"off", Takes::flag, 0x4000}};
constexpr Keyword update_words[]{{u"hdc", Takes::handle, 0x20000, 24}, {u"at", Takes::rect, 0x10000, 8}, {u"paint", Takes::flag, 0x40000}};

struct Command {
    std::u16string_view name;
    Dword message;
    std::span<const Keyword> words;
    bool core{true}, opens{};
};
constexpr Command commands[]{
    {u"open", m_open, open_words}, {u"close", m_close, {}}, {u"play", m_play, play_words, true, true}, {u"seek", m_seek, seek_words, true, true},
    {u"stop", m_stop, {}, true}, {u"pause", m_pause, {}, true, true}, {u"info", m_info, info_words, true, true},
    {u"capability", m_caps, caps_words, true, true}, {u"set", m_set, set_words, true, true}, {u"status", m_status, status_words, true, true},
    {u"record", m_record, record_words, true, true}, {u"save", m_save, {}, true}, {u"load", m_load, {}, true}, {u"resume", m_resume, {}, true},
    {u"sysinfo", m_sysinfo, sysinfo_words}, {u"sound", m_sound, {}}, {u"break", m_break, {}},
    {u"cue", m_cue, cue_words, false}, {u"delete", m_delete, delete_words, false}, {u"window", m_window, window_words, false},
    {u"put", m_put, put_words, false}, {u"where", m_where, where_words, false}, {u"step", m_step, step_words, false},
    {u"setaudio", m_setaudio, audio_words, false}, {u"realize", m_realize, {}, false}, {u"update", m_update, update_words, false},
};

class Scanner {
    std::u16string text_;
    std::size_t at_{};
public:
    explicit Scanner(std::u16string t) : text_(std::move(t)) {}
    void space() { while (at_ < text_.size() && (text_[at_] == u' ' || text_[at_] == u'\t')) ++at_; }
    bool end() { space(); return at_ == text_.size(); }
    // Consumes words, whatever the space between them is.
    bool take(std::u16string_view words) {
        space();
        auto at = at_;
        for (std::size_t i = 0; i < words.size(); ++i) {
            if (words[i] == u' ') {
                const auto first = at;
                while (at < text_.size() && (text_[at] == u' ' || text_[at] == u'\t')) ++at;
                if (at == first) return false;
                continue;
            }
            if (at == text_.size() || lower({&text_[at], 1})[0] != words[i]) return false;
            ++at;
        }
        if (at < text_.size() && text_[at] != u' ' && text_[at] != u'\t') return false;
        at_ = at;
        return true;
    }
    // One word, or a quoted string. An empty optional is a missing quote.
    std::optional<std::u16string> word() {
        space();
        std::u16string out;
        if (at_ < text_.size() && text_[at_] == u'"') {
            const auto close = text_.find(u'"', ++at_);
            if (close == text_.npos) return {};
            out = text_.substr(at_, close - at_);
            at_ = close + 1;
            return out;
        }
        while (at_ < text_.size() && text_[at_] != u' ' && text_[at_] != u'\t') out += text_[at_++];
        return out;
    }
};

// Decimal, or up to four bytes with colons between them, the lowest first.
std::optional<Dword> integer(std::u16string_view s) {
    if (s.empty()) return {};
    const bool negative = s[0] == u'-' && s.size() > 1;
    if (negative) s.remove_prefix(1);
    Dword value = 0, part = 0;
    unsigned parts = 0;
    bool colons = false;
    std::uint64_t digits = 0;
    for (std::size_t i = 0; i <= s.size(); ++i) {
        if (i < s.size() && s[i] >= u'0' && s[i] <= u'9') {
            digits = digits * 10 + (s[i] - u'0');
            if (digits > 0xffffffff) return {};
            continue;
        }
        if (i < s.size() && s[i] != u':') return {};
        colons |= i < s.size();
        part = Dword(digits);
        digits = 0;
        if (!colons) return negative ? 0 - part : part;
        if (parts == 4 || part > 255) return {};
        value |= part << 8 * parts++;
    }
    return negative ? 0 - value : value;
}

struct Parsed {
    Dword flags{};
    std::vector<Byte> block = std::vector<Byte>(96);
    std::vector<std::pair<unsigned, std::u16string>> texts; // pointers to put into the block
    template<class T> void put(unsigned at, T value) { std::memcpy(block.data() + at, &value, sizeof(value)); }
    template<class T> T get(unsigned at) const { T v; std::memcpy(&v, block.data() + at, sizeof(v)); return v; }
};

Dword parse(Scanner& in, const Command& c, unsigned who, Parsed& out) {
    bool item = false, unnamed = false;
    while (!in.end()) {
        if (in.take(u"notify")) {
            if (out.flags & f_notify) return duplicate_flags;
            out.flags |= f_notify;
            continue;
        }
        if (in.take(u"wait")) {
            if (out.flags & f_wait) return duplicate_flags;
            out.flags |= f_wait;
            continue;
        }
        const Keyword* k = nullptr; // the longest that matches
        Scanner after = in;
        for (const auto& w : c.words) {
            auto copy = in;
            if (w.who & who && (!k || w.text.size() > k->text.size()) && copy.take(w.text)) {
                k = &w;
                after = copy;
            }
        }
        if (!k) {
            const auto word = in.word();
            if (!word) return no_quote;
            const bool by_number = c.message == m_status || c.message == m_caps;
            if (by_number) {
                const auto n = integer(*word);
                if (!n) return bad_constant;
                if (std::exchange(item, true)) return not_compatible;
                out.flags |= 0x100;
                out.put<Dword>(c.message == m_status ? 16 : 12, *n);
                continue;
            }
            if ((c.message != m_save && c.message != m_load) || std::exchange(unnamed, true)) return bad_keyword;
            out.flags |= 0x100;
            out.texts.emplace_back(8, *word);
            continue;
        }
        in = after;
        const bool again = k->takes != Takes::item && (out.flags & k->flag) == k->flag;
        if (again) return k->takes == Takes::flag ? duplicate_flags : not_compatible;
        out.flags |= k->flag;
        switch (k->takes) {
        case Takes::flag: break;
        case Takes::item:
            if (std::exchange(item, true)) return not_compatible;
            out.put(k->at, k->value);
            break;
        case Takes::number: case Takes::handle: {
            const auto word = in.word();
            const auto n = word ? integer(*word) : std::nullopt;
            if (!n) return bad_integer;
            if (k->takes == Takes::handle) out.put<Va>(k->at, *n);
            else out.put(k->at, *n);
            if (k->value) out.put(k->at - 4, k->value);
            break;
        }
        case Takes::rect:
            for (unsigned i = 0; i < 4; ++i) {
                const auto word = in.word();
                const auto n = word ? integer(*word) : std::nullopt;
                if (!n) return bad_integer;
                out.put(k->at + 4 * i, *n);
            }
            break;
        case Takes::constant: {
            const std::pair<std::u16string_view, Dword>* found = nullptr;
            for (const auto& name : k->names) {
                auto copy = in;
                if ((!found || name.first.size() > found->first.size()) && copy.take(name.first)) {
                    found = &name;
                    after = copy;
                }
            }
            if (found) {
                in = after;
                out.put(k->at, found->second);
                break;
            }
            const auto word = in.word();
            const auto n = word ? integer(*word) : std::nullopt;
            if (!n) return bad_constant;
            out.put(k->at, *n);
            break;
        }
        case Takes::text: {
            auto word = in.word();
            if (!word) return no_quote;
            if (word->empty()) return no_string;
            out.texts.emplace_back(k->at, std::move(*word));
            break;
        }
        }
    }
    return 0;
}

std::u16string digits(std::uint64_t n, int width = 0) {
    auto s = std::to_string(n);
    if (int(s.size()) < width) s.insert(0, width - s.size(), '0');
    return widen(s);
}
std::u16string time_text(Dword format, Dword t) {
    const auto part = [&](unsigned i) { return digits(t >> 8 * i & 0xff, 2); };
    if (format >= fmt_smpte && format <= fmt_smpte_last) return part(0) + u":" + part(1) + u":" + part(2) + u":" + part(3);
    if (format == fmt_hms || format == fmt_msf) return part(0) + u":" + part(1) + u":" + part(2);
    return digits(t);
}
std::u16string mode_text(Dword mode) {
    constexpr std::u16string_view names[]{u"not ready", u"stopped", u"playing", u"recording", u"seeking", u"paused", u"open"};
    return std::u16string(mode - 524 < std::size(names) ? names[mode - 524] : u"");
}
std::u16string format_name(Dword format) {
    constexpr std::u16string_view names[]{u"milliseconds", u"hms", u"msf", u"frames", u"smpte 24", u"smpte 25", u"smpte 30", u"smpte 30 drop", u"bytes", u"samples", u"tmsf"};
    if (format == fmt_song) return u"song pointer";
    return std::u16string(format < std::size(names) ? names[format] : u"");
}

Dword run_string(Context& x, std::u16string text, Va window, bool buffer, std::u16string& result) {
    Scanner in(std::move(text));
    if (in.end()) return no_command;
    const auto verb = lower(in.word().value_or(u""));
    const auto it = std::ranges::find(commands, verb, &Command::name);
    if (it == std::end(commands)) return bad_command;
    const auto& c = *it;
    if (in.end()) return c.message == m_break ? Dword(missing_parameter) : c.core ? Dword(missing_name) : Dword(bad_command);
    auto name = in.word();
    if (!name) return no_quote;
    const bool all = lower(*name) == u"all";

    Parsed p;
    p.put<Va>(0, window);
    if (c.message == m_break) return 0;
    if (c.message == m_open && all) return cannot_use_all;
    if (all && !c.core) return bad_command;
    if (all && (c.message == m_status || c.message == m_caps || c.message == m_info || c.message == m_record || c.message == m_save || c.message == m_load))
        return cannot_use_all;
    Handle d;
    bool opened = false;
    unsigned who = any;
    if (c.message != m_open && c.message != m_sysinfo && c.message != m_sound && !all) {
        d = by_alias(x, *name);
        if (d) {
            who = d->type->kind;
        } else {
            if (!c.core) return bad_command;
            if (!c.opens) return bad_name;
            // Opened for this command alone, or until it has been played.
            const auto* type = find_type(*name);
            if (!type)
                for (const auto& [extension, t] : extensions) if (extension == extension_of(*name)) type = find_type(t);
            if (!type) return extension_of(*name).empty() ? bad_name : no_extension;
            who = type->kind;
        }
    }
    if (const auto e = parse(in, c, who, p)) return e;
    if (d && d->auto_opened && p.flags & f_notify) return notify_auto_open;
    if (!d && who != any) {
        if (p.flags & f_notify) return notify_auto_open;
        OpenRequest r;
        r.auto_open = opened = true;
        if (find_type(*name)) r.type = *name;
        else r.element = *name;
        if (const auto e = open(x, r, d)) return e;
    }

    // The parameter block, with room for its strings and for one returned.
    constexpr Dword text_limit = 1024;
    std::size_t size = 96 + 2 * text_limit;
    for (const auto& [at, t] : p.texts) size += 2 * t.size() + 2;
    Dword id = d ? d->id : all ? all_devices : 0;
    if (c.message == m_open) {
        const bool fresh = lower(*name) == u"new", typed = p.flags & 0x2000;
        if (fresh && !(p.flags & 0x400)) return new_requires_alias;
        if (fresh && !typed) return missing_parameter;
        if (!fresh && !typed && find_type(*name)) {
            p.flags |= 0x2000;
            p.texts.emplace_back(12, *name);
        } else {
            p.flags |= 0x200;
            p.texts.emplace_back(20, fresh ? std::u16string{} : *name);
        }
        size += 2 * name->size() + 2;
    } else if (c.message == m_sound) {
        p.texts.emplace_back(8, *name);
        size += 2 * name->size() + 2;
    } else if (c.message == m_sysinfo) {
        if (!buffer) return overflow;
        if (p.flags & 0x800) {
            if (all) return cannot_use_all;
            if (const auto open = by_alias(x, *name)) result = open->type->driver;
            else if (const auto* type = find_type(*name)) result = type->driver;
            else return bad_name;
            return 0;
        }
        if (!all) {
            const auto wanted = lower(*name);
            const auto t = std::ranges::find(device_types, wanted, [](const auto& e) { return e.first; });
            if (t == std::end(device_types)) return type_required;
            p.put(24, t->second);
        }
    }
    Scratch block(x, size);
    const Va returned = block + 96;
    Va next = returned + 2 * text_limit;
    for (const auto& [at, t] : p.texts) {
        x.memory.write(next, t.c_str(), 2 * t.size() + 2);
        p.put<Va>(at, next);
        next += 2 * t.size() + 2;
    }
    if (c.message == m_info || c.message == m_sysinfo) {
        p.put<Va>(8, returned);
        p.put<Dword>(16, text_limit);
    }
    x.memory.write(block, p.block.data(), p.block.size());
    const auto error = send_command(x, id, c.message, p.flags, block, true);
    if (!error) {
        switch (c.message) {
        case m_open: result = digits(number(x, block, 8)); break;
        case m_info: result = x.text(returned, true); break;
        case m_sysinfo: result = p.flags & 0x100 ? digits(x.memory.read<Dword>(returned)) : x.text(returned, true); break;
        case m_status: {
            const auto item = p.get<Dword>(16);
            const auto value = field(x, block, 8);
            switch (item) {
            case 1: case 2: result = time_text(d->time_format, Dword(value)); break;
            case 4: result = mode_text(Dword(value)); break;
            case 5: case 7: result = value ? u"true" : u"false"; break;
            case 6: result = format_name(Dword(value)); break;
            default:
                if (d->type->kind == midi && item == item_division) {
                    constexpr std::u16string_view names[]{u"PPQN", u"SMPTE 24 frame", u"SMPTE 25 frame", u"SMPTE 30 drop frame", u"SMPTE 30 frame"};
                    result = names[value - 1216];
                } else if (d->type->kind == midi && item != item_tempo) {
                    for (const auto& [name, n] : seq_names) if (n == value) result = name;
                    if (item == item_offset) result = digits(value);
                } else {
                    result = digits(value);
                }
            }
            break;
        }
        case m_caps: {
            const auto item = p.get<Dword>(12), value = number(x, block, 8);
            if (item == 4) result = d->type->group;
            else if (item < 0x4000 || d->type->kind != wave) result = value ? u"true" : u"false";
            else result = digits(value);
            break;
        }
        case m_where: {
            const auto r = x.memory.read<std::array<Long, 4>>(block + 8);
            for (const auto v : r) result += (result.empty() ? u"" : u" ") + widen(std::to_string(v));
            break;
        }
        }
    }
    if (d && (opened || d->auto_opened) && d->mode == mode_stop) close_device(x, d);
    return error;
}

template<bool Wide> Va mciSendString(Context& x) {
    const auto out = x.arg(1);
    const auto size = out ? x.u32(2) : 0;
    std::u16string result;
    Dword error = x.arg(0) ? run_string(x, x.text(x.arg(0), Wide), x.arg(3), size, result) : Dword(no_command);
    if (error) result.clear();
    if (size) {
        const auto length = Wide ? result.size() : Text::encode_bytes(ansi_page, result).size();
        if (length >= size) error = overflow;
        put_text(x.memory, out, size, result, Wide);
    }
    return error;
}
Va mciExecute(Context& x) {
    std::u16string result;
    return x.arg(0) && !run_string(x, x.text(x.arg(0), false), 0, true, result);
}

constexpr std::pair<Dword, std::u16string_view> messages[]{
    {0, u"The specified command was carried out."},
    {bad_id, u"The device ID is not in use by an open MCI device."},
    {bad_keyword, u"The driver does not know a parameter of the command."},
    {bad_command, u"The driver does not know this command."},
    {hardware, u"The media device reported a problem."},
    {bad_name, u"No open device or known device type has this name."},
    {out_of_memory, u"There is not enough memory for this task."},
    {device_open, u"The device name is already used as an alias by this application."},
    {cannot_load, u"The device driver could not be loaded."},
    {no_command, u"No command was specified."},
    {overflow, u"The output does not fit in the return buffer."},
    {no_string, u"The command needs a character-string parameter."},
    {bad_integer, u"An integer in the command is missing or not valid."},
    {missing_parameter, u"The command needs a parameter that was not given."},
    {unsupported, u"The MCI device in use does not support this command."},
    {file_not_found, u"The specified file cannot be found."},
    {276, u"The device driver is not ready."},
    {internal, u"The driver has an internal problem."},
    {cannot_use_all, u"\"all\" is not accepted as the device name for this command."},
    {multiple, u"Several devices reported different errors."},
    {no_extension, u"No device type is known for this file name extension."},
    {out_of_range, u"A parameter is out of the range of the command."},
    {not_compatible, u"Parameters of the command cannot be used together."},
    {not_saved, u"The file was not saved."},
    {type_required, u"The command needs a device type."},
    {duplicate_alias, u"The alias is already used by this application."},
    {bad_constant, u"The value given for a parameter is not known."},
    {291, u"The device is in use; it must be opened as shareable."},
    {missing_name, u"The command needs a device, file, driver or alias name."},
    {bad_time_format, u"The time format is not valid for this device."},
    {no_quote, u"A closing quotation mark is missing."},
    {duplicate_flags, u"A parameter was given twice."},
    {invalid_file, u"The file cannot be played on this MCI device."},
    {null_block, u"A null parameter block was passed to MCI."},
    {new_requires_alias, u"A new file needs an alias."},
    {notify_auto_open, u"\"notify\" cannot be used with a device that is opened automatically."},
    {not_applicable, u"The device cannot carry out this command in its present state."},
    {filename_required, u"A file name is required."},
    {325, u"No device was chosen for recording."},
    {326, u"No waveform output device can play files of this format."},
    {inputs_unsuitable, u"No waveform input device can record files of this format."},
    {no_midi, u"There are no MIDI devices on this system."},
    {no_window, u"There is no display window."},
};
template<bool Wide> Va mciGetErrorString(Context& x) {
    if (!x.arg(1) || !x.u32(2)) return 0;
    const auto error = x.u32(0);
    const auto it = std::ranges::find(messages, error, [](const auto& m) { return m.first; });
    if (it != std::end(messages)) {
        put_text(x.memory, x.arg(1), x.u32(2), it->second, Wide);
        return 1;
    }
    if (error && !Dword(x.system("winmm.dll", Wide ? "waveOutGetErrorTextW" : "waveOutGetErrorTextA", error, x.arg(1), x.u32(2)))) return 1;
    put_text(x.memory, x.arg(1), x.u32(2), u"", Wide);
    return 0;
}

template<bool Wide> Va mciGetDeviceID(Context& x) {
    if (!x.arg(0)) return 0;
    const auto name = x.text(x.arg(0), Wide);
    if (lower(name) == u"all") return all_devices;
    const auto d = by_alias(x, name);
    return d ? d->id : 0;
}

Handle by_id(Context& x) {
    const auto& open = x.core.state<Devices>().open;
    const auto it = open.find(x.u32(0));
    return it == open.end() ? nullptr : it->second;
}
Va mciSetYieldProc(Context& x) {
    const auto d = by_id(x);
    if (!d) return 0;
    d->yield = x.arg(1);
    d->yield_data = x.u32(2);
    return 1;
}
Va mciGetYieldProc(Context& x) {
    const auto d = by_id(x);
    if (!d) return 0;
    if (x.arg(1)) x.put(1, Dword(d->yield_data));
    return d->yield;
}
Va mciGetCreatorTask(Context& x) {
    const auto d = by_id(x);
    return d ? d->thread : 0;
}
Va mciGetDriverData(Context& x) {
    const auto d = by_id(x);
    return d ? d->driver_data : 0;
}
Va mciSetDriverData(Context& x) {
    const auto d = by_id(x);
    if (d) d->driver_data = x.arg(1);
    return d != nullptr;
}
Va mciDriverNotify(Context& x) {
    post(x, x.arg(0), x.u32(2), x.u32(1));
    return x.arg(0) != 0;
}
Va mciDriverYield(Context& x) {
    const auto d = by_id(x);
    return d && d->yield ? x.guest(d->yield, {d->id, d->yield_data}) : 0;
}

} // namespace

#define MCI(name) {"winmm.dll", #name, name}
#define MCI_TEXT(name) {"winmm.dll", #name "A", name<false>}, {"winmm.dll", #name "W", name<true>}
std::span<const Export> mci_exports() {
    static constexpr Export exports[] = {
        MCI_TEXT(mciSendCommand), MCI_TEXT(mciSendString), MCI(mciExecute), MCI_TEXT(mciGetErrorString), MCI_TEXT(mciGetDeviceID),
        MCI(mciSetYieldProc), MCI(mciGetYieldProc), MCI(mciGetCreatorTask), MCI(mciGetDriverData), MCI(mciSetDriverData),
        MCI(mciDriverNotify), MCI(mciDriverYield),
        {"media", "MciWindow", window_procedure},
    };
    return exports;
}

} // namespace transmute::win64::media
