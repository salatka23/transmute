#include "win64/media/controllers.hpp"

#include <algorithm>

// XInput. An empty slot answers ERROR_DEVICE_NOT_CONNECTED, which programs
// poll for.
namespace transmute::win64::media {
namespace {

constexpr Dword ok = 0, bad_arguments = 160, not_connected = 1167, nothing_new = 4306; // ERROR_EMPTY
constexpr Dword any_slot = 0xff;
constexpr std::int16_t left_dead = 7849, right_dead = 8689;
constexpr Dword trigger_threshold = 30;

struct Keystroke { Word key, character, flags; Byte user, code; };
static_assert(sizeof(Keystroke) == 8);
enum : Word { key_down = 1, key_up = 2, key_repeat = 4 };

struct Session : State {
    bool enabled{true};
    struct Keys {
        std::array<bool, 0x40> held{}; // from VK_PAD_A on
        Dword last{};                  // which of them repeats
        std::chrono::steady_clock::time_point again;
    };
    std::array<Keys, Controllers::slots> keys;
};

const Controllers::Slot* slot(Context& x, Dword n) {
    const auto& s = x.core.state<Controllers>().read(x)[n];
    return s.connected ? &s : nullptr;
}

Va get_state(Context& x, bool guide) {
    if (x.u32(0) >= Controllers::slots || !x.arg(1)) return bad_arguments;
    const auto* s = slot(x, x.u32(0));
    if (!s) return not_connected;
    auto pad = x.core.state<Session>().enabled ? s->pad : Pad{};
    if (!guide) pad.buttons &= Word(~Pad::guide);
    x.memory.write(x.arg(1), s->changes);
    x.memory.write(x.arg(1) + 4, pad);
    return ok;
}
Va state(Context& x) { return get_state(x, false); }
Va state_ex(Context& x) { return get_state(x, true); }

Va set_state(Context& x) {
    if (x.u32(0) >= Controllers::slots || !x.arg(1)) return bad_arguments;
    if (!slot(x, x.u32(0))) return not_connected;
    const auto speed = x.memory.read<std::array<Word, 2>>(x.arg(1));
    if (x.core.state<Session>().enabled) x.core.state<Controllers>().rumble(x, x.u32(0), speed[0], speed[1]);
    return ok;
}

struct Capabilities { Byte type, subtype; Word flags; Pad pad; Word left_motor, right_motor; };
static_assert(sizeof(Capabilities) == 20);
Capabilities abilities(const Controllers::Slot& s, bool tells_wireless) {
    Capabilities c{1, 1, Word(tells_wireless && !s.wired ? 2 : 0), {}, 0, 0}; // a gamepad
    c.pad = {0xf3ff, 255, 255, std::int16_t(0xffc0), std::int16_t(0xffc0), std::int16_t(0xffc0), std::int16_t(0xffc0)};
    if (s.motors) c.left_motor = c.right_motor = 255;
    return c;
}
template<bool Eighth> Va capabilities(Context& x) {
    if (x.u32(0) >= Controllers::slots || x.u32(1) > 1 || !x.arg(2)) return bad_arguments;
    const auto* s = slot(x, x.u32(0));
    if (!s) return not_connected;
    x.memory.write(x.arg(2), abilities(*s, Eighth));
    return ok;
}
Va capabilities_ex(Context& x) {
    if (x.u32(1) >= Controllers::slots || !x.arg(3)) return bad_arguments;
    const auto* s = slot(x, x.u32(1));
    if (!s) return not_connected;
    x.memory.write(x.arg(3), abilities(*s, true));
    x.memory.write(x.arg(3) + 20, std::array<Word, 6>{0x45e, 0x28e, 0x114, 0, 0, 0}); // vendor, product and version
    return ok;
}
Va battery(Context& x) {
    if (x.u32(0) >= Controllers::slots || !x.arg(2)) return bad_arguments;
    const auto* s = slot(x, x.u32(0));
    if (!s) return not_connected;
    std::array<Byte, 2> about{};                                    // a headset is not there
    if (!x.u32(1)) about = {Byte(s->wired ? 1 : 3), Byte(s->charge)}; // BATTERY_TYPE_WIRED, _NIMH
    x.memory.write(x.arg(2), about);
    return ok;
}

// Which virtual keys, from 0x5800 on, a controller holds down.
std::array<bool, 0x40> held(const Pad& pad) {
    std::array<bool, 0x40> v{};
    constexpr std::pair<Word, Byte> buttons[]{
        {Pad::a, 0}, {Pad::b, 1}, {Pad::x, 2}, {Pad::y, 3}, {Pad::right_shoulder, 4}, {Pad::left_shoulder, 5}, {Pad::up, 0x10}, {Pad::down, 0x11},
        {Pad::left, 0x12}, {Pad::right, 0x13}, {Pad::start, 0x14}, {Pad::back, 0x15}, {Pad::left_stick, 0x16}, {Pad::right_stick, 0x17}};
    for (const auto& [bit, key] : buttons) v[key] = pad.buttons & bit;
    v[6] = pad.left_trigger > trigger_threshold;
    v[7] = pad.right_trigger > trigger_threshold;
    const auto stick = [&](int h, int w, int dead, unsigned first) {
        const int column = w < -dead ? 0 : w > dead ? 2 : 1, row = h > dead ? 0 : h < -dead ? 2 : 1;
        constexpr int keys[3][3]{{4, 0, 5}, {3, -1, 2}, {7, 1, 6}}; // up left, up, up right; left, right; down left, down, down right
        if (keys[row][column] >= 0) v[first + unsigned(keys[row][column])] = true;
    };
    stick(pad.ly, pad.lx, left_dead, 0x20);
    stick(pad.ry, pad.rx, right_dead, 0x30);
    return v;
}
Va keystroke(Context& x) {
    const auto wanted = x.u32(0);
    if ((wanted >= Controllers::slots && wanted != any_slot) || !x.arg(2)) return bad_arguments;
    auto& session = x.core.state<Session>();
    const auto now = std::chrono::steady_clock::now();
    bool any = false;
    for (Dword n = 0; n < Controllers::slots; ++n) {
        if (wanted != any_slot && wanted != n) continue;
        const auto* s = slot(x, n);
        auto& keys = session.keys[n];
        any |= s != nullptr;
        const auto next = s && session.enabled ? held(s->pad) : std::array<bool, 0x40>{};
        const auto tell = [&](Dword key, Word flags) {
            x.memory.write(x.arg(2), Keystroke{Word(0x5800 + key), 0, flags, Byte(n), 0});
            return ok;
        };
        for (Dword key = 0; key < next.size(); ++key) {
            if (next[key] == keys.held[key]) continue;
            keys.held[key] = next[key];
            if (!next[key]) {
                if (keys.last == key) keys.again = {};
                return tell(key, key_up);
            }
            keys.last = key;
            keys.again = now + std::chrono::milliseconds(400);
            return tell(key, key_down);
        }
        if (keys.again != std::chrono::steady_clock::time_point{} && now >= keys.again) {
            keys.again = now + std::chrono::milliseconds(100);
            return tell(keys.last, key_down | key_repeat);
        }
    }
    return any ? nothing_new : not_connected;
}

// Nobody plugged a headset in.
Va sound_devices(Context& x) {
    if (x.u32(0) >= Controllers::slots || !x.arg(1) || !x.arg(2)) return bad_arguments;
    if (!slot(x, x.u32(0))) return not_connected;
    x.put(1, null_guid);
    x.put(2, null_guid);
    return ok;
}
Va audio_ids(Context& x) {
    if (x.u32(0) >= Controllers::slots) return bad_arguments;
    if (!slot(x, x.u32(0))) return not_connected;
    for (const unsigned i : {1u, 3u}) {
        if (x.arg(i) && x.arg(i + 1) && x.memory.read<Dword>(x.arg(i + 1))) x.memory.write<char16_t>(x.arg(i), 0);
        x.put(i + 1, Dword(0));
    }
    return ok;
}
// Waiting for the guide button and switching off are up to the driver.
Va other(Context& x) { return x.u32(0) >= Controllers::slots ? bad_arguments : slot(x, x.u32(0)) ? Dword(50) : not_connected; } // ERROR_NOT_SUPPORTED
Va enable(Context& x) {
    auto& session = x.core.state<Session>();
    if (session.enabled && !x.u32(0))
        for (Dword n = 0; n < Controllers::slots; ++n)
            if (slot(x, n)) x.core.state<Controllers>().rumble(x, n, 0, 0);
    session.enabled = x.u32(0);
    return 0;
}

constexpr Name v1 = "xinput1_1.dll", v2 = "xinput1_2.dll", v3 = "xinput1_3.dll", v4 = "xinput1_4.dll", v9 = "xinput9_1_0.dll";
constexpr auto capable = capabilities<false>;
constexpr Export exports[] = {
    {v1, "XInputGetState", state, 2}, {v1, "XInputSetState", set_state, 3}, {v1, "XInputGetCapabilities", capable, 4},
    {v1, "XInputEnable", enable, 5}, {v1, "XInputGetDSoundAudioDeviceGuids", sound_devices, 6},

    {v2, "XInputGetState", state, 2}, {v2, "XInputSetState", set_state, 3}, {v2, "XInputGetCapabilities", capable, 4},
    {v2, "XInputEnable", enable, 5}, {v2, "XInputGetDSoundAudioDeviceGuids", sound_devices, 6},

    {v3, "XInputGetState", state, 2}, {v3, "XInputSetState", set_state, 3}, {v3, "XInputGetCapabilities", capable, 4},
    {v3, "XInputEnable", enable, 5}, {v3, "XInputGetDSoundAudioDeviceGuids", sound_devices, 6},
    {v3, "XInputGetBatteryInformation", battery, 7}, {v3, "XInputGetKeystroke", keystroke, 8},
    // Exported by number only: the state with the guide button, waiting for
    // that button, cancelling the wait and switching a controller off.
    {v3, "#100", state_ex, 100}, {v3, "#101", other, 101}, {v3, "#102", other, 102}, {v3, "#103", other, 103},

    {v4, "XInputGetState", state, 2}, {v4, "XInputSetState", set_state, 3}, {v4, "XInputGetCapabilities", capabilities<true>, 4},
    {v4, "XInputEnable", enable, 5}, {v4, "XInputGetBatteryInformation", battery, 7},
    {v4, "XInputGetKeystroke", keystroke, 8}, {v4, "XInputGetAudioDeviceIds", audio_ids, 10},
    {v4, "#100", state_ex, 100}, {v4, "#101", other, 101}, {v4, "#102", other, 102}, {v4, "#103", other, 103},
    {v4, "#108", capabilities_ex, 108},

    {v9, "XInputGetCapabilities", capable, 2}, {v9, "XInputGetDSoundAudioDeviceGuids", sound_devices, 3},
    {v9, "XInputGetState", state, 4}, {v9, "XInputSetState", set_state, 5},
};

} // namespace

std::span<const Export> xinput_exports() { return exports; }

} // namespace transmute::win64::media
