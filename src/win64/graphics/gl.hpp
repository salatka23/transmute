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
class Gui;
class VirtualMemory;

// CGL runs on private framebuffer objects. Only checked guest addresses,
// handles and service tokens cross the WGL / OpenGL call boundary.
class Gl {
public:
    Gl(Gui& gui, VirtualMemory& vm);
    ~Gl();
    Gl(const Gl&) = delete;
    Gl& operator=(const Gl&) = delete;

    static std::string_view owner(std::string_view name);
    // True when the named library exports the routed name on Windows.
    // wglGetProcAddress resolves the rest.
    static bool exported(std::string_view library, std::string_view name);
    void bind(std::function<Va(std::string_view)> register_service);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va teb);
    Va presents() const; // successful SwapBuffers on OpenGL windows

private:
    struct Impl;
    Gui& gui_;
    VirtualMemory& vm_;
    std::mutex mutex_;
    std::atomic<Va> swaps_{};
    std::function<Va(std::string_view)> register_service_;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
