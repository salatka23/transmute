#include "win64/runtime/multimedia.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Word = std::uint16_t;
using Dword = std::uint32_t;
using Byte = std::uint8_t;

constexpr Dword bad_device = 2, allocated = 4, invalid_handle = 5, no_memory = 7,
    unsupported = 8, bad_error = 9, invalid_flag = 10, invalid_param = 11,
    bad_format = 32, still_playing = 33, unprepared = 34, timer_error = 97;
constexpr Dword done = 1, prepared = 2, loop_flags = 12, in_queue = 16;
constexpr Dword wom_open = 0x3bb, wom_close = 0x3bc, wom_done = 0x3bd;
constexpr Dword query = 1, function = 0x30000, callback_mask = 0x70000;
constexpr Dword max_period = 1'000'000;
constexpr std::size_t stream_limit = 128, header_limit = 4096, frame_limit = 4 * 1024 * 1024;

// Guest wire records. The 16-byte PCM prefix may end at a page boundary.
// The cbSize suffix is required only for non-PCM formats.
struct Format {
    Word tag, channels;
    Dword rate, bytes_per_second;
    Word align, bits;
};
struct Extension {
    Word size, valid_bits;
    Dword mask, subtype;
    std::array<Byte,12> guid_tail;
};
struct Header {
    Va data;
    Dword bytes, recorded;
    Va user;
    Dword flags, loops;
    Va next, reserved;
};
struct Position { Dword type, value, unused; };

// Device classes the guest never has: MIDI ports, mixer lines, joysticks,
// wave input and MCI devices, plus multimedia timer events. Enumeration finds none and every open, query or the MIDI
// mapper reports a bad device ID, as on a machine without those drivers.
constexpr Name absent_devices[]{
    "midiInGetNumDevs","midiOutGetNumDevs","midiInGetDevCapsA","midiInGetDevCapsW",
    "midiOutGetDevCapsA","midiOutGetDevCapsW","midiInOpen","midiOutOpen",
    "mixerGetNumDevs","mixerGetDevCapsA","mixerGetDevCapsW","mixerOpen","mixerClose",
    "mixerGetLineInfoA","mixerGetLineInfoW","mixerGetLineControlsA","mixerGetLineControlsW",
    "mixerGetControlDetailsA","mixerGetControlDetailsW","mixerSetControlDetails","mixerGetID",
    "joyGetNumDevs","joyGetDevCapsA","joyGetDevCapsW","joyGetPos","joyGetPosEx",
    "mciSendStringA","mciSendStringW","mciSendCommandA","mciSendCommandW",
    "mciGetErrorStringA","mciGetErrorStringW",
    "waveInGetDevCapsA","waveInGetDevCapsW","waveInOpen","waveInMessage","waveOutMessage",
    "timeSetEvent","timeKillEvent",
};
constexpr Dword joy_unplugged = 167, mci_cannot_load_driver = 266, no_driver = 6;

std::optional<Dword> absent(Name name, Call& c) {
    if (std::ranges::find(absent_devices,name) == std::end(absent_devices)) return std::nullopt;
    if (name.ends_with("GetNumDevs")) return 0;
    // Multimedia timer events would run guest callbacks on a separate
    // timer thread; creation fails, which callers (Qt) answer with SetTimer.
    if (name == "timeSetEvent") return 0;
    if (name == "timeKillEvent") return timer_error;
    if (name.starts_with("joyGetPos")) return joy_unplugged;
    if (name.starts_with("joy")) return no_driver;
    if (name.starts_with("mciGetErrorString")) {
        // Reports no text for any code; the buffer gets an empty string.
        if (!c.arg(1) || !c.arg(2)) return 0;
        if (name.ends_with('W')) c.memory.write<char16_t>(c.arg(1),0);
        else c.memory.write<char>(c.arg(1),0);
        return 1;
    }
    if (name.starts_with("mciSendString")) {
        // An empty return string accompanies the driver error.
        if (c.arg(1) && c.arg(2)) {
            if (name.ends_with('W')) c.memory.write<char16_t>(c.arg(1),0);
            else c.memory.write<char>(c.arg(1),0);
        }
        return mci_cannot_load_driver;
    }
    if (name.starts_with("mciSendCommand")) return mci_cannot_load_driver;
    if (name == "waveOutMessage") {
        // DRVM_MAPPER_PREFERRED_GET and DRVM_MAPPER_CONSOLEVOICECOM_GET: the
        // only output device, 0, is preferred and no flags are set.
        const auto message = Dword(c.arg(1));
        if (message != 0x2015 && message != 0x2017) return unsupported;
        if (!c.arg(2) || !c.arg(3)) return invalid_param;
        c.memory.write<Dword>(c.arg(2),0);
        c.memory.write<Dword>(c.arg(3),0);
        return 0;
    }
    if (name == "mixerOpen" || name == "midiInOpen" || name == "midiOutOpen" || name == "waveInOpen") {
        if (c.arg(0)) c.memory.write<Va>(c.arg(0),0);
        return bad_device;
    }
    if (name == "mixerClose" || name == "mixerGetID") return invalid_handle;
    return bad_device;
}
template<class Char>
struct Caps {
    Word manufacturer, product;
    Dword version;
    Char name[32];
    Dword formats;
    Word channels, reserved;
    Dword support;
};
static_assert(sizeof(Format) == 16 && sizeof(Extension) == 24 && offsetof(Extension,subtype) == 8);
static_assert(sizeof(Header) == 48 && offsetof(Header,flags) == 24 && sizeof(Position) == 12);
static_assert(sizeof(Caps<char>) == 52 && sizeof(Caps<char16_t>) == 84);
static_assert(std::endian::native == std::endian::little);

bool supported_format(Memory& m, Va address, Format& f) {
    f = m.read<Format>(address);
    if ((f.channels != 1 && f.channels != 2) || f.rate < 8000 || f.rate > 192000 ||
        f.align * 8 != f.channels * f.bits || f.bytes_per_second != f.rate * f.align) return false;
    if (f.tag == 0xfffe) {
        // Full-width PCM / IEEE float, default channel order or explicit
        // front centre (mono) and left/right (stereo).
        if (m.read<Word>(address+16) != 22) return false;
        const auto ex = m.read<Extension>(address+16);
        constexpr std::array<Byte,12> tail{0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71};
        if (ex.valid_bits != f.bits || (ex.mask && ex.mask != (f.channels == 1 ? 4u : 3u)) ||
            ex.guid_tail != tail || (ex.subtype != 1 && ex.subtype != 3)) return false;
        f.tag = Word(ex.subtype);
    } else if (f.tag == 3 && m.read<Word>(address+16)) return false;
    return (f.tag == 1 && (f.bits == 8 || f.bits == 16)) || (f.tag == 3 && f.bits == 32);
}

template<class Char>
Dword write_caps(Memory& m, Va address, Dword bytes) {
    if (!address) return invalid_param;
    // All standard mono/stereo PCM flags through 96 kHz. Only sample-accurate
    // position is advertised. Offline output never waits for a hardware clock.
    Caps<Char> caps{0,1,0x0100,{},0x000fffff,2,0,0x20};
    constexpr Name label = "Transmute Offline PCM";
    std::copy(label.begin(),label.end(),caps.name);
    m.write(address,&caps,std::min<std::size_t>(bytes,sizeof(caps)));
    return 0;
}

Name error_message(Dword error) {
    constexpr Name common[]{
        "Success", "Multimedia error", "Invalid device ID", "Device unavailable",
        "Resource already allocated", "Invalid device handle", "Driver unavailable",
        "Insufficient memory", "Operation not supported", "Unknown error number",
        "Invalid flags", "Invalid parameter", "Handle busy", "Invalid alias",
        "Invalid database", "Key not found", "Read error", "Write error", "Delete error",
        "Value not found", "No driver callback", "More data available"
    };
    constexpr Name wave[]{"Unsupported audio format", "Buffer still playing",
                          "Buffer not prepared", "Synchronous device"};
    if (error < std::size(common)) return common[error];
    if (error - bad_format < std::size(wave)) return wave[error - bad_format];
    return {};
}

template<class Char>
Dword write_error(Call& c) {
    const auto count = Dword(c.arg(2));
    if (!count) return 0;
    const auto message = error_message(Dword(c.arg(0)));
    if (message.empty()) return bad_error;
    if (!c.arg(1)) return invalid_param;
    std::array<Char,128> text{};
    const auto n = std::min<std::size_t>(count-1,message.size());
    std::copy_n(message.begin(),n,text.begin());
    c.memory.write(c.arg(1),text.data(),(n+1)*sizeof(Char));
    return 0;
}

struct Frame { Word left, right; };
static_assert(sizeof(Frame) == 4);

// No dependence on host audio APIs, sample alignment or the guest's rounding
// mode. Float conversion saturates at the rails and truncates toward zero.
Word sample(const Byte* src, Word bits) {
    if (bits == 8) return Word((*src ^ 0x80u) << 8);
    if (bits == 16) return Word(src[0] | (src[1] << 8));
    float value;
    std::memcpy(&value,src,sizeof(value));
    if (std::isnan(value)) return 0;
    if (value >= 1) return 0x7fff;
    if (value <= -1) return 0x8000;
    return Word(static_cast<int>(value * 32768));
}

std::vector<Frame> render(Memory& m, const Header& h, const Format& f) {
    std::vector<Frame> pcm(h.bytes / f.align);
    std::array<Byte,4096> input;
    auto* out = pcm.data();
    for (Dword offset = 0; offset < h.bytes;) {
        const auto count = std::min<Dword>(h.bytes-offset,input.size());
        m.read(h.data+offset,input.data(),count);
        // Every supported frame size divides the input chunk exactly.
        for (Dword i = 0; i < count; i += f.align) {
            const auto left = sample(input.data()+i,f.bits);
            const auto right = f.channels == 1 ? left : sample(input.data()+i+f.bits/8,f.bits);
            *out++ = {left,right};
        }
        offset += count;
    }
    return pcm;
}

void consume(MultimediaStats& stats, std::span<const Frame> pcm) {
    auto hash = stats.frames ? stats.checksum : Va{14695981039346656037ull};
    for (auto byte : std::as_bytes(pcm))
        hash = (hash ^ std::to_integer<Byte>(byte)) * 1099511628211ull;
    stats.checksum = hash;
    stats.frames += pcm.size();
}

struct Registration {
    Va owner, data;
    Dword capacity;
    bool queued{};
};

struct Block {
    Va header;
    std::vector<Frame> pcm;
    bool cancelled{};
};

struct Callback {
    Va target{}, instance{};
};

struct Notice {
    Callback callback{};
    Va handle{}, message{}, header{};
};

struct Stream {
    Format format{};
    Callback callback{};
    Va position{};
    bool paused{}, delivering{};
    std::deque<Block> queue;
};

Dword position(Call& c, const Stream& stream) {
    if (!c.arg(1) || Dword(c.arg(2)) < sizeof(Position)) return invalid_param;
    auto p = c.memory.read<Position>(c.arg(1));
    const auto frames = stream.position;
    const auto rate = stream.format.rate;
    if (p.type == 1) p.value = Dword(frames / rate * 1000 + frames % rate * 1000 / rate);
    else if (p.type == 4) p.value = Dword(frames * stream.format.align);
    else { p.type = 2; p.value = Dword(frames); } // TIME_SAMPLES is also our fallback.
    c.memory.write(c.arg(1),p);
    return 0;
}

} // namespace

struct Multimedia::Impl {
    std::mutex mutex;
    std::map<Va,Stream> streams;
    std::map<Va,Registration> headers;
    std::map<Dword,Dword> periods;
    Va next{0xf0000};
    std::size_t queued_frames{};
    MultimediaStats totals;

    Dword timer(Name name, Call& c) {
        // Platform already measures guest time in milliseconds. Account for
        // nested resolution requests locally without changing Darwin timers.
        if (name == "timeGetDevCaps") {
            if (!c.arg(0) || Dword(c.arg(1)) < 8) return timer_error;
            c.memory.write(c.arg(0),std::array<Dword,2>{1,max_period});
            return 0;
        }
        const auto period = Dword(c.arg(0));
        if (!period || period > max_period) return timer_error;
        if (name == "timeBeginPeriod") {
            auto& count = periods[period];
            if (count == UINT32_MAX) return timer_error;
            ++count;
        } else {
            auto it = periods.find(period);
            if (it == periods.end()) return timer_error;
            if (!--it->second) periods.erase(it);
        }
        return 0;
    }

    Dword open(Call& c, Notice& notice) {
        const auto id = Dword(c.arg(1)), flags = Dword(c.arg(5));
        if (id && id != UINT32_MAX) return bad_device;
        // QUERY, ALLOWSYNC, MAPPED and DIRECT all use the same native formats.
        if (flags & ~(callback_mask | 0xfu)) return invalid_flag;
        const auto mode = flags & callback_mask;
        if (mode && mode != function)
            return mode == 0x10000 || mode == 0x20000 || mode == 0x50000 ? unsupported : invalid_flag;
        if (!c.arg(2)) return invalid_param;
        Format format;
        if (!supported_format(c.memory,c.arg(2),format)) return bad_format;
        if (flags & query) return 0;
        if (!c.arg(0)) return invalid_param;
        Callback callback;
        if (mode == function) {
            callback = {c.arg(3),c.arg(4)};
            if (!callback.target || (c.memory.rights(callback.target) & (Execute | Guard)) != Execute)
                return invalid_param;
        }
        if (streams.size() >= stream_limit) return no_memory;
        // Reserve bank F in the low 20 bits. Never recycle a closed token.
        if (next == UINT32_MAX) ++next;
        if (!(next & 0xfffff)) next += 0xf0000;
        const auto token = next++;
        auto [it,inserted] = streams.try_emplace(token);
        if (!inserted) return no_memory;
        it->second.format = format;
        it->second.callback = callback;
        try { c.memory.write(c.arg(0),token); }
        catch (...) { streams.erase(it); throw; }
        notice = {callback,token,wom_open,0};
        return 0;
    }

    Dword prepare(Memory& m, Va token, Va address, const Header& h, const Format& format) {
        if (const auto it = headers.find(address); it != headers.end())
            return it->second.owner == token ? 0 : allocated;
        if (!h.data || !h.bytes || h.bytes % format.align || h.data > UINT64_MAX-h.bytes ||
            (h.flags & ~(prepared | done))) return invalid_param;
        if (headers.size() >= header_limit || h.bytes / format.align > frame_limit) return no_memory;
        // Validate every guest page without reading audio early. The contents
        // may change between preparation and submission.
        for (Va p = h.data; p < h.data+h.bytes; p += page_size - p % page_size)
            if ((m.rights(p) & (Read | Guard)) != Read) return invalid_param;
        headers.emplace(address,Registration{token,h.data,h.bytes});
        try { m.write(address+offsetof(Header,flags),h.flags | prepared); }
        catch (...) { headers.erase(address); throw; }
        return 0;
    }

    Dword buffer(Name name, Call& c, Stream& stream) {
        const auto token = c.arg(0), address = c.arg(1);
        if (!address || Dword(c.arg(2)) < sizeof(Header)) return invalid_param;
        auto& m = c.memory;
        const auto h = m.read<Header>(address);
        const auto flags = address + offsetof(Header,flags);
        if (name == "waveOutPrepareHeader") return prepare(m,token,address,h,stream.format);
        const auto it = headers.find(address);
        const bool release = name == "waveOutUnprepareHeader";
        if (it == headers.end()) return release ? 0 : unprepared;
        auto& reg = it->second;
        if (reg.owner != token) return unprepared;
        if (reg.queued) return still_playing;
        if (release) {
            m.write(flags,h.flags & ~prepared);
            headers.erase(it);
            return 0;
        }
        if (!(h.flags & prepared)) return unprepared;
        if (h.flags & loop_flags) return unsupported;
        if ((h.flags & ~(prepared | done)) || h.data != reg.data || !h.bytes ||
            h.bytes > reg.capacity || h.bytes % stream.format.align) return invalid_param;
        const auto count = h.bytes / stream.format.align;
        if (count > frame_limit - queued_frames) return no_memory;
        m.check_write(flags,sizeof(Dword));
        // Snapshot the converted frames before publishing WHDR_INQUEUE.
        // A fault in any source page leaves the queue and totals unchanged.
        stream.queue.push_back({address,render(m,h,stream.format)});
        try { m.write(flags,prepared | in_queue); }
        catch (...) { stream.queue.pop_back(); throw; }
        reg.queued = true;
        queued_frames += count;
        return 0;
    }

    Dword start(Name name, Call& c, Notice& notice, Va& drain) {
        if (auto result = absent(name,c)) return *result;
        if (name == "waveOutGetNumDevs") return 1;
        if (name == "waveInGetNumDevs") return 0;
        if (name.starts_with("time")) return timer(name,c);
        if (name == "waveOutGetErrorTextA") return write_error<char>(c);
        if (name == "waveOutGetErrorTextW") return write_error<char16_t>(c);
        if (name == "waveOutOpen") return open(c,notice);

        const auto token = c.arg(0);
        const auto it = streams.find(token);
        if (name == "waveOutGetDevCapsA" || name == "waveOutGetDevCapsW") {
            const auto bytes = Dword(c.arg(2));
            if (!bytes) return 0;
            if (token && token != UINT32_MAX && token != UINT64_MAX && it == streams.end())
                return bad_device;
            return name.ends_with('A') ? write_caps<char>(c.memory,c.arg(1),bytes)
                                       : write_caps<char16_t>(c.memory,c.arg(1),bytes);
        }
        if (it == streams.end()) return invalid_handle;
        auto& stream = it->second;
        if (name == "waveOutGetID") {
            if (!c.arg(1)) return invalid_param;
            c.memory.write<Dword>(c.arg(1),0);
            return 0;
        }
        if (name == "waveOutGetPosition") return position(c,stream);
        if (name == "waveOutClose") {
            if (!stream.queue.empty()) return still_playing;
            notice = {stream.callback,token,wom_close,0};
            // Idle registrations may point to freed guest storage. Retire
            // ownership without dereferencing any of those addresses.
            std::erase_if(headers,[token](const auto& pair) { return pair.second.owner == token; });
            streams.erase(it);
            return 0;
        }
        if (name == "waveOutPause") { stream.paused = true; return 0; }
        if (name == "waveOutReset" || name == "waveOutRestart") {
            stream.paused = false;
            if (name == "waveOutReset") {
                stream.position = 0;
                for (auto& block : stream.queue) block.cancelled = true;
            }
        } else {
            const auto result = buffer(name,c,stream);
            if (result || name != "waveOutWrite") return result;
        }
        if (!stream.delivering && !stream.paused && !stream.queue.empty()) drain = token;
        return 0;
    }

    // Complete one block before its callback. A callback can requeue the
    // same header, reset, pause, or even close the device. Always look up
    // the token again afterwards. The outer caller drains reentrant writes
    // iteratively, so a refilling callback cannot exhaust the host stack.
    void advance(Memory& memory, Va& drain, Notice& notice) {
        const auto it = streams.find(drain);
        if (it == streams.end()) { drain = 0; return; }
        auto& stream = it->second;
        stream.delivering = false;
        if (stream.queue.empty() || (stream.paused && !stream.queue.front().cancelled)) {
            drain = 0;
            return;
        }
        const auto& block = stream.queue.front();
        memory.write(block.header+offsetof(Header,flags),prepared | done);
        if (!block.cancelled) {
            consume(totals,block.pcm);
            stream.position += block.pcm.size();
        }
        queued_frames -= block.pcm.size();
        headers.at(block.header).queued = false;
        notice = {stream.callback,drain,wom_done,block.header};
        stream.queue.pop_front();
        stream.delivering = true;
    }
};

Multimedia::Multimedia() : impl_(std::make_unique<Impl>()) {}
Multimedia::~Multimedia() = default;

bool Multimedia::supports(Name name) {
    constexpr Name exports[]{
        "waveOutGetNumDevs","waveInGetNumDevs","waveOutGetDevCapsA","waveOutGetDevCapsW",
        "waveOutOpen","waveOutGetID","waveOutPrepareHeader","waveOutWrite","waveOutUnprepareHeader",
        "waveOutGetPosition","waveOutPause","waveOutRestart","waveOutReset","waveOutClose",
        "waveOutGetErrorTextA","waveOutGetErrorTextW","timeGetDevCaps","timeBeginPeriod","timeEndPeriod"
    };
    return std::ranges::find(exports,name) != std::end(exports) ||
           std::ranges::find(absent_devices,name) != std::end(absent_devices);
}

std::optional<Va> Multimedia::dispatch(Name name, Call& c) {
    if (!supports(name)) return std::nullopt;
    Va drain{};
    do {
        Notice notice;
        try {
            std::lock_guard lock(impl_->mutex);
            if (!drain) {
                if (auto result = impl_->start(name,c,notice,drain)) return result;
            }
            if (drain) impl_->advance(c.memory,drain,notice);
        } catch (const MemoryFault&) {
            return name == "timeGetDevCaps" ? timer_error : invalid_param;
        } catch (const std::bad_alloc&) {
            return no_memory;
        }
        // Never translate faults raised *inside* guest code to MMRESULTs.
        // No mutex, host references to queue entries or guest views survive.
        if (notice.callback.target) {
            try {
                c.callback(notice.callback.target,std::array<Va,5>{
                    notice.handle,notice.message,notice.callback.instance,notice.header,0});
            } catch (...) {
                std::lock_guard lock(impl_->mutex);
                if (auto it = impl_->streams.find(drain); it != impl_->streams.end())
                    it->second.delivering = false;
                throw;
            }
        }
    } while (drain);
    return 0;
}

MultimediaStats Multimedia::stats() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->totals;
}

} // namespace transmute::win64
