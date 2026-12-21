#pragma once

#include "win64/graphics/d3d9.hpp"

// Built-in d3d8.dll: IDirect3D8 and its objects are the d3d9 core's own,
// behind Direct3D 8 vtables. This layer converts structures and argument
// orders and keeps the shader and state-block handles D3D8 uses.
namespace transmute::win64::d3d8 {

class Runtime {
public:
    Runtime(Memory& memory, VirtualMemory& vm, d3d9::Runtime& core);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    static bool exports(std::string_view name);
    // Exports by name and COM methods as "D3D8.<method>".
    Va dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::d3d8
