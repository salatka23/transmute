#pragma once

#include "win64/abi/call.hpp"
#include "win64/graphics/graphics.hpp"
#include "win64/graphics/metal.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {
class VirtualMemory;
}

// Built-in d3d12.dll: ID3D12Device, command queues/allocators/lists, root
// signatures, graphics pipeline states, descriptor heaps, resources, and
// fences backed by the shared Metal queue, DXBC translator, and DXGI swap
// chains.
namespace transmute::win64::d3d12 {

struct Host {
    Memory& memory;
    VirtualMemory& vm;
    std::function<metal::Queue&()> queue;
    std::function<void()> flush;
    std::function<Va(std::string_view)> register_service;
    // Validate an optional IDXGIAdapter* passed to D3D12CreateDevice.
    std::function<bool(Va)> is_adapter;
    // Obtain a thread-safe signaler for a guest Win32 event handle without
    // resetting its current state.
    std::function<std::function<void()>(Va)> bind_event_signal;
    GraphicsStats& stats;
};

// Portable root signature representation used by both the runtime and unit
// tests. Serializes to our versioned binary blob format and also parses
// standard DXBC RTS0 containers.
struct DescriptorRange {
    std::uint32_t range_type{};        // D3D12_DESCRIPTOR_RANGE_TYPE (0=SRV,1=UAV,2=CBV,3=SAMPLER)
    std::uint32_t num_descriptors{};
    std::uint32_t base_register{};
    std::uint32_t register_space{};
    std::uint32_t flags{};             // D3D12_DESCRIPTOR_RANGE_FLAGS (v1.1)
    std::uint32_t offset_from_start{}; // D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND = 0xffffffff
    bool operator==(const DescriptorRange&) const = default;
};

struct RootParameter {
    std::uint32_t parameter_type{}; // D3D12_ROOT_PARAMETER_TYPE (0=TABLE,1=32BIT,2=CBV,3=SRV,4=UAV)
    std::uint32_t visibility{};     // D3D12_SHADER_VISIBILITY (0=ALL,1=VS..5=PS)
    std::vector<DescriptorRange> ranges;
    std::uint32_t shader_register{};
    std::uint32_t register_space{};
    std::uint32_t num_32bit_values{};
    std::uint32_t descriptor_flags{}; // D3D12_ROOT_DESCRIPTOR_FLAGS (v1.1)
    bool operator==(const RootParameter&) const = default;
};

struct StaticSampler {
    std::uint32_t filter{};
    std::uint32_t address_u{}, address_v{}, address_w{};
    float mip_lod_bias{};
    std::uint32_t max_anisotropy{};
    std::uint32_t comparison_func{};
    std::uint32_t border_color{};
    float min_lod{}, max_lod{};
    std::uint32_t shader_register{};
    std::uint32_t register_space{};
    std::uint32_t visibility{};
    bool operator==(const StaticSampler&) const = default;
};

struct ParsedRootSignature {
    std::uint32_t version{1}; // 1 = v1.0, 2 = v1.1
    std::uint32_t flags{};
    std::vector<RootParameter> parameters;
    std::vector<StaticSampler> static_samplers;
    bool operator==(const ParsedRootSignature&) const = default;
};

// Pure portable codec helpers for root signature blobs.
std::vector<std::byte> encode_root_signature(const ParsedRootSignature& sig);
std::optional<ParsedRootSignature> decode_root_signature(std::span<const std::byte> blob);

class Runtime {
public:
    explicit Runtime(Host host);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    static bool exports(std::string_view name);
    // Dispatches DLL exports and COM methods registered as "D3D12.<method>".
    Va dispatch(std::string_view name, Call& call);
    std::size_t live() const;

    // DXGI swap-chain interoperability.
    bool is_command_queue(Va object) const;
    Va command_queue_device(Va queue_object) const;
    Va create_swapchain_buffer(Va queue_object, unsigned width, unsigned height, std::uint32_t dxgi_format);
    bool is_exclusive(Va resource_object) const;
    metal::Image swapchain_buffer_image(Va resource_object) const;
    Va query_interface(Va object, Va iid_va, Va out_va);
    void add_ref(Va object);
    std::uint32_t release_object(Va object);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::d3d12
