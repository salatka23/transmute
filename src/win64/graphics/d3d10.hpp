#pragma once

#include "win64/graphics/d3d9.hpp"

// Built-in d3d10.dll and d3d10_1.dll: the objects are the D3D11 core's own,
// behind Direct3D 10 vtables. ID3D10Device is a device and its immediate
// context in one interface. This layer converts structures and arguments.
namespace transmute::win64::d3d10 {

struct Host {
    Memory& memory;
    VirtualMemory& vm;
    Graphics::RegisterService& service;
    // A D3D11 method on the object in argument 0, a device, context or child.
    std::function<Va(std::string_view, Call&)> core;
    // D3D11CreateDeviceAndSwapChain for a device with Direct3D 10 interfaces.
    std::function<Va(Call&)> create_device;
    // The immediate context of a device, or of a child's device.
    std::function<Va(Va)> context;
};

// Interfaces go by their names without the ID3D10 prefix.
class Runtime {
public:
    explicit Runtime(Host host);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    static bool exports(std::string_view name);
    // The DLL that exports a supported name.
    static std::string_view owner(std::string_view name);
    static bool accepts(std::string_view type, const d3d9::Guid& id);
    Va vtable(std::string_view type);
    // Exports by name and COM methods as "D3D10.<interface>.<method>".
    Va dispatch(std::string_view name, Call& call);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::d3d10
