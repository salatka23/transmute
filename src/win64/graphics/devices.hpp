#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// Game-facing device and scheduling DLLs: XInput, DirectInput 8,
// DirectSound and AVRT. Transmute runs offscreen without game
// controllers or a DirectSound driver, so these report exactly that:
// XInput slots are disconnected, DirectInput enumerates no devices,
// DirectSoundCreate fails with DSERR_NODRIVER. Programs then use their
// keyboard, mouse (window messages, raw input) and WinMM audio paths.
class Devices {
public:
    explicit Devices(VirtualMemory& vm);

    // Libraries every supported Windows installation provides that the
    // runtime binds; unimplemented imports trap at first use.
    static bool system_library(std::string_view library);
    static bool exported(std::string_view library, std::string_view name);
    static bool owns(std::string_view library);

    void bind(std::function<Va(std::string_view,std::string_view)> register_service);
    std::optional<Va> dispatch(std::string_view library, std::string_view name, Call& call);

private:
    VirtualMemory& vm_;
    std::function<Va(std::string_view,std::string_view)> register_;
    std::mutex mutex_;
    Va input_table_{};
    std::map<Va,unsigned> inputs_; // IDirectInput8 objects and reference counts
    std::map<Va,unsigned> tasks_;  // AVRT task handles

    Va create_input(Call& call);
};

} // namespace transmute::win64
