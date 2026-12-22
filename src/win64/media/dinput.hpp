#pragma once

#include "win64/media/core.hpp"

#include <algorithm>
#include <deque>

// What the devices of DirectInput share: the keyboard and the mouse in
// dinput.cpp and the game controllers in dinput_pad.cpp.
namespace transmute::win64::media::dinput {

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

// ---- Interfaces of a device ---------------------------------------------

constexpr Guid device_id(Dword first) { return guid(first, 0xc92e, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}); }
constexpr Guid device7_id(Dword first) { return guid(first, 0x2356, 0x11d3, {0x8e, 0x9d, 0, 0xc0, 0x4f, 0x68, 0x44, 0xae}); }
constexpr Guid device8_id(Dword first) { return guid(first, 0xdc15, 0x4833, {0xa4, 0x1b, 0x74, 0x8f, 0x73, 0xa3, 0x81, 0x79}); }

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

// ---- Shared by the devices ----------------------------------------------

struct Record { Dword slot, data, time, sequence; }; // of buffered input
struct Wanted { std::optional<Guid> guid; Dword offset, type; }; // an entry of a data format

// The objects of a program's data format.
Dword read_format(Context& x, Va address, std::vector<Wanted>& wanted, Dword& size, bool& relative);
// The number of the next input, for all devices.
Dword next_sequence();

// Game controllers. Their GUIDs name the slot.
std::optional<unsigned> pad_slot(const Guid& id);
Guid pad_guid(unsigned slot);
bool pad_connected(Context& x, unsigned slot);
std::vector<Byte> pad_instance(unsigned slot, bool wide, Dword version, Dword size);
std::shared_ptr<Object> make_pad(Context& x, unsigned slot, Dword version);
const Interface& pad_interface(bool wide, bool eight);

} // namespace transmute::win64::media::dinput
