#pragma once

#include <array>
#include <cstdint>
#include <vector>

// The fixed-function vertex pipeline on the CPU, for the ProcessVertices
// methods. Drawing does the same work on the GPU.
namespace transmute::win64::d3d9 {

using Matrix = std::array<float,16>;
constexpr Matrix identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
Matrix multiply(const Matrix& a, const Matrix& b);
Matrix transpose(const Matrix& m);
// The identity if there is none.
Matrix inverse(const Matrix& m, bool* exists = nullptr);
std::array<float,4> transform_row(const std::array<float,4>& v, const Matrix& m);

struct VertexState {
    using Color = std::array<float,4>; // red, green, blue, alpha
    struct Material { Color diffuse, ambient, specular, emissive; float power; };
    struct Light {
        std::uint32_t type;            // 1 point, 2 spot, 3 directional
        Color diffuse, specular, ambient;
        std::array<float,3> position, direction;
        float range, falloff;
        std::array<float,3> attenuation;
        float theta, phi;
    };
    struct Viewport { std::uint32_t x, y, width, height; float min_z, max_z; };

    Matrix world, view, projection;
    Viewport viewport;
    Material material;
    std::vector<Light> lights;         // the enabled ones
    Color ambient;
    bool lighting, specular, color_vertex, local_viewer, normalize;
    // D3DMCS_*: material, diffuse color or specular color.
    std::uint32_t diffuse_source, ambient_source, specular_source, emissive_source;
    std::uint32_t fog;                 // D3DFOG_* of the vertex fog, 0 for none
    bool range_fog;
    float fog_start, fog_end, fog_density;

    Matrix world_view, normal;         // set by prepare() from the above
    void prepare();
};

struct Vertex {
    std::array<float,4> position{0, 0, 0, 1};
    std::array<float,3> normal{};
    std::uint32_t diffuse{0xffffffff}, specular{};
    bool has_normal{}, has_diffuse{}, has_specular{};
};

// The position in pixels with 1/w, and both colors.
Vertex process_vertex(const VertexState& state, const Vertex& vertex);

} // namespace transmute::win64::d3d9
