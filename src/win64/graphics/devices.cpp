#include "win64/graphics/devices.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64 {
namespace {

using Name = std::string_view;

constexpr Name extra_libraries[] = {
    // Graphics, input and audio.
    "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll", "dinput8.dll", "dsound.dll", "avrt.dll",
    // Present on every supported Windows release; used by the games corpus.
    // Their imports bind to traps that report the exact name at first use.
    "usp10.dll", "ktmw32.dll", "dbgeng.dll",
};

constexpr Name xinput_names[] = {
    "XInputGetState", "XInputSetState", "XInputGetCapabilities", "XInputEnable",
    "XInputGetBatteryInformation", "XInputGetKeystroke", "XInputGetDSoundAudioDeviceGuids",
    "XInputGetAudioDeviceIds",
};
constexpr Name dsound_names[] = {
    "DirectSoundCreate", "DirectSoundCreate8", "DirectSoundEnumerateA", "DirectSoundEnumerateW",
    "DirectSoundCaptureCreate", "DirectSoundCaptureCreate8", "DirectSoundCaptureEnumerateA",
    "DirectSoundCaptureEnumerateW", "DirectSoundFullDuplexCreate",
};
constexpr Name avrt_names[] = {
    "AvSetMmThreadCharacteristicsA", "AvSetMmThreadCharacteristicsW", "AvSetMmThreadPriority",
    "AvRevertMmThreadCharacteristics",
};
// IDirectInput8 (A and W share the layout).
constexpr Name input_methods[] = {
    "QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus",
    "RunControlPanel", "Initialize", "FindDevice", "EnumDevicesBySemantics", "ConfigureDevices",
};

template<std::size_t N>
bool contains(const Name (&set)[N], Name name) { return std::find(std::begin(set),std::end(set),name) != std::end(set); }

bool xinput(Name library) {
    return library == "xinput1_4.dll" || library == "xinput1_3.dll" || library == "xinput9_1_0.dll";
}

using Guid = std::array<std::uint8_t,16>;
Guid guid(std::uint32_t a, std::uint16_t b, std::uint16_t c, std::array<std::uint8_t,8> d) {
    Guid g{};
    std::memcpy(g.data(),&a,4);
    std::memcpy(g.data()+4,&b,2);
    std::memcpy(g.data()+6,&c,2);
    std::memcpy(g.data()+8,d.data(),8);
    return g;
}
const Guid iid_unknown = guid(0x00000000,0x0000,0x0000,{0xc0,0,0,0,0,0,0,0x46});
const Guid iid_input8a = guid(0xbf798030,0x483a,0x4da2,{0xaa,0x99,0x5d,0x64,0xed,0x36,0x97,0x00});
const Guid iid_input8w = guid(0xbf798031,0x483a,0x4da2,{0xaa,0x99,0x5d,0x64,0xed,0x36,0x97,0x00});

constexpr std::uint32_t s_ok = 0, e_nointerface = 0x80004002, e_pointer = 0x80004003,
    e_invalidarg = 0x80070057, class_e_noaggregation = 0x80040110;
constexpr std::uint32_t dierr_devicenotreg = 0x80040154,
    dierr_oldversion = 0x8007047e, dierr_betaversion = 0x80070481, dierr_unsupported = 0x80004001;
constexpr std::uint32_t dserr_nodriver = 0x88780078;
constexpr unsigned error_device_not_connected = 1167, error_bad_arguments = 160,
    error_invalid_handle = 6, error_invalid_parameter = 87;

} // namespace

Devices::Devices(VirtualMemory& vm) : vm_(vm) {}

bool Devices::system_library(Name library) { return contains(extra_libraries,library); }

bool Devices::owns(Name library) {
    return xinput(library) || library == "dinput8.dll" || library == "dsound.dll" || library == "avrt.dll";
}

bool Devices::exported(Name library, Name name) {
    if (xinput(library)) {
        if (name == "XInputGetDSoundAudioDeviceGuids") return library != "xinput1_4.dll";
        if (name == "XInputGetAudioDeviceIds" || name == "XInputGetBatteryInformation" ||
            name == "XInputGetKeystroke") return library == "xinput1_4.dll" || library == "xinput1_3.dll" ||
                                                 name == "XInputGetBatteryInformation";
        return contains(xinput_names,name);
    }
    if (library == "dinput8.dll") return name == "DirectInput8Create";
    if (library == "dsound.dll") return contains(dsound_names,name);
    if (library == "avrt.dll") return contains(avrt_names,name);
    return false;
}

void Devices::bind(std::function<Va(Name,Name)> register_service) { register_ = std::move(register_service); }

Va Devices::create_input(Call& c) {
    const auto version = std::uint32_t(c.arg(1));
    const auto riid = c.arg(2), out = c.arg(3), outer = c.arg(4);
    if (!out) return e_pointer;
    c.memory.write<Va>(out,0);
    if (outer) return class_e_noaggregation;
    if (version < 0x0800) return dierr_oldversion;
    if (version > 0x0800) return dierr_betaversion;
    if (!riid) return e_pointer;
    const auto iid = c.memory.read<Guid>(riid);
    if (iid != iid_input8a && iid != iid_input8w && iid != iid_unknown) return e_nointerface;
    if (!input_table_) {
        std::array<Va,std::size(input_methods)> entries{};
        for (std::size_t i = 0; i < entries.size(); ++i)
            entries[i] = register_("dinput8.dll","DINPUT8." + std::string(input_methods[i]));
        input_table_ = vm_.allocate(sizeof(entries),true);
        if (!input_table_) return 0x8007000e;
        c.memory.write(input_table_,entries.data(),sizeof(entries));
    }
    const auto object = vm_.allocate(16,true);
    if (!object) return 0x8007000e;
    c.memory.write<Va>(object,input_table_);
    inputs_[object] = 1;
    c.memory.write<Va>(out,object);
    return s_ok;
}

std::optional<Va> Devices::dispatch(Name library, Name name, Call& c) {
    if (!owns(library)) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (xinput(library)) {
        if (name == "XInputEnable") return 0;
        if (!contains(xinput_names,name)) return std::nullopt;
        // No controller is ever connected to an offscreen session.
        return std::uint32_t(c.arg(0)) < 4 ? error_device_not_connected : error_bad_arguments;
    }
    if (library == "avrt.dll") {
        if (name == "AvSetMmThreadCharacteristicsA" || name == "AvSetMmThreadCharacteristicsW") {
            if (!c.arg(0) || !c.arg(1)) return (c.error(error_invalid_parameter), Va{0});
            // MMCSS only raises scheduling priority; register the task.
            static Va next = 0x7a5c0000;
            const auto handle = next += 4;
            tasks_[handle] = 0;
            c.memory.write<std::uint32_t>(c.arg(1),std::uint32_t(tasks_.size()));
            return handle;
        }
        if (name == "AvSetMmThreadPriority" || name == "AvRevertMmThreadCharacteristics") {
            auto it = tasks_.find(c.arg(0));
            if (it == tasks_.end()) return (c.error(error_invalid_handle), Va{0});
            if (name == "AvRevertMmThreadCharacteristics") tasks_.erase(it);
            return 1;
        }
        return std::nullopt;
    }
    if (library == "dsound.dll") {
        if (name.starts_with("DirectSoundEnumerate") || name.starts_with("DirectSoundCaptureEnumerate"))
            return c.arg(0) ? s_ok : e_invalidarg; // no devices: the callback is never called
        if (name.starts_with("DirectSound")) {
            const auto out = name == "DirectSoundFullDuplexCreate" ? c.arg(8) : c.arg(1);
            if (out) c.memory.write<Va>(out,0);
            if (name == "DirectSoundFullDuplexCreate" && c.arg(9)) c.memory.write<Va>(c.arg(9),0);
            return dserr_nodriver;
        }
        return std::nullopt;
    }
    // dinput8.dll
    if (name == "DirectInput8Create") return create_input(c);
    if (!name.starts_with("DINPUT8.")) return std::nullopt;
    const auto method = name.substr(8);
    const auto self = c.arg(0);
    auto object = inputs_.find(self);
    if (object == inputs_.end()) return e_pointer;
    if (method == "QueryInterface") {
        const auto out = c.arg(2);
        if (!out) return e_pointer;
        const auto iid = c.memory.read<Guid>(c.arg(1));
        if (iid != iid_input8a && iid != iid_input8w && iid != iid_unknown) {
            c.memory.write<Va>(out,0);
            return e_nointerface;
        }
        ++object->second;
        c.memory.write<Va>(out,self);
        return s_ok;
    }
    if (method == "AddRef") return ++object->second;
    if (method == "Release") {
        const auto left = --object->second;
        if (!left) {
            inputs_.erase(object);
            vm_.release(self);
        }
        return left;
    }
    if (method == "Initialize") return std::uint32_t(c.arg(2)) == 0x0800 ? s_ok : dierr_betaversion;
    if (method == "EnumDevices" || method == "EnumDevicesBySemantics")
        return c.arg(method == "EnumDevices" ? 2 : 3) ? s_ok : e_invalidarg;
    if (method == "CreateDevice") {
        if (c.arg(2)) c.memory.write<Va>(c.arg(2),0);
        return dierr_devicenotreg;
    }
    if (method == "GetDeviceStatus") return dierr_devicenotreg;
    if (method == "FindDevice") return dierr_devicenotreg;
    if (method == "RunControlPanel" || method == "ConfigureDevices") return dierr_unsupported;
    return std::nullopt;
}

} // namespace transmute::win64
