#pragma once

#include "win64/graphics/d3d9.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <string_view>

// Built-in ddraw.dll and ddrawex.dll: DirectDraw 1 to 7 with surfaces in
// guest memory, blitted here and shown through the window presentation the
// other Direct3D DLLs use, and Direct3D 7 over the Direct3D 9 device core.
namespace transmute::win64::ddraw {

struct Host {
    Memory& memory;
    VirtualMemory& vm;
    std::function<d3d9::Runtime&()> core;
    // Entry points of this and other system DLLs, by library and name.
    std::function<Va(std::string_view, std::string_view)> service;
    std::function<bool(Va, unsigned&, unsigned&, bool, std::span<const std::byte>)> present;
    GraphicsStats& stats;
    // Held by the caller of dispatch, released around calls into the guest.
    std::mutex& mutex;
};

class Runtime {
public:
    explicit Runtime(Host host);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    static bool exports(std::string_view name);
    // Exports by name and COM methods as "DDRAW.<interface>.<method>".
    Va dispatch(std::string_view name, Call& call);
    // The classes CoCreateInstance finds here.
    static std::span<const d3d9::Guid> classes();
    Va create(const d3d9::Guid& id, const d3d9::Guid& iid, Va out);
    std::size_t live() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::ddraw
