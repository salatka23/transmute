#pragma once

#include "win64/graphics/graphics.hpp"
#include "win64/graphics/metal.hpp"

#include <functional>
#include <memory>
#include <string_view>

namespace transmute::win64 {
class Call;
class VirtualMemory;
}

// Built-in d3d9.dll: IDirect3D9(Ex), its device and resources, rendered by
// the same Metal queue, statistics and window presentation as D3D11.
namespace transmute::win64::d3d9 {

struct Host {
    Memory& memory;
    VirtualMemory& vm;
    std::function<metal::Queue&()> queue;
    std::function<Va(std::string_view)> register_service;
    std::function<bool(Va, unsigned&, unsigned&, bool, std::span<const std::byte>)> present;
    GraphicsStats& stats;
};

class Runtime {
public:
    explicit Runtime(Host host);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    static bool exports(std::string_view name);
    // Exports by name and COM methods as "D3D9.<method>".
    Va dispatch(std::string_view name, Call& call);
    std::size_t live() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::d3d9
