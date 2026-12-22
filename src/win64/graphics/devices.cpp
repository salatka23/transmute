#include "win64/graphics/devices.hpp"

#include "win64/abi/call.hpp"

#include <algorithm>

namespace transmute::win64 {
namespace {

using Name = std::string_view;

constexpr Name extra_libraries[] = {
    "dsound.dll", "avrt.dll",
    // Present on every supported Windows release; used by the games corpus.
    // Their imports bind to traps that report the exact name at first use.
    "usp10.dll", "ktmw32.dll", "dbgeng.dll",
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
template<std::size_t N>
bool contains(const Name (&set)[N], Name name) { return std::find(std::begin(set),std::end(set),name) != std::end(set); }

constexpr std::uint32_t s_ok = 0, e_invalidarg = 0x80070057;
constexpr std::uint32_t dserr_nodriver = 0x88780078;
constexpr unsigned error_invalid_handle = 6, error_invalid_parameter = 87;

} // namespace

bool Devices::system_library(Name library) { return contains(extra_libraries,library); }

bool Devices::owns(Name library) {
    return library == "dsound.dll" || library == "avrt.dll";
}

bool Devices::exported(Name library, Name name) {
    if (library == "dsound.dll") return contains(dsound_names,name);
    if (library == "avrt.dll") return contains(avrt_names,name);
    return false;
}

std::optional<Va> Devices::dispatch(Name library, Name name, Call& c) {
    if (!owns(library)) return std::nullopt;
    std::lock_guard lock(mutex_);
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
    return std::nullopt;
}

} // namespace transmute::win64
