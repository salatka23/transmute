#pragma once

#include "win64/gui/desktop.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace transmute::win64::desktop {

// The display arm of the public Win64 DEVMODE union is 16 bytes. The
// printer fields and form name which follow it are unused on this adapter.
template<class Char>
struct DeviceMode {
    Char name[32]{};
    std::uint16_t spec{0x401}, driver{0x401}, size{}, extra{};
    std::uint32_t fields{};
    int x{}, y{};
    std::uint32_t rotation{}, output{};
    std::uint16_t printer[5]{};
    Char form[32]{};
    std::uint16_t pixels{};
    std::uint32_t bits{}, width{}, height{}, flags{}, rate{}, tail[8]{};

    static bool valid_size(unsigned size) {
        // The two older versions stop before the ICM and panning fields.
        return size == sizeof(DeviceMode) || size == sizeof(DeviceMode) - 8 ||
               size == offsetof(DeviceMode, tail);
    }
};

template<class Char>
struct Device {
    std::uint32_t size{};
    Char name[32]{}, description[128]{};
    std::uint32_t state{};
    Char id[128]{}, key[128]{};
};

static_assert(sizeof(DeviceMode<char>) == 156 && offsetof(DeviceMode<char>, bits) == 104);
static_assert(sizeof(DeviceMode<char16_t>) == 220 && offsetof(DeviceMode<char16_t>, bits) == 168);
static_assert(sizeof(Device<char>) == 424 && offsetof(Device<char>, state) == 164);
static_assert(sizeof(Device<char16_t>) == 840 && offsetof(Device<char16_t>, state) == 324);

template<class Char, std::size_t N, std::size_t M>
void label(Char (&target)[N], const char (&source)[M]) {
    static_assert(M <= N);
    std::copy_n(source, M, target);
}

// The supported modes do not depend on host hardware or change order when
// an application switches resolution. All use the same progressive scan,
// refresh rate, origin, depth and landscape orientation.
struct Display {
    using Rect = offscreen::Rect;
    using Word = std::uint32_t;
    static constexpr Rect modes[]{
        screen, {0,0,1600,900}, {0,0,1366,768}, {0,0,1280,1024},
        {0,0,1280,720}, {0,0,1024,768}, {0,0,800,600}, {0,0,640,480}
    };
    static bool valid(Rect mode) {
        return std::ranges::find(modes, mode) != std::end(modes);
    }

    Rect active{screen}, saved{screen};
    bool initialized{};

    static bool supports(std::string_view name) {
        constexpr std::string_view names[]{
            "EnumDisplayDevicesA", "EnumDisplayDevicesW", "EnumDisplaySettingsA", "EnumDisplaySettingsW",
            "EnumDisplaySettingsExA", "EnumDisplaySettingsExW", "ChangeDisplaySettingsA", "ChangeDisplaySettingsW",
            "ChangeDisplaySettingsExA", "ChangeDisplaySettingsExW"
        };
        return std::ranges::find(names, name) != std::end(names);
    }

    // All following values are Win32 LONG results, returned in EAX.
    static constexpr Word failed = Word(-1), bad_mode = Word(-2), not_updated = Word(-3),
                          bad_flags = Word(-4), bad_parameter = Word(-5);
    static constexpr Word update = 1, test = 2, fullscreen = 4, global = 8, primary = 16,
                          no_reset = 0x10000000, reset = 0x40000000;
    static constexpr Word position = 0x20, orientation = 0x80, bits = 0x40000, width = 0x80000,
                          height = 0x100000, flags = 0x200000, rate = 0x400000, fixed = 0x20000000;
    static constexpr Word fields = position | orientation | bits | width | height | flags | rate | fixed;

    // Compare only as far as the terminator of the one supported name. A
    // non-ASCII unit cannot match in either the UTF-8 or UTF-16 spelling.
    template<class Char>
    static bool match(Call& c, Va address) {
        if (!address) return true;
        for (char expected : adapter) {
            auto ch = c.memory.read<Char>(address);
            if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
            if (ch != expected) return false;
            address += sizeof(Char);
        }
        return true;
    }

    template<class Char>
    bool enumerate(std::string_view name, Call& c) const {
        const auto device = c.arg(0), target = c.arg(2);
        const auto index = Word(c.arg(1));
        if (!target || !match<Char>(c, device)) return false;
        if (name.starts_with("EnumDisplayDevices")) {
            Device<Char> record;
            if (index || (Word(c.arg(3)) & ~1u) || c.memory.read<Word>(target) != sizeof(record)) return false;
            record.size = sizeof(record);
            if (!device) {
                label(record.name, adapter);
                label(record.description, "Transmute Metal");
                label(record.id, "ROOT\\TRANSMUTE_DISPLAY\\0000");
                record.state = 5; // ATTACHED_TO_DESKTOP | PRIMARY_DEVICE
            } else {
                label(record.name, "\\\\.\\DISPLAY1\\Monitor0");
                label(record.description, "Transmute Virtual Monitor");
                if (Word(c.arg(3)) & 1) // EDD_GET_DEVICE_INTERFACE_NAME, GUID_DEVINTERFACE_MONITOR
                    label(record.id, "\\\\?\\DISPLAY#TMT0001#0000#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}");
                else label(record.id, "MONITOR\\TMT0001\\0000");
                record.state = 3; // ACTIVE | ATTACHED
            }
            c.memory.write(target, record);
            return true;
        }
        // EDS_RAWMODE and EDS_ROTATEDMODE expose no additional modes.
        if (name.starts_with("EnumDisplaySettingsEx") && (Word(c.arg(3)) & ~6u)) return false;
        Rect bounds;
        if (index == Word(-1)) bounds = active;
        else if (index == Word(-2)) bounds = saved;
        else if (index < std::size(modes)) bounds = modes[index];
        else return false;
        using Mode = DeviceMode<Char>;
        Mode mode;
        mode.size = c.memory.read<std::uint16_t>(target + offsetof(Mode, size));
        if (!Mode::valid_size(mode.size)) return false;
        label(mode.name, adapter);
        mode.fields = fields;
        mode.bits = depth;
        mode.width = bounds.right;
        mode.height = bounds.bottom;
        mode.rate = frequency;
        c.memory.write(target, &mode, mode.size);
        return true;
    }

    // Validate a complete request before changing any live state or writing
    // prefix preferences. Fields not selected in dmFields are immaterial.
    template<class Char>
    Word requested(Call& c, bool extended, Word options, Rect& target) const {
        if (options & ~(update | test | fullscreen | global | primary | no_reset | reset)) return bad_flags;
        if (((options & (global | no_reset)) && !(options & update)) ||
            ((options & no_reset) && (options & reset))) return bad_flags;
        if (extended && (c.arg(2) || c.arg(4) || !match<Char>(c, c.arg(0)))) return bad_parameter;
        const Va source = c.arg(extended ? 1 : 0);
        if (!source) {
            target = saved;
            return 0;
        }
        using Mode = DeviceMode<Char>;
        const auto size = c.memory.read<std::uint16_t>(source + offsetof(Mode, size));
        if (!Mode::valid_size(size)) return bad_parameter;
        Mode mode;
        c.memory.read(source, &mode, size);
        const Word use = mode.fields;
        if (mode.size != size || mode.extra || !use || (use & ~fields)) return bad_parameter;
        if (((use & position) && (mode.x || mode.y)) || ((use & orientation) && mode.rotation) ||
            ((use & fixed) && mode.output) || ((use & bits) && mode.bits != depth) ||
            ((use & flags) && mode.flags) || ((use & rate) && mode.rate > 1 && mode.rate != frequency))
            return bad_mode;
        target = active;
        if (use & width) target.right = int(mode.width);
        if (use & height) target.bottom = int(mode.height);
        return valid(target) ? 0 : bad_mode;
    }
};

// One process default with an optional override on the GUI thread. Window
// procedures run in the context in which their HWND was created.
struct Awareness {
    Va process{}, thread{};
    Va current() const { return thread ? thread : process ? process : Va(-1); }
    static bool valid(Va context) { return context >= Va(-5); }
    static int level(Va context) {
        if (!valid(context)) return -1;
        if (context == Va(-1) || context == Va(-5)) return 0;
        return context == Va(-2) ? 1 : 2;
    }
    static bool supports(std::string_view name) {
        constexpr std::string_view names[]{
            "SetProcessDPIAware", "IsProcessDPIAware", "SetProcessDpiAwarenessContext",
            "GetThreadDpiAwarenessContext", "SetThreadDpiAwarenessContext", "IsValidDpiAwarenessContext",
            "GetAwarenessFromDpiAwarenessContext", "AreDpiAwarenessContextsEqual"
        };
        return std::ranges::find(names, name) != std::end(names);
    }
    Va dispatch(std::string_view name, Call& c) {
        if (name == "IsProcessDPIAware") return level(process) > 0;
        if (name == "GetThreadDpiAwarenessContext") return current();
        const auto context = name == "SetProcessDPIAware" ? Va(-2) : c.arg(0);
        if (name == "GetAwarenessFromDpiAwarenessContext") return std::uint32_t(level(context));
        if (name == "IsValidDpiAwarenessContext") return valid(context);
        if (name == "AreDpiAwarenessContextsEqual") return valid(context) && context == c.arg(1);
        if (!valid(context)) { c.error(87); return 0; }
        if (name == "SetThreadDpiAwarenessContext") {
            const auto prior = current();
            thread = context;
            return prior;
        }
        if (process) { c.error(5); return 0; }
        process = context;
        return 1;
    }
    struct Scope {
        Awareness& state;
        Va prior;
        Scope(Awareness& a, Va context) : state(a), prior(std::exchange(a.thread, context)) {}
        ~Scope() { state.thread = prior; }
    };
};

} // namespace transmute::win64::desktop
