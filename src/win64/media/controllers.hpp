#pragma once

#include "win64/media/core.hpp"

#include <chrono>

// Game controllers with the buttons and axes of an Xbox pad, which XInput,
// DirectInput and the joystick functions of winmm show to programs. None are
// connected unless the runner was told where to look: on the host, through
// GameController.framework, or in a file that a test writes.
namespace transmute::win64::media {

struct Pad {
    enum : Word {
        up = 1, down = 2, left = 4, right = 8, start = 0x10, back = 0x20, left_stick = 0x40, right_stick = 0x80,
        left_shoulder = 0x100, right_shoulder = 0x200, guide = 0x400, a = 0x1000, b = 0x2000, x = 0x4000, y = 0x8000
    };
    Word buttons{};
    Byte left_trigger{}, right_trigger{};
    std::int16_t lx{}, ly{}, rx{}, ry{}; // up and right are positive
    bool operator==(const Pad&) const = default;
};
static_assert(sizeof(Pad) == 12); // XINPUT_GAMEPAD

struct Controllers : State {
    static constexpr unsigned slots = 4;
    struct Slot {
        bool connected{}, wired{true}, motors{};
        Dword charge{3}; // from 0 to 3
        Pad pad;
        Dword changes{};
    };
    // What the controllers do now.
    const std::array<Slot, slots>& read(Context& x);
    void rumble(Context& x, unsigned slot, Word left, Word right);
private:
    std::array<Slot, slots> now_;
    std::string text_; // of the file, when it was read last
    void read_file(const std::string& path);
};

// The controllers of the Mac. Sees new ones within a second.
void read_host_controllers(std::array<Controllers::Slot, Controllers::slots>& out);

} // namespace transmute::win64::media
