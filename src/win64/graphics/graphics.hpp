#pragma once

#include "win64/memory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class VirtualMemory;

struct GraphicsStats {
    Va metal_commands{}; // completed Metal command buffers
    Va metal_ns{};       // wall-clock time from commit through completion
    Va readback_bytes{}; // logical bytes, excluding row padding
    Va live_objects{};
    Va metal_draws{}, translated_shaders{};
    Va presents{};       // completed offscreen swap-chain frames
    Va metal_indirect_draws{}; // completed MTL indirect draw commands
    Va metal_dispatches{}; // completed Metal compute dispatches, including indirect
};

class Graphics {
public:
    Graphics(Memory& memory, VirtualMemory& vm);
    ~Graphics();
    Graphics(const Graphics&) = delete;
    Graphics& operator=(const Graphics&) = delete;

    using RegisterService = std::function<Va(std::string_view library, std::string_view name)>;
    void bind(RegisterService register_service);
    // Empty data asks for the guest window's size. Nonempty data is a
    // complete, tightly packed frame with no pointers into guest memory.
    using Present = std::function<bool(Va, unsigned&, unsigned&, bool, std::span<const std::byte>)>;
    void bind_present(Present present);
    // Win32 synchronization hooks for DXGI waitable swap chains and D3D12 fences.
    using CreateWaitableEvent = std::function<Va()>;
    using BindEventSignal = std::function<std::function<void()>(Va)>;
    void bind_events(CreateWaitableEvent create_event, BindEventSignal bind_signal);
    static bool supports(std::string_view name);
    // The DLL that exports a supported name.
    static std::string_view owner(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    // The COM classes of DirectDraw.
    using ClassId = std::array<std::uint8_t,16>;
    static std::vector<ClassId> classes();
    unsigned create(const ClassId& id, const ClassId& iid, Va out);
    GraphicsStats statistics() const;

private:
    struct Impl;
    Memory& memory_;
    VirtualMemory& vm_;
    mutable std::mutex mutex_;
    RegisterService register_service_;
    Present present_;
    CreateWaitableEvent create_event_;
    BindEventSignal bind_signal_;
    std::unique_ptr<Impl> impl_;
    Impl& state(); // under mutex_
};

} // namespace transmute::win64
