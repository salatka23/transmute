#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace transmute::win64::dxbc {

enum class Stage { Vertex, Pixel, Compute };
enum class Component : std::uint8_t { Float, Unorm, Uint, Sint };
struct Semantic {
    std::string name;
    unsigned index{}, reg{}, system{}, mask{};
    bool operator==(const Semantic&) const = default;
};
struct BufferType {
    unsigned stride{}; // bytes per element, 4 for raw views
    bool raw{}, used{};
};
struct Program {
    Stage stage{};
    std::vector<Semantic> inputs, outputs;
    std::string msl;
    // Indexed by compact Metal binding. Guest registers retain their
    // D3D11 numbering, including sparse high slots. Declarations alone
    // do not occupy a physical binding.
    std::array<std::uint8_t,8> resource_slots{}, sampler_slots{}, constant_slots{};
    std::uint8_t textures{}, samplers{}, array_textures{}, cube_textures{}, loads{};
    std::uint8_t comparison_textures{}, comparison_samplers{};
    bool generated_ids{}, model5{};
    // Typed srv/uav registers carry the bit interpretation of each lane.
    std::array<Component,8> srv_types{}, uav_types{};
    std::uint8_t stores{}, uav_loads{}, texture_atomics{};
    std::array<unsigned,3> threads{};
    std::array<BufferType,8> buffer_inputs{}, buffer_outputs{};
    // Highest referenced float4 index plus one, separately for each stage.
    std::array<std::uint16_t, 8> constants{};
};

// Trusted external integrity check for DXBC containers with a non-zero header
// digest (for example, backed by vkd3d_shader_parse_dxbc with flags == 0).
using ContainerVerifier = bool (*)(std::span<const std::byte> container);

// Register or query the verifier used by two-argument translate() for
// containers with a non-zero header digest. A null verifier accepts only
// explicit unsigned (all-zero digest) test containers.
ContainerVerifier set_container_verifier(ContainerVerifier verifier) noexcept;
ContainerVerifier container_verifier() noexcept;

// Restricted DXContainer 1.0, SM4 SHDR and SM5 SHEX, 32-bit registers.
// Unknown instruction, operand, declaration or interface forms are rejected.
std::optional<Program> translate(std::span<const std::byte> container, Stage stage);
std::optional<Program> translate(std::span<const std::byte> container, Stage stage,
                                 ContainerVerifier verifier);

} // namespace transmute::win64::dxbc
