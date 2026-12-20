#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

struct GraphicsStats {
    Va metal_commands{}; // completed Metal command buffers
    Va metal_ns{};       // wall-clock time from commit through completion
    Va readback_bytes{}; // logical bytes, excluding row padding
    Va live_objects{};
    Va metal_draws{}, translated_shaders{};
};

class Graphics {
public:
    Graphics(Memory& memory, VirtualMemory& vm);
    ~Graphics();
    Graphics(const Graphics&) = delete;
    Graphics& operator=(const Graphics&) = delete;

    using RegisterService = std::function<Va(std::string_view)>;
    void bind(RegisterService register_service);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    GraphicsStats statistics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
