#include "win64/media/controllers.hpp"

#import <GameController/GameController.h>

// Only programs that ask for controllers get here, and only when the runner
// was told to use those of the host.
#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64::media {
namespace {

std::int16_t axis(float v) { return std::int16_t(std::lround(std::clamp(v, -1.f, 1.f) * 32767.f)); }
Byte trigger(float v) { return Byte(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); }

} // namespace

void read_host_controllers(std::array<Controllers::Slot, Controllers::slots>& out) {
    @autoreleasepool {
        // A controller keeps its slot while it is connected.
        static std::array<GCController*, Controllers::slots> known;
        static std::chrono::steady_clock::time_point next;
        static dispatch_queue_t queue;
        const auto now = std::chrono::steady_clock::now();
        if (!queue) {
            queue = dispatch_queue_create("transmute.controllers", DISPATCH_QUEUE_SERIAL);
            // The guest's windows need not be those of this process.
            if (@available(macOS 11.3, *)) [TM_CLASS(GameController, GCController) setShouldMonitorBackgroundEvents:YES];
        }
        if (now >= next) {
            next = now + std::chrono::seconds(1);
            NSArray<GCController*>* all = [TM_CLASS(GameController, GCController) controllers];
            for (auto& c : known) if (c && ![all containsObject:c]) c = nil;
            for (GCController* c in all) {
                if (!c.extendedGamepad || std::ranges::find(known, c) != known.end()) continue;
                const auto free = std::ranges::find(known, static_cast<GCController*>(nil));
                if (free == known.end()) break;
                c.handlerQueue = queue;
                *free = c;
            }
        }
        for (unsigned i = 0; i < Controllers::slots; ++i) {
            auto& s = out[i];
            GCExtendedGamepad* g = known[i].extendedGamepad;
            s = {};
            if (!g) continue;
            s.connected = true;
            s.wired = false;
            if (GCDeviceBattery* battery = known[i].battery; battery && battery.batteryState != GCDeviceBatteryStateUnknown)
                s.charge = Dword(std::clamp(battery.batteryLevel * 4.f, 0.f, 3.f));
            const auto set = [&](GCControllerButtonInput* b, Word bit) { if (b.pressed) s.pad.buttons |= bit; };
            set(g.dpad.up, Pad::up); set(g.dpad.down, Pad::down); set(g.dpad.left, Pad::left); set(g.dpad.right, Pad::right);
            set(g.buttonMenu, Pad::start); set(g.buttonOptions, Pad::back); set(g.buttonHome, Pad::guide);
            set(g.leftThumbstickButton, Pad::left_stick); set(g.rightThumbstickButton, Pad::right_stick);
            set(g.leftShoulder, Pad::left_shoulder); set(g.rightShoulder, Pad::right_shoulder);
            set(g.buttonA, Pad::a); set(g.buttonB, Pad::b); set(g.buttonX, Pad::x); set(g.buttonY, Pad::y);
            s.pad.left_trigger = trigger(g.leftTrigger.value);
            s.pad.right_trigger = trigger(g.rightTrigger.value);
            s.pad.lx = axis(g.leftThumbstick.xAxis.value);
            s.pad.ly = axis(g.leftThumbstick.yAxis.value);
            s.pad.rx = axis(g.rightThumbstick.xAxis.value);
            s.pad.ry = axis(g.rightThumbstick.yAxis.value);
        }
    }
}

} // namespace transmute::win64::media
