#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Com;
class VirtualMemory;

// The built-in multimedia DLLs: Video for Windows (msvfw32, avifil32), the
// Audio Compression Manager (msacm32), the parts of winmm that are not wave
// output, DirectInput, DirectSound, Media Foundation and DirectShow. All of
// it runs offscreen and offline: no host audio, camera or input device is
// ever opened. See media/core.hpp for the object model the parts share.
class Media {
public:
    Media(Memory& memory, VirtualMemory& vm);
    ~Media();
    Media(const Media&) = delete;
    Media& operator=(const Media&) = delete;

    static bool system_library(std::string_view library);
    // Each export of these DLLs that is implemented here, and the name
    // behind an export that programs import by number.
    static bool exported(std::string_view library, std::string_view name);
    static std::string_view ordinal(std::string_view library, unsigned number);

    void bind(std::function<Va(std::string_view, std::string_view)> register_service);
    // Offers the COM classes to CoCreateInstance.
    void add_classes(Com& com);
    // Exports by name, and COM methods as "MEDIA:<interface>.<method>".
    std::optional<Va> dispatch(std::string_view library, std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
