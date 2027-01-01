#pragma once

#include "win64/memory.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

struct VulkanStats {
    Va calls{};             // guest Vulkan commands forwarded to the host
    Va presents{};          // successful vkQueuePresentKHR swapchain images
    Va window_frames{};     // presented images copied into guest windows
    Va mapped_bytes{};      // host pages aliased into guest memory by vkMapMemory
    Va callbacks{};         // debug messages and allocations delivered to guest code
    Va dropped_callbacks{}; // host callbacks outside a guest Vulkan call
    Va instances{}, devices{};  // created over the process lifetime
};

// vulkan-1.dll. Guest commands are thunked to the host's MoltenVK, a
// Vulkan implementation on Metal that is loaded at run time and never
// shipped. The guest sees a Windows Vulkan loader: VK_KHR_win32_surface
// instead of the Metal surface, and no layers. Handles are the host's.
// Structures are copied and their pointers rewritten from guest addresses.
// vkMapMemory aliases the host mapping into flat guest memory.
class Vulkan {
public:
    Vulkan(Memory& memory, VirtualMemory& vm);
    ~Vulkan();
    Vulkan(const Vulkan&) = delete;
    Vulkan& operator=(const Vulkan&) = delete;

    // Names exported by the real Windows loader (vulkan-1.dll).
    static bool exports(std::string_view name);
    // The host driver: TRANSMUTE_MOLTENVK, else libMoltenVK.dylib next to
    // the runner, else the path configured at build time, else dyld search.
    static std::string driver_path();

    void bind(std::function<Va(std::string_view)> register_service);
    // Same contract as Graphics::Present: empty data asks for the size of
    // the guest window's client area.
    using Present = std::function<bool(Va, unsigned&, unsigned&, bool, std::span<const std::byte>)>;
    void bind_present(Present present);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    // Frames a worker thread presented wait for the GUI thread.
    bool frames_waiting() const;
    void flush_frames();
    VulkanStats statistics() const;

    struct Impl;
private:
    Memory& memory_;
    VirtualMemory& vm_;
    std::function<Va(std::string_view)> register_service_;
    Present present_;
    std::once_flag once_;
    std::atomic<bool> ready_{};
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
