#include "win64/media/wave.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>

// waveOut and waveIn of winmm. There is one output device and no input.
namespace transmute::win64::media {

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void AudioOutput::play(std::span<const Frame> pcm) {
    auto hash = frames ? checksum : std::uint64_t{14695981039346656037ull};
    for (auto byte : std::as_bytes(pcm)) hash = (hash ^ std::to_integer<Byte>(byte)) * 1099511628211ull;
    if (!pcm.empty()) checksum = hash;
    frames += pcm.size();
}

bool renderable(const Wave& w) {
    const auto kind = w.kind();
    if (!w.channels || w.channels > 18 || !w.rate || w.align * 8 != w.channels * w.bits) return false;
    return (kind == tag_pcm && (w.bits == 8 || w.bits == 16 || w.bits == 24 || w.bits == 32)) || (kind == tag_float && w.bits == 32);
}

std::vector<Frame> render(const Wave& w, std::span<const Byte> data) {
    // No dependence on host audio APIs, alignment or the guest's rounding
    // mode. Float saturates at the rails and truncates toward zero.
    const auto sample = [&](const Byte* p) -> std::int16_t {
        switch (w.bits) {
        case 8: return std::int16_t((*p ^ 0x80) << 8);
        case 16: return std::int16_t(p[0] | p[1] << 8);
        case 24: return std::int16_t(p[1] | p[2] << 8);
        }
        if (w.kind() == tag_pcm) return std::int16_t(p[2] | p[3] << 8);
        float value;
        std::memcpy(&value, p, 4);
        if (std::isnan(value)) return 0;
        if (value >= 1) return 0x7fff;
        if (value <= -1) return -0x8000;
        return std::int16_t(value * 32768);
    };
    std::vector<Frame> pcm(data.size() / w.align);
    const auto* p = data.data();
    for (auto& f : pcm) {
        f.left = sample(p);
        f.right = w.channels == 1 ? f.left : sample(p + w.bits / 8);
        p += w.align;
    }
    return pcm;
}

std::optional<Sound> decode_sound(const Wave& w, std::span<const Byte> data) {
    if (renderable(w)) return Sound{render(w, data), w.rate};
    if (!w.rate || !w.align || !w.channels) return {};
    const auto pcm = Wave::pcm(std::min<Word>(w.channels, 2), w.rate, 16);
    const auto stream = open_audio(w, pcm);
    if (!stream) return {};
    std::vector<Byte> out;
    stream->convert(data, SIZE_MAX / 4, out);
    return Sound{render(pcm, out), w.rate};
}

void notify(Context& x, Dword kind, Va target, Va handle, Dword message, Va instance, Va first, Va second) {
    if (!target) return;
    switch (kind) {
    case callback_window: x.user("PostMessageW", target, message, handle, first); break;
    case callback_thread: x.user("PostThreadMessageW", target, message, handle, first); break;
    case callback_function: x.guest(target, {handle, message, instance, first, second}); break;
    case callback_event: x.set_event(target); break;
    }
}

namespace {

constexpr Dword bad_format = 32, still_playing = 33, unprepared = 34;
constexpr Dword header_done = 1, header_prepared = 2, begin_loop = 4, end_loop = 8, in_queue = 16;
constexpr Dword wom_open = 0x3bb, wom_close = 0x3bc, wom_done = 0x3bd;
constexpr std::size_t stream_limit = 128, header_limit = 4096, byte_limit = 64 << 20;

struct Header { // WAVEHDR
    Va data;
    Dword bytes, recorded;
    Va user;
    Dword flags, loops;
    Va next, reserved;
};
static_assert(sizeof(Header) == 48);
constexpr Va flags_at = offsetof(Header, flags);

template<class Char> struct Caps { // WAVEOUTCAPS
    Word maker, product;
    Dword version;
    Char name[32];
    Dword formats;
    Word channels, reserved;
    Dword support;
};
static_assert(sizeof(Caps<char>) == 52 && sizeof(Caps<char16_t>) == 84);

struct Block {
    Va header;
    std::vector<Frame> pcm;
    Dword bytes, flags, loops;
    bool cancelled{};
};

struct Stream {
    Va handle{};
    Wave format;
    std::unique_ptr<AudioStream> mapper; // for formats the device does not play itself
    Wave played;                         // what it converts to
    Dword device{}, kind{};
    Va target{}, instance{};
    Dword volume{0xffffffff};
    std::uint64_t position{}, bytes{};   // of finished buffers: output frames, and bytes of `format`
    PlayClock clock;                     // since the front buffer started
    bool paused{}, delivering{}, closed{};
    std::deque<Block> queue;
    std::vector<Block> loop;             // the finished part of a loop
    Dword passes{};                      // left to play after this one
    Va wake{};                           // event for the thread that finishes buffers
};

struct Registration {
    Va owner, data;
    Dword capacity;
    bool queued{};
};

struct Waves : State {
    std::map<Va, std::shared_ptr<Stream>> streams;
    std::map<Va, Registration> headers;
    Va next{0xf0000};
    Dword volume{0xffffffff};
    std::size_t queued{};
};

Name error_message(Dword error) {
    constexpr Name common[]{
        "Success", "Multimedia error", "Invalid device ID", "Device unavailable",
        "Resource already allocated", "Invalid device handle", "Driver unavailable",
        "Insufficient memory", "Operation not supported", "Unknown error number",
        "Invalid flags", "Invalid parameter", "Handle busy", "Invalid alias",
        "Invalid database", "Key not found", "Read error", "Write error", "Delete error",
        "Value not found", "No driver callback", "More data available"
    };
    constexpr Name wave[]{"Unsupported audio format", "Buffer still playing", "Buffer not prepared", "Synchronous device"};
    if (error < std::size(common)) return common[error];
    if (error - bad_format < std::size(wave)) return wave[error - bad_format];
    return {};
}

// Guest pointers are checked by touching them; a bad one is a parameter error.
template<Va (*F)(Context&)> Va checked(Context& x) {
    try { return F(x); }
    catch (const MemoryFault&) { return mm_bad_param; }
    catch (const std::bad_alloc&) { return mm_no_memory; }
}

template<bool Wide> Va error_text(Context& x) {
    if (!x.u32(2)) return 0;
    const auto message = error_message(x.u32(0));
    if (message.empty()) return mm_bad_error;
    if (!x.arg(1)) return mm_bad_param;
    put_text(x.memory, x.arg(1), x.u32(2), widen(message), Wide);
    return 0;
}

std::shared_ptr<Stream> find(Context& x) {
    auto& s = x.core.state<Waves>().streams;
    const auto it = s.find(x.arg(0));
    return it == s.end() ? nullptr : it->second;
}

template<class Char> Va device_caps(Context& x) {
    const auto id = x.arg(0);
    if (!x.u32(2)) return 0;
    if (id && Dword(id) != UINT32_MAX && !find(x)) return mm_bad_device;
    if (!x.arg(1)) return mm_bad_param;
    // Mono and stereo at every standard rate. The position is exact to a
    // sample, and each side has a volume.
    Caps<Char> caps{0, 1, 0x0100, {}, 0x000fffff, 2, 0, 0x2c};
    constexpr Name label = "Transmute Offline PCM";
    std::ranges::copy(label, caps.name);
    x.memory.write(x.arg(1), &caps, std::min<std::size_t>(x.u32(2), sizeof(caps)));
    return 0;
}

// Reads a WAVEFORMATEX. A PCM one may end before cbSize.
std::optional<Wave> read_format(Context& x, Va address) {
    const auto tag = x.memory.read<Word>(address);
    if (tag == tag_pcm) {
        const auto b = x.memory.read<std::array<Byte, 16>>(address);
        auto w = Wave::parse(b);
        return w;
    }
    auto w = Wave::read(x.memory, address);
    if (tag == tag_extensible) {
        // Full-width samples and a layout with the front speakers.
        if (w.extra.size() != 22 || (w.extra[0] | w.extra[1] << 8) != w.bits) return {};
        Guid sub;
        std::memcpy(&sub, w.extra.data() + 6, 16);
        constexpr Dword any = 0x80000000; // SPEAKER_ALL
        Dword mask;
        std::memcpy(&mask, w.extra.data() + 2, 4);
        if (sub != media_guid(tag_pcm) && sub != media_guid(tag_float)) return {};
        if (mask && w.channels == 1 && mask != 4 && mask != any) return {};
        if (mask && w.channels == 2 && mask != 3 && mask != any) return {};
    } else if (tag == tag_float && !w.extra.empty()) {
        return {};
    }
    return w;
}

bool playable(const Wave& w) {
    return renderable(w) && w.channels <= 8 && w.rate >= 1000 && w.rate <= 384000 && w.average == w.rate * w.align;
}

void finish_open(Context& x, Stream& s) { notify(x, s.kind, s.target, s.handle, wom_open, s.instance, 0, 0); }

Va waveOutOpen(Context& x) {
    const auto id = x.u32(1), flags = x.u32(5), kind = flags & callback_mask;
    if (id && id != UINT32_MAX) return mm_bad_device;
    if (flags & ~(callback_mask | 0x1fu)) return mm_bad_flag;
    if (kind && kind != callback_window && kind != callback_thread && kind != callback_function && kind != callback_event) return mm_bad_flag;
    if (!x.arg(2)) return mm_bad_param;
    auto format = read_format(x, x.arg(2));
    if (!format) return bad_format;
    if (!format->average && renderable(*format)) format->average = format->rate * format->align; // some leave it out
    auto s = std::make_shared<Stream>();
    s->format = s->played = *format;
    if (!playable(*format)) {
        // The mapper converts what the ACM can decode. WAVE_FORMAT_DIRECT
        // asks for the device alone.
        if (format->kind() == tag_pcm || format->kind() == tag_float || (flags & 8) || (id != UINT32_MAX && !(flags & 4))) return bad_format;
        s->played = Wave::pcm(std::min<Word>(format->channels, 2), format->rate, 16);
        if (!format->align || !format->rate || !(s->mapper = open_audio(*format, s->played))) return bad_format;
    }
    if (flags & 1) return 0; // WAVE_FORMAT_QUERY
    if (!x.arg(0)) return mm_bad_param;
    s->device = id;
    s->kind = kind;
    if (kind) {
        s->target = x.arg(3);
        s->instance = x.arg(4);
        if (!s->target) return mm_bad_param;
        if (kind == callback_function && (x.memory.rights(s->target) & (Execute | Guard)) != Execute) return mm_bad_param;
    }
    auto& all = x.core.state<Waves>();
    if (all.streams.size() >= stream_limit) return mm_no_memory;
    x.memory.check_write(x.arg(0), 8);
    // Never recycle a closed token.
    s->handle = all.next += 0x10;
    s->volume = all.volume;
    all.streams[s->handle] = s;
    x.memory.write(x.arg(0), s->handle);
    finish_open(x, *s);
    return 0;
}

// Finishes the front buffer. False when there is none to finish yet.
bool finish(Context& x, const std::shared_ptr<Stream>& s) {
    if (s->queue.empty() || (s->paused && !s->queue.front().cancelled)) return false;
    auto& all = x.core.state<Waves>();
    auto block = std::move(s->queue.front());
    s->queue.pop_front();
    all.queued -= block.bytes;
    const bool cancelled = block.cancelled;
    if (!cancelled) {
        const auto left = s->volume & 0xffff, right = s->volume >> 16;
        if (s->volume != UINT32_MAX) {
            for (auto& f : block.pcm) {
                f.left = std::int16_t(f.left * int(left) / 65535);
                f.right = std::int16_t(f.right * int(right) / 65535);
            }
        }
        x.core.state<AudioOutput>().play(block.pcm);
        s->position += block.pcm.size();
        s->bytes += block.bytes - block.bytes % s->format.align;
        if (s->clock.running()) s->clock.set(s->clock.seconds() - double(block.pcm.size()) / s->format.rate);
        // A loop starts over until its count is used up. Its buffers are
        // done when they were played for the last time.
        if (block.flags & begin_loop && s->loop.empty()) s->passes = std::max<Dword>(block.loops, 1) - 1;
        if (s->passes) {
            const bool last = block.flags & end_loop;
            s->loop.push_back(std::move(block));
            if (last) {
                --s->passes;
                for (const auto& b : s->loop) all.queued += b.bytes;
                s->queue.insert(s->queue.begin(), std::make_move_iterator(s->loop.begin()), std::make_move_iterator(s->loop.end()));
                s->loop.clear();
                // Not again from the first buffer's flag.
                for (auto& b : s->queue) {
                    if (&b == &s->queue.front()) b.flags &= ~begin_loop;
                    if (b.flags & end_loop) break;
                }
            }
            return true;
        }
    }
    if (const auto it = all.headers.find(block.header); it != all.headers.end()) it->second.queued = false;
    const auto flags = x.memory.read<Dword>(block.header + flags_at);
    x.memory.write<Dword>(block.header + flags_at, (flags & ~in_queue) | header_done);
    notify(x, s->kind, s->target, s->handle, wom_done, s->instance, block.header, 0);
    return true;
}

// Finishes everything that is due on this thread, one buffer at a time. A
// callback can write, reset, pause or close, and writes made in it wait
// their turn here, so that refilling never recurses.
void drain(Context& x, const std::shared_ptr<Stream>& s) {
    if (s->delivering) return;
    struct Delivering {
        bool& flag;
        explicit Delivering(bool& f) : flag(f) { flag = true; }
        ~Delivering() { flag = false; }
    } scope(s->delivering);
    while (finish(x, s) && !s->closed) {}
}

// The thread of a stream in real time. A device reports the buffers it
// finished once per period; between two reports a program gets to run.
void play(Context& x, const std::shared_ptr<Stream>& s) {
    constexpr double period = 0.01;
    double next = 0;
    x.kernel("SetThreadPriority", std::int64_t(-2), 15);
    while (!s->closed && !x.call.stopping()) {
        Dword timeout = infinite;
        if (s->queue.empty() || s->paused) {
            s->clock.pause();
            if (s->queue.empty()) s->clock.set(0);
        } else {
            s->clock.run();
            const auto length = [&] { return double(s->queue.front().pcm.size()) / s->format.rate; };
            const auto now = now_seconds();
            const auto left = std::max(length() - s->clock.seconds(), next - now);
            if (left <= 0) {
                // This thread can wake late. Buffers that became due meanwhile are
                // reported over the next periods: a program that waits for an event
                // per buffer would miss one that is set twice in a row. Two periods
                // of sound per report are enough to catch up with short buffers.
                double reported = 0;
                for (auto played = s->clock.seconds(); !s->queue.empty() && !s->paused && !s->closed;) {
                    const auto n = length();
                    if (n > std::min(played, s->clock.seconds()) || (reported && reported + n > 2 * period)) break;
                    played -= n;
                    reported += n;
                    finish(x, s);
                }
                next = now_seconds() + period;
                continue;
            }
            timeout = Dword(std::ceil(left * 1000));
        }
        x.wait(s->wake, timeout);
    }
    x.close(std::exchange(s->wake, 0));
}

void changed(Context& x, const std::shared_ptr<Stream>& s) {
    if (x.core.instant_audio) return drain(x, s);
    if (s->paused || s->queue.empty()) s->clock.pause();
    else s->clock.run();
    if (s->wake) x.set_event(s->wake);
}

Va waveOutPrepareHeader(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    const auto at = x.arg(1);
    if (!at || x.u32(2) < sizeof(Header)) return mm_bad_param;
    auto& all = x.core.state<Waves>();
    const auto h = x.memory.read<Header>(at);
    if (const auto it = all.headers.find(at); it != all.headers.end()) {
        if (it->second.owner != s->handle) return mm_allocated;
        if (h.flags & header_prepared) return 0;
        if (it->second.queued) return still_playing;
        all.headers.erase(it);
    }
    if (!h.data || !h.bytes || h.data > UINT64_MAX - h.bytes) return mm_bad_param;
    if (all.headers.size() >= header_limit || h.bytes > byte_limit) return mm_no_memory;
    // Validate every page without reading audio early. The contents may
    // change between preparation and submission.
    for (Va p = h.data; p < h.data + h.bytes; p += page_size - p % page_size)
        if ((x.memory.rights(p) & (Read | Guard)) != Read) return mm_bad_param;
    if (!(h.flags & header_prepared))
        x.memory.write(at + flags_at, (h.flags & ~(header_done | in_queue)) | header_prepared);
    all.headers[at] = {s->handle, h.data, h.bytes};
    return 0;
}

Va waveOutUnprepareHeader(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    const auto at = x.arg(1);
    if (!at || x.u32(2) < sizeof(Header)) return mm_bad_param;
    auto& all = x.core.state<Waves>();
    const auto flags = x.memory.read<Dword>(at + flags_at);
    const auto it = all.headers.find(at);
    if (it == all.headers.end()) return 0;
    if (it->second.owner != s->handle) return unprepared;
    if (it->second.queued) return still_playing;
    x.memory.write(at + flags_at, flags & ~header_prepared);
    all.headers.erase(it);
    return 0;
}

Va waveOutWrite(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    const auto at = x.arg(1);
    if (!at || x.u32(2) < sizeof(Header)) return mm_bad_param;
    auto& all = x.core.state<Waves>();
    const auto h = x.memory.read<Header>(at);
    const auto it = all.headers.find(at);
    if (it == all.headers.end() || it->second.owner != s->handle) return unprepared;
    if (it->second.queued) return still_playing;
    if (!(h.flags & header_prepared)) return unprepared;
    if ((h.flags & ~(header_prepared | header_done | begin_loop | end_loop)) || h.data != it->second.data || !h.bytes ||
        h.bytes > it->second.capacity) return mm_bad_param;
    if (h.bytes > byte_limit - std::min(byte_limit, all.queued)) return mm_no_memory;
    x.memory.check_write(at + flags_at, 4);
    // The samples are taken now; a fault in them changes nothing.
    // Part of a sample at the end is dropped.
    const auto data = read_array<Byte>(x.memory, h.data, h.bytes - h.bytes % s->format.align);
    Block block{at, {}, h.bytes, h.flags, h.loops};
    if (s->mapper) {
        std::vector<Byte> pcm;
        s->mapper->convert(data, SIZE_MAX / 4, pcm);
        block.pcm = render(s->played, pcm);
    } else {
        block.pcm = render(s->format, data);
    }
    x.memory.write(at + flags_at, (h.flags & ~header_done) | in_queue);
    it->second.queued = true;
    all.queued += h.bytes;
    s->queue.push_back(std::move(block));
    if (!x.core.instant_audio && !s->wake) {
        s->wake = x.make_event(false);
        x.close(x.spawn([s](Context& c) { play(c, s); }));
    }
    changed(x, s);
    return 0;
}

Va waveOutReset(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    s->paused = false;
    s->position = s->bytes = 0;
    if (s->mapper) s->mapper->reset();
    s->passes = 0;
    for (auto& b : s->loop) x.core.state<Waves>().queued += b.bytes;
    s->queue.insert(s->queue.begin(), std::make_move_iterator(s->loop.begin()), std::make_move_iterator(s->loop.end()));
    s->loop.clear();
    for (auto& b : s->queue) b.cancelled = true;
    s->clock.pause();
    s->clock.set(0);
    if (x.core.instant_audio) {
        drain(x, s);
        return 0;
    }
    // Buffers are given back before this returns.
    while (!s->queue.empty() && s->queue.front().cancelled && !s->closed) finish(x, s);
    if (!s->closed) changed(x, s);
    return 0;
}

Va waveOutPause(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    s->paused = true;
    if (!x.core.instant_audio) changed(x, s);
    return 0;
}
Va waveOutRestart(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    s->paused = false;
    changed(x, s);
    return 0;
}
Va waveOutBreakLoop(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    s->passes = 0; // the loop ends with this pass
    return 0;
}

Va waveOutClose(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    if (!s->queue.empty() || !s->loop.empty()) return still_playing;
    auto& all = x.core.state<Waves>();
    // Idle registrations may point to freed guest memory: forget them.
    std::erase_if(all.headers, [&](const auto& pair) { return pair.second.owner == s->handle; });
    all.streams.erase(s->handle);
    s->closed = true;
    if (s->wake) x.set_event(s->wake);
    notify(x, s->kind, s->target, s->handle, wom_close, s->instance, 0, 0);
    return 0;
}

Va waveOutGetPosition(Context& x) {
    const auto s = find(x);
    if (!s) return mm_bad_handle;
    if (!x.arg(1)) return mm_bad_param;
    if (x.u32(2) < 12) return mm_error;
    auto time = x.memory.read<std::array<Dword, 3>>(x.arg(1)); // MMTIME
    std::uint64_t ahead = 0; // into the front buffer
    if (!x.core.instant_audio && !s->queue.empty())
        ahead = std::min<std::uint64_t>(s->queue.front().pcm.size(), std::uint64_t(std::max(0.0, s->clock.seconds()) * s->format.rate));
    if (time[0] == 2) { // TIME_SAMPLES
        time[1] = Dword(s->position + ahead);
    } else { // everything else is answered in bytes
        time[0] = 4;
        time[1] = Dword(s->bytes + (s->mapper ? ahead * s->format.average / s->format.rate : ahead * s->format.align));
    }
    x.memory.write(x.arg(1), time);
    return 0;
}

Va waveOutGetID(Context& x) {
    if (!find(x)) return mm_bad_handle;
    return x.put<Dword>(1, find(x)->device) ? 0 : mm_bad_param;
}

Dword* volume_of(Context& x) {
    if (const auto s = find(x)) return &s->volume;
    const auto id = x.u32(0);
    return !id || id == UINT32_MAX ? &x.core.state<Waves>().volume : nullptr;
}
Va waveOutGetVolume(Context& x) {
    const auto* v = volume_of(x);
    if (!v) return mm_bad_handle;
    return x.put(1, *v) ? 0 : mm_bad_param;
}
Va waveOutSetVolume(Context& x) {
    auto* v = volume_of(x);
    if (!v) return mm_bad_handle;
    *v = x.u32(1);
    return 0;
}
// WAVECAPS_PITCH and WAVECAPS_PLAYBACKRATE are not reported.
Va rate_missing(Context& x) { return find(x) || !x.u32(0) ? mm_not_supported : mm_bad_handle; }

Va waveOutMessage(Context& x) {
    const auto message = x.u32(1);
    if (!find(x) && x.u32(0) && x.u32(0) != UINT32_MAX) return mm_bad_handle;
    constexpr std::u16string_view endpoint = u"{0.0.0.00000000}.{6d6d7063-0000-4000-8000-000000000001}";
    const auto path = u"\\\\?\\SWD#MMDEVAPI#" + std::u16string(endpoint) + u"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
    const auto size = [&](std::u16string_view text) -> Va { return x.put<Dword>(2, Dword(2 * text.size() + 2)) ? 0 : mm_bad_param; };
    const auto copy = [&](std::u16string_view text) -> Va {
        if (!x.arg(2) || x.arg(3) < 2 * text.size() + 2) return mm_bad_param;
        put_text(x.memory, x.arg(2), text.size() + 1, text, true);
        return 0;
    };
    switch (message) {
    case 0x2015: case 0x2017: // DRVM_MAPPER_PREFERRED_GET, DRVM_MAPPER_CONSOLEVOICECOM_GET
        if (!x.arg(2) || !x.arg(3)) return mm_bad_param;
        x.put<Dword>(2, 0);
        x.put<Dword>(3, 0);
        return 0;
    case 0x80d: return size(path);     // DRV_QUERYDEVICEINTERFACESIZE
    case 0x80c: return copy(path);     // DRV_QUERYDEVICEINTERFACE
    case 0x812: return size(endpoint); // DRV_QUERYFUNCTIONINSTANCEIDSIZE
    case 0x811: return copy(endpoint); // DRV_QUERYFUNCTIONINSTANCEID
    default: return mm_not_supported;
    }
}

// ---- Device classes with no devices ------------------------------------

Va none(Context&) { return 0; }
Va one(Context&) { return 1; }
Va no_device(Context&) { return mm_bad_device; }
Va no_handle(Context&) { return mm_bad_handle; }
Va no_open(Context& x) {
    x.put<Va>(0, 0);
    return mm_bad_device;
}

} // namespace

#define WAVE(name) {"winmm.dll", #name, checked<name>}
#define ANSWER(name, answer) {"winmm.dll", #name, checked<answer>}
std::span<const Export> wave_exports() {
    static constexpr Export exports[] = {
        ANSWER(waveOutGetNumDevs, one), ANSWER(waveOutGetDevCapsA, device_caps<char>), ANSWER(waveOutGetDevCapsW, device_caps<char16_t>),
        ANSWER(waveOutGetErrorTextA, error_text<false>), ANSWER(waveOutGetErrorTextW, error_text<true>),
        WAVE(waveOutOpen), WAVE(waveOutClose), WAVE(waveOutPrepareHeader), WAVE(waveOutUnprepareHeader), WAVE(waveOutWrite),
        WAVE(waveOutReset), WAVE(waveOutPause), WAVE(waveOutRestart), WAVE(waveOutBreakLoop), WAVE(waveOutGetPosition), WAVE(waveOutGetID),
        WAVE(waveOutGetVolume), WAVE(waveOutSetVolume), WAVE(waveOutMessage),
        ANSWER(waveOutGetPitch, rate_missing), ANSWER(waveOutSetPitch, rate_missing),
        ANSWER(waveOutGetPlaybackRate, rate_missing), ANSWER(waveOutSetPlaybackRate, rate_missing),
        // Recording never touches the microphone.
        ANSWER(waveInGetNumDevs, none), ANSWER(waveInGetDevCapsA, no_device), ANSWER(waveInGetDevCapsW, no_device),
        ANSWER(waveInGetErrorTextA, error_text<false>), ANSWER(waveInGetErrorTextW, error_text<true>), ANSWER(waveInOpen, no_open),
        ANSWER(waveInClose, no_handle), ANSWER(waveInPrepareHeader, no_handle), ANSWER(waveInUnprepareHeader, no_handle),
        ANSWER(waveInAddBuffer, no_handle), ANSWER(waveInStart, no_handle), ANSWER(waveInStop, no_handle), ANSWER(waveInReset, no_handle),
        ANSWER(waveInGetPosition, no_handle), ANSWER(waveInGetID, no_handle), ANSWER(waveInMessage, no_device),
        ANSWER(auxGetNumDevs, none), ANSWER(auxGetDevCapsA, no_device), ANSWER(auxGetDevCapsW, no_device),
        ANSWER(auxGetVolume, no_device), ANSWER(auxSetVolume, no_device), ANSWER(auxOutMessage, no_device),
        ANSWER(midiInGetNumDevs, none), ANSWER(midiInGetDevCapsA, no_device), ANSWER(midiInGetDevCapsW, no_device),
        ANSWER(midiInGetErrorTextA, error_text<false>), ANSWER(midiInGetErrorTextW, error_text<true>), ANSWER(midiInOpen, no_open),
        ANSWER(midiInClose, no_handle), ANSWER(midiInPrepareHeader, no_handle), ANSWER(midiInUnprepareHeader, no_handle),
        ANSWER(midiInAddBuffer, no_handle), ANSWER(midiInStart, no_handle), ANSWER(midiInStop, no_handle), ANSWER(midiInReset, no_handle),
        ANSWER(midiInGetID, no_handle), ANSWER(midiInMessage, no_device),
        ANSWER(midiOutGetNumDevs, none), ANSWER(midiOutGetDevCapsA, no_device), ANSWER(midiOutGetDevCapsW, no_device),
        ANSWER(midiOutGetErrorTextA, error_text<false>), ANSWER(midiOutGetErrorTextW, error_text<true>), ANSWER(midiOutOpen, no_open),
        ANSWER(midiOutClose, no_handle), ANSWER(midiOutPrepareHeader, no_handle), ANSWER(midiOutUnprepareHeader, no_handle),
        ANSWER(midiOutShortMsg, no_handle), ANSWER(midiOutLongMsg, no_handle), ANSWER(midiOutReset, no_handle),
        ANSWER(midiOutGetVolume, no_device), ANSWER(midiOutSetVolume, no_device), ANSWER(midiOutCachePatches, no_handle),
        ANSWER(midiOutCacheDrumPatches, no_handle), ANSWER(midiOutGetID, no_handle), ANSWER(midiOutMessage, no_device),
        ANSWER(midiConnect, no_handle), ANSWER(midiDisconnect, no_handle), ANSWER(midiStreamOpen, no_open), ANSWER(midiStreamClose, no_handle),
        ANSWER(midiStreamProperty, no_handle), ANSWER(midiStreamPosition, no_handle), ANSWER(midiStreamOut, no_handle),
        ANSWER(midiStreamPause, no_handle), ANSWER(midiStreamRestart, no_handle), ANSWER(midiStreamStop, no_handle),
        ANSWER(mixerGetNumDevs, none), ANSWER(mixerGetDevCapsA, no_device), ANSWER(mixerGetDevCapsW, no_device), ANSWER(mixerOpen, no_open),
        ANSWER(mixerClose, no_handle), ANSWER(mixerGetID, no_handle), ANSWER(mixerMessage, no_device),
        ANSWER(mixerGetLineInfoA, no_device), ANSWER(mixerGetLineInfoW, no_device), ANSWER(mixerGetLineControlsA, no_device),
        ANSWER(mixerGetLineControlsW, no_device), ANSWER(mixerGetControlDetailsA, no_device), ANSWER(mixerGetControlDetailsW, no_device),
        ANSWER(mixerSetControlDetails, no_device),
    };
    return exports;
}

} // namespace transmute::win64::media
