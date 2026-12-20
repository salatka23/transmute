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
    bool generated_ids{}, model5{};
    // Shader Model 5 typed stores and declared local workgroup size.
    std::uint8_t stores{}, unorm_stores{};
    std::array<unsigned,3> threads{};
    std::array<BufferType,8> buffer_inputs{}, buffer_outputs{};
    // Highest referenced float4 index plus one, separately for each stage.
    std::array<std::uint16_t, 8> constants{};
};

// Restricted DXContainer 1.0, SM4 SHDR and SM5 SHEX, 32-bit registers.
// Unknown instruction, operand, declaration or interface forms are rejected.
std::optional<Program> translate(std::span<const std::byte> container, Stage stage);

} // namespace transmute::win64::dxbc
