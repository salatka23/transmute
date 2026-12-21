#include "win64/media/avi.hpp"
#include "win64/media/guest_file.hpp"
#include "win64/media/wave.hpp"

#include <algorithm>
#include <cmath>

// The rest of winmm: timers, PlaySound, installable drivers, joysticks.
namespace transmute::win64::media {
namespace {

// ---- Timers ------------------------------------------------------------

constexpr Dword timer_error = 97, max_period = 1'000'000;

struct Timer {
    Dword id{}, delay{}, flags{};
    Va target{}, user{};
    double due{};
    Va thread{}; // running the callback
};

struct Timers : State {
    std::map<Dword, Dword> periods;
    std::vector<std::shared_ptr<Timer>> active;
    Dword serial{};
    Va wake{}, idle{}; // auto-reset; manual: no callback is running
};

Va timeGetDevCaps(Context& x) {
    try {
        if (x.u32(1) < 8 || !x.put(0, std::array<Dword, 2>{1, max_period})) return timer_error;
    } catch (const MemoryFault&) { return timer_error; }
    return 0;
}
// Guest time already has a resolution of a millisecond. Requests nest.
Va timeBeginPeriod(Context& x) {
    const auto period = x.u32(0);
    if (!period || period > max_period) return timer_error;
    ++x.core.state<Timers>().periods[period];
    return 0;
}
Va timeEndPeriod(Context& x) {
    auto& periods = x.core.state<Timers>().periods;
    const auto it = periods.find(x.u32(0));
    if (it == periods.end()) return timer_error;
    if (!--it->second) periods.erase(it);
    return 0;
}

void run_timers(Context& x) {
    x.kernel("SetThreadPriority", std::int64_t(-2), 15); // TIME_CRITICAL, as programs expect of the callback
    auto& s = x.core.state<Timers>();
    const auto self = x.kernel("GetCurrentThreadId");
    while (!x.call.stopping()) {
        std::shared_ptr<Timer> next;
        for (const auto& t : s.active)
            if (!next || t->due < next->due) next = t;
        const auto left = next ? next->due - now_seconds() : 0;
        if (!next || left > 0) {
            x.wait(s.wake, next ? Dword(std::ceil(left * 1000)) : infinite);
            continue;
        }
        if (next->flags & 1) { // TIME_PERIODIC
            next->due += next->delay / 1000.0;
            // Events that were missed are made up for, but not without end.
            if (now_seconds() - next->due > 1) next->due = now_seconds();
        }
        next->thread = self;
        x.reset_event(s.idle);
        switch (next->flags & 0x30) {
        case 0x10: x.set_event(next->target); break;
        case 0x20: x.kernel("PulseEvent", next->target); break;
        default: x.guest(next->target, {next->id, 0, next->user, 0, 0}); break;
        }
        next->thread = 0;
        if (!(next->flags & 1)) std::erase(s.active, next); // could be killed until here
        x.set_event(s.idle);
    }
}

Va timeSetEvent(Context& x) {
    const auto delay = x.u32(0);
    if (!delay || delay > max_period || !x.arg(2)) return 0;
    auto& s = x.core.state<Timers>();
    if (s.active.size() >= 16) return 0;
    if (!s.wake) {
        s.wake = x.make_event(false);
        s.idle = x.make_event(true, true);
        x.close(x.spawn(run_timers));
    }
    auto t = std::make_shared<Timer>();
    // The low bits differ among the timers that exist; an identifier is not
    // used again soon.
    t->id = ++s.serial * 16 + 1;
    t->delay = delay;
    t->flags = x.u32(4);
    t->target = x.arg(2);
    t->user = x.arg(3);
    t->due = now_seconds() + delay / 1000.0;
    s.active.push_back(t);
    x.set_event(s.wake);
    return t->id;
}

Va timeKillEvent(Context& x) {
    auto& s = x.core.state<Timers>();
    const auto it = std::ranges::find(s.active, x.u32(0), [](const auto& t) { return t->id; });
    if (it == s.active.end()) return timer_error;
    const auto t = *it;
    s.active.erase(it);
    if (t->flags & 0x100 && t->thread && t->thread != x.kernel("GetCurrentThreadId")) // TIME_KILL_SYNCHRONOUS
        while (t->thread && !x.call.stopping()) x.wait(s.idle, 100);
    x.set_event(s.wake);
    return 0;
}

Va timeGetSystemTime(Context& x) {
    if (!x.arg(0) || x.u32(1) < 12) return timer_error;
    x.memory.write(x.arg(0), std::array<Dword, 2>{1, Dword(x.system("winmm.dll", "timeGetTime"))}); // TIME_MS
    return 0;
}

// ---- PlaySound ---------------------------------------------------------

struct Playing {
    Sound sound;
    bool loop{}, stopped{};
    Va wake{};
};
struct Sounds : State { std::shared_ptr<Playing> current; };

// Plays on this thread until the end or until stopped.
void play_sound(Context& x, const std::shared_ptr<Playing>& p) {
    double due = now_seconds();
    do {
        if (!x.core.instant_audio) {
            due += double(p->sound.pcm.size()) / p->sound.rate;
            for (double left; !p->stopped && !x.call.stopping() && (left = due - now_seconds()) > 0;)
                x.wait(p->wake, Dword(std::ceil(left * 1000)));
        } else if (p->loop && !p->stopped) {
            x.wait(p->wake, 1);
        }
        if (!p->stopped) x.core.state<AudioOutput>().play(p->sound.pcm);
    } while (p->loop && !p->stopped && !x.call.stopping());
    if (auto& current = x.core.state<Sounds>().current; current == p) current.reset();
    x.close(p->wake);
}

std::optional<Sound> read_sound(std::span<const Byte> file) {
    avi::Stream s;
    const auto in = [&](std::uint64_t at, std::span<Byte> out) -> std::size_t {
        if (at >= file.size()) return 0;
        const auto n = std::min<std::size_t>(out.size(), file.size() - at);
        std::copy_n(file.begin() + at, n, out.begin());
        return n;
    };
    if (!avi::read_wave(in, file.size(), s) || s.chunks.empty() || s.format.size() < 16) return {};
    const auto& c = s.chunks.front();
    if (c.offset > file.size()) return {};
    return decode_sound(Wave::parse(s.format), file.subspan(c.offset, std::min<std::size_t>(c.size, file.size() - c.offset)));
}

std::optional<Sound> sound_file(Context& x, const std::u16string& name) {
    // Looked for as the loader would: here, in the system folders, on PATH.
    Scratch text(x, 2 * name.size() + 2 + 8 + 2 * 1024);
    x.memory.write(text, name.c_str(), 2 * name.size() + 2);
    x.memory.write(text + 2 * name.size() + 2, u".wav", 10);
    const Va found = (text + 2 * name.size() + 2 + 10 + 7) & ~Va{7};
    if (!Dword(x.kernel("SearchPathW", 0, text, text + 2 * name.size() + 2, 1000, found, 0))) return {};
    GuestFile file;
    if (!file.open(x, x.text(found, true), GuestFile::read, 1, GuestFile::open_existing)) return {};
    const auto bytes = file.bytes(x, 0, std::min<std::uint64_t>(file.size(x), 256 << 20));
    file.close(x);
    return read_sound(bytes);
}

// The file a system event is given in the registry.
std::u16string sound_alias(Context& x, const std::u16string& alias) {
    const auto key = u"AppEvents\\Schemes\\Apps\\.Default\\" + alias + u"\\.Current";
    Scratch cell(x, 2 * key.size() + 32 + 2 * 1024);
    x.memory.write(cell + 16, key.c_str(), 2 * key.size() + 2);
    if (Dword(x.system("advapi32.dll", "RegOpenKeyExW", 0xffffffff80000001, cell + 16, 0, 0x20019, Va(cell)))) return {};
    const auto handle = x.memory.read<Va>(cell);
    const Va text = cell + 2 * key.size() + 24;
    x.memory.write<Dword>(cell + 8, 2000);
    const auto error = Dword(x.system("advapi32.dll", "RegQueryValueExW", handle, 0, 0, 0, text, cell + 8));
    x.system("advapi32.dll", "RegCloseKey", handle);
    return error ? std::u16string{} : x.text(text, true);
}

Va play(Context& x, Va sound, Va module, Dword flags, bool wide) {
    constexpr Dword async = 1, no_default = 2, memory = 4, loop = 8, no_stop = 0x10, purge = 0x40, alias = 0x10000, filename = 0x20000,
                    resource = 0x40000, alias_id = 0x100000;
    auto& s = x.core.state<Sounds>();
    if (flags & no_stop && s.current) return 0;
    if (s.current) {
        s.current->stopped = true;
        x.set_event(s.current->wake);
        s.current.reset();
    }
    if (!sound || flags & purge) return 1;
    std::optional<Sound> found;
    if (flags & resource) {
        Scratch kind(x, 16);
        x.memory.write(kind, u"WAVE", 10);
        const auto find = !wide && sound > 0xffff ? [&] {
            const auto name = x.text(sound, false);
            Scratch text(x, 2 * name.size() + 2);
            x.memory.write(text, name.c_str(), 2 * name.size() + 2);
            return x.kernel("FindResourceW", module, text, kind);
        }() : x.kernel("FindResourceW", module, sound, kind);
        const auto size = find ? Dword(x.kernel("SizeofResource", module, find)) : 0;
        const auto data = size ? x.kernel("LockResource", x.kernel("LoadResource", module, find)) : 0;
        if (data) found = read_sound(read_array<Byte>(x.memory, data, size));
    } else if (flags & memory) {
        const auto riff = x.memory.read<std::array<Dword, 2>>(sound);
        if (riff[0] == fourcc('R', 'I', 'F', 'F') && riff[1] < 256u << 20) found = read_sound(read_array<Byte>(x.memory, sound, riff[1] + 8));
    } else {
        std::u16string name;
        if ((flags & (alias | alias_id)) == (alias | alias_id) && sound <= 0xffff) {
            // sndAlias('S', '*') and so on
            const std::pair<Word, std::u16string_view> events[]{
                {'S' | '*' << 8, u"SystemAsterisk"}, {'S' | '?' << 8, u"SystemQuestion"}, {'S' | 'H' << 8, u"SystemHand"},
                {'S' | 'E' << 8, u"SystemExit"}, {'S' | 'S' << 8, u"SystemStart"}, {'S' | 'W' << 8, u"SystemWelcome"},
                {'S' | '!' << 8, u"SystemExclamation"}, {'S' | 'D' << 8, u"SystemDefault"}};
            for (const auto& [id, event] : events) if (id == sound) name = event;
        } else {
            if (sound <= 0xffff) return 0;
            name = x.text(sound, wide);
        }
        if (!(flags & filename) && !name.empty())
            if (const auto file = sound_alias(x, name); !file.empty()) found = sound_file(x, file);
        if (!found && !name.empty()) found = sound_file(x, name);
        if (!found && !(flags & no_default))
            if (const auto file = sound_alias(x, u".Default"); !file.empty()) found = sound_file(x, file);
    }
    if (!found || !found->rate) return 0;
    auto p = std::make_shared<Playing>();
    p->sound = std::move(*found);
    p->loop = flags & loop && flags & async;
    p->wake = x.make_event(false);
    s.current = p;
    if (flags & async) x.close(x.spawn([p](Context& c) { play_sound(c, p); }));
    else play_sound(x, p);
    return 1;
}
template<bool Wide> Va PlaySound(Context& x) { return play(x, x.arg(0), x.arg(1), x.u32(2), Wide); }
template<bool Wide> Va sndPlaySound(Context& x) { return play(x, x.arg(0), 0, x.u32(1) & 0x13001f, Wide); }

// ---- Installable drivers -----------------------------------------------

struct Driver {
    Va module{}, procedure{}, id{};
};
struct Drivers : State {
    std::map<Va, Driver> open;
    Va next{0x44520000};
};

Va send(Context& x, const Driver& d, Va handle, Dword message, Va first, Va second) {
    return x.guest(d.procedure, {d.id, handle, message, first, second});
}
bool close_driver(Context& x, Va handle, Va first, Va second) {
    auto& open = x.core.state<Drivers>().open;
    const auto it = open.find(handle);
    if (it == open.end()) return false;
    const auto d = it->second;
    send(x, d, handle, 4, first, second); // DRV_CLOSE
    open.erase(handle);
    const bool last = std::ranges::none_of(open, [&](const auto& o) { return o.second.module == d.module; });
    if (last) {
        send(x, d, handle, 5, 0, 0); // DRV_DISABLE
        send(x, d, handle, 6, 0, 0); // DRV_FREE
    }
    x.kernel("FreeLibrary", d.module);
    return true;
}

Va OpenDriver(Context& x) {
    if (!x.arg(0)) return 0;
    const auto name = x.text(x.arg(0), true), section = x.arg(1) ? x.text(x.arg(1), true) : u"Drivers32";
    const auto parameter = x.arg(2);
    Scratch cell(x, 4096);
    const Va key = cell, value = cell + 1024, file = cell + 2048;
    if (name.size() > 500 || section.size() > 500) return 0;
    x.memory.write(key, section.c_str(), 2 * section.size() + 2);
    x.memory.write(value, name.c_str(), 2 * name.size() + 2);
    x.memory.write(file + 1024, u"system.ini", 22);
    // An entry of the section, or a file name.
    if (!Dword(x.kernel("GetPrivateProfileStringW", key, value, value, file, 500, file + 1024))) return 0;
    auto path = x.text(file, true);
    std::u16string rest;
    if (const auto space = path.find(u' '); space != path.npos) { rest = path.substr(space + 1); path.resize(space); }
    x.memory.write(file, path.c_str(), 2 * path.size() + 2);
    Driver d;
    d.module = x.kernel("LoadLibraryW", file);
    if (!d.module) return 0;
    x.memory.write(key, "DriverProc", 11);
    d.procedure = x.kernel("GetProcAddress", d.module, key);
    auto& s = x.core.state<Drivers>();
    const auto handle = s.next += 16;
    const bool first = std::ranges::none_of(s.open, [&](const auto& o) { return o.second.module == d.module; });
    if (d.procedure && (!first || send(x, d, handle, 1, 0, 0))) { // DRV_LOAD
        if (first) send(x, d, handle, 2, 0, 0); // DRV_ENABLE
        x.memory.write(value, rest.c_str(), 2 * rest.size() + 2);
        d.id = send(x, d, handle, 3, value, parameter); // DRV_OPEN
    }
    if (!d.id) {
        x.kernel("FreeLibrary", d.module);
        return 0;
    }
    s.open[handle] = d;
    return handle;
}
Va CloseDriver(Context& x) { return close_driver(x, x.arg(0), x.arg(1), x.arg(2)); }
Va SendDriverMessage(Context& x) {
    const auto& open = x.core.state<Drivers>().open;
    const auto it = open.find(x.arg(0));
    if (it == open.end()) return 0;
    const auto d = it->second;
    return send(x, d, x.arg(0), x.u32(1), x.arg(2), x.arg(3));
}
Va GetDriverModuleHandle(Context& x) {
    const auto& open = x.core.state<Drivers>().open;
    const auto it = open.find(x.arg(0));
    return it == open.end() ? 0 : it->second.module;
}
Va DefDriverProc(Context& x) {
    const auto message = x.u32(2);
    return message == 1 || message == 6 || message == 2 || message == 5; // LOAD, FREE, ENABLE, DISABLE
}
Va DriverCallback(Context& x) {
    const auto kind = (x.u32(1) & 7) << 16; // DCB_ to CALLBACK_
    if (!x.arg(0) || !kind) return 0;
    notify(x, kind, x.arg(0), x.arg(2), x.u32(3), x.arg(4), x.arg(5), x.arg(6));
    return 1;
}

// ---- Joysticks: none ---------------------------------------------------

constexpr Dword joy_unplugged = 167, joy_parameters = 165;
Va none(Context&) { return 0; }
Va unplugged(Context&) { return joy_unplugged; }
Va no_joystick(Context& x) { return x.arg(0) != ~Va{0} && x.u32(0) >= 16 ? joy_parameters : mm_no_driver; }
Va joyGetPos(Context& x) { return !x.arg(1) ? mm_bad_param : x.u32(0) >= 16 ? joy_parameters : joy_unplugged; }
Va joyGetPosEx(Context& x) {
    if (!x.arg(1)) return mm_bad_param;
    return x.u32(0) >= 16 || x.memory.read<Dword>(x.arg(1)) < 52 ? joy_parameters : joy_unplugged;
}

// ---- Leftovers ---------------------------------------------------------

Va mmsystemGetVersion(Context&) { return 0x30a; }
Va mmGetCurrentTask(Context& x) { return Dword(x.kernel("GetCurrentThreadId")); }
Va mmTaskSignal(Context& x) { return x.user("PostThreadMessageW", x.arg(0), 0x400, 0, 0); }
Va mmTaskYield(Context& x) { x.sleep(0); return 0; }

} // namespace

#define MM(name) {"winmm.dll", #name, name}
#define MMA(name, function) {"winmm.dll", #name, function}
std::span<const Export> winmm_exports() {
    static constexpr Export exports[] = {
        MM(timeGetDevCaps), MM(timeBeginPeriod), MM(timeEndPeriod), MM(timeSetEvent), MM(timeKillEvent), MM(timeGetSystemTime),
        {"winmm.dll", "PlaySoundA", PlaySound<false>}, {"winmm.dll", "PlaySoundW", PlaySound<true>},
        {"winmm.dll", "PlaySound", PlaySound<false>, 2},
        {"winmm.dll", "sndPlaySoundA", sndPlaySound<false>}, {"winmm.dll", "sndPlaySoundW", sndPlaySound<true>},
        MM(OpenDriver), MM(CloseDriver), MM(SendDriverMessage), MM(GetDriverModuleHandle), MMA(DrvGetModuleHandle, GetDriverModuleHandle),
        MM(DefDriverProc), MM(DriverCallback),
        MMA(joyGetNumDevs, none), MMA(joyGetDevCapsA, no_joystick), MMA(joyGetDevCapsW, no_joystick), MM(joyGetPos), MM(joyGetPosEx),
        MMA(joyGetThreshold, unplugged), MMA(joySetThreshold, unplugged), MMA(joySetCapture, unplugged), MMA(joyReleaseCapture, none),
        MMA(joyConfigChanged, none),
        MM(mmsystemGetVersion), MM(mmGetCurrentTask), MM(mmTaskSignal), MM(mmTaskYield),
    };
    return exports;
}

} // namespace transmute::win64::media
