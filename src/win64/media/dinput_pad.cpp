#include "win64/media/controllers.hpp"
#include "win64/media/dinput.hpp"

// Game controllers in DirectInput. They look as an Xbox 360 pad does with
// Microsoft's driver: two sticks, one axis for both triggers, ten buttons and
// a hat. There is no force feedback.
namespace transmute::win64::media::dinput {
namespace {

constexpr Dword unplugged = 0x80040209;
constexpr Guid joystick_guid = system_guid(0x6f1d2b70); // GUID_Joystick: the first one
constexpr Guid turn_x = direct_guid(0xa36d02f4), turn_y = direct_guid(0xa36d02f5), hat_guid = direct_guid(0xa36d02f2);
constexpr Dword product = 0x028e045e; // product and vendor
constexpr Guid product_guid = guid(product, 0, 0, {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'});
constexpr Guid hid_class = guid(0x4d1e55b2, 0xf16f, 0x11cf, {0x88, 0xcb, 0, 0x11, 0x11, 0, 0, 0x30});
constexpr std::u16string_view product_text = u"Controller (XBOX 360 For Windows)";

struct Part {
    Guid guid;
    Dword offset, type, instance, flags; // offset in the device's own format
    Word page, usage;                    // as HID describes it
    std::u16string_view name;
};
constexpr Dword axes = 5, hat = 15, part_count = 16; // buttons are between
constexpr Dword absolute_axis = 2, push_button = 4;
constexpr Part parts[part_count] = {
    {y_axis, 0, absolute_axis, 1, aspect_position, 1, 0x31, u"Y Axis"},
    {x_axis, 4, absolute_axis, 0, aspect_position, 1, 0x30, u"X Axis"},
    {turn_y, 8, absolute_axis, 4, aspect_position, 1, 0x34, u"Y Rotation"},
    {turn_x, 12, absolute_axis, 3, aspect_position, 1, 0x33, u"X Rotation"},
    {z_axis, 16, absolute_axis, 2, aspect_position, 1, 0x32, u"Z Axis"},
    {button_guid, 24, push_button, 0, 0, 9, 1, u"Button 0"}, {button_guid, 25, push_button, 1, 0, 9, 2, u"Button 1"},
    {button_guid, 26, push_button, 2, 0, 9, 3, u"Button 2"}, {button_guid, 27, push_button, 3, 0, 9, 4, u"Button 3"},
    {button_guid, 28, push_button, 4, 0, 9, 5, u"Button 4"}, {button_guid, 29, push_button, 5, 0, 9, 6, u"Button 5"},
    {button_guid, 30, push_button, 6, 0, 9, 7, u"Button 6"}, {button_guid, 31, push_button, 7, 0, 9, 8, u"Button 7"},
    {button_guid, 32, push_button, 8, 0, 9, 9, u"Button 8"}, {button_guid, 33, push_button, 9, 0, 9, 10, u"Button 9"},
    {hat_guid, 20, type_pov, 0, 0, 1, 0x39, u"Hat Switch"}};

struct Axis {
    Long low{0}, high{65535};
    Dword dead{0}, full{10000}; // in ten thousandths of the way from the centre

    // `v` is from -1 to 1, with down and right positive.
    Long scale(double v) const {
        const auto way = std::abs(v) * 10000;
        const auto part = way <= dead ? 0. : way >= full ? 1. : (way - dead) / (full - dead);
        const auto centre = (std::int64_t(low) + high) >> 1;
        return Long(std::lround(double(centre) + part * double(v < 0 ? low - centre : high - centre)));
    }
};

using Values = std::array<Long, part_count>;

struct PadOwners : State { const Object* exclusive[Controllers::slots]{}; };

template<class Char> std::vector<Byte> instance_of(unsigned slot, Dword version, Dword size) {
    Instance<Char> i{};
    i.size = size;
    i.instance = pad_guid(slot);
    i.product = product_guid;
    i.type = version >= 0x800 ? 0x10215 : 0x10404; // HID; a gamepad
    set_name(i.name, product_text);
    set_name(i.product_name, product_text);
    i.usage_page = 1;
    i.usage = 5;
    const auto* p = reinterpret_cast<const Byte*>(&i);
    return {p, p + size};
}

template<class Char> std::vector<Byte> object_of(const Part& p, Dword size) {
    ObjectInstance<Char> o{};
    o.size = size;
    o.type = p.guid;
    o.offset = p.offset;
    o.kind = p.type | p.instance << 8;
    o.flags = p.flags;
    set_name(o.name, p.name);
    o.usage_page = p.page;
    o.usage = p.usage;
    const auto* b = reinterpret_cast<const Byte*>(&o);
    return {b, b + size};
}

extern const Interface pad7w, pad7a, pad8w, pad8a;

struct PadDevice : Object {
    struct Entry { Dword offset; Long slot; Dword type; };

    const unsigned slot;
    const Dword version;
    std::optional<std::vector<Entry>> format;
    std::array<bool, part_count> chosen{}; // parts in the data format
    std::array<Axis, axes> ranges;
    std::array<Va, part_count> app;
    Dword data_size{};
    Dword level{background | nonexclusive};
    Va window{}, event{};
    bool relative{}, acquired{}, lost{}, overflow{}, watching{};
    Values now{}, taken{}; // positions already told of in relative mode
    std::deque<Record> records;
    Dword limit{};

    PadDevice(unsigned s, Dword v) : slot(s), version(v) { app.fill(~Va{}); }

    std::vector<const Interface*> interfaces() const override {
        if (version >= 0x800) return {&pad8w, &pad8a};
        return {&pad7w, &pad7a};
    }
    void closing(Context& x) override {
        acquired = false;
        yield(x);
    }
    void yield(Context& x) {
        auto& holder = x.core.state<PadOwners>().exclusive[slot];
        if (holder == this) holder = nullptr;
    }
    static bool wide(Context& x) {
        unsigned face = 0;
        x.core.find(x.arg(0), &face);
        return face == 1;
    }

    const Part* find(Dword object, Dword how) const {
        if (how == by_offset && format)
            for (const auto& e : *format)
                if (e.offset == object && e.slot >= 0) return &parts[e.slot];
        for (const auto& p : parts) {
            if (how == by_id && p.type & object && p.instance == (object >> 8 & 0xffff)) return &p;
            if (how == by_usage && object == (Dword(p.page) << 16 | p.usage)) return &p;
        }
        return nullptr;
    }

    // ---- What the controller does

    Values values(const Pad& pad) const {
        const auto way = [](std::int16_t v) { return v < 0 ? v / 32768. : v / 32767.; };
        Values v{ranges[0].scale(-way(pad.ly)), ranges[1].scale(way(pad.lx)), ranges[2].scale(-way(pad.ry)), ranges[3].scale(way(pad.rx)),
                 ranges[4].scale((pad.left_trigger - pad.right_trigger) / 255.)};
        constexpr Word buttons[] = {Pad::a, Pad::b, Pad::x, Pad::y, Pad::left_shoulder, Pad::right_shoulder, Pad::back, Pad::start,
                                    Pad::left_stick, Pad::right_stick};
        for (Dword i = 0; i < std::size(buttons); ++i) v[axes + i] = pad.buttons & buttons[i] ? 0x80 : 0;
        // From north, clockwise.
        constexpr Long directions[] = {-1, 0, 18000, -1, 27000, 31500, 22500, 27000, 9000, 4500, 13500, 9000, -1, 0, 18000, -1};
        v[hat] = directions[pad.buttons & 15];
        return v;
    }

    void record(Dword part, Dword data, Dword time, Dword sequence) {
        if (!limit || !chosen[part]) return;
        while (records.size() + 1 >= std::max(limit, 2u)) { // the last entry is never used
            records.pop_front();
            overflow = true;
        }
        records.push_back({part, data, time, sequence});
    }

    // Takes note of changes. True when there were any.
    bool sample(Context& x) {
        const auto next = values(x.core.state<Controllers>().read(x)[slot].pad);
        if (next == now) return false;
        const auto time = now_ms(), sequence = next_sequence();
        for (Dword i = 0; i < part_count; ++i)
            if (next[i] != now[i]) record(i, Dword(relative && i < axes ? next[i] - now[i] : next[i]), time, sequence);
        now = next;
        return true;
    }

    // Looks at the device, which another window or the end of the
    // connection takes away. The first read after that says so.
    Dword reading(Context& x) {
        if (acquired && ((window && x.user("GetForegroundWindow") != window) || !pad_connected(x, slot))) {
            yield(x);
            acquired = false;
            lost = true;
        }
        if (!acquired) return std::exchange(lost, false) ? input_lost : not_acquired;
        sample(x);
        return s_ok;
    }

    // Sets the program's event, for as long as the device is in use.
    void watch(Context& x) {
        if (!event || std::exchange(watching, true)) return;
        x.close(x.spawn([this, keep = shared_from_this()](Context& c) {
            while (acquired && event) {
                c.sleep(4);
                if (!acquired || !event) break;
                const bool gone = !pad_connected(c, slot);
                if (gone || sample(c)) c.set_event(event);
                if (gone) break;
            }
            watching = false;
        }));
    }

    // ---- Description

    Va GetCapabilities(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto size = x.memory.read<Dword>(x.arg(1));
        if (size != sizeof(Caps) && size != 24) return e_invalid_arg;
        const Caps caps{size, 4u | (pad_connected(x, slot) ? 1u : 0u), version >= 0x800 ? 0x10215u : 0x10404u, axes, 10, 1, 0, 0, 0, 0, 0};
        x.memory.write(x.arg(1), &caps, size);
        return s_ok;
    }
    Va EnumObjects(Context& x) {
        const auto callback = x.arg(1), context = x.arg(2);
        const auto wanted = x.u32(3);
        if (!callback || wanted & ~(0xffffffu | type_forced)) return e_invalid_arg;
        if (wanted & type_forced) return s_ok;
        const bool w = wide(x);
        const auto size = Dword(w ? 576 : 316);
        Scratch memory(x, size);
        for (const auto& p : parts) {
            if (wanted & 0xff && !(wanted & p.type)) continue;
            const auto info = w ? object_of<char16_t>(p, size) : object_of<char>(p, size);
            x.memory.write(memory, info.data(), info.size());
            if (!Dword(x.guest(callback, {memory, context}))) break; // DIENUM_STOP
        }
        return s_ok;
    }
    Va GetObjectInfo(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const bool w = wide(x);
        const auto size = x.memory.read<Dword>(x.arg(1));
        if (size != (w ? 576 : 316) && size != (w ? 552 : 292)) return e_invalid_arg;
        if (!x.u32(3) || x.u32(3) > by_usage) return e_invalid_arg;
        const auto* p = find(x.u32(2), x.u32(3));
        if (!p) return not_found;
        const auto info = w ? object_of<char16_t>(*p, size) : object_of<char>(*p, size);
        x.memory.write(x.arg(1), info.data(), info.size());
        return s_ok;
    }
    Va GetDeviceInfo(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const bool w = wide(x);
        const auto size = x.memory.read<Dword>(x.arg(1));
        if (size != (w ? 1100 : 580) && size != (w ? 1080 : 560)) return e_invalid_arg;
        const auto info = pad_instance(slot, w, version, size);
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
        return pad_slot(x.id(3)) == slot ? s_ok : not_registered;
    }

    // ---- Properties

    static Dword size_of(Dword property) {
        switch (property) {
        case range: case physical_range: case logical_range: case app_data: return 24;
        case guid_and_path: return 552;
        case instance_name: case product_name: case user_name: case type_name: return 536;
        default: return 20;
        }
    }
    Dword common(Context& x, PropertyHeader& h) const {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        if (x.arg(1) >> 16) return unsupported; // a property of a driver
        h = x.memory.read<PropertyHeader>(x.arg(2));
        if (h.header != sizeof(h) || h.how > by_usage || (h.how == by_device && h.object)) return e_invalid_arg;
        if (x.u32(1) >= app_data && version < 0x800) return unsupported;
        return h.size == size_of(x.u32(1)) ? s_ok : e_invalid_arg;
    }

    Va GetProperty(Context& x) {
        PropertyHeader h{};
        if (const auto hr = common(x, h)) return hr;
        const auto property = x.u32(1);
        const auto body = x.arg(2) + sizeof(h);
        const auto number = [&](Dword v) -> Va { x.memory.write(body, v); return s_ok; };
        switch (property) {
        case buffer_size: return h.how == by_device ? number(limit) : e_invalid_arg;
        case axis_mode: return h.how == by_device ? number(relative) : e_invalid_arg;
        case force_gain: return h.how == by_device ? number(10000) : e_invalid_arg;
        case joystick_id: return h.how == by_device ? number(slot) : e_invalid_arg;
        case vendor_product: return h.how == by_device ? number(product << 16 | product >> 16) : e_invalid_arg;
        case instance_name: case product_name:
            if (h.how != by_device) return e_invalid_arg;
            put_text(x.memory, body, 260, product_text, true);
            return s_ok;
        case guid_and_path: {
            if (h.how != by_device) return e_invalid_arg;
            // "IG_" marks what XInput also shows, for programs that use both.
            const auto path = widen("\\\\?\\hid#vid_045e&pid_028e&ig_0" + std::to_string(slot) + "#7&" + std::to_string(slot) +
                                    "&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}");
            x.memory.write(body, hid_class);
            put_text(x.memory, body + 16, 260, path, true);
            return s_ok;
        }
        case user_name:
            if (h.how != by_device) return e_invalid_arg;
            put_text(x.memory, body, 260, u"", true);
            return no_effect;
        case granularity: case range: case physical_range: case logical_range: case dead_zone: case saturation: case app_data: {
            if (h.how == by_device) return property == app_data ? e_invalid_arg : unsupported;
            const auto* p = find(h.object, h.how);
            if (!p) return not_found;
            if (property == app_data) {
                x.memory.write(body, app[Dword(p - parts)]);
                return s_ok;
            }
            if (!(p->type & type_axis)) return unsupported;
            const auto& a = ranges[Dword(p - parts)];
            if (property == granularity) return number(1);
            if (property == dead_zone) return number(a.dead);
            if (property == saturation) return number(a.full);
            const bool own = property == range;
            x.memory.write(body, std::array<Long, 2>{own ? a.low : 0, own ? a.high : 65535});
            return s_ok;
        }
        default: return unsupported;
        }
    }

    Va SetProperty(Context& x) {
        PropertyHeader h{};
        if (const auto hr = common(x, h)) return hr;
        const auto property = x.u32(1);
        const auto body = x.arg(2) + sizeof(h);
        const auto value = x.memory.read<Dword>(body);
        switch (property) {
        case buffer_size: case axis_mode:
            if (h.how != by_device || (property == axis_mode && value > 1)) return e_invalid_arg;
            if (acquired) return acquired_already;
            if (property == axis_mode) {
                relative = value;
            } else {
                limit = std::min(value, 0x10000u);
                records.clear();
                overflow = false;
            }
            return s_ok;
        case force_gain: return h.how != by_device || value > 10000 ? e_invalid_arg : s_ok; // applies to no effect
        case range: case dead_zone: case saturation: {
            const auto low = Long(value), high = property == range ? x.memory.read<Long>(body + 4) : 0;
            if (property == range ? low > high : value > 10000) return e_invalid_arg;
            if (acquired) return acquired_already;
            const auto change = [&](Axis& a) {
                if (property == range) a.low = low, a.high = high;
                else (property == dead_zone ? a.dead : a.full) = value;
            };
            if (h.how == by_device) {
                std::ranges::for_each(ranges, change);
                return s_ok;
            }
            const auto* p = find(h.object, h.how);
            if (!p) return not_found;
            if (!(p->type & type_axis)) return unsupported;
            change(ranges[Dword(p - parts)]);
            return s_ok;
        }
        case app_data: {
            if (h.how == by_device) return e_invalid_arg;
            const auto* p = find(h.object, h.how);
            if (!p) return not_found;
            app[Dword(p - parts)] = x.memory.read<Va>(body);
            return s_ok;
        }
        default: return unsupported;
        }
    }

    // ---- Use

    Va SetDataFormat(Context& x) {
        std::vector<Wanted> wanted;
        Dword size{};
        bool by_change{};
        if (const auto hr = read_format(x, x.arg(1), wanted, size, by_change)) return hr;
        if (acquired) return acquired_already;
        std::vector<Entry> entries;
        std::array<bool, part_count> used{};
        for (const auto& w : wanted) {
            const auto instance = w.type >> 8 & 0xffff;
            Long found = -1;
            for (Dword i = 0; i < part_count && found < 0; ++i) {
                const auto& p = parts[i];
                if (!used[i] && w.type & p.type & 0xff && (!w.guid || *w.guid == p.guid) && (instance == 0xffff || instance == p.instance))
                    found = Long(i);
            }
            if (w.offset + (w.type & type_button ? 1 : 4) > size || (found < 0 && !(w.type & type_optional))) return e_invalid_arg;
            if (found >= 0) used[Dword(found)] = true;
            entries.push_back({w.offset, found, w.type});
        }
        app.fill(~Va{});
        format = std::move(entries);
        chosen = used;
        data_size = size;
        relative = by_change;
        return s_ok;
    }
    Va SetEventNotification(Context& x) {
        if (acquired) return acquired_already;
        event = x.arg(1);
        return s_ok;
    }
    Va SetCooperativeLevel(Context& x) {
        const auto owner = x.arg(1);
        const auto flags = x.u32(2);
        const auto share = flags & (exclusive | nonexclusive), place = flags & (foreground | background);
        if ((share != exclusive && share != nonexclusive) || (place != foreground && place != background)) return e_invalid_arg;
        if (!owner ? flags != (nonexclusive | background)
                   : !x.user("IsWindow", owner) || Dword(x.user("GetWindowLongW", owner, Long(-16))) & 0x40000000) return e_handle; // WS_CHILD
        if (acquired) return acquired_already;
        level = flags;
        window = place == foreground ? owner : 0;
        return s_ok;
    }
    Va Acquire(Context& x) {
        if (!format) return e_invalid_arg;
        if (!pad_connected(x, slot)) return unplugged;
        if (window && x.user("GetForegroundWindow") != window) return other_has_priority;
        if (acquired) return no_effect;
        if (level & exclusive) {
            auto& holder = x.core.state<PadOwners>().exclusive[slot];
            if (holder && holder != this) return other_has_priority;
            holder = this;
        }
        acquired = true;
        lost = false;
        now = taken = values(x.core.state<Controllers>().read(x)[slot].pad);
        watch(x);
        return s_ok;
    }
    Va Unacquire(Context& x) {
        yield(x);
        lost = false;
        return std::exchange(acquired, false) ? s_ok : no_effect;
    }
    Va Poll(Context& x) { return reading(x); }

    Va GetDeviceState(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (const auto hr = reading(x)) return hr;
        if (x.u32(1) != data_size) return e_invalid_arg;
        std::vector<Byte> data(data_size);
        for (const auto& e : *format) {
            const bool missing = e.slot < 0;
            Long value = missing ? (e.type & type_pov ? -1 : 0) : now[Dword(e.slot)];
            if (relative && !missing && Dword(e.slot) < axes) value -= taken[Dword(e.slot)];
            std::copy_n(reinterpret_cast<const Byte*>(&value), e.type & type_button ? 1 : 4, data.begin() + e.offset);
        }
        taken = now;
        x.memory.write(x.arg(2), data.data(), data.size());
        return s_ok;
    }
    Va GetDeviceData(Context& x) {
        const auto size = x.u32(1), flags = x.u32(4);
        const auto out = x.arg(2), count = x.arg(3);
        if (!count) return e_pointer;
        if ((size != 24 && (size != 16 || version >= 0x800)) || flags & ~1u) return e_invalid_arg;
        if (const auto hr = reading(x); hr && (version >= 0x800 || records.empty())) return hr;
        if (!limit) return not_buffered;
        const auto n = std::min<std::size_t>(x.memory.read<Dword>(count), records.size());
        for (std::size_t i = 0; out && i < n; ++i) {
            const auto& r = records[i];
            const auto entry = std::ranges::find(*format, Long(r.slot), &Entry::slot);
            const ObjectData data{entry == format->end() ? 0 : entry->offset, r.data, r.time, r.sequence, app[r.slot]};
            x.memory.write(out + i * size, &data, size);
        }
        const bool over = overflow;
        if (!(flags & 1)) { // DIGDD_PEEK
            records.erase(records.begin(), records.begin() + std::ptrdiff_t(n));
            overflow = false;
        }
        x.memory.write(count, Dword(n));
        return over ? overflowed : s_ok;
    }

    // ---- Force feedback, which there is none of

    Va CreateEffect(Context& x) {
        if (!x.arg(3)) return e_pointer;
        x.put<Va>(3, 0);
        return unsupported;
    }
    Va EnumEffects(Context& x) { return x.arg(1) ? s_ok : e_invalid_arg; }
    Va GetEffectInfo(Context& x) { return x.arg(1) ? not_registered : e_pointer; }
    Va GetForceFeedbackState(Context& x) { return x.arg(1) ? unsupported : e_pointer; }
    Va EnumCreatedEffectObjects(Context& x) { return x.arg(1) ? s_ok : e_invalid_arg; }
};

constexpr Method methods1[] = {
    MEDIA_METHOD(PadDevice, GetCapabilities), MEDIA_METHOD(PadDevice, EnumObjects), MEDIA_METHOD(PadDevice, GetProperty),
    MEDIA_METHOD(PadDevice, SetProperty), MEDIA_METHOD(PadDevice, Acquire), MEDIA_METHOD(PadDevice, Unacquire),
    MEDIA_METHOD(PadDevice, GetDeviceState), MEDIA_METHOD(PadDevice, GetDeviceData), MEDIA_METHOD(PadDevice, SetDataFormat),
    MEDIA_METHOD(PadDevice, SetEventNotification), MEDIA_METHOD(PadDevice, SetCooperativeLevel), MEDIA_METHOD(PadDevice, GetObjectInfo),
    MEDIA_METHOD(PadDevice, GetDeviceInfo), MEDIA_METHOD(PadDevice, RunControlPanel), MEDIA_METHOD(PadDevice, Initialize)};
constexpr Method methods2[] = {
    MEDIA_METHOD(PadDevice, CreateEffect), MEDIA_METHOD(PadDevice, EnumEffects), MEDIA_METHOD(PadDevice, GetEffectInfo),
    MEDIA_METHOD(PadDevice, GetForceFeedbackState), MEDIA_MISSING(SendForceFeedbackCommand),
    MEDIA_METHOD(PadDevice, EnumCreatedEffectObjects), MEDIA_MISSING(Escape), MEDIA_METHOD(PadDevice, Poll), MEDIA_MISSING(SendDeviceData)};
constexpr Method methods7[] = {MEDIA_MISSING(EnumEffectsInFile), MEDIA_MISSING(WriteEffectToFile)};
constexpr Method methods8[] = {MEDIA_MISSING(BuildActionMap), MEDIA_MISSING(SetActionMap), MEDIA_MISSING(GetImageInfo)};

const Interface pad1w{"PadDeviceW", device_id(0x5944e681), nullptr, methods1};
const Interface pad1a{"PadDeviceA", device_id(0x5944e680), nullptr, methods1};
const Interface pad2w{"PadDevice2W", device_id(0x5944e683), &pad1w, methods2};
const Interface pad2a{"PadDevice2A", device_id(0x5944e682), &pad1a, methods2};
const Interface pad7w{"PadDevice7W", device7_id(0x57d7c6bd), &pad2w, methods7};
const Interface pad7a{"PadDevice7A", device7_id(0x57d7c6bc), &pad2a, methods7};
const Interface part1{"PadDevice", {}, nullptr, methods1};
const Interface part2{"PadDevice2", {}, &part1, methods2};
const Interface part7{"PadDevice7", {}, &part2, methods7};
const Interface pad8w{"PadDevice8W", device8_id(0x54d41081), &part7, methods8};
const Interface pad8a{"PadDevice8A", device8_id(0x54d41080), &part7, methods8};

} // namespace

Guid pad_guid(unsigned slot) { return guid(0x7a1c5e40 + slot, 0x3b0e, 0x4c57, {0x9d, 0x21, 0x54, 0x52, 0x4d, 0x50, 0x41, 0x44}); }

std::optional<unsigned> pad_slot(const Guid& id) {
    if (id == joystick_guid || id == product_guid) return 0;
    for (unsigned i = 0; i < Controllers::slots; ++i)
        if (id == pad_guid(i)) return i;
    return {};
}

bool pad_connected(Context& x, unsigned slot) { return x.core.state<Controllers>().read(x)[slot].connected; }

std::vector<Byte> pad_instance(unsigned slot, bool wide, Dword version, Dword size) {
    return wide ? instance_of<char16_t>(slot, version, size) : instance_of<char>(slot, version, size);
}

std::shared_ptr<Object> make_pad(Context& x, unsigned slot, Dword version) { return x.core.make<PadDevice>(slot, version); }

const Interface& pad_interface(bool wide, bool eight) { return eight ? (wide ? pad8w : pad8a) : (wide ? pad7w : pad7a); }

} // namespace transmute::win64::media::dinput
