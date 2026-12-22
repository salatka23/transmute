#include "win64/gui/events.hpp"
#include "win64/media/core.hpp"

#include <algorithm>
#include <deque>

// DirectInput 1 to 8 with one keyboard and one mouse. Both follow the event
// scripts and synthesized input of the offscreen session; no host device is
// opened and there are no game controllers.
namespace transmute::win64::media {
namespace {

// ---- Results and constants ---------------------------------------------

constexpr Dword no_effect = 1, overflowed = 1, settings_not_saved = 0xb; // DI_NOEFFECT, DI_BUFFEROVERFLOW
constexpr Dword old_version = 0x8007047e, beta_version = 0x80070481, not_initialized = 0x80070015, not_registered = 0x80040154,
                not_found = 0x80070002, input_lost = 0x8007001e, not_acquired = 0x8007000c, acquired_already = 0x800700aa,
                other_has_priority = 0x80070005, not_buffered = 0x80040207, no_more_items = 0x80070103, unsupported = e_not_impl;

constexpr Dword type_relative = 1, type_axis = 3, type_push = 4, type_button = 0xc, type_pov = 0x10;
constexpr Dword type_optional = 0x80000000, type_forced = 0x01800000 /* DIDFT_FFACTUATOR, DIDFT_FFEFFECTTRIGGER */;
constexpr Dword aspect_position = 0x100;
constexpr Dword exclusive = 1, nonexclusive = 2, foreground = 4, background = 8;
constexpr Dword by_device = 0, by_offset = 1, by_id = 2, by_usage = 3;

enum Property : Dword {
    buffer_size = 1, axis_mode, granularity, range, dead_zone, saturation, force_gain, force_load, auto_center, calibration_mode,
    calibration, guid_and_path, instance_name, product_name, joystick_id, port_display_name, physical_range = 18, logical_range,
    key_name, calibration_points, app_data, scan_code, vendor_product, user_name, type_name
};

constexpr Guid direct_guid(Dword first) { return guid(first, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}); }
constexpr Guid x_axis = direct_guid(0xa36d02e0), y_axis = direct_guid(0xa36d02e1), z_axis = direct_guid(0xa36d02e2),
               button_guid = direct_guid(0xa36d02f0), key_guid = guid(0x55728220, 0xd33c, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0});
constexpr Guid system_guid(Dword first) { return guid(first, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}); }
constexpr Guid mouse_guid = system_guid(0x6f1d2b60), keyboard_guid = system_guid(0x6f1d2b61);
constexpr Guid other_mice[] = {system_guid(0x6f1d2b80), system_guid(0x6f1d2b81)},
               other_keyboards[] = {system_guid(0x6f1d2b82), system_guid(0x6f1d2b83)};

bool is_mouse(const Guid& g) { return g == mouse_guid || std::ranges::find(other_mice, g) != std::end(other_mice); }
bool is_keyboard(const Guid& g) { return g == keyboard_guid || std::ranges::find(other_keyboards, g) != std::end(other_keyboards); }

// ---- What the devices consist of ---------------------------------------

// The keyboard has a slot per DIK code, the mouse three axes and then its
// buttons.
constexpr Dword mouse_buttons = 5, key_slots = 256;

struct Part {
    Dword slot;
    Guid guid;
    Dword offset, type, instance, flags; // offset in the device's own format
    std::u16string_view name;
};

// Keys of the enhanced US keyboard, with the media keys Windows reports.
constexpr Byte absent_keys[] = {0x54, 0x55, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60, 0x61, 0x62, 0x63};
bool has_key(Dword k) {
    constexpr Byte extended[] = {0x90, 0x99, 0x9c, 0x9d, 0xa0, 0xa1, 0xa2, 0xa4, 0xae, 0xb0, 0xb2, 0xb5, 0xb7, 0xb8, 0xc5,
                                 0xc7, 0xc8, 0xc9, 0xcb, 0xcd, 0xcf, 0xd0, 0xd1, 0xd2, 0xd3, 0xdb, 0xdc, 0xdd, 0xde, 0xdf,
                                 0xe3, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed};
    if (k < 0x80) return k && k <= 0x66 && std::ranges::find(absent_keys, Byte(k)) == std::end(absent_keys);
    return std::ranges::find(extended, Byte(k)) != std::end(extended);
}

const std::vector<Part>& parts(bool mouse) {
    static const auto pointer = [] {
        constexpr std::u16string_view names[] = {u"Button 0", u"Button 1", u"Button 2", u"Button 3", u"Button 4"};
        std::vector<Part> v{{0, x_axis, 0, type_relative, 0, aspect_position, u"X-axis"},
                            {1, y_axis, 4, type_relative, 1, aspect_position, u"Y-axis"},
                            {2, z_axis, 8, type_relative, 2, aspect_position, u"Wheel"}};
        for (Dword i = 0; i < mouse_buttons; ++i) v.push_back({3 + i, button_guid, 12 + i, type_push, 3 + i, 0, names[i]});
        return v;
    }();
    static const auto keys = [] {
        std::vector<Part> v;
        for (Dword k = 1; k < key_slots; ++k)
            if (has_key(k)) v.push_back({k, key_guid, k, type_push, k, 0, {}});
        return v;
    }();
    return mouse ? pointer : keys;
}

// ---- Structures --------------------------------------------------------

struct ObjectFormat { Va guid; Dword offset, type, flags, padding; }; // DIOBJECTDATAFORMAT
struct DataFormat { Dword size, object_size, flags, data_size, count, padding; Va objects; }; // DIDATAFORMAT
struct PropertyHeader { Dword size, header, object, how; };
struct ObjectData { Dword offset, data, time, sequence; Va app; }; // DIDEVICEOBJECTDATA; before version 8 without `app`
struct Caps { Dword size, flags, type, axes, buttons, povs, sample_period, time_resolution, firmware, hardware, driver; };
template<class Char> struct Instance { // DIDEVICEINSTANCE
    Dword size;
    Guid instance, product;
    Dword type;
    Char name[260], product_name[260];
    Guid force_driver;
    Word usage_page, usage;
};
template<class Char> struct ObjectInstance { // DIDEVICEOBJECTINSTANCE
    Dword size;
    Guid type;
    Dword offset, kind, flags;
    Char name[260];
    Dword max_force, force_resolution;
    Word collection, designator, usage_page, usage;
    Dword dimension;
    Word exponent, report;
};
struct Action { Va app; Dword semantic, flags; Va name; Guid instance; Dword object, how; }; // DIACTION
struct ActionFormat { // DIACTIONFORMAT up to its name
    Dword size, action_size, data_size, count;
    Va actions;
    Guid map;
    Dword genre, buffer;
    Long axis_low, axis_high;
    Va strings;
};
static_assert(sizeof(ObjectFormat) == 24 && sizeof(DataFormat) == 32 && sizeof(ObjectData) == 24 && sizeof(Caps) == 44);
static_assert(sizeof(Instance<char>) == 580 && sizeof(Instance<char16_t>) == 1100);
static_assert(sizeof(ObjectInstance<char>) == 316 && sizeof(ObjectInstance<char16_t>) == 576);
static_assert(sizeof(Action) == 48 && sizeof(ActionFormat) == 64);

template<class Char> void set_name(Char (&out)[260], std::u16string_view text) { std::copy(text.begin(), text.end(), out); }

template<class Char> std::vector<Byte> device_instance(const Guid& id, bool mouse, Dword version, Dword size) {
    Instance<Char> i{};
    i.size = size;
    i.instance = i.product = id;
    i.type = version >= 0x800 ? (mouse ? 0x112 : 0x413) : (mouse ? 0x102 : 0x403);
    const std::u16string_view name = mouse ? u"Mouse" : u"Keyboard";
    set_name(i.name, name);
    set_name(i.product_name, name);
    const auto* p = reinterpret_cast<const Byte*>(&i);
    return {p, p + size};
}

// ---- State shared by the devices ---------------------------------------

struct Owners : State {
    std::map<bool, std::u16string> user; // by device, once an action map is set
    const Object* exclusive[2]{};
};

// ---- Input as it arrives -----------------------------------------------

struct Record { Dword slot, data, time, sequence; };

// The side of a device that the input feed writes to. Everything is guarded
// by the feed's mutex.
struct Channel : InputFeed::Listener {
    const bool mouse;
    const Dword version;
    bool acquired{}, lost{};
    Va window{};             // that must be in front, or zero
    Va event{};
    std::array<Byte, key_slots> down{};
    std::array<Long, 3> total{}, taken{};
    bool relative{};
    std::array<bool, key_slots> wanted{}; // slots in the data format
    std::deque<Record> records;
    Dword limit{};
    bool overflow{};

    Channel(bool m, Dword v) : mouse(m), version(v) {}

    void record(Dword slot, Dword data, Dword time, Dword sequence) {
        if (!limit || !wanted[slot]) return;
        // The last entry of a buffer is never used.
        while (records.size() + 1 >= std::max(limit, 2u)) {
            records.pop_front();
            overflow = true;
        }
        records.push_back({slot, data, time, sequence});
    }

    bool set(Dword slot, bool on, Dword time, Dword sequence) {
        const Byte value = on ? 0x80 : 0;
        if (std::exchange(down[slot], value) == value) return false;
        record(slot, value, time, sequence);
        return true;
    }

    static Dword key(const InputEvent& e, Dword version) {
        // Programs may inject a virtual key alone. Old versions translate it.
        if (!e.scan && version >= 0x800) return 0;
        if (e.key == 0x13) return 0xc5; // Pause shares its scan code with Num Lock
        if (e.scan == 0x45) return 0x45;
        if (e.scan) return e.scan | (e.extended ? 0x80 : 0);
        const auto scan = events::Keyboard::map(e.key, 4); // MAPVK_VK_TO_VSC_EX
        return (scan & 0x7f) | (scan > 255 ? 0x80 : 0);
    }

    Va receive(const InputEvent& e) override {
        if (!acquired || mouse != (e.kind == InputEvent::Kind::Mouse) || (window && window != e.foreground)) return 0;
        static Dword last = 0;
        const auto time = now_ms(), sequence = ++last;
        bool changed = false;
        if (!mouse) {
            changed = set(key(e, version), !e.up, time, sequence);
        } else {
            const std::array<int, 3> moved{e.dx, e.dy, e.wheel};
            for (Dword i = 0; i < 3; ++i) {
                if (!moved[i]) continue;
                total[i] += moved[i];
                record(i, Dword(relative ? moved[i] : total[i]), time, sequence);
                changed = true;
            }
            for (Dword i = 0; i < 5; ++i) {
                if (e.pressed >> i & 1) changed |= set(3 + i, true, time, sequence);
                if (e.released >> i & 1) changed |= set(3 + i, false, time, sequence);
            }
        }
        return changed ? event : 0;
    }
};

// ---- IDirectInputDevice ------------------------------------------------

struct Entry { Dword offset; Long slot; Dword type; };

extern const Interface device7w, device7a, device8w, device8a;

struct Device : Object {
    Guid id;
    const bool mouse;
    Dword version;
    std::shared_ptr<Channel> channel;
    std::optional<std::vector<Entry>> format;
    Dword data_size{};
    Dword gain{10000};
    Dword level{background | nonexclusive};
    std::array<Va, key_slots> app;

    Device(const Guid& g, Dword v) : id(g), mouse(is_mouse(g)), version(v), channel(std::make_shared<Channel>(mouse, v)) { app.fill(~Va{}); }

    std::vector<const Interface*> interfaces() const override {
        if (version >= 0x800) return {&device8w, &device8a};
        return {&device7w, &device7a};
    }
    void closing(Context& x) override {
        x.core.input.remove(*channel);
        auto& holder = x.core.state<Owners>().exclusive[mouse];
        if (holder == this) holder = nullptr;
    }

    auto lock(Context& x) const { return std::lock_guard<std::mutex>(x.core.input.mutex); }
    static bool wide(Context& x) {
        unsigned face = 0;
        x.core.find(x.arg(0), &face);
        return face == 1;
    }
    bool acquired(Context& x) const {
        const auto guard = lock(x);
        return channel->acquired;
    }

    const Part* find(Dword object, Dword how) const {
        if (how == by_offset) {
            if (!format) return nullptr;
            for (const auto& e : *format)
                if (e.offset == object && e.slot >= 0) return part(Dword(e.slot));
        }
        if (how == by_id)
            for (const auto& p : parts(mouse))
                if (p.type & object && p.instance == (object >> 8 & 0xffff)) return &p;
        return nullptr;
    }
    const Part* part(Dword slot) const {
        for (const auto& p : parts(mouse))
            if (p.slot == slot) return &p;
        return nullptr;
    }

    std::u16string name(Context& x, const Part& p) const {
        if (mouse) return std::u16string(p.name);
        Scratch text(x, 128);
        const auto n = Dword(x.user("GetKeyNameTextW", (p.slot & 0x7f) << 16 | (p.slot & 0x80) << 17, text, 64));
        return n ? x.memory.read<std::array<char16_t, 64>>(text).data() : u"Key";
    }
    template<class Char> std::vector<Byte> describe(Context& x, const Part& p, Dword size) const {
        ObjectInstance<Char> o{};
        o.size = size;
        o.type = p.guid;
        o.offset = p.offset;
        o.kind = p.type | p.instance << 8;
        o.flags = p.flags;
        set_name(o.name, name(x, p));
        const auto* b = reinterpret_cast<const Byte*>(&o);
        return {b, b + size};
    }

    // ---- Description

    Va GetCapabilities(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto size = x.memory.read<Dword>(x.arg(1));
        if (size != sizeof(Caps) && size != 24) return e_invalid_arg;
        const auto type = version >= 0x800 ? (mouse ? 0x112u : 0x413u) : (mouse ? 0x102u : 0x403u);
        const Caps caps{size, 1 | 4, type, mouse ? 3u : 0u, mouse ? mouse_buttons : 128u, 0, 0, 0, 0, 0, 0}; // ATTACHED, EMULATED
        x.memory.write(x.arg(1), &caps, size);
        return s_ok;
    }

    Va EnumObjects(Context& x) {
        const auto callback = x.arg(1);
        const auto wanted = x.u32(3);
        if (!callback) return e_invalid_arg;
        if (wanted & ~(0xffffffu | type_forced)) return e_invalid_arg;
        const bool w = wide(x);
        const auto size = Dword(w ? sizeof(ObjectInstance<char16_t>) : sizeof(ObjectInstance<char>));
        Scratch memory(x, size);
        if (wanted & type_forced) return s_ok;
        for (const auto& p : parts(mouse)) {
            if (wanted & 0xff && !(wanted & p.type)) continue;
            const auto info = w ? describe<char16_t>(x, p, size) : describe<char>(x, p, size);
            x.memory.write(memory, info.data(), info.size());
            if (!Dword(x.guest(callback, {memory, x.arg(2)}))) break; // DIENUM_STOP
        }
        return s_ok;
    }

    Va GetObjectInfo(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const bool w = wide(x);
        const auto size = x.memory.read<Dword>(x.arg(1));
        if (size != (w ? 576 : 316) && size != (w ? 552 : 292)) return e_invalid_arg;
        const auto how = x.u32(3);
        if (how == by_usage) return unsupported;
        if (how != by_offset && how != by_id) return e_invalid_arg;
        const auto* p = find(x.u32(2), how);
        if (!p) return not_found;
        const auto info = w ? describe<char16_t>(x, *p, size) : describe<char>(x, *p, size);
        x.memory.write(x.arg(1), info.data(), info.size());
        return s_ok;
    }

    Va GetDeviceInfo(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const bool w = wide(x);
        const auto size = x.memory.read<Dword>(x.arg(1));
        if (size != (w ? 1100 : 580) && size != (w ? 1080 : 560)) return e_invalid_arg;
        const auto info = w ? device_instance<char16_t>(id, mouse, version, size) : device_instance<char>(id, mouse, version, size);
        x.memory.write(x.arg(1), info.data(), info.size());
        return s_ok;
    }

    Va RunControlPanel(Context& x) {
        if (x.arg(1) && !x.user("IsWindow", x.arg(1))) return e_handle;
        return x.u32(2) ? e_invalid_arg : unsupported;
    }
    Va Initialize(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        if (!x.arg(3)) return e_pointer;
        const auto g = x.id(3);
        return (mouse ? is_mouse(g) : is_keyboard(g)) ? s_ok : not_registered;
    }

    // ---- Properties

    // Checks the header for a property of `size` bytes.
    static bool shaped(const PropertyHeader& h, Dword size) { return h.size == size; }

    Dword common(Context& x, PropertyHeader& h, Dword& property) const {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        if (x.arg(1) >> 16) return unsupported; // a property of a driver
        property = x.u32(1);
        h = x.memory.read<PropertyHeader>(x.arg(2));
        if (h.header != sizeof(h) || h.how > by_usage || (h.how == by_device && h.object)) return e_invalid_arg;
        if (property >= app_data && version < 0x800) return property == scan_code && h.how == by_offset && !find(h.object, h.how)
                                                                ? not_found : unsupported;
        return s_ok;
    }

    Va GetProperty(Context& x) {
        PropertyHeader h{};
        Dword property = 0;
        if (const auto hr = common(x, h, property)) return hr;
        const auto body = x.arg(2) + sizeof(h);
        const auto number = [&](Dword v) -> Va {
            if (!shaped(h, 20)) return e_invalid_arg;
            x.memory.write(body, v);
            return s_ok;
        };
        switch (property) {
        case buffer_size: case axis_mode: case force_gain: {
            if (h.how != by_device) return e_invalid_arg;
            Dword value = gain;
            {
                const auto guard = lock(x);
                if (property == buffer_size) value = channel->limit;
                if (property == axis_mode) value = channel->relative;
            }
            return number(value);
        }
        case calibration: return e_invalid_arg;
        case user_name: {
            if (h.how != by_device || !shaped(h, 536)) return e_invalid_arg;
            const auto& users = x.core.state<Owners>().user;
            const auto it = users.find(mouse);
            put_text(x.memory, body, 260, it == users.end() ? u"" : it->second, true);
            return it == users.end() ? no_effect : s_ok;
        }
        case granularity: case range: case dead_zone: case saturation: case calibration_mode: case physical_range: case logical_range:
        case key_name: case scan_code: case app_data: {
            if (h.how == by_device) return property == scan_code || property == app_data ? e_invalid_arg : unsupported;
            if (h.how == by_usage) return unsupported;
            const auto* p = find(h.object, h.how);
            if (!p) return not_found;
            if (property == app_data) {
                if (!shaped(h, 24)) return e_invalid_arg;
                x.memory.write(body, app[p->slot]);
                return s_ok;
            }
            if (mouse && p->type & type_axis) {
                if (property == granularity) return number(p->slot == 2 ? 120 : 1);
                if (property == range) {
                    if (!shaped(h, 24)) return e_invalid_arg;
                    x.memory.write(body, std::array<Dword, 2>{0x80000000, 0x7fffffff}); // no limits
                    return s_ok;
                }
            }
            if (!mouse && property == key_name) {
                if (!shaped(h, 536)) return e_invalid_arg;
                put_text(x.memory, body, 260, name(x, *p), true);
                return s_ok;
            }
            if (!mouse && property == scan_code)
                return number(p->slot == 0x45 ? 0x451de1 : p->slot == 0xc5 ? 0x45 : p->slot & 0x80 ? (p->slot & 0x7f) << 8 | 0xe0 : p->slot);
            return unsupported;
        }
        default: return unsupported;
        }
    }

    Va SetProperty(Context& x) {
        PropertyHeader h{};
        Dword property = 0;
        if (const auto hr = common(x, h, property)) return hr;
        const auto body = x.arg(2) + sizeof(h);
        switch (property) {
        case buffer_size: case axis_mode: case force_gain: {
            if (h.how != by_device || !shaped(h, 20)) return e_invalid_arg;
            const auto value = x.memory.read<Dword>(body);
            const auto guard = lock(x);
            if (property == force_gain) {
                if (value > 10000) return e_invalid_arg;
                gain = value;
                return s_ok;
            }
            if (channel->acquired) return acquired_already;
            if (property == axis_mode) {
                if (value > 1) return e_invalid_arg;
                channel->relative = value;
            } else {
                channel->limit = std::min(value, 0x10000u);
                channel->records.clear();
                channel->overflow = false;
            }
            return s_ok;
        }
        case app_data: {
            if (h.how == by_device) return e_invalid_arg;
            if (h.how == by_usage) return unsupported;
            if (!shaped(h, 24)) return e_invalid_arg;
            const auto* p = find(h.object, h.how);
            if (!p) return not_found;
            app[p->slot] = x.memory.read<Va>(body);
            return s_ok;
        }
        default: return unsupported;
        }
    }

    // ---- Data format

    struct Wanted { std::optional<Guid> guid; Dword offset, type; };

    // Gives each entry the first unused part that fits.
    Dword use(Context& x, const std::vector<Wanted>& wanted, Dword size, bool relative) {
        std::vector<Entry> entries;
        std::array<bool, key_slots> used{};
        for (const auto& w : wanted) {
            const auto instance = w.type >> 8 & 0xffff;
            const Part* found = nullptr;
            for (const auto& p : parts(mouse)) {
                if (used[p.slot] || !(w.type & p.type & 0xff) || (w.guid && *w.guid != p.guid) ||
                    (instance != 0xffff && instance != p.instance)) continue;
                found = &p;
                break;
            }
            const Dword bytes = w.type & type_button ? 1 : 4;
            if (w.offset + bytes > size) return e_invalid_arg;
            Long slot = found ? Long(found->slot) : -1;
            if (!found) {
                if (!(w.type & type_optional)) return e_invalid_arg;
                // Codes that name no key can still be injected.
                if (!mouse && w.type & type_button && instance < key_slots && (!w.guid || *w.guid == key_guid)) slot = Long(instance);
            }
            if (slot >= 0) used[Dword(slot)] = true;
            entries.push_back({w.offset, slot, w.type});
        }
        app.fill(~Va{});
        format = std::move(entries);
        data_size = size;
        const auto guard = lock(x);
        channel->wanted = used;
        channel->wanted[0] = channel->wanted[0] && mouse;
        channel->relative = relative;
        return s_ok;
    }

    Va SetDataFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto f = x.memory.read<DataFormat>(x.arg(1));
        if (f.size != sizeof(DataFormat) || f.object_size != sizeof(ObjectFormat) || f.data_size & 3 || f.data_size > 0x10000 ||
            f.count > 0x1000 || (f.flags & 3) == 3) return e_invalid_arg;
        if (acquired(x)) return acquired_already;
        std::vector<Wanted> wanted;
        for (const auto& o : read_array<ObjectFormat>(x.memory, f.objects, f.count))
            wanted.push_back({o.guid ? std::optional(x.memory.read<Guid>(o.guid)) : std::nullopt, o.offset, o.type});
        return use(x, wanted, f.data_size, f.flags & 2);
    }

    // ---- Reading

    Va SetEventNotification(Context& x) {
        const auto guard = lock(x);
        if (channel->acquired) return acquired_already;
        channel->event = x.arg(1);
        return s_ok;
    }

    Va SetCooperativeLevel(Context& x) {
        const auto window = x.arg(1);
        const auto flags = x.u32(2);
        const auto share = flags & (exclusive | nonexclusive), place = flags & (foreground | background);
        if ((share != exclusive && share != nonexclusive) || (place != foreground && place != background)) return e_invalid_arg;
        if (!window) {
            if (flags != (nonexclusive | background)) return e_handle;
        } else {
            if (!x.user("IsWindow", window) || Dword(x.user("GetWindowLongW", window, Long(-16))) & 0x40000000) return e_handle; // WS_CHILD
            if (share == exclusive && version <= 0x500 && !mouse) return e_invalid_arg;
            if (share == exclusive && place == background) return unsupported;
        }
        const auto guard = lock(x);
        if (channel->acquired) return acquired_already;
        level = flags;
        channel->window = place == foreground ? window : 0;
        return s_ok;
    }

    Va Acquire(Context& x) {
        if (!format) return e_invalid_arg;
        if (const auto window = channel->window; window && x.user("GetForegroundWindow") != window) return other_has_priority;
        auto& holder = x.core.state<Owners>().exclusive[mouse];
        if (level & exclusive) {
            if (holder && holder != this) return other_has_priority;
            holder = this;
        }
        const auto guard = lock(x);
        if (channel->acquired) return no_effect;
        channel->acquired = true;
        channel->lost = false;
        channel->down.fill(0);
        channel->total = channel->taken = {};
        return s_ok;
    }

    Va Unacquire(Context& x) {
        auto& holder = x.core.state<Owners>().exclusive[mouse];
        if (holder == this) holder = nullptr;
        const auto guard = lock(x);
        channel->lost = false;
        return std::exchange(channel->acquired, false) ? s_ok : no_effect;
    }

    // Another window in front takes a foreground device away. The first read
    // after that says so.
    Dword reading(Context& x) {
        const auto window = channel->window;
        const bool behind = window && x.user("GetForegroundWindow") != window;
        const auto guard = lock(x);
        if (behind && channel->acquired) {
            channel->acquired = false;
            channel->lost = true;
        }
        if (channel->acquired) return s_ok;
        return std::exchange(channel->lost, false) ? input_lost : not_acquired;
    }

    Va Poll(Context& x) {
        const auto hr = reading(x);
        return hr ? hr : no_effect;
    }

    Va GetDeviceState(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (const auto hr = reading(x)) return hr;
        if (x.u32(1) != data_size) return e_invalid_arg;
        std::vector<Byte> data(data_size);
        {
            const auto guard = lock(x);
            for (const auto& e : *format) {
                Dword value = 0;
                if (e.slot < 0) {
                    if (e.type & type_pov) value = ~0u; // centered
                    else continue;
                } else if (!mouse || e.slot >= 3) {
                    data[e.offset] = channel->down[Dword(e.slot)];
                    continue;
                } else {
                    value = Dword(channel->total[Dword(e.slot)] - (channel->relative ? channel->taken[Dword(e.slot)] : 0));
                }
                std::copy_n(reinterpret_cast<const Byte*>(&value), 4, data.begin() + e.offset);
            }
            channel->taken = channel->total;
        }
        x.memory.write(x.arg(2), data.data(), data.size());
        return s_ok;
    }

    Va GetDeviceData(Context& x) {
        const auto size = x.u32(1);
        const auto out = x.arg(2), count = x.arg(3);
        const auto flags = x.u32(4);
        if (!count) return e_pointer;
        if ((size != 24 && (size != 16 || version >= 0x800)) || flags & ~1u) return e_invalid_arg;
        const auto state = reading(x);
        std::vector<Record> taken;
        bool over = false;
        {
            const auto guard = lock(x);
            if (state && (version >= 0x800 || channel->records.empty())) return state;
            if (!channel->limit) return not_buffered;
            const auto n = std::min<std::size_t>(x.memory.read<Dword>(count), channel->records.size());
            taken.assign(channel->records.begin(), channel->records.begin() + std::ptrdiff_t(n));
            // Before version 8 these two devices never tell of lost input.
            over = channel->overflow && version >= 0x800;
            if (!(flags & 1)) { // DIGDD_PEEK
                channel->records.erase(channel->records.begin(), channel->records.begin() + std::ptrdiff_t(n));
                channel->overflow = false;
            }
        }
        for (std::size_t i = 0; out && i < taken.size(); ++i) {
            const auto& r = taken[i];
            const auto entry = std::ranges::find(*format, Long(r.slot), &Entry::slot);
            const ObjectData data{entry == format->end() ? 0 : entry->offset, r.data, r.time, r.sequence, app[r.slot]};
            x.memory.write(out + i * size, &data, size);
        }
        x.memory.write(count, Dword(taken.size()));
        return over ? overflowed : s_ok;
    }

    // ---- Force feedback, which neither device has

    Va CreateEffect(Context& x) {
        if (!x.arg(3)) return e_pointer;
        x.put<Va>(3, 0);
        return unsupported;
    }
    Va EnumEffects(Context& x) { return x.arg(1) ? s_ok : e_invalid_arg; }
    Va GetEffectInfo(Context& x) { return x.arg(1) ? not_registered : e_pointer; }
    Va GetForceFeedbackState(Context& x) { return x.arg(1) ? unsupported : e_pointer; }
    Va EnumCreatedEffectObjects(Context& x) { return x.arg(1) ? s_ok : e_invalid_arg; }

    // ---- Action mapping

    static bool meant(Dword semantic, bool mouse) { return semantic >> 24 == (mouse ? 0x82 : 0x81); }

    // The part an action's semantic names by its offset in the device's own format.
    const Part* mapped(Dword semantic) const {
        if (!meant(semantic, mouse)) return nullptr;
        for (const auto& p : parts(mouse))
            if (p.offset == (semantic & 0xff)) return &p;
        return nullptr;
    }

    static std::optional<ActionFormat> actions(Context& x, unsigned argument) {
        if (!x.arg(argument)) return {};
        const auto f = x.memory.read<ActionFormat>(x.arg(argument));
        if (f.action_size != sizeof(Action) || f.count > 0x1000 || f.map == null_guid) return {};
        return f;
    }

    Va BuildActionMap(Context& x) {
        const auto f = actions(x, 1);
        if (!f) return e_invalid_arg;
        bool any = false;
        for (Dword i = 0; i < f->count; ++i) {
            const auto at = f->actions + i * sizeof(Action);
            auto a = x.memory.read<Action>(at);
            const auto* p = mapped(a.semantic);
            if (!p) continue;
            a.flags = 0;
            a.instance = id;
            a.object = p->type | p->instance << 8;
            a.how = 0x20; // DIAH_DEFAULT
            x.memory.write(at, a);
            any = true;
        }
        return any ? s_ok : no_effect;
    }

    Va SetActionMap(Context& x) {
        const auto f = actions(x, 1);
        if (!f) return e_invalid_arg;
        if (acquired(x)) return acquired_already;
        const auto user = x.arg(2) ? x.text(x.arg(2), wide(x)) : std::u16string{};
        const auto list = read_array<Action>(x.memory, f->actions, f->count);
        std::vector<Wanted> wanted;
        std::vector<Va> values;
        for (Dword i = 0; i < f->count; ++i) {
            if (list[i].instance != id || !mapped(list[i].semantic)) continue;
            wanted.push_back({std::nullopt, 4 * i, list[i].object | type_optional});
            values.push_back(list[i].app);
        }
        if (wanted.empty()) return no_effect;
        if (const auto hr = use(x, wanted, std::max(f->data_size, 4 * f->count), true)) return hr;
        for (std::size_t i = 0; i < values.size(); ++i)
            if ((*format)[i].slot >= 0) app[Dword((*format)[i].slot)] = values[i];
        if (f->buffer) {
            const auto guard = lock(x);
            channel->limit = std::min(f->buffer, 0x10000u);
        }
        auto& users = x.core.state<Owners>().user;
        if (x.u32(3) & 1) users.erase(mouse); // DIDSAM_NOUSER
        else users[mouse] = user;
        return x.u32(3) & 2 ? settings_not_saved : s_ok; // DIDSAM_FORCESAVE
    }
};

constexpr Method device_methods[] = {
    MEDIA_METHOD(Device, GetCapabilities), MEDIA_METHOD(Device, EnumObjects), MEDIA_METHOD(Device, GetProperty),
    MEDIA_METHOD(Device, SetProperty), MEDIA_METHOD(Device, Acquire), MEDIA_METHOD(Device, Unacquire),
    MEDIA_METHOD(Device, GetDeviceState), MEDIA_METHOD(Device, GetDeviceData), MEDIA_METHOD(Device, SetDataFormat),
    MEDIA_METHOD(Device, SetEventNotification), MEDIA_METHOD(Device, SetCooperativeLevel), MEDIA_METHOD(Device, GetObjectInfo),
    MEDIA_METHOD(Device, GetDeviceInfo), MEDIA_METHOD(Device, RunControlPanel), MEDIA_METHOD(Device, Initialize)};
constexpr Method device2_methods[] = {
    MEDIA_METHOD(Device, CreateEffect), MEDIA_METHOD(Device, EnumEffects), MEDIA_METHOD(Device, GetEffectInfo),
    MEDIA_METHOD(Device, GetForceFeedbackState), MEDIA_MISSING(SendForceFeedbackCommand),
    MEDIA_METHOD(Device, EnumCreatedEffectObjects), MEDIA_MISSING(Escape), MEDIA_METHOD(Device, Poll), MEDIA_MISSING(SendDeviceData)};
constexpr Method device7_methods[] = {MEDIA_MISSING(EnumEffectsInFile), MEDIA_MISSING(WriteEffectToFile)};
constexpr Method device8_methods[] = {
    MEDIA_METHOD(Device, BuildActionMap), MEDIA_METHOD(Device, SetActionMap), MEDIA_MISSING(GetImageInfo)};

constexpr Guid device_id(Dword first) { return guid(first, 0xc92e, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}); }
constexpr Guid device7_id(Dword first) { return guid(first, 0x2356, 0x11d3, {0x8e, 0x9d, 0, 0xc0, 0x4f, 0x68, 0x44, 0xae}); }
constexpr Guid device8_id(Dword first) { return guid(first, 0xdc15, 0x4833, {0xa4, 0x1b, 0x74, 0x8f, 0x73, 0xa3, 0x81, 0x79}); }
const Interface device1w{"IDirectInputDeviceW", device_id(0x5944e681), nullptr, device_methods};
const Interface device1a{"IDirectInputDeviceA", device_id(0x5944e680), nullptr, device_methods};
const Interface device2w{"IDirectInputDevice2W", device_id(0x5944e683), &device1w, device2_methods};
const Interface device2a{"IDirectInputDevice2A", device_id(0x5944e682), &device1a, device2_methods};
const Interface device7w{"IDirectInputDevice7W", device7_id(0x57d7c6bd), &device2w, device7_methods};
const Interface device7a{"IDirectInputDevice7A", device7_id(0x57d7c6bc), &device2a, device7_methods};
// Version 8 has the same methods but does not answer to the old interfaces.
const Interface part1{"IDirectInputDevice", {}, nullptr, device_methods};
const Interface part2{"IDirectInputDevice2", {}, &part1, device2_methods};
const Interface part7{"IDirectInputDevice7", {}, &part2, device7_methods};
const Interface device8w{"IDirectInputDevice8W", device8_id(0x54d41081), &part7, device8_methods};
const Interface device8a{"IDirectInputDevice8A", device8_id(0x54d41080), &part7, device8_methods};

// ---- IDirectInput ------------------------------------------------------

extern const Interface input7w, input7a, input8w, input8a, joystick_config;

constexpr Dword versions7[] = {0x300, 0x500, 0x50a, 0x5b2, 0x602, 0x61a, 0x700};

struct DirectInput : Object {
    const bool eight;
    Dword version{}; // zero until initialized

    explicit DirectInput(bool e) : eight(e) {}
    std::vector<const Interface*> interfaces() const override {
        if (eight) return {&input8w, &input8a, &joystick_config};
        return {&input7w, &input7a};
    }

    static Dword check(bool eight, Va instance, Dword version) {
        if (!instance && !(version == 0x300 && !eight)) return e_invalid_arg;
        if (!version) return not_initialized;
        if (eight) return version == 0x800 ? s_ok : version < 0x800 ? beta_version : old_version;
        if (std::ranges::find(versions7, version) != std::end(versions7)) return s_ok;
        return version < 0x700 ? beta_version : old_version;
    }

    Va Initialize(Context& x) {
        const auto hr = check(eight, x.arg(1), x.u32(2));
        if (!hr) version = x.u32(2);
        return hr;
    }

    Va CreateDevice(Context& x) {
        if (!x.arg(2)) return e_pointer;
        x.put<Va>(2, 0);
        if (!x.arg(1)) return e_pointer;
        if (!version) return not_initialized;
        if (x.arg(3)) return class_no_aggregation;
        const auto id = x.id(1);
        if (!is_mouse(id) && !is_keyboard(id)) return not_registered;
        const auto device = create(x, id);
        unsigned face = 0;
        x.core.find(x.arg(0), &face);
        return x.give(x.arg(2), device, face == 1 ? eight ? device8w : device7w : eight ? device8a : device7a);
    }
    Va CreateDeviceEx(Context& x) {
        if (!x.arg(3)) return e_pointer;
        x.put<Va>(3, 0);
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (!version) return not_initialized;
        const auto id = x.id(1);
        if (!is_mouse(id) && !is_keyboard(id)) return not_registered;
        return x.give(x.arg(3), create(x, id), x.id(2));
    }
    std::shared_ptr<Device> create(Context& x, const Guid& id) {
        auto device = x.core.make<Device>(is_mouse(id) ? mouse_guid : keyboard_guid, version);
        x.core.input.add(device->channel);
        return device;
    }

    // Whether EnumDevices asks for this device; empty for a bad filter.
    std::optional<bool> matches(Dword type, bool mouse) const {
        if (eight) {
            if (type >= 5 && (type < 0x11 || type > 0x1c)) return {};
            return type == 0 || (type == 2 && mouse) || (type == 3 && !mouse) || (type == 0x12 && mouse) || (type == 0x13 && !mouse);
        }
        if (type > 4) return {};
        return type == 0 || (type == 2 && mouse) || (type == 3 && !mouse);
    }

    Va EnumDevices(Context& x) {
        const auto callback = x.arg(2);
        const auto flags = x.u32(4), type = x.u32(1);
        if (!callback || flags & ~(eight ? 0x70101u : 0x101u) || !matches(type, true)) return e_invalid_arg;
        if (!version) return not_initialized;
        if (flags & 0x100) return s_ok; // DIEDFL_FORCEFEEDBACK
        unsigned face = 0;
        x.core.find(x.arg(0), &face);
        for (const bool mouse : {true, false}) {
            if (!*matches(type, mouse)) continue;
            const auto info = describe(mouse, face == 1);
            Scratch memory(x, info.size());
            x.memory.write(memory, info.data(), info.size());
            if (!Dword(x.guest(callback, {memory, x.arg(3)}))) break;
        }
        return s_ok;
    }
    std::vector<Byte> describe(bool mouse, bool wide) const {
        const auto& id = mouse ? mouse_guid : keyboard_guid;
        return wide ? device_instance<char16_t>(id, mouse, version, 1100) : device_instance<char>(id, mouse, version, 580);
    }

    Va GetDeviceStatus(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!version) return not_initialized;
        const auto id = x.id(1);
        return is_mouse(id) || is_keyboard(id) ? s_ok : not_registered;
    }
    Va RunControlPanel(Context& x) {
        if (x.arg(1) && !x.user("IsWindow", x.arg(1))) return e_handle;
        if (x.u32(2)) return e_invalid_arg;
        return version ? unsupported : not_initialized;
    }
    Va FindDevice(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        if (!version) return not_initialized;
        x.put(3, null_guid);
        return not_registered; // names belong to pluggable devices
    }

    Va EnumDevicesBySemantics(Context& x) {
        const auto callback = x.arg(3), context = x.arg(4);
        const auto flags = x.u32(5);
        const auto format = Device::actions(x, 2);
        if (!format || !callback || flags & ~0x7110u) return e_invalid_arg;
        if (!version) return not_initialized;
        if (flags & 0x100) return s_ok; // DIEDBSFL_FORCEFEEDBACK
        unsigned face = 0;
        x.core.find(x.arg(0), &face);
        const bool wide = face == 1;
        const auto user = x.arg(1) ? x.text(x.arg(1), wide) : std::u16string{};
        const auto actions = read_array<Action>(x.memory, format->actions, format->count);
        std::vector<bool> chosen;
        for (const bool mouse : {false, true}) {
            if (std::ranges::none_of(actions, [&](const Action& a) { return Device::meant(a.semantic, mouse); })) continue;
            const auto& users = x.core.state<Owners>().user;
            const auto owner = users.find(mouse);
            const bool owned = owner != users.end();
            const bool own = owned && (user.empty() || owner->second == user);
            const bool any = !(flags & 0x1010);
            if (any || (flags & 0x10 && own) || (flags & 0x1000 && !owned)) chosen.push_back(mouse); // THISUSER, AVAILABLEDEVICES
        }
        for (std::size_t i = 0; i < chosen.size(); ++i) {
            const auto info = describe(chosen[i], wide);
            Scratch memory(x, info.size());
            x.memory.write(memory, info.data(), info.size());
            const auto device = create(x, chosen[i] ? mouse_guid : keyboard_guid);
            const auto pointer = device->pointer(wide ? device8w : device8a);
            const auto more = Dword(x.guest(callback, {memory, pointer, 1 /* DIEDBS_MAPPEDPRI1 */, chosen.size() - 1 - i, context}));
            x.core.release(x, *device);
            if (!more) break;
        }
        return s_ok;
    }

    // IDirectInputJoyConfig8: there is no controller to configure.
    Va GetConfig(Context&) { return no_more_items; }
    Va EnumTypes(Context& x) { return x.arg(1) ? s_ok : e_invalid_arg; }
};

constexpr Method input_methods[] = {
    MEDIA_METHOD(DirectInput, CreateDevice), MEDIA_METHOD(DirectInput, EnumDevices), MEDIA_METHOD(DirectInput, GetDeviceStatus),
    MEDIA_METHOD(DirectInput, RunControlPanel), MEDIA_METHOD(DirectInput, Initialize)};
constexpr Method input2_methods[] = {MEDIA_METHOD(DirectInput, FindDevice)};
constexpr Method input7_methods[] = {MEDIA_METHOD(DirectInput, CreateDeviceEx)};
constexpr Method input8_methods[] = {
    MEDIA_METHOD(DirectInput, CreateDevice), MEDIA_METHOD(DirectInput, EnumDevices), MEDIA_METHOD(DirectInput, GetDeviceStatus),
    MEDIA_METHOD(DirectInput, RunControlPanel), MEDIA_METHOD(DirectInput, Initialize), MEDIA_METHOD(DirectInput, FindDevice),
    MEDIA_METHOD(DirectInput, EnumDevicesBySemantics), MEDIA_MISSING(ConfigureDevices)};
constexpr Method config_methods[] = {
    MEDIA_MISSING(Acquire), MEDIA_MISSING(Unacquire), MEDIA_MISSING(SetCooperativeLevel), MEDIA_MISSING(SendNotify),
    MEDIA_METHOD(DirectInput, EnumTypes), MEDIA_MISSING(GetTypeInfo), MEDIA_MISSING(SetTypeInfo), MEDIA_MISSING(DeleteType),
    MEDIA_METHOD(DirectInput, GetConfig), MEDIA_MISSING(SetConfig), MEDIA_MISSING(DeleteConfig), MEDIA_MISSING(GetUserValues),
    MEDIA_MISSING(SetUserValues), MEDIA_MISSING(AddNewHardware), MEDIA_MISSING(OpenTypeKey), MEDIA_MISSING(OpenAppStatusKey)};

constexpr Guid input_id(Dword first) { return guid(first, 0xaa8a, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}); }
constexpr Guid input7_id(Dword first) { return guid(first, 0x236d, 0x11d3, {0x8e, 0x9d, 0, 0xc0, 0x4f, 0x68, 0x44, 0xae}); }
constexpr Guid input8_id(Dword first) { return guid(first, 0x483a, 0x4da2, {0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0}); }
const Interface input1w{"IDirectInputW", input_id(0x89521361), nullptr, input_methods};
const Interface input1a{"IDirectInputA", input_id(0x89521360), nullptr, input_methods};
const Interface input2w{"IDirectInput2W", input_id(0x5944e663), &input1w, input2_methods};
const Interface input2a{"IDirectInput2A", input_id(0x5944e662), &input1a, input2_methods};
const Interface input7w{"IDirectInput7W", input7_id(0x9a4cb685), &input2w, input7_methods};
const Interface input7a{"IDirectInput7A", input7_id(0x9a4cb684), &input2a, input7_methods};
const Interface input8w{"IDirectInput8W", input8_id(0xbf798031), nullptr, input8_methods};
const Interface input8a{"IDirectInput8A", input8_id(0xbf798030), nullptr, input8_methods};
const Interface joystick_config{"IDirectInputJoyConfig8", guid(0xeb0d7dfa, 0x1990, 0x4f27, {0xb4, 0xd6, 0xed, 0xf2, 0xee, 0xc4, 0xa4, 0x4c}),
                                nullptr, config_methods};

// ---- Exports -----------------------------------------------------------

Dword create(Context& x, bool eight, const Interface& type, Va instance, Dword version, Va out, Va outer) {
    if (outer) return s_ok; // with no object, as Windows answers
    if (const auto hr = DirectInput::check(eight, instance, version)) return hr;
    const auto object = x.core.make<DirectInput>(eight);
    object->version = version;
    return Dword(x.give(out, object, type));
}

template<bool Wide> Va DirectInputCreate(Context& x) {
    if (!x.arg(2)) return e_pointer;
    x.put<Va>(2, 0);
    return create(x, false, Wide ? input7w : input7a, x.arg(0), x.u32(1), x.arg(2), x.arg(3));
}
Va DirectInputCreateEx(Context& x) {
    const auto id = x.arg(2) ? x.id(2) : null_guid;
    const Interface* type = nullptr;
    for (const auto* face : {&input7w, &input7a})
        for (const auto* t = face; t; t = t->base)
            if (t->id == id) type = face;
    if (!type) return e_no_interface;
    if (!x.arg(3)) return e_pointer;
    x.put<Va>(3, 0);
    return create(x, false, *type, x.arg(0), x.u32(1), x.arg(3), x.arg(4));
}
Va DirectInput8Create(Context& x) {
    if (!x.arg(3)) return e_pointer;
    x.put<Va>(3, 0);
    const auto id = x.arg(2) ? x.id(2) : null_guid;
    const auto* type = id == input8a.id ? &input8a : id == input8w.id || id == iid_unknown ? &input8w : nullptr;
    if (!type) return e_no_interface;
    return create(x, true, *type, x.arg(0), x.u32(1), x.arg(3), x.arg(4));
}

} // namespace

std::span<const Export> dinput_exports() {
    static constexpr Export table[] = {
        {"dinput.dll", "DirectInputCreateA", DirectInputCreate<false>, 1}, {"dinput.dll", "DirectInputCreateW", DirectInputCreate<true>, 3},
        {"dinput.dll", "DirectInputCreateEx", DirectInputCreateEx, 2}, {"dinput8.dll", "DirectInput8Create", DirectInput8Create, 1},
    };
    return table;
}

std::span<const Class> dinput_classes() {
    constexpr auto id = [](Dword first) { return guid(first, 0xb259, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}); };
    static constexpr Class table[] = {
        {id(0x25e609e0), [](Context& x) -> std::shared_ptr<Object> { return x.core.make<DirectInput>(false); }, false},
        {id(0x25e609e4), [](Context& x) -> std::shared_ptr<Object> { return x.core.make<DirectInput>(true); }, false},
    };
    return table;
}

} // namespace transmute::win64::media
