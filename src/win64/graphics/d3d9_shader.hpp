#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

// Direct3D 9 shader model 1.x-3.0 token streams and the fixed-function
// pipeline, both lowered to Metal Shading Language. The token format is the
// one documented for D3D9 drivers ("Shader Code Format"); no compiler,
// SDK header or reference implementation is used.
namespace transmute::win64::d3d9 {

using Dword = std::uint32_t;

enum Usage : unsigned {
    Position, BlendWeight, BlendIndices, Normal, PointSize, TexCoord, Tangent, Binormal,
    TessFactor, PositionT, Color, Fog, Depth, Sample
};

struct Declaration {
    unsigned usage{}, index{}, reg{}, mask{0xf};
};

struct Param {
    unsigned type{}, reg{};
    unsigned mask{0xf};      // destination write mask
    unsigned swizzle{0xe4};  // source component selection
    unsigned modifier{};     // source modifier or destination result modifier bits
    int shift{};             // ps_1_x destination scale, a signed power of two
    bool relative{};
    unsigned rel_type{}, rel_reg{}, rel_component{};
};

struct Instruction {
    unsigned opcode{}, controls{};
    bool predicated{}, coissue{};
    std::optional<Param> dst;
    std::vector<Param> src;
    Param predicate;
    Declaration dcl;
    unsigned texture_type{}; // dcl sampler type, D3DSAMPLER_TEXTURE_TYPE >> 27
    std::array<Dword,4> literal{};
};

struct Program {
    bool pixel{};
    unsigned major{}, minor{};
    std::vector<Dword> tokens;
    std::vector<Instruction> code;
    std::vector<Declaration> inputs, outputs;
    std::array<std::uint8_t,16> samplers{}; // declared texture types: 2 = 2D, 3 = cube, 4 = volume
    std::vector<std::pair<unsigned,std::array<float,4>>> float_constants;
    unsigned version() const { return major << 8 | minor; }
};

// Validates the stream and records declarations. Unsupported forms fail.
std::optional<Program> parse(std::span<const Dword> tokens);

// Varyings follow one canonical layout. SM3 semantics outside it travel as
// extra user members named by usage and index.
struct Extra { unsigned usage{}, index{}; bool operator==(const Extra&) const = default; };

enum class Attribute : std::uint8_t { Absent, Float, Int, Uint };

struct VertexLink {
    bool operator==(const VertexLink&) const = default;
    std::array<Attribute,16> inputs{};
    unsigned clip_planes{};
    bool points{};
    std::array<std::uint8_t,4> textures{}; // vertex texture types for vs_3_0
};

// A bound depth texture, beside the D3DSAMPLER_TEXTURE_TYPE codes.
constexpr std::uint8_t ShadowMap = 5;

struct PixelLink {
    bool operator==(const PixelLink&) const = default;
    std::vector<Extra> extras;               // SM3 vertex outputs beyond the canonical set
    unsigned alpha_func{8};                  // D3DCMP_*, 8 = always
    unsigned fog{};                          // 0 none, 1 vertex factor, 2 exp, 3 exp2, 4 linear (table)
    bool flat{}, fog_enabled{}, point_sprite{};
    std::array<std::uint8_t,16> textures{};  // bound texture types for ps_1_x
    unsigned targets{1};
    std::array<bool,16> projected{}; // ps_1_x stages with D3DTTFF_PROJECTED
};

std::string vertex_msl(const Program& program, const VertexLink& link, std::vector<Extra>* extras);
std::string pixel_msl(const Program& program, const PixelLink& link);

// Fixed-function state that selects generated code. Values that change
// without altering control flow travel in uniforms instead.
struct FixedVertex {
    bool rhw{}, normal{}, diffuse{}, specular{}, lighting{}, normalize{}, local_viewer{}, color_vertex{};
    bool point_size{}, points{}, range_fog{}, highlights{};
    unsigned blend_weights{}, texcoords{};       // number of blend weights; texcoord set bitmask
    std::array<std::uint8_t,8> texcoord_size{};  // components per incoming set
    std::array<Dword,8> texcoord_index{};        // D3DTSS_TEXCOORDINDEX per stage
    std::array<Dword,8> texture_flags{};         // D3DTSS_TEXTURETRANSFORMFLAGS per stage
    std::array<std::uint8_t,8> lights{};         // D3DLIGHTTYPE of each active light, 0 = none
    unsigned diffuse_source{}, specular_source{}, ambient_source{}, emissive_source{};
    unsigned vertex_fog{}, clip_planes{};
    bool operator==(const FixedVertex&) const = default;
};

struct FixedStage {
    std::uint8_t color_op{}, color_args[3]{}, alpha_op{}, alpha_args[3]{}, result{}, texture{};
    bool projected{};
    bool operator==(const FixedStage&) const = default;
};

struct FixedPixel {
    std::array<FixedStage,8> stages{};
    bool specular{};
    bool operator==(const FixedPixel&) const = default;
};

std::string fixed_vertex_msl(const FixedVertex& state, const VertexLink& link);
std::string fixed_pixel_msl(const FixedPixel& state, const PixelLink& link);

// Uniform layouts shared with the device.
struct VertexMisc {
    std::array<std::array<std::int32_t,4>,16> i{};
    std::array<std::uint32_t,16> b{};
    std::array<float,4> fixup{}, fog{}, point{}, point_scale{};
    std::array<std::array<float,4>,6> clip{};
    std::array<float,4> rt{};
};
struct PixelMisc {
    std::array<std::array<std::int32_t,4>,16> i{};
    std::array<std::uint32_t,16> b{};
    std::array<float,4> tfactor{}, fog_color{}, fog{};
    std::array<std::array<float,4>,8> stage{}, bump{}, luminance{};
};

// The fixed-function vertex uniforms.
struct FixedLight {
    std::array<float,4> diffuse, specular, ambient, position, direction;
    std::array<float,4> range;  // range, falloff, cos(theta/2), cos(phi/2)
    std::array<float,4> attenuation;
};
struct FixedUniforms {
    std::array<float,16> world_view_projection, world_view, normal, projection;
    std::array<std::array<float,16>,8> texture;
    std::array<std::array<float,16>,4> blend_world_view;
    std::array<float,4> material_diffuse, material_ambient, material_specular, material_emissive;
    std::array<float,4> ambient, power;
    std::array<FixedLight,8> lights;
};

} // namespace transmute::win64::d3d9
