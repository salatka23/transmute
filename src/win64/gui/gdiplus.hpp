#pragma once

#include "win64/memory.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;
class Gui;
class VirtualMemory;

// The GDI+ flat API (gdiplus.dll). Objects are process-local records behind
// opaque guest handles. Images keep their pixels in the format they were made
// with; drawing uses CoreGraphics and CoreText offscreen for coverage, either
// on such an image or on a GDI device context borrowed from Gui.
class GdiPlus {
public:
    using RegisterService = std::function<Va(std::string_view)>;
    GdiPlus(Memory& memory, VirtualMemory& vm, Gui& gui, Files& files);
    ~GdiPlus();
    GdiPlus(const GdiPlus&) = delete;
    GdiPlus& operator=(const GdiPlus&) = delete;

    void bind(RegisterService service);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    Va live_objects() const;

private:
    struct Impl;
    Impl& ensure_impl();
    Memory& memory_;
    VirtualMemory& vm_;
    Gui& gui_;
    Files& files_;
    RegisterService service_;
    mutable std::mutex init_mutex_;
    std::atomic<Impl*> impl_ptr_{};
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
