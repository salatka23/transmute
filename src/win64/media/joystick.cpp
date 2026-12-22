#include "win64/media/controllers.hpp"

// The joystick functions of winmm. Without controllers no slot exists.
namespace transmute::win64::media {
namespace {

constexpr Dword mm_no_driver = 6, mm_bad_param = 11, joy_parameters = 165, joy_cannot = 166, joy_unplugged = 167;
constexpr Dword joystick_slots = 16;

struct Position { Dword x, y, z, r, u, v, buttons, pressed, hat; };

template<class Char> struct JoyCaps {
    Word maker, product;
    Char name[32];
    Dword x_low, x_high, y_low, y_high, z_low, z_high, buttons, period_low, period_high;
    Dword r_low, r_high, u_low, u_high, v_low, v_high, caps, max_axes, axes, max_buttons;
    Char key[32], driver[260];
};
static_assert(sizeof(JoyCaps<char>) == 404 && sizeof(JoyCaps<char16_t>) == 728);

const Pad* pad(Context& x, Dword id) {
    if (id >= Controllers::slots) return nullptr;
    const auto& s = x.core.state<Controllers>().read(x)[id];
    return s.connected ? &s.pad : nullptr;
}

// An axis is from 0 to 65535, down and right.
Position position(const Pad& p) {
    const auto across = [](int v) { return Dword(v + 32768); };
    const auto down = [](int v) { return Dword(32767 - v); };
    Position at{across(p.lx), down(p.ly), Dword(32767 + (p.left_trigger - p.right_trigger) * 32768 / 255), down(p.ry), across(p.rx), 0, 0, 0, 0xffff};
    if (p.left_trigger == p.right_trigger) at.z = 32767;
    constexpr Word buttons[] = {Pad::a, Pad::b, Pad::x, Pad::y, Pad::left_shoulder, Pad::right_shoulder, Pad::back, Pad::start,
                                Pad::left_stick, Pad::right_stick};
    for (Dword i = 0; i < std::size(buttons); ++i) {
        if (!(p.buttons & buttons[i])) continue;
        at.buttons |= 1u << i;
        ++at.pressed;
    }
    constexpr Dword none = 0xffff;
    constexpr Dword directions[] = {none, 0, 18000, none, 27000, 31500, 22500, 27000, 9000, 4500, 13500, 9000, none, 0, 18000, none};
    at.hat = directions[p.buttons & 15];
    return at;
}

Va joyGetNumDevs(Context& x) { return x.core.controllers.empty() ? 0 : joystick_slots; }

template<class Char> Va joyGetDevCaps(Context& x) {
    const auto id = x.arg(0);
    if (id != ~Va{0} && Dword(id) >= joystick_slots) return joy_parameters;
    if (id == ~Va{0} || !pad(x, Dword(id))) return mm_no_driver;
    if (!x.arg(1)) return mm_bad_param;
    if (x.u32(2) != sizeof(JoyCaps<Char>)) return joy_parameters;
    JoyCaps<Char> c{0x45e, 0x28e, {}, 0, 65535, 0, 65535, 0, 65535, 10, 10, 1000, 0, 65535, 0, 65535, 0, 0,
                    1 | 2 | 4 | 0x10 | 0x20, 6, 5, 32, {}, {}}; // HASZ, HASR, HASU, HASPOV, POV4DIR
    const std::u16string_view name = u"Microsoft PC-joystick driver", key = u"DINPUT.DLL";
    std::copy(name.begin(), name.end(), c.name);
    std::copy(key.begin(), key.end(), c.key);
    x.memory.write(x.arg(1), c);
    return 0;
}

Va joyGetPos(Context& x) {
    if (!x.arg(1)) return mm_bad_param;
    if (x.u32(0) >= joystick_slots) return joy_parameters;
    const auto* p = pad(x, x.u32(0));
    if (!p) return joy_unplugged;
    const auto at = position(*p);
    x.put(1, std::array<Dword, 4>{at.x, at.y, at.z, at.buttons & 15});
    return 0;
}

Va joyGetPosEx(Context& x) {
    if (!x.arg(1)) return mm_bad_param;
    if (x.u32(0) >= joystick_slots) return joy_parameters;
    const auto* p = pad(x, x.u32(0));
    if (!p) return joy_unplugged;
    auto info = x.memory.read<std::array<Dword, 13>>(x.arg(1));
    if (info[0] < sizeof(info)) return joy_parameters;
    const auto at = position(*p);
    const auto flags = info[1];
    const Dword values[] = {at.x, at.y, at.z, at.r, at.u, at.v};
    for (Dword i = 0; i < 6; ++i) info[2 + i] = flags >> i & 1 ? values[i] : 0; // JOY_RETURNX to JOY_RETURNV
    info[8] = flags & 0x80 ? at.buttons : 0;
    info[9] = flags & 0x80 ? at.pressed : 0;
    info[10] = flags & 0x40 ? at.hat : 0;
    x.put(1, info);
    return 0;
}

struct Thresholds : State { std::array<Dword, joystick_slots> of{}; };
Va joyGetThreshold(Context& x) {
    if (x.u32(0) >= joystick_slots) return joy_parameters;
    if (!pad(x, x.u32(0))) return joy_unplugged;
    return x.put(1, x.core.state<Thresholds>().of[x.u32(0)]) ? 0 : mm_bad_param;
}
Va joySetThreshold(Context& x) {
    if (x.u32(0) >= joystick_slots) return joy_parameters;
    if (!pad(x, x.u32(0))) return joy_unplugged;
    if (x.u32(1) > 65535) return joy_parameters;
    x.core.state<Thresholds>().of[x.u32(0)] = x.u32(1);
    return 0;
}
// Messages about the position are not sent.
Va joySetCapture(Context& x) { return pad(x, x.u32(1)) ? joy_cannot : joy_unplugged; }
Va joyReleaseCapture(Context&) { return 0; }
Va joyConfigChanged(Context&) { return 0; }

} // namespace

#define JOY(name) {"winmm.dll", #name, name}
std::span<const Export> joystick_exports() {
    static constexpr Export exports[] = {
        JOY(joyGetNumDevs), {"winmm.dll", "joyGetDevCapsA", joyGetDevCaps<char>}, {"winmm.dll", "joyGetDevCapsW", joyGetDevCaps<char16_t>},
        JOY(joyGetPos), JOY(joyGetPosEx), JOY(joyGetThreshold), JOY(joySetThreshold), JOY(joySetCapture), JOY(joyReleaseCapture),
        JOY(joyConfigChanged)};
    return exports;
}

} // namespace transmute::win64::media
