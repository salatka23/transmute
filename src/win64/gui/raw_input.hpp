#pragma once

#include "win64/gui/events.hpp"
#include "win64/gui/input_event.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// Raw input: WM_INPUT for the devices that a program registers, and the
// services that describe them. A device without a registration costs nothing.
// Windows of the foreground process get input at their focus window or at the
// one they named; others only when they asked to be a sink.
namespace transmute::win64::raw_input {

using Word = std::uint32_t;
using Half = std::uint16_t;

enum : Word { type_mouse = 0, type_keyboard = 1, type_hid = 2 };
enum : Word { remove = 1, exclude = 0x10, page_only = 0x20, no_legacy = 0x30, sink = 0x100, sink_ex = 0x1000, notify = 0x2000 };
enum : Word { wm_change = 0xfe, wm_input = 0xff };

struct Registration { // RAWINPUTDEVICE
    Half page, usage;
    Word flags;
    Va target;
};
struct Header { Word type, size; Va device, w; };
struct Mouse { Half flags, pad, buttons, data; Word raw_buttons; std::int32_t x, y; Word extra; };
struct Keyboard { Half code, flags, reserved, key; Word message, extra; };
struct Listed { Va device; Word type, pad; };
static_assert(sizeof(Registration) == 16 && sizeof(Header) == 24 && sizeof(Mouse) == 24 && sizeof(Keyboard) == 16 && sizeof(Listed) == 16);

struct Device {
    Va handle;
    Word type;
    Half page, usage;
    std::u16string name;
    std::array<Word, 6> about; // the tail of RID_DEVICE_INFO
    std::vector<std::uint8_t> parsed; // HIDP_PREPARSED_DATA
};
inline std::vector<Device> system_devices() {
    return {{0x10001, type_mouse, 1, 2, u"\\\\?\\HID#VID_0000&PID_0001#1&0&0&0000#{378de44c-56ef-11d1-bc8c-00a0c91405dd}", {0x100, 5, 0, 1}, {}},
            {0x10003, type_keyboard, 1, 6, u"\\\\?\\HID#VID_0000&PID_0002#1&0&0&0000#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}", {4, 0, 1, 12, 3, 101}, {}}};
}

struct State {
    std::vector<Registration> registered; // by page and usage
    std::map<Va, std::vector<std::uint8_t>> packets;
    std::map<Word, Va> current; // what each thread took from its queue last
    Va next{0x10000};
    // The windows whose program has the device to itself with DirectInput:
    // while they are in front, no messages come from it.
    Va own_mouse{}, own_keys{};
    std::vector<Device> devices = system_devices();

    const Registration* find(Half page, Half usage) const {
        const auto exact = std::ranges::find_if(registered, [&](const auto& r) { return r.page == page && r.usage == usage; });
        if (exact != registered.end()) return (exact->flags & no_legacy) == exclude ? nullptr : &*exact;
        const auto all = std::ranges::find_if(registered, [&](const auto& r) { return r.page == page && !r.usage && (r.flags & page_only); });
        return all == registered.end() ? nullptr : &*all;
    }
    // Whether messages of this kind stay away.
    bool silences(Word message, Va foreground) const {
        const bool key = message >= 0x100 && message <= 0x109;
        const bool mouse = (message >= 0x200 && message <= 0x20e) || (message >= 0xa0 && message <= 0xad);
        if (!key && !mouse) return false;
        if (const auto owner = key ? own_keys : own_mouse; owner && owner == foreground) return true;
        const auto* r = registered.empty() ? nullptr : find(1, key ? 6 : 2);
        return r && (r->flags & no_legacy) == no_legacy;
    }
    // A thread took a message from its queue: the data of the one before goes.
    void taken(Word thread, Va handle) {
        auto& last = current[thread];
        if (last == handle) return;
        packets.erase(last);
        last = handle;
    }

    template<class Gui, class Body> void post(Gui& gui, const Registration& r, Va device, Word type, const Body& body) {
        auto win = gui.window(r.target);
        Word w = 0;
        if (!gui.foreground) {
            if (!win || !(r.flags & (sink | sink_ex))) return;
            w = 1; // RIM_INPUTSINK
        } else if (!win) {
            win = gui.window(gui.input_of(gui.foreground_thread).focus);
            if (!win) win = gui.window(gui.foreground);
        }
        if (!win || win->destroying) return;
        const Header head{type, Word(sizeof(Header) + sizeof(Body)), device, w};
        std::vector<std::uint8_t> bytes(head.size);
        std::memcpy(bytes.data(), &head, sizeof head);
        std::memcpy(bytes.data() + sizeof head, &body, sizeof body);
        next += 0x10;
        packets[next] = std::move(bytes);
        if (packets.size() > 10000) packets.erase(packets.begin());
        gui.enqueue(win->hwnd, wm_input, w, next);
    }
    template<class Gui> void publish(Gui& gui, const InputEvent& e) {
        if (registered.empty()) return;
        if (e.kind == InputEvent::Kind::Key) {
            const auto* r = find(1, 6);
            if (!r) return;
            const Word key = e.key >= 0xa0 && e.key <= 0xa5 ? 0x10 + (e.key - 0xa0) / 2 : e.key; // left and right are flags here
            const Keyboard k{Half(e.scan), Half((e.up ? 1 : 0) | (e.extended ? 2 : 0)), 0, Half(key), (e.system ? 0x104u : 0x100u) + e.up, 0};
            return post(gui, *r, e.injected ? 0 : devices[1].handle, type_keyboard, k);
        }
        const auto* r = find(1, 2);
        if (!r) return;
        Mouse m{};
        m.x = e.dx;
        m.y = e.dy;
        for (unsigned i = 0; i < 5; ++i) {
            if (e.pressed >> i & 1) m.buttons |= Half(1 << 2 * i);
            if (e.released >> i & 1) m.buttons |= Half(2 << 2 * i);
        }
        if (e.wheel) { m.buttons |= 0x400; m.data = Half(e.wheel); }
        if (e.tilt) { m.buttons |= 0x800; m.data = Half(e.tilt); }
        post(gui, *r, e.injected ? 0 : devices[0].handle, type_mouse, m);
    }
};

constexpr std::string_view names[]{"RegisterRawInputDevices", "GetRegisteredRawInputDevices", "GetRawInputDeviceList", "GetRawInputData",
                                   "GetRawInputDeviceInfoA", "GetRawInputDeviceInfoW", "GetRawInputBuffer"};
inline bool supports(std::string_view name) { return std::ranges::find(names, name) != std::end(names); }

template<class Gui> struct Services {
    Gui& gui;
    State& state;
    Call& c;
    std::string_view name;

    static constexpr Va failed = 0xffffffff;
    static constexpr Word bad_parameter = 87, no_access = 998, too_small = 122, bad_handle = 6;
    Va fail(Word error, Va value = failed) { c.error(error); return value; }
    Word number(unsigned n) { return Word(c.arg(n)); }

    Va enroll() {
        const auto count = number(1);
        if (!c.arg(0) || !count || count > 0x1000 || number(2) != sizeof(Registration)) return fail(bad_parameter, 0);
        std::vector<Registration> wanted(count);
        c.memory.read(c.arg(0), wanted.data(), count * sizeof(Registration));
        for (const auto& r : wanted) {
            if (r.flags & remove ? r.target != 0 : (r.flags & (sink | sink_ex)) && !r.target) return fail(bad_parameter, 0);
            const Word mode = r.flags & no_legacy;
            if (!(r.flags & remove) && (mode == page_only ? r.usage != 0 : mode && !r.usage && mode != no_legacy)) return fail(bad_parameter, 0);
            if (r.target && !gui.window(r.target)) return fail(1400, 0); // ERROR_INVALID_WINDOW_HANDLE
        }
        auto& list = state.registered;
        for (const auto& r : wanted) {
            const std::pair key{r.page, r.usage};
            const auto at = std::ranges::lower_bound(list, key, {}, [](const Registration& o) { return std::pair{o.page, o.usage}; });
            const bool known = at != list.end() && at->page == r.page && at->usage == r.usage;
            if (r.flags & remove) {
                if (known) list.erase(at);
                continue;
            }
            if (known) *at = r;
            else list.insert(at, r);
            if (r.flags & notify && r.target)
                for (const auto& d : state.devices)
                    if (d.page == r.page && (d.usage == r.usage || r.flags & page_only)) gui.enqueue(r.target, wm_change, 1, d.handle); // GIDC_ARRIVAL
        }
        // Movement that no one has seen yet is not told any more.
        if (state.silences(0x200, gui.foreground)) gui.forget_movement();
        return 1;
    }
    Va enrolled() {
        const auto out = c.arg(0), count = c.arg(1);
        if (!count || number(2) != sizeof(Registration)) return fail(bad_parameter);
        const auto room = c.memory.template read<Word>(count), n = Word(state.registered.size());
        if (out && !room) return fail(bad_parameter);
        c.memory.write(count, n);
        if (!out) return 0;
        if (room < n) return fail(too_small);
        c.memory.write(out, state.registered.data(), n * sizeof(Registration));
        return n;
    }
    Va list() {
        const auto out = c.arg(0), count = c.arg(1);
        if (number(2) != sizeof(Listed)) return fail(bad_parameter);
        if (!count) return fail(no_access);
        const auto room = c.memory.template read<Word>(count), n = Word(state.devices.size());
        c.memory.write(count, n);
        if (!out) return 0;
        if (room < n) return fail(too_small);
        for (Word i = 0; i < n; ++i) c.memory.write(out + i * sizeof(Listed), Listed{state.devices[i].handle, state.devices[i].type, 0});
        return n;
    }
    Va describe() {
        const auto out = c.arg(2), size = c.arg(3);
        if (!size) return fail(no_access);
        const auto device = std::ranges::find(state.devices, c.arg(0), &Device::handle);
        if (device == state.devices.end()) return fail(bad_handle);
        const auto give = [&](const void* data, Word units, Word unit) -> Va {
            const auto room = c.memory.template read<Word>(size);
            c.memory.write(size, units);
            if (!out) return 0;
            if (room < units) return fail(too_small);
            c.memory.write(out, data, units * unit);
            return units;
        };
        switch (number(1)) {
        case 0x20000005: return give(device->parsed.data(), Word(device->parsed.size()), 1); // RIDI_PREPARSEDDATA
        case 0x20000007: { // RIDI_DEVICENAME, counted in characters
            if (name.ends_with('W')) return give(device->name.c_str(), Word(device->name.size() + 1), 2);
            const std::string narrow(device->name.begin(), device->name.end());
            return give(narrow.c_str(), Word(narrow.size() + 1), 1);
        }
        case 0x2000000b: { // RIDI_DEVICEINFO
            std::array<Word, 8> info{32, device->type};
            std::ranges::copy(device->about, info.begin() + 2);
            return give(info.data(), 32, 1);
        }
        default: return fail(bad_parameter);
        }
    }
    Va data() {
        const auto out = c.arg(2), size = c.arg(3);
        if (number(4) != sizeof(Header) || !size) return fail(bad_parameter);
        const auto packet = state.packets.find(c.arg(0));
        if (packet == state.packets.end()) return fail(bad_handle);
        const auto command = number(1);
        if (command != 0x10000003 && command != 0x10000005) return fail(bad_parameter); // RID_INPUT, RID_HEADER
        const auto need = command == 0x10000005 ? Word(sizeof(Header)) : Word(packet->second.size());
        const auto room = c.memory.template read<Word>(size);
        if (!out) return c.memory.write(size, need), 0;
        if (room < need) return c.memory.write(size, need), fail(too_small);
        c.memory.write(out, packet->second.data(), need);
        return need;
    }
    // Takes what waits in the queue without its messages.
    Va buffer() {
        const auto out = c.arg(0), size = c.arg(1);
        if (!size || number(2) != sizeof(Header)) return fail(bad_parameter);
        auto& queue = gui.self(c);
        const auto next = [&] { return std::ranges::find_if(queue.posted, [](const auto& m) { return m.id == wm_input; }); };
        auto at = next();
        const auto length = [&] {
            const auto packet = state.packets.find(at->l);
            return packet == state.packets.end() ? 0 : Word(packet->second.size());
        };
        while (at != queue.posted.end() && !length()) { queue.posted.erase(at); at = next(); }
        const auto room = c.memory.template read<Word>(size);
        if (at == queue.posted.end()) return c.memory.write(size, Word(0)), 0;
        const auto first = length();
        if (!out) return c.memory.write(size, first), 0;
        if (room < first) return c.memory.write(size, first), fail(too_small);
        Word count{}, used{};
        while (at != queue.posted.end()) {
            const auto n = length();
            if (!n) { queue.posted.erase(at); at = next(); continue; }
            if (used + n > room) break;
            c.memory.write(out + used, state.packets[at->l].data(), n);
            used += (n + 7) & ~7u;
            ++count;
            queue.message_time = at->time;
            state.packets.erase(at->l);
            queue.posted.erase(at);
            at = next();
        }
        // One that fits exactly is handed over and yet counts as an error.
        return room == first ? fail(too_small) : count;
    }

    Va run() {
        if (name == "RegisterRawInputDevices") return enroll();
        if (name == "GetRegisteredRawInputDevices") return enrolled();
        if (name == "GetRawInputDeviceList") return list();
        if (name == "GetRawInputData") return data();
        if (name == "GetRawInputBuffer") return buffer();
        return describe();
    }
};

} // namespace transmute::win64::raw_input
