#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace transmute::win64::dxbc {

enum class Stage { Vertex, Pixel };
struct Semantic {
    std::string name;
    unsigned index{}, reg{}, system{}, mask{};
    bool operator==(const Semantic&) const = default;
};
struct Program {
    Stage stage{};
    std::vector<Semantic> inputs, outputs;
    std::string msl;
    // Sampled PS resources and integer texture loads, slots 0..7.
    std::uint8_t textures{}, samplers{}, array_textures{}, loads{};
    bool generated_ids{};
    // Highest referenced float4 index plus one, separately for each stage.
    std::array<std::uint16_t, 8> constants{};
};

// Restricted DXContainer 1.0, SHDR shader model 4.0, 32-bit registers.
// Unknown instruction, operand, declaration or interface forms are rejected.
std::optional<Program> translate(std::span<const std::byte> container, Stage stage);

} // namespace transmute::win64::dxbc
