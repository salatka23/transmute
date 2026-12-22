#include "win64/media/core.hpp"

// XInput. No controller is ever connected: every slot of a valid request
// answers ERROR_DEVICE_NOT_CONNECTED, which programs poll for.
namespace transmute::win64::media {
namespace {

constexpr Dword bad_arguments = 160, not_connected = 1167;
constexpr Dword slots = 4, any_slot = 0xff;

Va answer(bool valid) { return valid ? not_connected : bad_arguments; }

Va state(Context& x) { return answer(x.u32(0) < slots && x.arg(1)); }
Va capabilities(Context& x) { return answer(x.u32(0) < slots && x.u32(1) <= 1 && x.arg(2)); }
Va capabilities_ex(Context& x) { return answer(x.u32(1) < slots && x.arg(3)); }
Va battery(Context& x) { return answer(x.u32(0) < slots && x.arg(2)); }
Va keystroke(Context& x) { return answer((x.u32(0) < slots || x.u32(0) == any_slot) && x.arg(2)); }
Va sound_devices(Context& x) { return answer(x.u32(0) < slots && x.arg(1) && x.arg(2)); }
Va audio_ids(Context& x) { return answer(x.u32(0) < slots); }
Va slot(Context& x) { return answer(x.u32(0) < slots); }
Va enable(Context&) { return 0; }

constexpr Name v1 = "xinput1_1.dll", v2 = "xinput1_2.dll", v3 = "xinput1_3.dll", v4 = "xinput1_4.dll", v9 = "xinput9_1_0.dll";
constexpr Export exports[] = {
    {v1, "XInputGetState", state, 2}, {v1, "XInputSetState", state, 3}, {v1, "XInputGetCapabilities", capabilities, 4},
    {v1, "XInputEnable", enable, 5}, {v1, "XInputGetDSoundAudioDeviceGuids", sound_devices, 6},

    {v2, "XInputGetState", state, 2}, {v2, "XInputSetState", state, 3}, {v2, "XInputGetCapabilities", capabilities, 4},
    {v2, "XInputEnable", enable, 5}, {v2, "XInputGetDSoundAudioDeviceGuids", sound_devices, 6},

    {v3, "XInputGetState", state, 2}, {v3, "XInputSetState", state, 3}, {v3, "XInputGetCapabilities", capabilities, 4},
    {v3, "XInputEnable", enable, 5}, {v3, "XInputGetDSoundAudioDeviceGuids", sound_devices, 6},
    {v3, "XInputGetBatteryInformation", battery, 7}, {v3, "XInputGetKeystroke", keystroke, 8},
    // Exported by number only: the state with the guide button, waiting for
    // that button, cancelling the wait and switching a controller off.
    {v3, "#100", state, 100}, {v3, "#101", slot, 101}, {v3, "#102", slot, 102}, {v3, "#103", slot, 103},

    {v4, "XInputGetState", state, 2}, {v4, "XInputSetState", state, 3}, {v4, "XInputGetCapabilities", capabilities, 4},
    {v4, "XInputEnable", enable, 5}, {v4, "XInputGetBatteryInformation", battery, 7},
    {v4, "XInputGetKeystroke", keystroke, 8}, {v4, "XInputGetAudioDeviceIds", audio_ids, 10},
    {v4, "#100", state, 100}, {v4, "#101", slot, 101}, {v4, "#102", slot, 102}, {v4, "#103", slot, 103},
    {v4, "#108", capabilities_ex, 108},

    {v9, "XInputGetCapabilities", capabilities, 2}, {v9, "XInputGetDSoundAudioDeviceGuids", sound_devices, 3},
    {v9, "XInputGetState", state, 4}, {v9, "XInputSetState", state, 5},
};

} // namespace

std::span<const Export> xinput_exports() { return exports; }

} // namespace transmute::win64::media
