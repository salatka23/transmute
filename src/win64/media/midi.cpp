#include "win64/media/midi_synth.hpp"

#include <algorithm>
#include <cmath>
#include <deque>

// midiOut, midiStream and midiIn of winmm. There is one output device, the
// software synthesizer every Windows has, and no input.
namespace transmute::win64::media {
namespace {

constexpr Dword midi_unprepared = 64, midi_playing = 65;
constexpr Dword header_done = 1, header_prepared = 2, in_queue = 4, is_stream = 8;
constexpr Dword mom_open = 0x3c7, mom_close = 0x3c8, mom_done = 0x3c9, mom_position = 0x3ca;
constexpr Dword mapper = UINT32_MAX;
constexpr std::size_t port_limit = 64, stream_buffer_limit = 65536, long_limit = 16 << 20;

#pragma pack(push, 1)
struct Header { // MIDIHDR
    Va data;
    Dword bytes, recorded;
    Va user;
    Dword flags;
    Va next, reserved;
    Dword offset;
    Va unused[8];
};
#pragma pack(pop)
static_assert(sizeof(Header) == 112 && offsetof(Header, offset) == 44);
constexpr Va flags_at = offsetof(Header, flags), offset_at = offsetof(Header, offset);
constexpr Dword old_size = offsetof(Header, offset);

template<class Char> struct Caps { // MIDIOUTCAPS
    Word maker, product;
    Dword version;
    Char name[32];
    Word technology, voices, notes, channels;
    Dword support;
};
static_assert(sizeof(Caps<char>) == 52 && sizeof(Caps<char16_t>) == 84);

struct Buffer {
    Va header;
    std::vector<Byte> events;
    std::size_t at{};
    bool fresh{true};  // nothing of it was played yet
    bool cancelled{};
};

struct Port {
    Va handle{};
    Dword device{}, kind{};
    Va target{}, instance{};
    Dword volume{0xffffffff};
    MidiVoice voice;
    MidiParser parser;
    double sounded{now_seconds()}; // up to this moment the output has its sound
    bool closed{};
    // Streams only. Ticks are counted from the last change of tempo.
    bool stream{}, paused{true}, delivering{};
    Dword tempo{500000}, division{24};
    PlayClock clock;
    double base_tick{}, base_time{}, last_tick{};
    std::deque<Buffer> queue;
    Va wake{};

    double step() const { // seconds per tick
        if (!(division & 0x8000)) return tempo / 1e6 / std::max<Dword>(division, 1);
        const auto rate = 256 - (division >> 8 & 0xff);
        return 1 / ((rate == 29 ? 30 / 1.001 : rate) * std::max<Dword>(division & 0xff, 1));
    }
    double ticks(double at) const { return base_tick + (at - base_time) / step(); }
    double time(double tick) const { return base_time + (tick - base_tick) * step(); }
    void rebase(double at) {
        base_tick = ticks(at);
        base_time = at;
    }
};
using Handle = std::shared_ptr<Port>;

struct Ports : State {
    std::map<Va, Handle> open;
    Va next{0x4d0000};
    Dword volume{0xffffffff};
};

template<Va (*F)(Context&)> Va checked(Context& x) {
    try { return F(x); }
    catch (const MemoryFault&) { return mm_bad_param; }
    catch (const std::bad_alloc&) { return mm_no_memory; }
}

Handle find(Context& x) {
    auto& s = x.core.state<Ports>().open;
    const auto it = s.find(x.arg(0));
    return it == s.end() ? nullptr : it->second;
}

template<bool Wide> Va error_text(Context& x) {
    constexpr Name texts[]{
        "MIDI buffer not prepared", "MIDI buffer still playing", "No MIDI mapping", "MIDI hardware is busy",
        "MIDI port no longer connected", "Invalid MIDI setup", "Operation not possible in this open mode", "No further callback data"};
    const auto error = x.u32(0);
    if (error - midi_unprepared >= std::size(texts)) return x.system("winmm.dll", Wide ? "waveOutGetErrorTextW" : "waveOutGetErrorTextA", error, x.arg(1), x.u32(2));
    if (!x.u32(2)) return 0;
    if (!x.arg(1)) return mm_bad_param;
    put_text(x.memory, x.arg(1), x.u32(2), widen(texts[error - midi_unprepared]), Wide);
    return 0;
}

// ---- Sound -------------------------------------------------------------

void sound(Context& x, Port& p, double seconds) {
    const auto side = [&](unsigned shift) { return (p.volume >> shift & 0xffff) / 65535.0; };
    p.voice.advance(x.core.state<AudioOutput>(), std::size_t(std::llround(seconds * Synth::rate)), side(0), side(16));
}
// Gives the output everything that was heard until a moment. A long time
// without messages is cut short: held notes have died away by then.
void catch_up(Context& x, Port& p, double moment) {
    if (x.core.instant_audio || moment <= p.sounded) return;
    sound(x, p, std::min(moment - p.sounded, 20.0));
    p.sounded = moment;
}
void send(Port& p, std::span<const Byte> bytes) {
    p.parser.feed(bytes, [&](std::span<const Byte> m) { p.voice.send(m); });
}

// ---- Devices -----------------------------------------------------------

Va midiOutGetNumDevs(Context&) { return Synth::available(); }

template<class Char> Va device_caps(Context& x) {
    auto id = x.u32(0);
    if (const auto p = find(x)) id = p->device;
    if (!Synth::available() || (id && id != mapper)) return mm_bad_device;
    if (!x.u32(2)) return 0;
    if (!x.arg(1)) return mm_bad_param;
    const bool maps = id == mapper;
    // Volume for each side; streams are played by the system.
    Caps<Char> caps{0, Word(maps ? 0 : 1), 0x0100, {}, Word(maps ? 5 : 7), Word(maps ? 0 : 32), Word(maps ? 0 : 32), 0xffff, 3};
    std::ranges::copy(maps ? Name("Transmute MIDI Mapper") : Name("Transmute GS Wavetable Synth"), caps.name);
    x.memory.write(x.arg(1), &caps, std::min<std::size_t>(x.u32(2), sizeof(caps)));
    return 0;
}

// Opens a port for the arguments (callback, instance, flags) from `first` on.
Va open_port(Context& x, Dword id, unsigned first, bool stream) {
    const auto flags = x.u32(first + 2), kind = flags & callback_mask;
    if (!x.arg(0)) return mm_bad_param;
    if (!Synth::available() || (id && id != mapper)) return mm_bad_device;
    if (flags & ~(callback_mask | 0x20u)) return mm_bad_flag;
    if (kind && kind != callback_window && kind != callback_thread && kind != callback_function && kind != callback_event) return mm_bad_flag;
    const auto target = kind ? x.arg(first) : 0;
    if (target && kind == callback_window && !Dword(x.user("IsWindow", target))) return mm_bad_param;
    if (target && kind == callback_function && (x.memory.rights(target) & (Execute | Guard)) != Execute) return mm_bad_param;
    auto& all = x.core.state<Ports>();
    if (all.open.size() >= port_limit) return mm_no_memory;
    x.memory.check_write(x.arg(0), 8);
    auto p = std::make_shared<Port>();
    p->device = id;
    p->kind = kind;
    p->target = target;
    p->instance = x.arg(first + 1);
    p->volume = all.volume;
    p->stream = stream;
    p->handle = all.next += 0x10; // a closed handle is never used again
    all.open[p->handle] = p;
    x.memory.write(x.arg(0), p->handle);
    notify(x, kind, target, p->handle, mom_open, p->instance, 0, 0);
    return 0;
}
Va midiOutOpen(Context& x) { return open_port(x, x.u32(1), 2, false); }
Va midiStreamOpen(Context& x) {
    if (!x.arg(1) || x.u32(2) != 1) return mm_bad_param;
    return open_port(x, x.memory.read<Dword>(x.arg(1)), 3, true);
}

Va midiOutClose(Context& x) {
    const auto p = find(x);
    if (!p) return mm_bad_handle;
    if (!p->queue.empty()) return midi_playing;
    catch_up(x, *p, now_seconds());
    p->closed = true;
    x.core.state<Ports>().open.erase(p->handle);
    if (p->wake) x.set_event(p->wake);
    notify(x, p->kind, p->target, p->handle, mom_close, p->instance, 0, 0);
    return 0;
}
Va midiStreamClose(Context& x) {
    const auto p = find(x);
    return p && p->stream ? midiOutClose(x) : Va(mm_bad_handle);
}

Va midiOutGetID(Context& x) {
    const auto p = find(x);
    if (!p) return mm_bad_handle;
    return x.put<Dword>(1, p->device) ? 0 : mm_bad_param;
}

} // namespace

Dword midi_volume(Context& x) { return x.core.state<Ports>().volume; }

namespace {

Dword* volume_of(Context& x) {
    if (const auto p = find(x)) return &p->volume;
    const auto id = x.u32(0);
    return !id || id == mapper ? &x.core.state<Ports>().volume : nullptr;
}
Va midiOutGetVolume(Context& x) {
    const auto* v = volume_of(x);
    if (!v) return mm_bad_handle;
    return x.put(1, *v) ? 0 : mm_bad_param;
}
Va midiOutSetVolume(Context& x) {
    auto* v = volume_of(x);
    if (!v) return mm_bad_handle;
    if (const auto p = find(x)) catch_up(x, *p, now_seconds());
    *v = x.u32(1);
    return 0;
}

Va midiOutMessage(Context& x) {
    if (!find(x) && x.u32(0) && x.u32(0) != mapper) return mm_bad_handle;
    if (x.u32(1) != 0x2015) return mm_not_supported; // DRVM_MAPPER_PREFERRED_GET
    if (!x.arg(2) || !x.arg(3)) return mm_bad_param;
    x.put<Dword>(2, 0);
    x.put<Dword>(3, 0);
    return 0;
}

// ---- Messages ----------------------------------------------------------

Va midiOutShortMsg(Context& x) {
    const auto p = find(x);
    if (!p) return mm_bad_handle;
    const auto word = x.u32(1);
    const std::array<Byte, 3> bytes{Byte(word), Byte(word >> 8), Byte(word >> 16)};
    // Without a status byte the last one still counts.
    const auto size = bytes[0] & 0x80 ? std::max(1u, MidiParser::length(bytes[0])) : 2;
    catch_up(x, *p, now_seconds());
    send(*p, std::span(bytes).first(size));
    return 0;
}

Va midiOutPrepareHeader(Context& x) {
    const auto p = find(x);
    if (!p) return mm_bad_handle;
    const auto at = x.arg(1);
    if (!at || x.u32(2) < old_size) return mm_bad_param;
    const auto flags = x.memory.read<Dword>(at + flags_at);
    if (flags & header_prepared) return 0;
    if (!x.memory.read<Va>(at)) return mm_bad_param;
    if (p->stream && x.memory.read<Dword>(at + offsetof(Header, bytes)) > stream_buffer_limit) return mm_bad_param;
    x.memory.write(at + flags_at, (flags & ~(header_done | in_queue)) | header_prepared);
    return 0;
}
Va midiOutUnprepareHeader(Context& x) {
    if (!find(x)) return mm_bad_handle;
    const auto at = x.arg(1);
    if (!at || x.u32(2) < old_size) return mm_bad_param;
    const auto flags = x.memory.read<Dword>(at + flags_at);
    if (!(flags & header_prepared)) return 0;
    if (flags & in_queue) return midi_playing;
    x.memory.write(at + flags_at, flags & ~header_prepared);
    return 0;
}

Va midiOutLongMsg(Context& x) {
    const auto p = find(x);
    if (!p) return mm_bad_handle;
    const auto at = x.arg(1);
    if (!at || x.u32(2) < old_size) return mm_bad_param;
    const auto flags = x.memory.read<Dword>(at + flags_at);
    if (!(flags & header_prepared)) return midi_unprepared;
    if (flags & in_queue) return midi_playing;
    const auto size = x.memory.read<Dword>(at + offsetof(Header, bytes));
    if (size > long_limit) return mm_no_memory;
    const auto data = read_array<Byte>(x.memory, x.memory.read<Va>(at), size);
    catch_up(x, *p, now_seconds());
    send(*p, data);
    x.memory.write(at + flags_at, flags | header_done);
    notify(x, p->kind, p->target, p->handle, mom_done, p->instance, at, 0);
    return 0;
}

// ---- Streams -----------------------------------------------------------

Dword word(std::span<const Byte> b, std::size_t at) {
    Dword v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

void complete(Context& x, const Handle& p, Va header) {
    const auto flags = x.memory.read<Dword>(header + flags_at);
    x.memory.write(header + flags_at, (flags & ~in_queue) | header_done);
    notify(x, p->kind, p->target, p->handle, mom_done, p->instance, header, 0);
}

// The tick of the next event, and whether there is one in the first buffer.
std::optional<double> due(const Port& p) {
    const auto& b = p.queue.front();
    if (b.cancelled || b.at + 12 > b.events.size()) return {};
    const auto tick = p.last_tick + word(b.events, b.at);
    // A buffer that came too late starts now, not in the past.
    return b.fresh ? std::max(tick, p.ticks(p.clock.seconds())) : tick;
}

// Plays the event that is due, or gives the first buffer back.
void step(Context& x, const Handle& p) {
    auto& b = p->queue.front();
    const auto tick = due(*p);
    if (!tick) {
        const auto header = b.header;
        p->queue.pop_front();
        return complete(x, p, header);
    }
    const auto at = p->time(*tick);
    if (x.core.instant_audio) {
        sound(x, *p, std::max(0.0, at - p->clock.seconds()));
        p->clock.set(std::max(at, p->clock.seconds()));
    } else {
        catch_up(x, *p, now_seconds() - std::max(0.0, p->clock.seconds() - at));
    }
    p->last_tick = *tick;
    b.fresh = false;
    const auto offset = b.at;
    const auto event = word(b.events, offset + 8);
    const auto kind = event >> 24 & 0xbf;
    b.at += 12;
    if (event & 0x80000000) { // MEVT_F_LONG
        const auto size = std::min<std::size_t>(event & 0xffffff, b.events.size() - b.at);
        if (kind == 0x80) send(*p, std::span(b.events).subspan(b.at, size));
        b.at += std::min((size + 3) & ~std::size_t{3}, b.events.size() - b.at);
    } else if (kind == 0) { // MEVT_SHORTMSG
        const std::array<Byte, 3> bytes{Byte(event), Byte(event >> 8), Byte(event >> 16)};
        send(*p, std::span(bytes).first(bytes[0] & 0x80 ? std::max(1u, MidiParser::length(bytes[0])) : 2));
    } else if (kind == 1 && event & 0xffffff) { // MEVT_TEMPO
        p->rebase(at);
        p->tempo = event & 0xffffff;
    }
    if (event & 0x40000000) { // MEVT_F_CALLBACK
        const auto header = b.header;
        x.memory.write(header + offset_at, Dword(offset));
        notify(x, p->kind, p->target, p->handle, mom_position, p->instance, header, 0);
    }
}

// Without real time everything is played by the thread that queues it. A
// callback may queue more.
void drain(Context& x, const Handle& p) {
    if (std::exchange(p->delivering, true)) return;
    while (!p->closed && !p->queue.empty() && (!p->paused || p->queue.front().cancelled)) step(x, p);
    p->delivering = false;
}

void play(Context& x, const Handle& p) {
    x.kernel("SetThreadPriority", std::int64_t(-2), 15);
    while (!p->closed && !x.call.stopping()) {
        if (p->paused || p->queue.empty()) {
            x.wait(p->wake, infinite);
            continue;
        }
        if (const auto tick = due(*p)) {
            const auto left = p->time(*tick) - p->clock.seconds();
            if (left > 0) {
                x.wait(p->wake, Dword(std::min(std::ceil(left * 1000), 1e6)));
                continue;
            }
        }
        step(x, p);
    }
    x.close(std::exchange(p->wake, 0));
}

void changed(Context& x, const Handle& p) {
    if (x.core.instant_audio) return drain(x, p);
    if (p->wake) x.set_event(p->wake);
}

// Returns all buffers. The caller's thread reports them.
void give_back(Context& x, const Handle& p) {
    for (auto& b : p->queue) b.cancelled = true;
    while (!p->queue.empty() && p->queue.front().cancelled && !p->closed) {
        const auto header = p->queue.front().header;
        p->queue.pop_front();
        complete(x, p, header);
    }
}

Handle find_stream(Context& x) {
    auto p = find(x);
    return p && p->stream ? p : nullptr;
}

Va midiStreamOut(Context& x) {
    const auto p = find_stream(x);
    if (!p) return mm_bad_handle;
    const auto at = x.arg(1);
    if (!at || x.u32(2) < old_size) return mm_bad_param;
    const auto flags = x.memory.read<Dword>(at + flags_at);
    if (!(flags & header_prepared)) return midi_unprepared;
    if (flags & in_queue) return midi_playing;
    const auto size = x.memory.read<Dword>(at + offsetof(Header, bytes)), used = x.memory.read<Dword>(at + offsetof(Header, recorded));
    if (used > size || used % 4 || used > stream_buffer_limit) return mm_bad_param;
    Buffer b{at, read_array<Byte>(x.memory, x.memory.read<Va>(at), used)};
    x.memory.write(at + flags_at, (flags & ~header_done) | in_queue | is_stream);
    b.fresh = p->queue.empty(); // what follows another buffer keeps its time
    p->queue.push_back(std::move(b));
    if (!x.core.instant_audio && !p->wake) {
        p->wake = x.make_event(false);
        x.close(x.spawn([p](Context& c) { play(c, p); }));
    }
    changed(x, p);
    return 0;
}

Va midiStreamRestart(Context& x) {
    const auto p = find_stream(x);
    if (!p) return mm_bad_handle;
    p->paused = false;
    if (!x.core.instant_audio) p->clock.run();
    changed(x, p);
    return 0;
}
Va midiStreamPause(Context& x) {
    const auto p = find_stream(x);
    if (!p) return mm_bad_handle;
    p->clock.pause();
    p->paused = true;
    return 0;
}

Va midiOutReset(Context& x) {
    const auto p = find(x);
    if (!p) return mm_bad_handle;
    catch_up(x, *p, now_seconds());
    p->parser.reset();
    p->voice.reset();
    give_back(x, p);
    return 0;
}
Va midiStreamStop(Context& x) {
    const auto p = find_stream(x);
    if (!p) return mm_bad_handle;
    p->paused = true;
    p->clock.pause();
    p->clock.set(0);
    p->base_tick = p->base_time = p->last_tick = 0;
    return midiOutReset(x);
}

Va midiStreamProperty(Context& x) {
    const auto p = find_stream(x);
    if (!p) return mm_bad_handle;
    constexpr Dword setting = 0x80000000, getting = 0x40000000, division = 1, tempo = 2;
    const auto flags = x.u32(2), item = flags & ~(setting | getting);
    if (!x.arg(1) || (item != division && item != tempo) || !(flags & setting) == !(flags & getting)) return mm_bad_param;
    if (x.memory.read<Dword>(x.arg(1)) < 8) return mm_bad_param;
    if (flags & getting) {
        x.memory.write(x.arg(1) + 4, item == tempo ? p->tempo : p->division);
        return 0;
    }
    const auto value = x.memory.read<Dword>(x.arg(1) + 4);
    if (item == division && (!p->paused || !(value & 0x7fff))) return mm_bad_param;
    if (item == tempo && !value) return mm_bad_param;
    p->rebase(p->clock.seconds());
    (item == tempo ? p->tempo : p->division) = value;
    changed(x, p);
    return 0;
}

Va midiStreamPosition(Context& x) {
    const auto p = find_stream(x);
    if (!p) return mm_bad_handle;
    if (!x.arg(1) || x.u32(2) < 12) return mm_bad_param;
    auto time = x.memory.read<std::array<Dword, 3>>(x.arg(1)); // MMTIME
    constexpr Dword ms = 1, smpte = 8, song = 16, tick = 32;
    const auto seconds = p->clock.seconds();
    const auto ticks = std::floor(p->ticks(seconds) + 1e-6);
    const bool frames = p->division & 0x8000;
    if (time[0] == tick) {
        time[1] = Dword(ticks);
    } else if (time[0] == song && !frames) { // sixteenth notes
        const auto quarter = p->division & 0x7fff;
        time[1] = Dword((ticks + quarter / 8) / std::max(quarter / 4.0, 1.0));
    } else if (time[0] == smpte && frames) {
        const auto rate = 256 - (p->division >> 8 & 0xff);
        const auto whole = std::uint64_t(seconds);
        const auto shown = Dword((seconds - double(whole)) * rate);
        time[1] = Dword(whole / 3600 % 24 | whole / 60 % 60 << 8 | whole % 60 << 16) | shown << 24;
        time[2] = rate;
    } else {
        time[0] = ms;
        time[1] = Dword(seconds * 1000);
    }
    x.memory.write(x.arg(1), time);
    return 0;
}

// ---- What is not there -------------------------------------------------

Va none(Context&) { return 0; }
Va no_device(Context&) { return mm_bad_device; }
Va no_handle(Context&) { return mm_bad_handle; }
Va no_cache(Context& x) { return find(x) ? mm_not_supported : mm_bad_handle; }
Va no_open(Context& x) {
    x.put<Va>(0, 0);
    return mm_bad_device;
}

} // namespace

#define MIDI(name) {"winmm.dll", #name, checked<name>}
#define ANSWER(name, answer) {"winmm.dll", #name, checked<answer>}
std::span<const Export> midi_exports() {
    static constexpr Export exports[] = {
        MIDI(midiOutGetNumDevs), ANSWER(midiOutGetDevCapsA, device_caps<char>), ANSWER(midiOutGetDevCapsW, device_caps<char16_t>),
        ANSWER(midiOutGetErrorTextA, error_text<false>), ANSWER(midiOutGetErrorTextW, error_text<true>),
        MIDI(midiOutOpen), MIDI(midiOutClose), MIDI(midiOutPrepareHeader), MIDI(midiOutUnprepareHeader), MIDI(midiOutShortMsg),
        MIDI(midiOutLongMsg), MIDI(midiOutReset), MIDI(midiOutGetVolume), MIDI(midiOutSetVolume), MIDI(midiOutGetID), MIDI(midiOutMessage),
        ANSWER(midiOutCachePatches, no_cache), ANSWER(midiOutCacheDrumPatches, no_cache),
        MIDI(midiStreamOpen), MIDI(midiStreamClose), MIDI(midiStreamProperty), MIDI(midiStreamPosition), MIDI(midiStreamOut),
        MIDI(midiStreamPause), MIDI(midiStreamRestart), MIDI(midiStreamStop),
        ANSWER(midiInGetNumDevs, none), ANSWER(midiInGetDevCapsA, no_device), ANSWER(midiInGetDevCapsW, no_device),
        ANSWER(midiInGetErrorTextA, error_text<false>), ANSWER(midiInGetErrorTextW, error_text<true>), ANSWER(midiInOpen, no_open),
        ANSWER(midiInClose, no_handle), ANSWER(midiInPrepareHeader, no_handle), ANSWER(midiInUnprepareHeader, no_handle),
        ANSWER(midiInAddBuffer, no_handle), ANSWER(midiInStart, no_handle), ANSWER(midiInStop, no_handle), ANSWER(midiInReset, no_handle),
        ANSWER(midiInGetID, no_handle), ANSWER(midiInMessage, no_device),
        ANSWER(midiConnect, no_handle), ANSWER(midiDisconnect, no_handle),
    };
    return exports;
}

} // namespace transmute::win64::media
