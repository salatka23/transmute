#pragma once

#include "win64/memory.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class Com;
class VirtualMemory;
struct InputEvent;

struct AudioStats {
    Va frames{};   // completed stereo frames across all streams
    Va checksum{}; // FNV-1a of signed 16-bit little-endian L/R pairs, zero until first frame
};

// The built-in multimedia DLLs: Video for Windows (msvfw32, avifil32), the
// Audio Compression Manager (msacm32), winmm, DirectInput and XInput. All of it runs
// offscreen and offline: no host audio or camera is ever opened, and game
// controllers only when the runner was told to. See media/core.hpp for the object model the parts share.
class Media {
public:
    // Sound takes as long as on a real device unless `instant_audio`. Game
    // controllers are those of the "host", or what a file says, or none.
    Media(Memory& memory, VirtualMemory& vm, bool instant_audio, std::string controllers);
    ~Media();
    Media(const Media&) = delete;
    Media& operator=(const Media&) = delete;

    static bool system_library(std::string_view library);
    // Each export of these DLLs that is implemented here, and the name
    // behind an export that programs import by number.
    static bool exported(std::string_view library, std::string_view name);
    static std::string_view ordinal(std::string_view library, unsigned number);

    void bind(std::function<Va(std::string_view, std::string_view)> register_service);
    // Keys and mouse actions for DirectInput, and how to set the event of a
    // program that waits for them.
    void bind_input_signal(std::function<void(Va)> set_event);
    void bind_input_claim(std::function<void(bool mouse, Va window)> claim); // for exclusive use
    void input(const InputEvent& event);
    // Offers the COM classes to CoCreateInstance.
    void add_classes(Com& com);
    // Exports by name, and COM methods as "MEDIA:<interface>.<method>".
    std::optional<Va> dispatch(std::string_view library, std::string_view name, Call& call);

    // What was played so far, by every API.
    AudioStats audio_statistics() const;

private:
    struct Impl;
    Memory& memory_;
    VirtualMemory& vm_;
    bool instant_audio_;
    std::string controllers_;
    std::function<Va(std::string_view, std::string_view)> register_service_;
    std::function<void(Va)> signal_;
    std::function<void(bool, Va)> claim_;
    std::once_flag once_;
    std::atomic<bool> ready_{};
    std::unique_ptr<Impl> impl_;
    Impl& state();
};

} // namespace transmute::win64
