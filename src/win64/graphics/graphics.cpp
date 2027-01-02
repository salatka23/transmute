#include "win64/graphics/graphics.hpp"

#include "win64/abi/call.hpp"
#include "win64/graphics/metal.hpp"
#include "win64/graphics/raster.hpp"
#include "win64/graphics/d3d10.hpp"
#include "win64/graphics/d3d8.hpp"
#include "win64/graphics/d3d9.hpp"
#include "win64/graphics/d3d12.hpp"
#include "win64/graphics/ddraw.hpp"
#include "win64/graphics/dxbc.hpp"
#include "win64/graphics/dxgi.hpp"
#include "win64/graphics/upload.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Name = std::string_view;
constexpr Dword invalid = 0x80070057, no_interface = 0x80004002, bad_pointer = 0x80004003;
constexpr Dword no_memory = 0x8007000e, unsupported = 0x887a0004, invalid_call = 0x887a0001;
constexpr Dword depth_target = 0x40, render_target = 0x20, shader_resource = 8, constant_buffer = 4;
constexpr Dword dynamic = 2, staging = 3, draw_indirect_args = 0x10;
constexpr Dword unordered_access = 0x80, typed_uav = 0x2000000;
constexpr Dword raw_buffer = 0x20, structured_buffer = 0x40, r32_typeless = 39;
constexpr Dword view_buffer = 1, view_buffer_ex = 11;
constexpr Dword cpu_read = 0x20000, cpu_write = 0x10000;
constexpr Dword rgba8 = 28, d32_float = 40, bgra8 = 87, view_texture2d = 4, dsv_texture2d = 3;
constexpr Dword view_texture2d_array = 5, view_cube = 9, view_cube_array = 10;
constexpr Dword generate_mips = 1, texture_cube = 4;
constexpr Va graphics_budget = 512ull << 20;

enum Kind : unsigned {
    Device, Context, Texture, View, Buffer, Layout, VertexShader, PixelShader, SwapChain,
    ShaderView, Sampler, BlendState, DepthView, DepthState, RasterState, Query, Predicate,
    DxgiFactory, DxgiAdapter, DxgiOutput, DxgiDevice, ComputeShader, UnorderedView, KindCount
};
struct Failure { Dword code; };

struct Guid {
    Dword first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> last;
    bool operator==(const Guid&) const = default;
};
constexpr Guid unknown{0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
constexpr Guid child{0x1841e5c8,0x16b0,0x489b,{0xbc,0xc8,0x44,0xcf,0xb0,0xd5,0xde,0xae}};
constexpr Guid resource{0xdc8e63f3,0xd12b,0x4952,{0xb4,0x7b,0x5e,0x45,0x02,0x6a,0x86,0x2d}};
constexpr Guid base_view{0x839d1216,0xbb2e,0x412b,{0xb7,0xf4,0xa9,0xdb,0xeb,0xe0,0x8e,0xd1}};
constexpr Guid dxgi_object{0xaec22fb8,0x76f3,0x4639,{0x9b,0xe0,0x28,0xeb,0x43,0xa6,0x7a,0x2e}};
constexpr Guid dxgi_child{0x3d3e0379,0xf9de,0x4d58,{0xbb,0x6c,0x18,0xd6,0x29,0x92,0xf1,0xa6}};
constexpr Guid asynchronous{0x4b35d0cd,0x1e15,0x4258,{0x9c,0x98,0x1b,0x13,0x33,0xf6,0xdd,0x3b}};
constexpr Guid dxgi_factory{0x7b7166ec,0x21c7,0x44ae,{0xb2,0x1a,0xc9,0xae,0x32,0x1a,0xe3,0x69}};
constexpr Guid dxgi_adapter{0x2411e7e1,0x12ac,0x4ccf,{0xbd,0x14,0x97,0x98,0xe8,0x53,0x4d,0xc0}};
constexpr Guid factory2_id{0x50c83a1c,0xe072,0x4c48,{0x87,0xb0,0x36,0x30,0xfa,0x36,0xa6,0xd0}};
constexpr Guid factory3_id{0x25483823,0xcd46,0x4c7d,{0x86,0xca,0x47,0xaa,0x95,0xb8,0x37,0xbd}};
constexpr Guid factory4_id{0x1bc6ea02,0xef36,0x464f,{0xbf,0x0c,0x21,0xca,0x39,0xe5,0x16,0x8a}};
constexpr Guid factory5_id{0x7632e1f5,0xee65,0x4dca,{0x87,0xfd,0x84,0xcd,0x75,0xf8,0x83,0x8d}};
constexpr Guid chain1_id{0x790a45f7,0x0d42,0x4876,{0x98,0x3a,0x0a,0x55,0xcf,0xe6,0xf4,0xaa}};
constexpr Guid chain2_id{0xa8be2ac4,0x199f,0x4946,{0xb3,0x31,0x79,0x59,0x9f,0xb9,0x8d,0xe7}};
constexpr Guid chain3_id{0x94d99bdb,0xf1f8,0x4ab0,{0xb2,0x36,0x7d,0xa0,0x17,0x0e,0xda,0xb1}};
constexpr Guid chain4_id{0x3d585d5a,0xbd4a,0x489e,{0xb1,0xf4,0x3d,0xbc,0xb6,0x45,0x2f,0xfb}};
constexpr Guid interfaces[KindCount] = {
    {0xdb6f6ddb,0xac77,0x4e88,{0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}},
    {0xc0bfa96c,0xe089,0x44fb,{0x8e,0xaf,0x26,0xf8,0x79,0x61,0x90,0xda}},
    {0x6f15aaf2,0xd208,0x4e89,{0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}},
    {0xdfdba067,0x0b8d,0x4865,{0x87,0x5b,0xd7,0xb4,0x51,0x6c,0xc1,0x64}},
    {0x48570b85,0xd1ee,0x4fcd,{0xa2,0x50,0xeb,0x35,0x07,0x22,0xb0,0x37}},
    {0xe4819ddc,0x4cf0,0x4025,{0xbd,0x26,0x5d,0xe8,0x2a,0x3e,0x07,0xb7}},
    {0x3b301d64,0xd678,0x4289,{0x88,0x97,0x22,0xf8,0x92,0x8b,0x72,0xf3}},
    {0xea82e40d,0x51dc,0x4f33,{0x93,0xd4,0xdb,0x7c,0x91,0x25,0xae,0x8c}},
    {0x310d36a0,0xd2e7,0x4c0a,{0xaa,0x04,0x6a,0x9d,0x23,0xb8,0x88,0x6a}},
    {0xb0e06fe0,0x8192,0x4e1a,{0xb1,0xca,0x36,0xd7,0x41,0x47,0x10,0xb2}},
    {0xda6fea51,0x564c,0x4487,{0x98,0x10,0xf0,0xd0,0xf9,0xb4,0xe3,0xa5}},
    {0x75b68faa,0x347d,0x4159,{0x8f,0x45,0xa0,0x64,0x0f,0x01,0xcd,0x9a}},
    {0x9fdac92a,0x1876,0x48c3,{0xaf,0xad,0x25,0xb9,0x4f,0x84,0xa9,0xb6}},
    {0x03823efb,0x8d8f,0x4e1c,{0x9a,0xa2,0xf6,0x4b,0xb2,0xcb,0xfd,0xf1}},
    {0x9bb4ab81,0xab1a,0x4d8f,{0xb5,0x06,0xfc,0x04,0x20,0x0b,0x6e,0xe7}},
    {0xd6c00747,0x87b7,0x425e,{0xb8,0x4d,0x44,0xd1,0x08,0x56,0x0a,0xfd}},
    {0x9eb576dd,0x9f77,0x4d86,{0x81,0xaa,0x8b,0xab,0x5f,0xe4,0x90,0xe2}},
    {0x770aae78,0xf26f,0x4dba,{0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87}},
    {0x29038f61,0x3839,0x4626,{0x91,0xfd,0x08,0x68,0x79,0x01,0x1a,0x05}},
    {0xae02eedb,0xc735,0x4690,{0x8d,0x52,0x5a,0x8d,0xc2,0x02,0x13,0xaa}},
    {0x54ec77fa,0x1377,0x44e6,{0x8c,0x32,0x88,0xfd,0x5f,0x44,0xc8,0x4c}},
    {0x4f5b196e,0xc2bd,0x495e,{0xbd,0x01,0x1f,0xde,0xcf,0x41,0x46,0x03}},
    {0x28acf509,0x7f5c,0x48f6,{0x86,0x11,0xf3,0x16,0x01,0x0a,0x63,0x80}}
};

// Copying between formats in the same DXGI family preserves storage
// bits. A typeless resource uses the first enumerated backing format,
// then creates typed views only from the same supported family.
struct TypeFamily { Dword parent, primary, alternate{}, third{}, fourth{}; };
constexpr TypeFamily texture_families[] = {
    {1,2}, {9,11,10}, {15,16}, {23,24}, {27,rgba8,29}, {33,35,34},
    {r32_typeless,41,d32_float,42,43}, {48,49}, {53,56,54}, {60,61},
    {70,71,72}, {73,74,75}, {76,77,78}, {79,80,81}, {82,83,84},
    {90,bgra8,91}, {97,98,99}
};
constexpr Dword type_family(Dword format) {
    if (format) for (const auto& family : texture_families)
        if (format == family.primary || format == family.alternate ||
            format == family.third || format == family.fourth) return family.parent;
    return format;
}
constexpr bool typeless(Dword format) {
    for (const auto& family : texture_families)
        if (format == family.parent) return true;
    return false;
}

constexpr dxbc::Component read_type(Dword format) {
    return format == 42 ? dxbc::Component::Uint :
           format == 43 ? dxbc::Component::Sint : dxbc::Component::Float;
}

// Keep DXGI format numbers at the guest boundary. The Metal backend uses
// the same storage geometry for creation, mips, transfers and staging maps.
constexpr std::optional<metal::Format> texture_format(Dword format) {
    using F = metal::Format;
    for (const auto& family : texture_families)
        if (format == family.parent) format = family.primary;
    switch (format) {
    case 2: return F::Rgba32F;
    case 10: return F::Rgba16F;
    case 11: return F::Rgba16;
    case 16: return F::Rg32F;
    case 24: return F::Rgb10A2;
    case rgba8: return F::Rgba8;
    case 29: return F::Rgba8Srgb;
    case 34: return F::Rg16F;
    case 35: return F::Rg16;
    case d32_float: return F::Depth32;
    case 41: return F::R32F;
    case 42: return F::R32U;
    case 43: return F::R32I;
    case 49: return F::Rg8;
    case 54: return F::R16F;
    case 56: return F::R16;
    case 61: return F::R8;
    case 71: return F::Bc1;
    case 72: return F::Bc1Srgb;
    case 74: return F::Bc2;
    case 75: return F::Bc2Srgb;
    case 77: return F::Bc3;
    case 78: return F::Bc3Srgb;
    case 80: return F::Bc4;
    case 81: return F::Bc4Signed;
    case 83: return F::Bc5;
    case 84: return F::Bc5Signed;
    case bgra8: return F::Bgra8;
    case 91: return F::Bgra8Srgb;
    case 98: return F::Bc7;
    case 99: return F::Bc7Srgb;
    default: return {};
    }
}

struct Description {
    Dword width, height, mips, layers, format, samples, quality, usage, bind, cpu, misc;
    Dword mip_width(Dword level) const { return std::max(1u,width >> level); }
    Dword mip_height(Dword level) const { return std::max(1u,height >> level); }
    metal::Format encoding() const { return texture_format(format).value(); }
    Dword row_bytes(Dword pixels) const {
        return metal::elements(encoding(),pixels) * metal::element_bytes(encoding());
    }
    Dword rows(Dword pixels) const { return metal::elements(encoding(),pixels); }
    Va mip_bytes(Dword level) const { return Va{row_bytes(mip_width(level))} * rows(mip_height(level)); }
    Va size() const {
        Va bytes{};
        for (Dword level = 0; level < mips; ++level) bytes += mip_bytes(level);
        return bytes * layers;
    }
};
struct TextureRange {
    Dword first_level{}, levels{1}, first_layer{}, layers{1}, dimension{view_texture2d};
    bool cube() const { return dimension == view_cube || dimension == view_cube_array; }
    bool array() const { return dimension == view_texture2d_array || dimension == view_cube_array; }
    bool contains(const TextureRange& target) const {
        return target.first_level >= first_level && target.first_level-first_level < levels &&
               target.first_layer >= first_layer && target.first_layer-first_layer < layers;
    }
};
struct Box { Dword left, top, front, right, bottom, back; };
struct Mapping { Va address{}; Dword pitch{}, size{}; };
static_assert(sizeof(Guid) == 16 && sizeof(Description) == 44 && sizeof(Mapping) == 16);

struct InputElement { Va name; Dword index, format, slot, offset, classification, step; };
struct BufferDescription { Dword size, usage, bind, cpu, misc, stride; };
static_assert(sizeof(InputElement) == 32 && sizeof(BufferDescription) == 24 && sizeof(metal::Viewport) == 24);

struct BlendTarget {
    Dword enabled, source, destination, operation, alpha_source, alpha_destination, alpha_operation;
    std::uint8_t mask;
    std::array<std::uint8_t, 3> pad;
    bool operator==(const BlendTarget&) const = default;
};
struct BlendDesc {
    Dword coverage, independent;
    std::array<BlendTarget, 8> targets;
    bool operator==(const BlendDesc&) const = default;
};
static_assert(sizeof(BlendTarget) == 32 && sizeof(BlendDesc) == 264);

metal::Factor blend_factor(Dword value, bool alpha) {
    using enum metal::Factor;
    if (alpha && (value == 3 || value == 4 || value == 9 || value == 10)) throw Failure{invalid};
    switch (value) {
    case 1: return Zero;
    case 2: return One;
    case 3: return SourceColor;
    case 4: return InverseSourceColor;
    case 5: return SourceAlpha;
    case 6: return InverseSourceAlpha;
    case 7: return DestinationAlpha;
    case 8: return InverseDestinationAlpha;
    case 9: return DestinationColor;
    case 10: return InverseDestinationColor;
    case 11: return SaturatedSourceAlpha;
    case 14: return Constant;
    case 15: return InverseConstant;
    default: throw Failure{unsupported};
    }
}

metal::Combine blend_op(Dword value) {
    using enum metal::Combine;
    switch (value) {
    case 1: return Add;
    case 2: return Subtract;
    case 3: return ReverseSubtract;
    case 4: return Minimum;
    case 5: return Maximum;
    default: throw Failure{invalid};
    }
}

metal::Blend blending(const BlendTarget& t) {
    if (t.mask & ~15u) throw Failure{invalid};
    metal::Blend b;
    b.write_mask = t.mask;
    if (!t.enabled) return b;
    b.enabled = true;
    b.source = blend_factor(t.source, false);
    b.destination = blend_factor(t.destination, false);
    b.source_alpha = blend_factor(t.alpha_source, true);
    b.destination_alpha = blend_factor(t.alpha_destination, true);
    b.color_op = blend_op(t.operation);
    b.alpha_op = blend_op(t.alpha_operation);
    return b;
}

struct SamplerDesc {
    Dword filter, u, v, w;
    float bias;
    Dword anisotropy, comparison;
    std::array<float, 4> border;
    float minimum, maximum;
    bool operator==(const SamplerDesc&) const = default;
};
static_assert(sizeof(SamplerDesc) == 52);

struct ChainDesc {
    Dword width, height, numerator, denominator, format, scanline, scaling;
    Dword samples, quality, usage, buffers, pad;
    Va window;
    Dword windowed, effect, flags, tail;
};
static_assert(sizeof(ChainDesc) == 72 && offsetof(ChainDesc, window) == 48);

constexpr Dword flip_sequential = 3, flip_discard = 4;
constexpr Dword allow_mode_switch = 2, frame_latency_waitable = 0x40;
bool flip_model(const ChainDesc& desc) {
    return desc.effect == flip_sequential || desc.effect == flip_discard;
}
Va composition_bytes(const ChainDesc& desc) {
    return desc.effect == flip_sequential ? Va{desc.width} * desc.height * 4 : 0;
}
struct Chain {
    ChainDesc desc;
    Dword presents{}, scaling{}, alpha{};
    Dword current_index{}, max_latency{1};
    Va restricted{}, d3d12_queue{};
    std::array<float,4> background{0,0,0,1};
    // Index zero is also the chain's ordinary resource reference for D3D11.
    // For D3D12 (d3d12_queue != 0), all entries are distinct ID3D12Resources.
    std::vector<Va> buffers;
    std::vector<std::byte> previous;
};

struct VertexBinding {
    Va buffer{};
    Dword stride{}, offset{};
};

std::optional<metal::VertexFormat> vertex_format(Dword dxgi) {
    using F = metal::VertexFormat;
    switch (dxgi) {
    case 2: return F::Float4;
    case 6: return F::Float3;
    case 10: return F::Half4;
    case 11: return F::UNorm16x4;
    case 13: return F::SNorm16x4;
    case 16: return F::Float2;
    case 28: return F::UNorm8x4;
    case 31: return F::SNorm8x4;
    case 34: return F::Half2;
    case 35: return F::UNorm16x2;
    case 37: return F::SNorm16x2;
    case 41: return F::Float;
    default: return {};
    }
}

// Report only tested operations, independently of feature-level negotiation.
Dword format_support(Dword format, Dword feature_level, const metal::Queue& queue) {
    constexpr Dword buffer = 1, vertex_input = 2, index_input = 4, texture2d = 0x20;
    constexpr Dword cube = 0x80, load = 0x100, sample = 0x200, mip = 0x1000, autogen = 0x2000, target = 0x4000;
    constexpr Dword blend = 0x8000, depth = 0x10000, cpu_lockable = 0x20000;
    if (!format) throw Failure{invalid};
    if (format > 115 && !(format >= 130 && format <= 132) && format != 189 && format != 190)
        throw Failure{0x80004005}; // E_FAIL for an unknown format
    constexpr Dword cast_within_layout = 0x100000;
    if (typeless(format)) {
        const auto storage = texture_format(format);
        if (!storage || (metal::compressed(*storage) && !queue.supports_bc())) return 0;
        return texture2d | cube | mip | cpu_lockable | cast_within_layout;
    }
    Dword flags = vertex_format(format) ? buffer | vertex_input : 0;
    if (format == 42 || format == 57) flags |= buffer | index_input;
    if (const auto encoding = texture_format(format); format != d32_float && encoding) {
        if (metal::compressed(*encoding)) {
            if (queue.supports_bc()) flags |= texture2d | cube | load | sample | mip | cpu_lockable;
        } else if (read_type(format) != dxbc::Component::Float) {
            flags |= texture2d | load | mip | cpu_lockable;
        } else flags |= texture2d | cube | load | sample | mip | autogen | target | blend | cpu_lockable;
    }
    if (feature_level >= 0xb000 && (format == rgba8 || (format >= 41 && format <= 43))) flags |= typed_uav;
    if (format == d32_float) flags |= texture2d | depth;
    if (flags && typeless(type_family(format))) flags |= cast_within_layout;
    return flags;
}

constexpr Dword query_event = 0, query_occlusion = 1, query_predicate = 5;
struct QueryDesc {
    Dword kind{}, flags{};
    Dword size() const { return kind == query_occlusion ? 8 : 4; }
};
static_assert(sizeof(QueryDesc) == 8);

struct DrawState {
    Va layout{}, vertex{}, pixel{}, indices{}, compute{};
    bool signatures_checked{};
    std::array<Va,8> targets{};
    std::array<Va,8> unordered{};
    // Preserve all API slots, including unreferenced high bindings.
    // No geometry shader can exist yet, so its stage only keeps what is set.
    std::array<Va,128> vertex_resources{}, geometry_resources{}, resources{}, compute_resources{};
    std::array<Va,16> vertex_samplers{}, geometry_samplers{}, samplers{}, compute_samplers{};
    std::array<Va,14> vertex_constants{}, geometry_constants{}, pixel_constants{}, compute_constants{};
    Va predicate{};
    Dword predicate_value{};
    std::vector<VertexBinding> streams;
    Dword topology{}, index_format{}, index_offset{};
    Va blend{}, depth_view{}, depth{}, rasterizer{};
    Dword stencil_ref{};
    std::optional<raster::Rect> scissor;
    std::array<float, 4> blend_color{1,1,1,1};
    Dword sample_mask{UINT32_MAX};
    std::optional<metal::Viewport> viewport;
};

// A layout and a vertex shader often use identical bytecode. They have
// distinct COM lifetimes but can share the immutable translation.
struct ShaderCode {
    dxbc::Program program;
    metal::Shader shader;
    std::map<unsigned,metal::Shader> depth_variants;
};

struct Object {
    Kind kind{};
    Dword references{1};
    Va device{}, context{}, resource{};
    // Children retain the DXGI parent. Enumeration caches a weak child.
    // A device's secondary DXGI interface shares its IUnknown and refcount.
    Va parent{}, enumerated{}, alias{}, association{};
    bool read_only{}, presentable{};
    bool tenth{}; // behind Direct3D 10 interfaces
    Dword level{}, flags{};
    Description desc{};
    metal::Image texture;
    TextureRange range;
    struct Access { Mapping mapping; Dword mode; };
    std::map<Dword,Access> maps;
    // Only device contexts own the complete shader-state tables.
    std::unique_ptr<DrawState> bindings;
    // Query brackets survive ClearState. Active entries are weak so the
    // application may abandon a query simply by releasing the object.
    std::vector<Va> active_queries;
    QueryDesc query{};
    std::uint64_t query_result{};
    BufferDescription buffer_desc{};
    Dword first_element{}, elements{};
    metal::Vertices buffer;
    std::shared_ptr<ShaderCode> code;
    std::vector<metal::Attribute> attributes;
    std::unique_ptr<Chain> chain;
    struct Sampling {
        SamplerDesc desc;
        metal::Sampling state;
    };
    std::unique_ptr<Sampling> sampler;
    std::unique_ptr<BlendDesc> blend_desc;
    std::unique_ptr<raster::Depth> depth_desc;
    std::unique_ptr<raster::State> raster_desc;
};

// Vtables contain only guest service tokens. Unsupported entries keep their
// interface name and slot number so the dispatcher can identify a missing API.
struct Slot { unsigned index; Name name; };
constexpr Slot common[] = {{0,"QueryInterface"},{1,"AddRef"},{2,"Release"}};
constexpr Slot device[] = {
    {3,"CreateBuffer"}, {5,"CreateTexture2D"}, {7,"CreateShaderResourceView"},
    {8,"CreateUnorderedAccessView"}, {9,"CreateRenderTargetView"},
    {10,"CreateDepthStencilView"}, {11,"CreateInputLayout"}, {12,"CreateVertexShader"}, {15,"CreatePixelShader"},
    {18,"CreateComputeShader"}, {20,"CreateBlendState"}, {21,"CreateDepthStencilState"}, {22,"CreateRasterizerState"},
    {23,"CreateSamplerState"}, {24,"CreateQuery"}, {25,"CreatePredicate"}, {29,"CheckFormatSupport"},
    {30,"CheckMultisampleQualityLevels"}, {33,"CheckFeatureSupport"}, {37,"GetFeatureLevel"},
    {38,"GetCreationFlags"}, {39,"GetDeviceRemovedReason"}, {40,"GetImmediateContext"}
};
constexpr Slot context[] = {
    {3,"GetDevice"}, {7,"VSSetConstantBuffers"}, {8,"PSSetShaderResources"}, {9,"PSSetShader"}, {10,"PSSetSamplers"},
    {11,"VSSetShader"}, {12,"DrawIndexed"}, {13,"Draw"}, {14,"Map"}, {15,"Unmap"},
    {16,"PSSetConstantBuffers"}, {17,"IASetInputLayout"}, {18,"IASetVertexBuffers"}, {19,"IASetIndexBuffer"},
    {20,"DrawIndexedInstanced"}, {21,"DrawInstanced"}, {23,"GSSetShader"}, {24,"IASetPrimitiveTopology"},
    {25,"VSSetShaderResources"}, {26,"VSSetSamplers"},
    {27,"Begin"}, {28,"End"}, {29,"GetData"}, {30,"SetPredication"},
    {33,"OMSetRenderTargets"}, {35,"OMSetBlendState"}, {36,"OMSetDepthStencilState"},
    {39,"DrawIndexedInstancedIndirect"}, {40,"DrawInstancedIndirect"},
    {41,"Dispatch"}, {42,"DispatchIndirect"}, {43,"RSSetState"}, {44,"RSSetViewports"}, {45,"RSSetScissorRects"},
    {46,"CopySubresourceRegion"}, {47,"CopyResource"}, {48,"UpdateSubresource"}, {50,"ClearRenderTargetView"}, {53,"ClearDepthStencilView"},
    {54,"GenerateMips"}, {60,"HSSetShader"}, {64,"DSSetShader"}, {67,"CSSetShaderResources"}, {68,"CSSetUnorderedAccessViews"},
    {69,"CSSetShader"}, {70,"CSSetSamplers"}, {71,"CSSetConstantBuffers"},
    {72,"VSGetConstantBuffers"}, {73,"PSGetShaderResources"}, {74,"PSGetShader"}, {75,"PSGetSamplers"},
    {76,"VSGetShader"},
    {77,"PSGetConstantBuffers"}, {78,"IAGetInputLayout"}, {79,"IAGetVertexBuffers"}, {80,"IAGetIndexBuffer"},
    {82,"GSGetShader"}, {83,"IAGetPrimitiveTopology"}, {84,"VSGetShaderResources"}, {85,"VSGetSamplers"}, {86,"GetPredication"},
    {89,"OMGetRenderTargets"}, {91,"OMGetBlendState"}, {92,"OMGetDepthStencilState"},
    {94,"RSGetState"}, {95,"RSGetViewports"}, {96,"RSGetScissorRects"}, {98,"HSGetShader"}, {102,"DSGetShader"},
    {105,"CSGetShaderResources"}, {106,"CSGetUnorderedAccessViews"}, {107,"CSGetShader"}, {108,"CSGetSamplers"},
    {109,"CSGetConstantBuffers"}, {110,"ClearState"},
    {111,"Flush"}, {112,"GetType"}, {113,"GetContextFlags"}
};
constexpr Slot factory_methods[] = {
    {6,"GetParent"}, {7,"EnumAdapters"}, {8,"MakeWindowAssociation"}, {9,"GetWindowAssociation"},
    {10,"CreateSwapChain"}, {11,"CreateSoftwareAdapter"}, {12,"EnumAdapters1"}, {13,"IsCurrent"},
    {14,"IsWindowedStereoEnabled"}, {15,"CreateSwapChainForHwnd"}, {16,"CreateSwapChainForCoreWindow"},
    {17,"GetSharedResourceAdapterLuid"}, {24,"CreateSwapChainForComposition"},
    {25,"GetCreationFlags"}, {26,"EnumAdapterByLuid"}, {27,"EnumWarpAdapter"}, {28,"FactoryCheckFeatureSupport"}
};
constexpr Slot adapter_methods[] = {
    {6,"GetParent"}, {7,"EnumOutputs"}, {8,"AdapterDescription"}, {9,"CheckInterfaceSupport"},
    {10,"AdapterDescription1"}
};
constexpr Slot output_methods[] = {
    {6,"GetParent"}, {7,"OutputDescription"}, {8,"GetDisplayModeList"}, {9,"FindClosestMatchingMode"}
};
constexpr Slot dxgi_device_methods[] = {
    {6,"GetParent"}, {7,"GetAdapter"}, {8,"CreateSurface"}, {9,"QueryResourceResidency"},
    {10,"SetGPUThreadPriority"}, {11,"GetGPUThreadPriority"}
};
constexpr Slot swap_chain[] = {
    {6,"GetParent"}, {7,"ChainDevice"}, {8,"Present"}, {9,"GetBuffer"}, {10,"SetFullscreenState"},
    {11,"GetFullscreenState"}, {12,"ChainDescription"}, {13,"ResizeBuffers"}, {15,"GetContainingOutput"},
    {17,"GetLastPresentCount"}, {18,"ChainDescription1"}, {19,"GetFullscreenDesc"}, {20,"GetHwnd"},
    {21,"GetCoreWindow"}, {22,"Present1"}, {23,"IsTemporaryMonoSupported"}, {24,"GetRestrictToOutput"},
    {25,"SetBackgroundColor"}, {26,"GetBackgroundColor"}, {27,"SetRotation"}, {28,"GetRotation"},
    {29,"SetSourceSize"}, {30,"GetSourceSize"}, {31,"SetMaximumFrameLatency"}, {32,"GetMaximumFrameLatency"},
    {33,"GetFrameLatencyWaitableObject"}, {34,"SetMatrixTransform"}, {35,"GetMatrixTransform"},
    {36,"GetCurrentBackBufferIndex"}, {37,"CheckColorSpaceSupport"}, {38,"SetColorSpace1"}, {39,"ResizeBuffers1"}
};
constexpr Slot texture[] = {{3,"GetDevice"}, {7,"ResourceType"}, {10,"TextureDescription"}};
constexpr Slot buffer[] = {{3,"GetDevice"}, {7,"ResourceType"}, {10,"BufferDescription"}};
constexpr Slot unordered_view[] = {{3,"GetDevice"}, {7,"GetResource"}, {8,"UnorderedViewDescription"}};
constexpr Slot sampled_view[] = {{3,"GetDevice"}, {7,"GetResource"}, {8,"ShaderViewDescription"}};
constexpr Slot depth_view[] = {{3,"GetDevice"}, {7,"GetResource"}, {8,"DepthViewDescription"}};
constexpr Slot depth_state[] = {{3,"GetDevice"}, {7,"DepthDescription"}};
constexpr Slot raster_state[] = {{3,"GetDevice"}, {7,"RasterDescription"}};
constexpr Slot blend_state[] = {{3,"GetDevice"}, {7,"BlendDescription"}};
constexpr Slot sampler[] = {{3,"GetDevice"}, {7,"SamplerDescription"}};
constexpr Slot device_child[] = {{3,"GetDevice"}};
constexpr Slot query_methods[] = {{3,"GetDevice"}, {7,"GetDataSize"}, {8,"QueryDescription"}};
constexpr Slot view[] = {{3,"GetDevice"}, {7,"GetResource"}, {8,"ViewDescription"}};
struct Interface { Name name; unsigned count; std::span<const Slot> slots; };
constexpr Interface layout[KindCount] = {
    {"ID3D11Device",43,device}, {"ID3D11DeviceContext",115,context},
    {"ID3D11Texture2D",11,texture}, {"ID3D11RenderTargetView",9,view},
    {"ID3D11Buffer",11,buffer}, {"ID3D11InputLayout",7,device_child},
    {"ID3D11VertexShader",7,device_child}, {"ID3D11PixelShader",7,device_child},
    {"IDXGISwapChain3",40,swap_chain}, {"ID3D11ShaderResourceView",9,sampled_view},
    {"ID3D11SamplerState",8,sampler}, {"ID3D11BlendState",8,blend_state},
    {"ID3D11DepthStencilView",9,depth_view}, {"ID3D11DepthStencilState",8,depth_state},
    {"ID3D11RasterizerState",8,raster_state},
    {"ID3D11Query",9,query_methods}, {"ID3D11Predicate",9,query_methods},
    {"IDXGIFactory5",29,factory_methods}, {"IDXGIAdapter1",11,adapter_methods},
    {"IDXGIOutput",19,output_methods}, {"IDXGIDevice",12,dxgi_device_methods},
    {"ID3D11ComputeShader",7,device_child}, {"ID3D11UnorderedAccessView",9,unordered_view}
};

// The Direct3D 10 counterpart of an interface, without its prefix.
constexpr Name tenth_name(Kind kind) { return layout[kind].name.substr(Name("ID3D11").size()); }

bool accepts(Kind kind, const Guid& id) {
    if (kind == SwapChain)
        return id == unknown || id == dxgi_object || id == dxgi_child || id == interfaces[kind] ||
               id == chain1_id || id == chain2_id || id == chain3_id || id == chain4_id;
    if (kind == DxgiFactory || kind == DxgiAdapter || kind == DxgiOutput || kind == DxgiDevice)
        return id == unknown || id == dxgi_object || id == interfaces[kind] ||
               (kind == DxgiFactory && (id == dxgi_factory || id == factory2_id || id == factory3_id ||
                                        id == factory4_id || id == factory5_id)) ||
               (kind == DxgiAdapter && id == dxgi_adapter);
    return id == unknown || id == interfaces[kind] || (kind != Device && id == child) ||
           ((kind == Texture || kind == Buffer) && id == resource) ||
           ((kind == Query || kind == Predicate) && (id == asynchronous || id == interfaces[Query])) ||
           ((kind == View || kind == ShaderView || kind == DepthView || kind == UnorderedView) && id == base_view);
}

Dword feature_level(Call& c) {
    auto ptr = c.arg(4);
    auto count = Dword(c.arg(5));
    if (!ptr && !count) return 0xb000;
    if (!ptr || !count || count > 32) throw Failure{invalid};
    for (Dword i = 0; i < count; ++i) {
        const auto level = c.memory.read<Dword>(ptr + i * 4);
        if (level == 0xb000 || level == 0xa100 || level == 0xa000) return level;
    }
    throw Failure{unsupported};
}

} // namespace

struct Graphics::Impl {
    Memory& memory;
    VirtualMemory& vm;
    std::mutex& mutex;
    RegisterService& register_service;
    Present& present;
    CreateWaitableEvent& create_event;
    BindEventSignal& bind_signal;
    GraphicsStats stats; // outlives queue, including its final drain
    std::unique_ptr<metal::Queue> queue;
    std::array<metal::Image,6> null_textures;
    metal::Sampling null_sampler;
    metal::Vertices null_buffer;
    std::array<Va, KindCount> tables{};
    std::unordered_map<Va, Object> objects;
    struct Translation {
        std::vector<std::byte> bytes;
        std::shared_ptr<ShaderCode> code;
    };
    static constexpr std::size_t translation_slots = 32;
    std::unique_ptr<Translation[]> translations;
    Va allocated_bytes{};
    std::unique_ptr<d3d9::Runtime> d3d9;
    std::unique_ptr<d3d8::Runtime> d3d8;
    std::unique_ptr<d3d10::Runtime> d3d10;
    std::unique_ptr<ddraw::Runtime> ddraw;
    std::unique_ptr<d3d12::Runtime> d3d12;

    explicit Impl(Graphics& g) : memory(g.memory_), vm(g.vm_), mutex(g.mutex_),
        register_service(g.register_service_), present(g.present_),
        create_event(g.create_event_), bind_signal(g.bind_signal_) {}

    Present presenter() {
        return [this](Va window, unsigned& width, unsigned& height, bool bgra, std::span<const std::byte> data) {
            return present && present(window, width, height, bgra, data);
        };
    }

    d3d9::Runtime& direct3d9() {
        if (!d3d9)
            d3d9 = std::make_unique<d3d9::Runtime>(d3d9::Host{
                memory, vm,
                [this]() -> metal::Queue& {
                    if (!queue) queue = std::make_unique<metal::Queue>(&stats);
                    return *queue;
                },
                [this] { if (queue) queue->flush(); },
                [this](std::string_view name) { return register_service("d3d11.dll", name); }, presenter(), stats});
        return *d3d9;
    }

    d3d8::Runtime& direct3d8() {
        if (!d3d8) d3d8 = std::make_unique<d3d8::Runtime>(memory, vm, direct3d9());
        return *d3d8;
    }

    d3d10::Runtime& direct3d10() {
        if (!d3d10)
            d3d10 = std::make_unique<d3d10::Runtime>(d3d10::Host{
                memory, vm, register_service,
                [this](Name op, Call& c) { return method(op, c); },
                [this](Call& c) { return factory(c, true, true); },
                [this](Va p) {
                    const auto& o = get(p);
                    return o.kind == Device ? o.context : get(o.device).context;
                }});
        return *d3d10;
    }

    ddraw::Runtime& direct_draw() {
        if (!ddraw)
            ddraw = std::make_unique<ddraw::Runtime>(ddraw::Host{
                memory, vm, [this]() -> d3d9::Runtime& { return direct3d9(); }, register_service, presenter(), stats, mutex});
        return *ddraw;
    }

    d3d12::Runtime& direct3d12() {
        if (!d3d12)
            d3d12 = std::make_unique<d3d12::Runtime>(d3d12::Host{
                memory, vm,
                [this]() -> metal::Queue& {
                    if (!queue) queue = std::make_unique<metal::Queue>(&stats);
                    return *queue;
                },
                [this] { if (queue) queue->flush(); },
                [this](std::string_view name) { return register_service("d3d12.dll", name); },
                [this](Va p) {
                    auto it = objects.find(p);
                    return it != objects.end() && it->second.kind == DxgiAdapter;
                },
                [this](Va handle) -> std::function<void()> {
                    return bind_signal ? bind_signal(handle) : std::function<void()>{};
                },
                stats});
        return *d3d12;
    }

    Va allocate(std::size_t n) {
        const auto p = vm.allocate(n, true);
        if (!p) throw Failure{no_memory};
        return p;
    }

    Va vtable(Kind kind, bool tenth) {
        if (!tenth && tables[kind]) return tables[kind];
        if (!register_service) throw std::runtime_error("D3D11 service registry unavailable");
        if (tenth) return direct3d10().vtable(tenth_name(kind));
        const auto& spec = layout[kind];
        std::vector<Va> entries(spec.count);
        auto add = [&](Slot slot) { entries[slot.index] = register_service("d3d11.dll", "D3D11." + std::string(slot.name)); };
        for (auto slot : common) add(slot);
        for (auto slot : spec.slots) add(slot);
        for (unsigned i = 0; i < entries.size(); ++i) {
            if (!entries[i]) entries[i] = register_service("d3d11.dll", std::string(spec.name) + ".slot" + std::to_string(i));
        }
        auto ptr = allocate(entries.size() * sizeof(Va));
        memory.write(ptr, entries.data(), entries.size() * sizeof(Va));
        return tables[kind] = ptr;
    }

    Object& get(Va p, Kind kind = KindCount, Va owner = 0) {
        auto it = objects.find(p);
        if (it == objects.end() || (kind != KindCount && it->second.kind != kind) ||
            (owner && it->second.device != owner)) throw Failure{invalid};
        return it->second;
    }

    // The children of a Direct3D 10 device have such interfaces too. Its
    // context has none, and DXGI objects are the same for all versions.
    Va create(Kind kind, Va owner = 0, Va target = 0, bool tenth = false) {
        if (owner && kind != SwapChain) tenth = get(owner).tenth;
        auto bindings = kind == Context ? std::make_unique<DrawState>() : nullptr;
        auto table = tenth && kind == Context ? Va{} : vtable(kind, tenth);
        auto p = allocate(sizeof(Va));
        try {
            memory.write(p, table);
            auto [it, inserted] = objects.try_emplace(p);
            if (!inserted) throw Failure{invalid};
            auto& o = it->second;
            o.kind = kind;
            o.tenth = tenth;
            o.bindings = std::move(bindings);
            o.device = owner;
            o.resource = target;
            // Each view holds its texture. A texture or context holds the
            // device. The device's context link is weak to avoid a cycle.
            if (owner) ++get(target ? target : owner).references;
        } catch (...) {
            vm.release(p);
            throw;
        }
        return p;
    }

    // Every pipeline slot that can refer to an object.
    template<class Fn>
    static void each_binding(DrawState& state, Fn fn) {
        for (auto* id : {&state.layout, &state.indices, &state.vertex, &state.pixel, &state.compute,
                         &state.blend, &state.depth_view, &state.depth, &state.rasterizer, &state.predicate}) fn(*id);
        for (auto& stream : state.streams) fn(stream.buffer);
        for (auto& id : state.targets) fn(id);
        for (auto& id : state.unordered) fn(id);
        for (auto* slots : {&state.vertex_resources, &state.geometry_resources, &state.resources, &state.compute_resources})
            for (auto& id : *slots) fn(id);
        for (auto* slots : {&state.vertex_samplers, &state.geometry_samplers, &state.samplers, &state.compute_samplers})
            for (auto& id : *slots) fn(id);
        for (auto* slots : {&state.vertex_constants, &state.geometry_constants,
                            &state.pixel_constants, &state.compute_constants})
            for (auto& id : *slots) fn(id);
    }

    // Unlike in Direct3D 11, a Direct3D 10 pipeline holds no reference to the
    // objects bound to it, and the last Release unbinds them. Every slot still
    // counts here, so this is the part of `references` to hide from the guest.
    Dword bound(Va p) {
        const auto& o = get(p);
        if (!o.tenth || o.kind == Device) return 0;
        Dword count{};
        each_binding(*get(get(o.device).context).bindings, [&](Va id) { count += id == p; });
        return count;
    }

    Dword release(Va p) {
        auto& o = get(p);
        if (const auto slots = bound(p)) {
            if (o.references > slots + 1) return --o.references - slots;
            each_binding(*get(get(o.device).context).bindings, [&](Va& id) { if (id == p) id = 0; });
            o.references = 1;
        }
        if (o.references == 1 && queue && (o.texture || o.buffer || o.kind == Context || o.kind == SwapChain))
            queue->flush();
        if (--o.references) return o.references;
        const auto owner = o.resource ? o.resource : o.device;
        const auto parent = o.parent;
        if (parent && get(parent).enumerated == p) get(parent).enumerated = 0;
        if (o.alias) {
            objects.erase(o.alias);
            vm.release(o.alias);
        }
        if (o.kind == Device && o.tenth && o.context) {
            // Everything that could be bound would still hold the device.
            objects.erase(o.context);
            vm.release(o.context);
        }
        if (o.kind == SwapChain) {
            const auto& chain = *o.chain;
            if (chain.d3d12_queue) {
                for (auto buf : chain.buffers) direct3d12().release_object(buf);
                direct3d12().release_object(chain.d3d12_queue);
            } else {
                for (std::size_t i = 1; i < chain.buffers.size(); ++i) release(chain.buffers[i]);
            }
            if (chain.restricted) release(chain.restricted);
            allocated_bytes -= composition_bytes(chain.desc);
        }
        if (o.kind == Context) {
            get(o.device).context = 0;
            clear_state(o);
        }
        if (o.kind == Query || o.kind == Predicate) {
            if (auto context = get(o.device).context) std::erase(get(context).active_queries,p);
        }
        if (o.kind == Buffer) allocated_bytes -= o.buffer_desc.size;
        if (o.kind == Texture) allocated_bytes -= o.desc.size();
        for (const auto& [index, access] : o.maps) vm.release(access.mapping.address);
        objects.erase(p);
        vm.release(p);
        if (owner) release(owner);
        if (parent) release(parent);
        return 0;
    }

    Va immediate(Va d) {
        auto& object = get(d, Device);
        if (!object.context) object.context = create(Context, d);
        else ++get(object.context).references;
        return object.context;
    }

    Va store_texture(Va device, const Description& desc, metal::Image image) {
        const auto p = create(Texture, device);
        auto& o = get(p);
        o.desc = desc;
        o.texture = std::move(image);
        allocated_bytes += desc.size();
        return p;
    }

    Dword check_chain(ChainDesc& desc) {
        // Keep both presentation models windowed. Never modify a host display.
        // ALLOW_MODE_SWITCH is benign while windowed; FRAME_LATENCY_WAITABLE_OBJECT is
        // valid on flip-model swap chains (matching Windows DXGI).
        const Dword allowed_flags = allow_mode_switch | (flip_model(desc) ? frame_latency_waitable : 0u);
        if (!desc.windowed || (desc.effect > 1 && !flip_model(desc)) || (desc.flags & ~allowed_flags) ||
            desc.samples != 1 || desc.quality ||
            (desc.format != rgba8 && desc.format != bgra8) || (desc.usage & ~0x30u)) return unsupported;
        if (!(desc.usage & 0x20u) || !desc.buffers || desc.buffers > 16 ||
            desc.scanline > 3 || desc.scaling > 2) return invalid_call;
        if (desc.effect == 1 && desc.buffers != 1) return unsupported;
        if (flip_model(desc) && desc.buffers < 2) return invalid_call;
        unsigned width{}, height{};
        if (!present || !present(desc.window, width, height, false, {})) return invalid_call;
        if (!desc.width) desc.width = width;
        if (!desc.height) desc.height = height;
        if (!desc.width || !desc.height || desc.width > 16384 || desc.height > 16384)
            return invalid_call;
        desc.pad = desc.tail = 0;
        return 0;
    }

    Va back_buffer(Va device, const ChainDesc& chain) {
        auto bind = render_target | ((chain.usage & 0x10) ? shader_resource : 0);
        Description desc{chain.width, chain.height, 1, 1, chain.format, 1, 0, 0, bind, 0, 0};
        if (allocated_bytes + desc.size() > graphics_budget) throw Failure{no_memory};
        auto format = desc.format == rgba8 ? metal::Format::Rgba8 : metal::Format::Bgra8;
        auto id = store_texture(device, desc, queue->texture(desc.width, desc.height, format, true));
        get(id).presentable = true;
        return id;
    }

    std::vector<Va> back_buffers(Va device, const ChainDesc& desc) {
        const auto count = flip_model(desc) ? desc.buffers : 1;
        const auto requested = Va{desc.width}*desc.height*4*count + composition_bytes(desc);
        if (requested > graphics_budget-allocated_bytes) throw Failure{no_memory};
        std::vector<Va> ids;
        ids.reserve(count);
        try {
            for (unsigned i = 0; i < count; ++i) {
                auto p = back_buffer(device,desc);
                if (i) {
                    get(p).read_only = true;
                    get(p).desc.bind &= ~render_target;
                }
                ids.push_back(p);
            }
        } catch (...) {
            for (auto id : ids) release(id);
            throw;
        }
        return ids;
    }

    Va make_chain(Va device, const ChainDesc& desc) {
        if (flip_model(desc)) {
            for (const auto& entry : objects) {
                const auto& existing = entry.second.chain;
                if (existing && existing->desc.window == desc.window && flip_model(existing->desc))
                    throw Failure{invalid_call};
            }
        }
        auto state = std::make_unique<Chain>();
        state->desc = desc;
        state->buffers = back_buffers(device,desc);
        auto back = state->buffers.front();
        Va chain{};
        try { chain = create(SwapChain, device, back); }
        catch (...) {
            for (auto id : state->buffers) release(id);
            throw;
        }
        release(back);
        allocated_bytes += composition_bytes(desc);
        get(chain).chain = std::move(state);
        return chain;
    }

    std::vector<Va> d3d12_back_buffers(Va cmd_queue, const ChainDesc& desc) {
        const auto count = flip_model(desc) ? desc.buffers : 1;
        if (composition_bytes(desc) > graphics_budget - allocated_bytes) throw Failure{no_memory};
        std::vector<Va> ids;
        ids.reserve(count);
        try {
            for (unsigned i = 0; i < count; ++i) {
                const auto id = direct3d12().create_swapchain_buffer(cmd_queue, desc.width, desc.height, desc.format);
                if (!id) throw Failure{invalid_call};
                ids.push_back(id);
            }
        } catch (...) {
            for (auto id : ids) direct3d12().release_object(id);
            throw;
        }
        return ids;
    }

    Va make_d3d12_chain(Va cmd_queue, const ChainDesc& desc) {
        if (flip_model(desc)) {
            for (const auto& entry : objects) {
                const auto& existing = entry.second.chain;
                if (existing && existing->desc.window == desc.window && flip_model(existing->desc))
                    throw Failure{invalid_call};
            }
        }
        auto state = std::make_unique<Chain>();
        state->desc = desc;
        state->d3d12_queue = cmd_queue;
        state->buffers = d3d12_back_buffers(cmd_queue, desc);
        Va chain{};
        try { chain = create(SwapChain); }
        catch (...) {
            for (auto id : state->buffers) direct3d12().release_object(id);
            throw;
        }
        direct3d12().add_ref(cmd_queue);
        allocated_bytes += composition_bytes(desc);
        get(chain).chain = std::move(state);
        return chain;
    }

    Va create_factory(Name op, Call& c) {
        const unsigned base = op == "CreateDXGIFactory2" ? 1 : 0;
        const auto out = c.arg(base+1);
        if (!out) return bad_pointer;
        memory.write(out,Va{});
        const auto flags = base ? Dword(c.arg(0)) : 0;
        if (flags & ~1u) return invalid;
        if (flags) return 0x887a002d; // DXGI debug layer unavailable
        if (!accepts(DxgiFactory,memory.read<Guid>(c.arg(base)))) return no_interface;
        if (!queue) queue = std::make_unique<metal::Queue>(&stats);
        memory.write(out,create(DxgiFactory));
        return 0;
    }

    // Return a new reference. The adapter/output retains its enumerator,
    // allowing GetParent even after the application's original reference dies.
    Va enumerate(Va parent, Kind kind) {
        auto& root = get(parent);
        if (root.enumerated) {
            ++get(root.enumerated,kind).references;
            return root.enumerated;
        }
        const auto result = create(kind);
        get(result).parent = parent;
        ++root.references;
        root.enumerated = result;
        return result;
    }

    Va adapter_for(Va device) {
        auto& object = get(device,Device);
        if (!object.parent) {
            // D3D11CreateDevice(NULL, HARDWARE, ...) selects the same
            // backend as DXGI adapter zero and supports the same parent walk.
            const auto implicit_factory = create(DxgiFactory);
            try { object.parent = enumerate(implicit_factory,DxgiAdapter); }
            catch (...) { release(implicit_factory); throw; }
            release(implicit_factory);
        }
        return object.parent;
    }

    Va query_interface(Va source, Va iid, Va out) {
        if (!out) return bad_pointer;
        memory.write(out,Va{});
        const auto id = memory.read<Guid>(iid);
        auto& root = get(source);
        auto result = source;
        if (root.kind == Device && (id == dxgi_object || id == interfaces[DxgiDevice])) {
            if (!root.alias) {
                root.alias = create(DxgiDevice);
                get(root.alias).device = source; // weak reference to the controlling identity
            }
            result = root.alias;
        } else if (!(root.tenth ? d3d10::Runtime::accepts(tenth_name(root.kind),std::bit_cast<d3d9::Guid>(id))
                                : accepts(root.kind,id))) return no_interface;
        memory.write(out,result);
        ++root.references;
        return 0;
    }

    Va parent_of(Object& object, Call& c) {
        if (!c.arg(2)) return bad_pointer;
        memory.write(c.arg(2),Va{});
        auto parent = object.parent;
        if (object.kind == DxgiDevice) parent = adapter_for(object.device);
        if (object.kind == SwapChain && !parent) parent = get(adapter_for(object.device)).parent;
        if (!parent) return no_interface;
        return query_interface(parent,c.arg(1),c.arg(2));
    }

    Va factory_method(Name op, Va self, Object& factory, Call& c) {
        if (op == "IsCurrent") return 1;
        if (op == "IsWindowedStereoEnabled") return 0;
        if (op == "GetCreationFlags") return 0;
        if (op == "FactoryCheckFeatureSupport") {
            const auto feature = Dword(c.arg(1));
            const auto data = c.arg(2);
            const auto size = Dword(c.arg(3));
            if (feature != 0 || !data || size != 4) return invalid;
            // Report DXGI_FEATURE_PRESENT_ALLOW_TEARING as unsupported (FALSE).
            memory.write(data, 0u);
            return 0;
        }
        if (op == "EnumAdapterByLuid") {
            if (!c.arg(3)) return invalid_call;
            memory.write(c.arg(3), Va{});
            if (c.arg(1) != dxgi::AdapterDesc{}.luid) return dxgi::not_found;
            const auto adapter = enumerate(self, DxgiAdapter);
            const auto hr = query_interface(adapter, c.arg(2), c.arg(3));
            release(adapter);
            return hr;
        }
        if (op == "EnumWarpAdapter") {
            if (!c.arg(2)) return invalid_call;
            memory.write(c.arg(2), Va{});
            const auto adapter = enumerate(self, DxgiAdapter);
            const auto hr = query_interface(adapter, c.arg(1), c.arg(2));
            release(adapter);
            return hr;
        }
        if (op == "CreateSwapChainForCoreWindow" || op == "CreateSwapChainForComposition" ||
            op == "GetSharedResourceAdapterLuid") return unsupported;
        if (op == "GetWindowAssociation") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1),factory.association);
            return 0;
        }
        if (op == "MakeWindowAssociation") {
            const auto window = c.arg(1);
            const auto flags = Dword(c.arg(2));
            if ((flags & ~7u) || (!window && flags)) return invalid_call;
            unsigned width{}, height{};
            if (window && (!present || !present(window,width,height,false,{}))) return invalid_call;
            // Host window managers, hotkeys and capture settings are untouched.
            factory.association = window;
            return 0;
        }
        if (op == "CreateSoftwareAdapter") {
            if (c.arg(2)) memory.write(c.arg(2),Va{});
            return unsupported;
        }
        const bool modern = op == "CreateSwapChainForHwnd";
        if (!modern && op != "CreateSwapChain") return invalid_call;
        const auto out = c.arg(modern ? 6 : 3);
        if (!out) return invalid_call;
        memory.write(out,Va{});
        if (!c.arg(1) || !c.arg(2)) return invalid_call;
        const bool is_d3d12 = d3d12 && d3d12->is_command_queue(c.arg(1));
        Va device{};
        if (!is_d3d12) {
            const auto& supplied = get(c.arg(1));
            device = supplied.kind == DxgiDevice ? supplied.device : c.arg(1);
            (void)get(device,Device);
        }
        ChainDesc desc{};
        dxgi::ChainDesc1 info;
        Va restriction{};
        if (modern) {
            if (!c.arg(3)) return invalid_call;
            info = memory.read<dxgi::ChainDesc1>(c.arg(3));
            if (info.stereo || info.scaling || (info.alpha && info.alpha != 3)) return unsupported;
            const auto full = c.arg(4) ? memory.read<dxgi::FullscreenDesc>(c.arg(4)) : dxgi::FullscreenDesc{};
            restriction = c.arg(5);
            if (restriction) get(restriction,DxgiOutput);
            desc = {info.width,info.height,full.numerator,full.denominator,info.format,full.scanline,full.scaling,
                    info.samples,info.quality,info.usage,info.buffers,0,c.arg(2),full.windowed,info.effect,info.flags,0};
        } else desc = memory.read<ChainDesc>(c.arg(2));
        if (const auto status = check_chain(desc)) return status;
        Va chain{};
        if (is_d3d12) {
            chain = make_d3d12_chain(c.arg(1), desc);
        } else {
            auto& d = get(device,Device);
            if (!d.parent) d.parent = enumerate(self,DxgiAdapter);
            chain = make_chain(device,desc);
        }
        auto& state = *get(chain).chain;
        state.alpha = info.alpha;
        state.scaling = info.scaling;
        state.restricted = restriction;
        if (restriction) ++get(restriction).references;
        get(chain).parent = self;
        ++factory.references;
        memory.write(out,chain);
        return 0;
    }

    Va output_method(Name op, Call& c) {
        if (op == "OutputDescription") {
            if (!c.arg(1)) return invalid;
            memory.write(c.arg(1),dxgi::OutputDesc{});
            return 0;
        }
        dxgi::Mode mode;
        if (op == "GetDisplayModeList") {
            if (!c.arg(3) || Dword(c.arg(2)) & ~3u) return invalid_call;
            mode.format = Dword(c.arg(1));
            const Dword count = mode.format == rgba8 || mode.format == bgra8;
            const auto capacity = c.arg(4) ? memory.read<Dword>(c.arg(3)) : 0;
            memory.write(c.arg(3),count);
            if (!count || !c.arg(4)) return 0;
            if (!capacity) return dxgi::more_data;
            memory.write(c.arg(4),mode);
            return 0;
        }
        if (op != "FindClosestMatchingMode" || !c.arg(1) || !c.arg(2)) return invalid_call;
        const auto requested = memory.read<dxgi::Mode>(c.arg(1));
        if (bool(requested.width) != bool(requested.height) || (!requested.format && !c.arg(3)))
            return invalid_call;
        mode.format = requested.format ? requested.format : rgba8;
        if (mode.format != rgba8 && mode.format != bgra8) return dxgi::not_found;
        memory.write(c.arg(2),mode);
        return 0;
    }

    Va dxgi_method(Name op, Va self, Object& object, Call& c) {
        if (op == "EnumAdapters" || op == "EnumAdapters1" || op == "EnumOutputs") {
            if (object.kind != (op == "EnumOutputs" ? DxgiAdapter : DxgiFactory) || !c.arg(2)) return invalid_call;
            memory.write(c.arg(2),Va{});
            if (Dword(c.arg(1))) return dxgi::not_found;
            memory.write(c.arg(2),enumerate(self,op == "EnumOutputs" ? DxgiOutput : DxgiAdapter));
            return 0;
        }
        if (object.kind == DxgiFactory) return factory_method(op,self,object,c);
        if (object.kind == DxgiOutput) return output_method(op,c);
        if (object.kind == DxgiAdapter) {
            if (op == "CheckInterfaceSupport") return unsupported;
            if (!c.arg(1)) return invalid;
            dxgi::AdapterDesc1 desc;
            desc.base.shared = graphics_budget;
            if (op == "AdapterDescription") memory.write(c.arg(1),desc.base);
            else if (op == "AdapterDescription1") memory.write(c.arg(1),desc);
            else return invalid_call;
            return 0;
        }
        if (op == "GetAdapter") {
            if (!c.arg(1)) return invalid_call;
            output_reference(c.arg(1),adapter_for(object.device));
            return 0;
        }
        if (op == "QueryResourceResidency") {
            const auto count = Dword(c.arg(3));
            if (count && (!c.arg(1) || !c.arg(2))) return invalid;
            for (Dword i = 0; i < count; ++i) {
                const auto& resource = get(memory.read<Va>(c.arg(1)+i*sizeof(Va)),KindCount,object.device);
                if (resource.kind != Texture && resource.kind != Buffer) return invalid;
            }
            for (Dword i = 0; i < count; ++i)
                memory.write(c.arg(2)+i*sizeof(Dword),1u); // fully resident in unified memory
            return 0;
        }
        if (op == "GetGPUThreadPriority") {
            if (!c.arg(1)) return invalid;
            memory.write(c.arg(1),0u);
            return 0;
        }
        if (op == "SetGPUThreadPriority" && !Dword(c.arg(1))) return 0;
        return unsupported;
    }

    Va factory(Call& c, bool with_chain, bool tenth = false) {
        const auto base = with_chain ? 9u : 7u;
        const auto out_device = c.arg(base), out_level = c.arg(base+1), out_context = c.arg(base+2);
        const auto out_chain = with_chain ? c.arg(8) : 0;
        if (out_chain) memory.write(out_chain, Va{});
        if (out_device) memory.write(out_device, Va{});
        if (out_context) memory.write(out_context, Va{});
        if (out_level) memory.write(out_level, 0u);
        const auto selected = c.arg(0);
        const auto driver = Dword(c.arg(1));
        if (Dword(c.arg(6)) != 7 || c.arg(2) || (selected ? driver != 0 : driver == 0)) return invalid;
        if (selected) get(selected,DxgiAdapter);
        const auto flags = Dword(c.arg(3));
        if (flags & 2) return 0x887a002d; // no native D3D debug layer
        if ((!selected && driver != 1) || (flags & ~0x21u)) return unsupported;
        const auto level = feature_level(c);
        ChainDesc desc{};
        if (with_chain) {
            if (bool(c.arg(7)) != bool(out_chain)) return invalid;
            if (out_chain) {
                desc = memory.read<ChainDesc>(c.arg(7));
                if (auto status = check_chain(desc)) return status;
            }
        }
        if (!queue) queue = std::make_unique<metal::Queue>(&stats);
        if (!out_device && !out_context && !out_chain) {
            if (out_level) memory.write(out_level, level);
            return 0;
        }
        const auto d = create(Device,0,0,tenth);
        auto& o = get(d);
        if (selected) {
            o.parent = selected;
            ++get(selected).references;
        }
        o.level = level;
        o.flags = flags;
        Va ctx{}, chain{};
        try {
            if (tenth) {
                o.context = create(Context, d);
                --o.references; // owned by the device, not by the guest
            }
            if (out_chain) chain = make_chain(d, desc);
            if (out_context) ctx = immediate(d);
            if (out_chain) memory.write(out_chain, chain);
            if (out_context) memory.write(out_context, ctx);
            if (out_level) memory.write(out_level, level);
            if (out_device) memory.write(out_device, d);
            else release(d);
        } catch (...) {
            if (chain) release(chain);
            if (ctx) release(ctx);
            release(d);
            throw;
        }
        return 0;
    }

    void advance_chain(Object& o) {
        const auto& buffers = o.chain->buffers;
        if (auto context = get(o.device).context) {
            auto& bindings = *get(context,Context).bindings;
            for (auto& target : bindings.targets)
                if (target && get(target).resource == o.resource) set(target,0,View,o.device);
            for (auto slots : {&bindings.vertex_resources,&bindings.geometry_resources,
                               &bindings.resources,&bindings.compute_resources})
                for (auto& input : *slots)
                    if (input && get(input).resource == o.resource) set(input,0,ShaderView,o.device);
        }
        std::array<metal::Image,16> images;
        for (std::size_t i = 0; i < buffers.size(); ++i) images[i] = get(buffers[i]).texture;
        queue->rotate(std::span(images).first(buffers.size()));
    }

    Va present_frame(Object& o, Dword interval, Dword flags, const dxgi::PresentParameters& params) {
        auto& state = *o.chain;
        const auto& desc = state.desc;
        if (interval > 4 || (flags & ~0x4bu) || ((flags & 0x40) && !state.restricted)) return invalid_call;
        unsigned width{}, height{};
        if (!present || !present(desc.window,width,height,false,{})) return invalid_call;
        queue->flush();
        if (flags & 1) return 0; // TEST performs no readback, rotation or unbinding.
        const metal::Image surface = state.d3d12_queue
            ? direct3d12().swapchain_buffer_image(state.buffers[state.current_index])
            : get(o.resource,Texture,o.device).texture;
        const auto pitch = desc.width*4u;
        const auto frame_bytes = std::size_t(pitch) * desc.height;
        std::vector<std::byte> bytes;
        if (!params.count && !params.scroll && !params.offset) {
            bytes.resize(frame_bytes);
            // Streaming presents go directly to the compositor's frame,
            // without populating the readback cache on every swap.
            queue->read_region(surface,0,0,desc.width,desc.height,bytes,pitch);
            stats.readback_bytes += bytes.size();
        } else {
            using offscreen::Rect;
            if (desc.effect != flip_sequential || (params.count && !params.dirty) ||
                (!params.scroll && params.offset) || Va{params.count}*sizeof(Rect) > graphics_budget)
                return invalid_call;
            auto fits = [&](const Rect& r) {
                return !r.empty() && r.left >= 0 && r.top >= 0 &&
                       Dword(r.right) <= desc.width && Dword(r.bottom) <= desc.height;
            };
            std::vector<Rect> dirty;
            for (Dword i = 0; i < params.count; ++i) {
                const auto rect = memory.read<Rect>(params.dirty+i*sizeof(Rect));
                if (!fits(rect)) return invalid_call;
                dirty.push_back(rect);
            }
            bytes = state.previous;
            if (params.scroll) {
                const auto dest = memory.read<Rect>(params.scroll);
                const auto delta = params.offset ? memory.read<dxgi::Offset>(params.offset) : dxgi::Offset{};
                const auto sx = std::int64_t(dest.left)-delta.x, sy = std::int64_t(dest.top)-delta.y;
                if (bytes.empty() || !fits(dest) || sx < 0 || sy < 0 ||
                    sx+dest.right-dest.left > desc.width || sy+dest.bottom-dest.top > desc.height)
                    return invalid_call;
                // The scroll rectangle is the destination. Read only the
                // previous composited frame, even when the regions overlap.
                for (int y = dest.top; y < dest.bottom; ++y)
                    std::copy_n(state.previous.data() + (sy+y-dest.top)*pitch + sx*4,
                                (dest.right-dest.left)*4,bytes.data() + y*pitch + dest.left*4);
            }
            if (bytes.empty()) bytes.resize(frame_bytes);
            // Dirty rectangles override scrolled pixels. Restrict Metal
            // readback to those rectangles, respecting the full frame pitch.
            for (const auto& r : dirty) {
                const auto w = r.right-r.left, h = r.bottom-r.top;
                auto output = std::span(bytes).subspan(r.top*pitch + r.left*4);
                queue->read_region(surface,r.left,r.top,w,h,output,pitch);
                stats.readback_bytes += Va(w)*h*4;
            }
        }
        width = desc.width;
        height = desc.height;
        if (!present(desc.window,width,height,desc.format == bgra8,bytes)) return invalid_call;
        if (desc.effect == flip_sequential) state.previous = std::move(bytes);
        if (flip_model(desc) && !(flags & 2)) {
            if (state.d3d12_queue) state.current_index = (state.current_index + 1) % Dword(state.buffers.size());
            else advance_chain(o);
        }
        ++state.presents;
        ++stats.presents;
        return 0;
    }

    Va chain_method(Name op, Object& o, Call& c) {
        auto& state = *o.chain;
        auto& desc = state.desc;
        if (op == "IsTemporaryMonoSupported") return 0;
        if (op == "SetRotation") return Dword(c.arg(1)) == 1 ? 0 : unsupported;
        if (op == "GetCurrentBackBufferIndex") return state.current_index;
        if (op == "SetMaximumFrameLatency") {
            const auto latency = Dword(c.arg(1));
            if (!(desc.flags & frame_latency_waitable) || !latency || latency > 16) return invalid_call;
            state.max_latency = latency;
            return 0;
        }
        if (op == "GetMaximumFrameLatency") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), state.max_latency);
            return 0;
        }
        if (op == "GetFrameLatencyWaitableObject") {
            if (!(desc.flags & frame_latency_waitable)) return 0;
            return create_event ? create_event() : Va{};
        }
        if (op == "CheckColorSpaceSupport") {
            if (!c.arg(2)) return invalid_call;
            memory.write(c.arg(2), Dword(c.arg(1)) == 0 ? 1u : 0u);
            return 0;
        }
        if (op == "SetColorSpace1") return Dword(c.arg(1)) == 0 ? 0 : unsupported;
        if (op == "SetSourceSize" || op == "GetSourceSize" ||
            op == "SetMatrixTransform" || op == "GetMatrixTransform") return unsupported;
        if (op == "ChainDescription1" || op == "GetFullscreenDesc" || op == "GetHwnd" ||
            op == "GetRestrictToOutput" || op == "GetRotation" || op == "SetBackgroundColor" ||
            op == "GetBackgroundColor") {
            const auto out = c.arg(1);
            if (!out) return invalid_call;
            if (op == "ChainDescription1") {
                memory.write(out,dxgi::ChainDesc1{desc.width,desc.height,desc.format,0,desc.samples,
                    desc.quality,desc.usage,desc.buffers,state.scaling,desc.effect,state.alpha,desc.flags});
            } else if (op == "GetFullscreenDesc") {
                memory.write(out,dxgi::FullscreenDesc{desc.numerator,desc.denominator,desc.scanline,
                                                       desc.scaling,desc.windowed});
            } else if (op == "GetHwnd") memory.write(out,desc.window);
            else if (op == "GetRestrictToOutput") output_reference(out,state.restricted);
            else if (op == "GetRotation") memory.write(out,1u);
            else if (op == "GetBackgroundColor") memory.write(out,state.background);
            else state.background = memory.read<std::array<float,4>>(out);
            return 0;
        }
        if (op == "GetCoreWindow") {
            if (c.arg(2)) memory.write(c.arg(2),Va{});
            return no_interface;
        }
        if (op == "ChainDescription" || op == "GetLastPresentCount") {
            if (!c.arg(1)) return bad_pointer;
            if (op == "ChainDescription") memory.write(c.arg(1), desc);
            else memory.write(c.arg(1), state.presents);
            return 0;
        }
        if (op == "ChainDevice" || op == "GetBuffer") {
            const bool buffer = op == "GetBuffer";
            auto out = c.arg(buffer ? 3 : 2);
            if (!out) return bad_pointer;
            memory.write(out, Va{});
            const auto index = Dword(c.arg(1));
            if (buffer && index >= state.buffers.size()) return invalid_call;
            if (state.d3d12_queue) {
                const auto target = buffer ? state.buffers[index] : direct3d12().command_queue_device(state.d3d12_queue);
                return direct3d12().query_interface(target, c.arg(buffer ? 2 : 1), out);
            }
            return query_interface(buffer ? state.buffers[index] : o.device,c.arg(buffer ? 2 : 1),out);
        }
        if (op == "GetContainingOutput") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1),Va{});
            if (state.d3d12_queue) {
                if (!o.parent) return unsupported;
                const auto adapter = enumerate(o.parent, DxgiAdapter);
                const auto output = enumerate(adapter, DxgiOutput);
                release(adapter);
                memory.write(c.arg(1), output);
                return 0;
            }
            memory.write(c.arg(1),enumerate(adapter_for(o.device),DxgiOutput));
            return 0;
        }
        if (op == "SetFullscreenState") {
            if (Dword(c.arg(1))) return unsupported;
            return c.arg(2) ? invalid_call : 0;
        }
        if (op == "GetFullscreenState") {
            if (c.arg(1)) memory.write(c.arg(1), 0u);
            if (c.arg(2)) memory.write(c.arg(2), Va{});
            return 0;
        }
        if (op == "ResizeBuffers" || op == "ResizeBuffers1") {
            // Views and context bindings contribute transitive references.
            // Keep the old texture live if validation or allocation fails.
            if (state.d3d12_queue) {
                for (auto buffer : state.buffers)
                    if (!direct3d12().is_exclusive(buffer)) return invalid_call;
            } else {
                for (auto buffer : state.buffers)
                    if (get(buffer,Texture,o.device).references != 1) return invalid_call;
            }
            auto next = desc;
            if (Dword(c.arg(1))) next.buffers = Dword(c.arg(1));
            next.width = Dword(c.arg(2));
            next.height = Dword(c.arg(3));
            if (Dword(c.arg(4))) next.format = Dword(c.arg(4));
            next.flags = Dword(c.arg(5));
            if (auto status = check_chain(next)) return status;
            if (state.d3d12_queue) {
                auto replacements = d3d12_back_buffers(state.d3d12_queue, next);
                std::swap(replacements, state.buffers);
                state.current_index = 0;
                allocated_bytes -= composition_bytes(desc);
                allocated_bytes += composition_bytes(next);
                state.previous = std::vector<std::byte>();
                desc = next;
                for (auto old : replacements) direct3d12().release_object(old);
                return 0;
            }
            auto replacements = back_buffers(o.device,next);
            std::swap(replacements,state.buffers);
            o.resource = state.buffers.front();
            allocated_bytes -= composition_bytes(desc);
            allocated_bytes += composition_bytes(next);
            state.previous = std::vector<std::byte>();
            desc = next;
            for (auto old : replacements) release(old);
            return 0;
        }
        if (op != "Present" && op != "Present1") return invalid;
        if (op == "Present1" && !c.arg(3)) return invalid_call;
        const auto params = op == "Present1" ? memory.read<dxgi::PresentParameters>(c.arg(3))
                                              : dxgi::PresentParameters{};
        return present_frame(o,Dword(c.arg(1)),Dword(c.arg(2)),params);
    }

    std::span<const std::byte> texels(Va source, Dword pitch, Dword row, Dword height,
                                      std::unique_ptr<std::byte[]>& data) {
        const auto span = Va{height-1} * pitch + row;
        if (!source || pitch < row) throw Failure{invalid};
        if (source > UINT64_MAX - span) throw Failure{bad_pointer};
        if (pitch == row)
            if (auto bytes = graphics::flat_bytes(memory, source, span); !bytes.empty()) return bytes;
        // Every byte is written before submission. For padded input, do
        // not touch padding that might cross a checked page.
        const auto size = Va{row} * height;
        data = std::make_unique_for_overwrite<std::byte[]>(size);
        if (pitch == row) memory.read(source, data.get(), size);
        else for (Va y = 0; y < height; ++y)
            memory.read(source + y*pitch, data.get() + y*row, row);
        return {data.get(),size};
    }

    Va create_texture(Va d, Call& c) {
        const auto out = c.arg(3);
        if (out) memory.write(out, Va{});
        if (!c.arg(1)) return invalid;
        auto desc = memory.read<Description>(c.arg(1));
        if (!desc.width || !desc.height || desc.width > 16384 || desc.height > 16384 ||
            !desc.layers || desc.layers > 2048 || !desc.samples) return invalid;
        const auto maximum = Dword(std::bit_width(std::max(desc.width,desc.height)));
        if (!desc.mips) desc.mips = maximum;
        if (desc.mips > maximum) return invalid;
        // R32_TYPELESS is one DWORD wide for either interpretation.
        // Keep depth data in private Metal depth storage across passes.
        auto format = texture_format(desc.format);
        if (desc.format == r32_typeless && (desc.bind & depth_target)) format = metal::Format::Depth32;
        if (!format || desc.samples != 1 || desc.quality || (desc.misc & ~(generate_mips | texture_cube)))
            return unsupported;
        if (desc.misc & texture_cube) {
            if (desc.width != desc.height || desc.layers%6 || desc.cpu) return invalid;
            if (desc.layers > 6 && get(d).level < 0xa100) return unsupported;
        }
        if (metal::compressed(*format)) {
            if (!queue->supports_bc()) return unsupported;
            if (((desc.width | desc.height) & 3) || (desc.misc & generate_mips) ||
                (desc.bind & ~shader_resource)) return invalid;
        }
        if (read_type(desc.format) != dxbc::Component::Float &&
            ((desc.bind & render_target) || desc.misc)) return unsupported;
        if (desc.bind & unordered_access) {
            const auto view_format = desc.format == r32_typeless ? 41u : desc.format;
            if (!(format_support(view_format,get(d).level,*queue) & typed_uav) ||
                desc.layers != 1 || desc.usage) return unsupported;
        }
        if ((desc.misc & generate_mips) &&
            (desc.usage || !(desc.bind & render_target) || !(desc.bind & shader_resource))) return invalid;
        if (*format == metal::Format::Depth32) {
            const auto allowed = depth_target | (desc.format == r32_typeless ? shader_resource : 0u);
            if (!(desc.bind & depth_target) || (desc.bind & ~allowed) || desc.usage || desc.cpu || c.arg(2) ||
                desc.mips != 1 || desc.layers != 1) return unsupported;
        } else if (desc.usage == staging) {
            if (desc.bind || !desc.cpu || desc.cpu & ~(cpu_read | cpu_write)) return invalid;
        } else if (desc.usage == dynamic) {
            if (desc.cpu != cpu_write || desc.bind & ~shader_resource) return invalid;
            if (desc.mips != 1 || desc.layers != 1) return unsupported;
        } else {
            if (desc.usage > 1 || desc.cpu || (desc.bind & ~(render_target | shader_resource | unordered_access))) return unsupported;
            if (desc.usage == 1 && (!c.arg(2) || (desc.bind & render_target))) return invalid;
        }
        if (!out) return 1; // S_FALSE, descriptor validation without creation
        if (allocated_bytes + desc.size() > graphics_budget) return no_memory;
        auto image = queue->texture(desc.width, desc.height, *format, desc.bind & render_target,
                                    desc.mips, desc.layers, desc.bind & unordered_access);
        if (auto initial = c.arg(2)) {
            // D3D11CalcSubresource orders mip levels inside each array slice.
            for (Dword index = 0; index < desc.mips*desc.layers; ++index) {
                const auto level = index % desc.mips, layer = index / desc.mips;
                const auto source = memory.read<Va>(initial + index*16);
                const auto pitch = memory.read<Dword>(initial + index*16 + 8);
                const auto row = desc.row_bytes(desc.mip_width(level));
                std::unique_ptr<std::byte[]> scratch;
                auto data = texels(source,pitch,row,desc.rows(desc.mip_height(level)),scratch);
                queue->upload(image,data,row,level,layer);
            }
        }
        memory.write(out, store_texture(d, desc, std::move(image)));
        return 0;
    }

    Va texture_view(Kind kind, Va device, Va target, Va out, const TextureRange& range, Dword requested) {
        const auto& resource = get(target,Texture,device);
        const auto& desc = resource.desc;
        const auto format = requested ? requested : desc.format;
        // Ordinary typed resources keep their fixed format. Swap chain
        // buffers are the exception and may be reinterpreted for output.
        const bool flexible = typeless(desc.format) || resource.presentable;
        if (desc.format == r32_typeless) {
            if (format < 41 || format > 43 ||
                (format != 41 && ((desc.bind & depth_target) || kind == View || range.array() || range.cube())))
                return invalid;
        } else if (typeless(format) || (format != desc.format &&
                   (!flexible || type_family(format) != type_family(desc.format)))) return invalid;
        if (!out) return 1;
        auto image = (desc.bind & depth_target) ? resource.texture :
            queue->view(resource.texture,range.first_level,range.levels,
                        range.first_layer,range.layers,range.array(),range.cube(),texture_format(format));
        auto id = create(kind,device,target);
        auto& view = get(id);
        view.texture = std::move(image);
        view.range = range;
        view.desc = desc;
        view.desc.format = format;
        view.desc.width = desc.mip_width(range.first_level);
        view.desc.height = desc.mip_height(range.first_level);
        view.desc.mips = range.levels;
        view.desc.layers = range.layers;
        memory.write(out,id);
        return 0;
    }

    Va create_buffer_view(Va d, Call& c, Kind kind) {
        const bool write = kind == UnorderedView;
        const auto& desc = get(c.arg(1),Buffer,d).buffer_desc;
        if (!(desc.bind & (write ? unordered_access : shader_resource))) return invalid;
        const bool raw = desc.misc & raw_buffer;
        if (!raw && !(desc.misc & structured_buffer)) return unsupported;
        const auto capacity = desc.size / (raw ? 4u : desc.stride);
        Dword first = 0, count = capacity;
        if (c.arg(2)) {
            const auto v = memory.read<std::array<Dword,5>>(c.arg(2));
            if (v[0] != (raw ? r32_typeless : 0u) || v[1] != (raw && !write ? view_buffer_ex : view_buffer))
                return invalid;
            if ((raw && v[4] != 1) || (!raw && write && v[4])) return unsupported;
            first = v[2];
            count = v[3];
            if (!count || first >= capacity || count > capacity-first) return invalid;
        } else if (raw) return invalid; // raw format and flag must be explicit
        if (!c.arg(3)) return 1;
        const auto id = create(kind,d,c.arg(1));
        auto& view = get(id);
        view.first_element = first;
        view.elements = count;
        memory.write(c.arg(3),id);
        return 0;
    }

    Va create_view(Va d, Call& c, Kind kind = View) {
        const auto out = c.arg(3);
        if (out) memory.write(out, Va{});
        if (kind == UnorderedView && get(c.arg(1),KindCount,d).kind == Buffer)
            return create_buffer_view(d,c,kind);
        const auto& texture = get(c.arg(1),Texture,d).desc;
        if (!(texture.bind & (kind == View ? render_target : unordered_access))) return invalid;
        Dword requested{};
        TextureRange range;
        if (auto desc = c.arg(2)) {
            const auto v = memory.read<std::array<Dword,3>>(desc);
            requested = v[0];
            if (v[2] >= texture.mips ||
                v[1] != (texture.layers > 1 ? view_texture2d_array : view_texture2d)) return invalid;
            range.first_level = v[2];
            if (texture.layers > 1) {
                range.first_layer = memory.read<Dword>(desc+12);
                range.layers = memory.read<Dword>(desc+16);
                if (range.first_layer >= texture.layers || !range.layers ||
                    range.layers > texture.layers-range.first_layer) return invalid;
            }
        } else range.layers = texture.layers;
        if (range.layers != 1) return unsupported; // no layered render-target output yet
        return texture_view(kind,d,c.arg(1),out,range,requested);
    }

    Va create_depth_view(Va device, Call& c) {
        auto out = c.arg(3);
        if (out) memory.write(out, Va{});
        const auto& texture = get(c.arg(1), Texture, device);
        if (!(texture.desc.bind & depth_target)) return invalid;
        if (auto desc = c.arg(2)) {
            const auto v = memory.read<std::array<Dword, 4>>(desc);
            const auto format = v[0] ? v[0] : texture.desc.format;
            if (format != d32_float || v[1] != dsv_texture2d || v[2] || v[3]) return invalid;
        } else if (texture.desc.format != d32_float) return invalid;
        if (!out) return 1;
        memory.write(out, create(DepthView, device, c.arg(1)));
        return 0;
    }

    Va create_shader_view(Va device, Call& c) {
        auto out = c.arg(3);
        if (out) memory.write(out, Va{});
        if (get(c.arg(1),KindCount,device).kind == Buffer)
            return create_buffer_view(device,c,ShaderView);
        const auto& texture = get(c.arg(1),Texture,device).desc;
        if (!(texture.bind & shader_resource)) return invalid;
        const bool cube = texture.misc & texture_cube;
        const auto planar = texture.layers > 1 ? view_texture2d_array : view_texture2d;
        Dword requested{};
        TextureRange range{0,texture.mips,0,texture.layers,
                           cube ? (texture.layers > 6 ? view_cube_array : view_cube) : planar};
        if (auto desc = c.arg(2)) {
            const auto v = memory.read<std::array<Dword,4>>(desc);
            range.dimension = v[1];
            requested = v[0];
            if (v[2] >= texture.mips ||
                (v[1] != planar && !(cube && range.cube()))) return invalid;
            range.first_level = v[2];
            range.levels = v[3] == UINT32_MAX ? texture.mips-v[2] : v[3];
            if (!range.levels || range.levels > texture.mips-v[2]) return invalid;
            if (range.array()) {
                // A cube-array SRV starts at a face index but its count
                // is in whole cubes. Validate before conversion to faces.
                const Dword unit = range.cube() ? 6 : 1;
                range.first_layer = memory.read<Dword>(desc+16);
                auto count = memory.read<Dword>(desc+20);
                if (range.first_layer >= texture.layers || range.first_layer%unit) return invalid;
                const auto capacity = (texture.layers-range.first_layer)/unit;
                if (count == UINT32_MAX) count = capacity;
                if (!count || count > capacity) return invalid;
                range.layers = count*unit;
            } else if (range.cube()) range.layers = 6;
        }
        return texture_view(ShaderView,device,c.arg(1),out,range,requested);
    }

    // Identical immutable state objects on a device have COM identity.
    template<class T>
    Va cache_state(Va device, Va out, Kind kind, const T& desc, std::unique_ptr<T> Object::*field) {
        if (!out) return 1;
        for (auto& [id, obj] : objects) {
            if (obj.kind == kind && obj.device == device && *(obj.*field) == desc) {
                memory.write(out, id);
                ++obj.references;
                return 0;
            }
        }
        auto state = std::make_unique<T>(desc);
        auto id = create(kind, device);
        get(id).*field = std::move(state);
        memory.write(out, id);
        return 0;
    }

    Va create_depth_state(Va device, Call& c) {
        auto out = c.arg(2);
        if (out) memory.write(out, Va{});
        if (!c.arg(1)) return invalid;
        auto desc = memory.read<raster::Depth>(c.arg(1));
        if (desc.stencil) return unsupported;
        if (desc.write > 1 || !desc.compare || desc.compare > 8) return invalid;
        desc.enabled = desc.enabled != 0;
        desc.pad = {};
        return cache_state(device, out, DepthState, desc, &Object::depth_desc);
    }

    Va create_raster_state(Va device, Call& c) {
        auto out = c.arg(2);
        if (out) memory.write(out, Va{});
        if (!c.arg(1)) return invalid;
        auto desc = memory.read<raster::State>(c.arg(1));
        if (desc.cull < 1 || desc.cull > 3) return invalid;
        if (desc.fill != 3 || desc.bias || desc.clamp != 0 || desc.slope != 0 || desc.multisample || desc.antialias)
            return unsupported;
        desc.counter_clockwise = desc.counter_clockwise != 0;
        desc.depth_clip = desc.depth_clip != 0;
        desc.scissor = desc.scissor != 0;
        return cache_state(device, out, RasterState, desc, &Object::raster_desc);
    }

    Va create_blend(Va device, Call& c) {
        auto out = c.arg(2);
        if (out) memory.write(out, Va{});
        if (!c.arg(1)) return invalid;
        auto desc = memory.read<BlendDesc>(c.arg(1));
        // Direct3D 10.0 has an enable and a mask, if not factors, per target.
        const auto& d = get(device);
        if (desc.coverage || (desc.independent && !d.tenth && d.level < 0xa100)) return unsupported;
        // Only slot zero is significant without independent blending.
        // Ignore reserved bytes for state object identity.
        desc.independent = desc.independent != 0;
        for (unsigned i = 0; i < desc.targets.size(); ++i) {
            auto& target = desc.targets[i];
            if (i && !desc.independent) { target = {}; continue; }
            target.pad = {};
            target.enabled = target.enabled != 0;
            blending(target);
        }
        return cache_state(device, out, BlendState, desc, &Object::blend_desc);
    }

    Va create_sampler(Va device, Call& c) {
        auto out = c.arg(2);
        if (out) memory.write(out, Va{});
        if (!c.arg(1)) return invalid;
        const auto desc = memory.read<SamplerDesc>(c.arg(1));
        if ((desc.filter & ~0x95u) || desc.bias != 0) return unsupported;
        const bool compare = desc.filter & 0x80;
        if (compare && !desc.comparison) return invalid;
        if (desc.anisotropy > 16 || desc.comparison > 8 || !std::isfinite(desc.minimum) ||
            !std::isfinite(desc.maximum) || desc.minimum > desc.maximum) return invalid;
        auto address = [](Dword value) {
            switch (value) {
            case 1: return metal::Address::Repeat;
            case 2: return metal::Address::Mirror;
            case 3: return metal::Address::Clamp;
            default: throw Failure{unsupported};
            }
        };
        auto u = address(desc.u), v = address(desc.v), w = address(desc.w);
        if (!out) return 1;
        // Identical immutable state objects on a device have COM identity.
        for (auto& [id, obj] : objects) {
            if (obj.kind == Sampler && obj.device == device && obj.sampler->desc == desc) {
                memory.write(out, id);
                ++obj.references;
                return 0;
            }
        }
        auto sampler = queue->sampler(desc.filter & 0x10, desc.filter & 4, u, v, w,
                                      desc.filter & 1, desc.minimum, desc.maximum,
                                      compare ? raster::comparison(desc.comparison) : metal::Compare::Never);
        auto state = std::make_unique<Object::Sampling>(desc, std::move(sampler));
        auto id = create(Sampler, device);
        get(id).sampler = std::move(state);
        memory.write(out, id);
        return 0;
    }

    Va map(Object& obj, Call& c) {
        const auto mode = Dword(c.arg(3)), flags = Dword(c.arg(4));
        const auto out = c.arg(5);
        const auto index = Dword(c.arg(2));
        if (!out || (obj.kind == Buffer ? index != 0 : index >= obj.desc.mips*obj.desc.layers)) return invalid;
        auto staging_access = [&](const auto& desc) {
            return desc.usage == staging && mode >= 1 && mode <= 3 && !(flags & ~0x100000u) &&
                   (mode == 2 || (desc.cpu & cpu_read)) && (mode == 1 || (desc.cpu & cpu_write));
        };
        Dword pitch, size, level{}, layer{};
        if (obj.kind == Buffer) {
            const auto& desc = obj.buffer_desc;
            // WRITE_NO_OVERWRITE in D3D11.0 applies only to VB/IB data.
            const bool dynamic_write = desc.usage == dynamic && !flags &&
                                       (mode == 4 || (mode == 5 && (desc.bind & 3)));
            if (!dynamic_write && !staging_access(desc)) return invalid;
            pitch = size = desc.size;
        } else {
            const auto& desc = obj.desc;
            // WRITE_DISCARD publishes fresh bytes on Unmap. Completed Metal
            // commands cannot still reference the texture's old contents.
            const bool discard = desc.usage == dynamic && mode == 4 && !flags;
            if (!discard && !staging_access(desc)) return invalid;
            level = index % desc.mips;
            layer = index / desc.mips;
            pitch = (desc.row_bytes(desc.mip_width(level)) + 255) & ~255u;
            size = pitch * desc.rows(desc.mip_height(level));
        }
        if (obj.maps.contains(index)) return invalid_call;
        queue->flush();
        // Guest memory is isolated. Its pitch need not match physical Metal
        // storage and no returned pointer can alias Darwin memory.
        const auto ptr = allocate(size);
        try {
            if (mode == 5 || mode == 1 || mode == 3) {
                std::vector<std::byte> data(size);
                if (obj.kind == Buffer) {
                    queue->read_buffer(obj.buffer, data);
                    if (obj.buffer_desc.usage == staging) stats.readback_bytes += size;
                } else {
                    stats.readback_bytes += queue->read(obj.texture,data,pitch,level,layer);
                }
                memory.write(ptr, data.data(), size);
            }
            Mapping mapped{ptr, pitch, size};
            obj.maps.emplace(index,Object::Access{mapped,mode});
            memory.write(out,mapped);
        } catch (...) {
            obj.maps.erase(index);
            vm.release(ptr);
            throw;
        }
        return 0;
    }

    void unmap(Object& obj, Dword index) {
        auto entry = obj.maps.find(index);
        if (entry == obj.maps.end()) throw Failure{invalid_call};
        const auto& mapping = entry->second.mapping;
        if (entry->second.mode != 1) {
            std::vector<std::byte> scratch;
            const auto data = graphics::upload_bytes(memory, mapping.address, mapping.size, scratch);
            if (obj.kind == Buffer) queue->update_buffer(obj.buffer, 0, data);
            else queue->upload(obj.texture,data,mapping.pitch,index % obj.desc.mips,index / obj.desc.mips);
        }
        vm.release(mapping.address);
        obj.maps.erase(entry);
    }

    Va update_subresource(Object& ctx, Call& c) {
        auto& dst = get(c.arg(1), KindCount, ctx.device);
        const auto index = Dword(c.arg(2));
        if (dst.read_only || !dst.maps.empty() || (dst.desc.bind & depth_target) ||
            !((dst.kind == Buffer && !dst.buffer_desc.usage) || (dst.kind == Texture && !dst.desc.usage)))
            throw std::runtime_error("D3D11 UpdateSubresource requires an unmapped default resource");
        const bool buffer = dst.kind == Buffer;
        if (buffer ? index != 0 : index >= dst.desc.mips*dst.desc.layers)
            throw std::runtime_error("D3D11 invalid UpdateSubresource index");
        const auto level = buffer ? 0 : index % dst.desc.mips;
        const Dword width = buffer ? dst.buffer_desc.size : dst.desc.mip_width(level);
        const Dword height = buffer ? 1 : dst.desc.mip_height(level);
        const auto box = c.arg(3) ? memory.read<Box>(c.arg(3)) : Box{0,0,0,width,height,1};
        if (box.left >= box.right || box.top >= box.bottom || box.front >= box.back) return 0;
        if (box.right > width || box.bottom > height || box.back > 1 || !c.arg(4))
            throw std::runtime_error("D3D11 invalid UpdateSubresource region");
        if (buffer) {
            if (dst.buffer_desc.bind == constant_buffer && c.arg(3))
                throw std::runtime_error("D3D11 constant buffer requires a full update");
            std::vector<std::byte> scratch;
            const auto data = graphics::upload_bytes(memory, c.arg(4), box.right - box.left, scratch);
            queue->update_buffer(dst.buffer, box.left, data);
        } else {
            const auto format = dst.desc.encoding();
            if (!metal::aligned(format,box.left,box.right,width) || !metal::aligned(format,box.top,box.bottom,height))
                throw std::runtime_error("D3D11 misaligned compressed texture update");
            const auto pitch = Dword(c.arg(5)), row = dst.desc.row_bytes(box.right-box.left);
            if (pitch < row) throw std::runtime_error("D3D11 short UpdateSubresource source pitch");
            std::unique_ptr<std::byte[]> scratch;
            auto data = texels(c.arg(4),pitch,row,dst.desc.rows(box.bottom-box.top),scratch);
            queue->upload_region(dst.texture, box.left, box.top, box.right-box.left, box.bottom-box.top,
                                 data,level,index / dst.desc.mips);
        }
        return 0;
    }

    std::shared_ptr<ShaderCode> program(Va address, Va length, dxbc::Stage stage) {
        if (!address || !length || length > (1u << 20)) throw Failure{invalid};
        std::vector<std::byte> bytes;
        const auto input = graphics::upload_bytes(memory, address, length, bytes);
        // Verify every byte on hits. Translate an owned snapshot on misses
        // so the guest cannot change the container between parser passes.
        const std::string_view key(reinterpret_cast<const char*>(input.data()), input.size());
        const auto index = std::hash<std::string_view>{}(key) % translation_slots;
        if (translations) {
            const auto& slot = translations[index];
            if (slot.code && slot.code->program.stage == stage && std::ranges::equal(slot.bytes, input)) return slot.code;
        }
        if (bytes.empty()) bytes.assign(input.begin(), input.end());
        auto result = dxbc::translate(bytes, stage);
        if (!result) throw Failure{invalid};
        auto code = std::make_shared<ShaderCode>();
        code->program = std::move(*result);
        // At most 2 MiB of containers and 4 MiB of generated source.
        if (length <= 65536 && code->program.msl.capacity() <= (4u << 20) / translation_slots) {
            if (!translations) translations = std::make_unique<Translation[]>(translation_slots);
            translations[index] = {std::move(bytes),code};
        }
        return code;
    }

    static metal::Stage metal_stage(Kind kind) {
        return kind == ComputeShader ? metal::Stage::Compute :
               kind == VertexShader ? metal::Stage::Vertex : metal::Stage::Fragment;
    }

    Va create_shader(Va d, Call& c, Kind kind) {
        const auto out = c.arg(4);
        if (out) memory.write(out, Va{});
        if (c.arg(3)) return unsupported;
        const auto stage = kind == ComputeShader ? dxbc::Stage::Compute :
                           kind == VertexShader ? dxbc::Stage::Vertex : dxbc::Stage::Pixel;
        auto code = program(c.arg(1),c.arg(2),stage);
        if (code->program.model5 && get(d).level < 0xb000) return unsupported;
        if (!out) return 1;
        if (!code->shader) code->shader = queue->compile(code->program.msl,metal_stage(kind));
        auto p = create(kind,d);
        get(p).code = std::move(code);
        memory.write(out, p);
        ++stats.translated_shaders;
        return 0;
    }

    Va create_layout(Va d, Call& c) {
        const auto out = c.arg(5);
        if (out) memory.write(out, Va{});
        auto code = program(c.arg(3), c.arg(4), dxbc::Stage::Vertex);
        if (code->program.model5 && get(d).level < 0xb000) return unsupported;
        const auto& inputs = code->program.inputs;
        auto count = Dword(c.arg(2));
        if (!count || count != inputs.size()) return invalid;
        std::vector<metal::Attribute> attributes;
        attributes.reserve(count);
        std::array<Dword,32> end{};
        for (unsigned i = 0; i < count; ++i) {
            const auto element = memory.read<InputElement>(c.arg(1) + i * sizeof(InputElement));
            const auto format = vertex_format(element.format);
            if (!format) return unsupported;
            if (element.slot >= end.size() || element.classification > 1 ||
                (!element.classification && element.step)) return invalid;
            auto same = std::ranges::find(attributes, element.slot, &metal::Attribute::slot);
            if (same != attributes.end() &&
                (same->per_instance != bool(element.classification) || same->step != element.step)) return invalid;
            std::string name;
            for (unsigned j = 0; j <= 64; ++j) {
                auto ch = memory.read<char>(element.name + j);
                if (!ch) break;
                if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
                name.push_back(ch);
            }
            auto match = std::ranges::find_if(inputs, [&](const auto& sem) {
                return sem.name == name && sem.index == element.index;
            });
            if (match == inputs.end() ||
                std::ranges::find(attributes, match->reg, &metal::Attribute::index) != attributes.end()) return invalid;
            // APPEND_ALIGNED_ELEMENT advances within its input slot even
            // when the application interleaves declarations for other slots.
            const auto offset = element.offset == UINT32_MAX ? end[element.slot] : element.offset;
            const auto width = metal::vertex_width(*format);
            if (offset > 2048 - width || offset % 4) return invalid;
            attributes.push_back({match->reg, offset, element.slot, *format,
                                  bool(element.classification), element.step});
            end[element.slot] = offset + width;
        }
        if (!out) return 1;
        auto p = create(Layout, d);
        auto& o = get(p);
        o.code = std::move(code);
        o.attributes = std::move(attributes);
        memory.write(out, p);
        return 0;
    }

    Va create_buffer(Va d, Call& c) {
        const auto out = c.arg(3);
        if (out) memory.write(out, Va{});
        if (!c.arg(1)) return invalid;
        const auto desc = memory.read<BufferDescription>(c.arg(1));
        if (!desc.size || (desc.usage == 1 && !c.arg(2))) return invalid;
        if ((desc.bind & constant_buffer) && (desc.bind != constant_buffer || desc.size % 16 || desc.size > 65536))
            return invalid;
        if ((desc.bind & ~(7u | shader_resource | unordered_access)) || desc.usage > staging ||
            (desc.misc & ~(draw_indirect_args | raw_buffer | structured_buffer))) return unsupported;
        if ((desc.bind & unordered_access) && (desc.usage || get(d).level < 0xb000)) return unsupported;
        if (desc.misc & structured_buffer) {
            if (desc.misc & raw_buffer || desc.bind & 7 || !desc.stride || desc.stride > 2048 ||
                desc.stride % 4 || desc.size % desc.stride) return invalid;
        } else {
            if (desc.stride || ((desc.misc & raw_buffer) && (desc.size%4 || desc.bind & constant_buffer)))
                return invalid;
            if ((desc.bind & (shader_resource | unordered_access)) && !(desc.misc & raw_buffer)) return unsupported;
        }
        if (desc.usage == staging) {
            if (desc.bind || desc.misc || !desc.cpu || desc.cpu & ~(cpu_read|cpu_write)) return invalid;
        } else {
            if (desc.cpu != (desc.usage == dynamic ? cpu_write : 0)) return invalid;
            if (desc.usage == dynamic && (desc.misc || !desc.bind)) return invalid;
        }
        const auto source = c.arg(2) ? memory.read<Va>(c.arg(2)) : 0;
        if (c.arg(2) && !source) return invalid;
        if (!out) return 1;
        if (allocated_bytes + desc.size > graphics_budget) return no_memory;
        std::vector<std::byte> scratch;
        auto buffer = source ? queue->vertices(graphics::upload_bytes(memory, source, desc.size, scratch))
                             : queue->zero_vertices(desc.size);
        const auto p = create(Buffer, d);
        auto& o = get(p);
        o.buffer = std::move(buffer);
        o.buffer_desc = desc;
        allocated_bytes += desc.size;
        memory.write(out, p);
        return 0;
    }

    void set(Va& slot, Va target, Kind kind, Va owner) {
        if (slot == target) return;
        if (target) ++get(target, kind, owner).references;
        auto old = std::exchange(slot, target);
        if (old) release(old);
    }

    void clear_state(Object& ctx) {
        auto state = std::exchange(*ctx.bindings, DrawState{});
        each_binding(state, [&](Va id) { if (id) release(id); });
    }

    bool overlaps(Va input, Va output) {
        if (!input || !output) return false;
        const auto& a = get(input);
        const auto& b = get(output);
        // An output view in this profile always selects one mip and slice.
        return a.resource == b.resource && a.range.contains(b.range);
    }

    void unbind_reads(Object& ctx, Va output) {
        auto& state = *ctx.bindings;
        for (auto slots : {&state.vertex_resources,&state.geometry_resources,&state.resources,&state.compute_resources})
            for (auto& id : *slots)
                if (overlaps(id,output)) set(id,0,ShaderView,ctx.device);
    }

    void shader_bindings(Name op, Object& ctx, Call& c) {
        const auto first = Dword(c.arg(1)), count = Dword(c.arg(2));
        if (!count) return;
        const bool constants = op.ends_with("ConstantBuffers"), sampling = op.ends_with("Samplers");
        auto& state = *ctx.bindings;
        const bool compute = op.starts_with("CS"), writing = op.ends_with("UnorderedAccessViews");
        const bool vertex = op.starts_with("VS"), geometry = op.starts_with("GS");
        std::span<Va> slots;
        if (writing) slots = state.unordered;
        else if (constants) slots = compute ? state.compute_constants : vertex ? state.vertex_constants :
                                    geometry ? state.geometry_constants : state.pixel_constants;
        else if (sampling) slots = compute ? state.compute_samplers : vertex ? state.vertex_samplers :
                                   geometry ? state.geometry_samplers : state.samplers;
        else slots = compute ? state.compute_resources : vertex ? state.vertex_resources :
                     geometry ? state.geometry_resources : state.resources;
        if (first >= slots.size() || count > slots.size() - first)
            throw std::runtime_error("D3D11 shader input slot out of range");
        if (op.substr(2, 3) == "Get") {
            if (!c.arg(3)) return;
            memory.write(c.arg(3), slots.data() + first, count*sizeof(Va));
            for (Dword i = 0; i < count; ++i)
                if (auto id = slots[first+i]) ++get(id).references;
            return;
        }
        std::array<Va,128> values;
        memory.read(c.arg(3), values.data(), count*sizeof(Va));
        if (!writing && std::equal(values.begin(), values.begin() + count, slots.begin() + first)) return;
        auto kind = writing ? UnorderedView : constants ? Buffer : sampling ? Sampler : ShaderView;
        for (Dword i = 0; i < count; ++i) {
            if (!values[i]) continue;
            const auto& obj = get(values[i], kind, ctx.device);
            if (constants && obj.buffer_desc.bind != constant_buffer)
                throw std::runtime_error("D3D11 expected constant buffer");
            // Reads of disjoint levels and slices remain legal.
            if (kind == ShaderView) {
                if (overlaps(values[i],state.depth_view)) values[i] = 0;
                for (auto out : state.targets)
                    if (overlaps(values[i],out)) values[i] = 0;
                for (auto out : state.unordered)
                    if (overlaps(values[i],out)) values[i] = 0;
            } else if (writing) {
                for (Dword j = 0; j < i; ++j)
                    if (overlaps(values[i],values[j]))
                        throw std::runtime_error("D3D11 duplicate compute UAV subresource");
            }
        }
        // Retain every replacement before unbinding conflicts. In a slot
        // exchange the context may own the only references to both objects.
        for (auto id : std::span(values).first(count)) if (id) ++get(id).references;
        for (Dword i = 0; i < count; ++i) {
            if (writing && values[i]) {
                unbind_reads(ctx,values[i]);
                for (auto& color : state.targets)
                    if (overlaps(color,values[i])) set(color,0,View,ctx.device);
                for (Dword j = 0; j < slots.size(); ++j)
                    if ((j < first || j >= first+count) && overlaps(slots[j],values[i]))
                        set(slots[j],0,UnorderedView,ctx.device);
            }
            if (auto old = std::exchange(slots[first+i],values[i])) release(old);
        }
    }

    void vertex_buffers(Object& ctx, Call& c, bool reading) {
        const auto start = Dword(c.arg(1)), count = Dword(c.arg(2));
        if (!count) return;
        std::array<Va,32> ids{};
        std::array<Dword,32> strides{}, offsets{};
        if (start >= ids.size() || count > ids.size()-start)
            throw std::runtime_error("D3D11 vertex input slot out of range");
        auto& streams = ctx.bindings->streams;
        if (reading) {
            for (Dword i = 0; i < count && start+i < streams.size(); ++i) {
                const auto& input = streams[start+i];
                ids[i] = input.buffer;
                strides[i] = input.stride;
                offsets[i] = input.offset;
            }
            if (c.arg(4)) memory.write(c.arg(4), strides.data(), count*sizeof(Dword));
            if (c.arg(5)) memory.write(c.arg(5), offsets.data(), count*sizeof(Dword));
            if (c.arg(3)) {
                memory.write(c.arg(3), ids.data(), count*sizeof(Va));
                for (auto id : ids) if (id) ++get(id).references;
            }
            return;
        }
        if (c.arg(3)) memory.read(c.arg(3), ids.data(), count*sizeof(Va));
        if (c.arg(4)) memory.read(c.arg(4), strides.data(), count*sizeof(Dword));
        if (c.arg(5)) memory.read(c.arg(5), offsets.data(), count*sizeof(Dword));
        for (auto id : ids)
            if (id && !(get(id, Buffer, ctx.device).buffer_desc.bind & 1))
                throw std::runtime_error("D3D11 requires a vertex buffer");
        // Validate and retain the whole new range before releasing any old
        // binding. A call may swap two buffers held only by the context.
        if (streams.size() < start+count) streams.resize(start+count);
        for (auto id : ids) if (id) ++get(id).references;
        for (Dword i = 0; i < count; ++i) {
            auto old = std::exchange(streams[start+i], VertexBinding{ids[i],strides[i],offsets[i]});
            if (old.buffer) release(old.buffer);
        }
    }

    const metal::Image& null_texture(bool array, bool cube, dxbc::Component type) {
        // Use all four physical components for null views. Unlike an
        // out-of-range R32 read, the alpha channel must also be zero.
        const bool uint_view = type == dxbc::Component::Uint, sint_view = type == dxbc::Component::Sint;
        auto& image = null_textures[uint_view ? 4 : sint_view ? 5 : (cube ? 2 : 0) + (array ? 1 : 0)];
        if (!image) {
            const unsigned layers = cube ? 6 : array ? 2 : 1;
            const auto encoding = uint_view ? metal::Format::Rgba8U :
                                  sint_view ? metal::Format::Rgba8I : metal::Format::Rgba8;
            auto blank = queue->texture(1,1,encoding,false,1,layers);
            const std::array<std::byte,4> zero{};
            for (unsigned i = 0; i < layers; ++i) queue->upload(blank,zero,4,0,i);
            image = cube ? queue->view(blank,0,1,0,layers,array,true) : std::move(blank);
        }
        return image;
    }

    const metal::Sampling& default_sampler() {
        // A NULL state remains NULL for GetSamplers. Metal still needs
        // D3D11's default trilinear clamp state for actual sampling.
        constexpr auto clamp = metal::Address::Clamp;
        if (!null_sampler) null_sampler = queue->sampler(true,true,clamp,clamp,clamp,true);
        return null_sampler;
    }

    const metal::Vertices& zero_buffer() {
        // A null binding behaves as all zeroes. Keep one valid element
        // for Metal, with every larger address handled by the bounds check.
        if (!null_buffer) null_buffer = queue->vertices(std::array<std::byte,16>{});
        return null_buffer;
    }

    void bind_constants(Object& ctx, const dxbc::Program& program, const std::array<Va,14>& slots,
                        std::array<metal::Uniform,8>& buffers) {
        for (unsigned i = 0; i < buffers.size(); ++i) {
            if (!program.constants[i]) continue;
            const auto guest = program.constant_slots[i];
            auto label = [&] {
                const auto* stage = program.stage == dxbc::Stage::Vertex ? "VS" :
                                    program.stage == dxbc::Stage::Compute ? "CS" : "PS";
                return std::string(stage) + " constant buffer b" + std::to_string(guest);
            };
            if (!slots[guest]) {
                buffers[i].buffer = zero_buffer();
                continue;
            }
            const auto& obj = get(slots[guest],Buffer,ctx.device);
            if (!obj.maps.empty()) throw std::runtime_error("D3D11 mapped " + label());
            buffers[i].buffer = obj.buffer;
        }
    }

    metal::Shader bind_textures(Object& ctx, Object& shader, const std::array<Va,128>& textures,
                                const std::array<Va,16>& samplers, metal::TextureBindings& resources) {
        auto& code = *shader.code;
        const auto& program = code.program;
        unsigned depths{};
        resources.loads = program.loads;
        for (unsigned used = program.textures | program.loads | program.samplers; used; used &= used - 1) {
            const auto i = std::countr_zero(used);
            const auto bit = 1u << i;
            const auto texture = program.resource_slots[i], sampler = program.sampler_slots[i];
            auto label = [&](const char* type, unsigned slot) {
                const auto* stage = program.stage == dxbc::Stage::Vertex ? "vertex " :
                                    program.stage == dxbc::Stage::Compute ? "compute " : "pixel ";
                return std::string(stage) + type + std::to_string(slot);
            };
            if (((program.textures | program.loads) & bit) && !textures[texture]) {
                resources.textures[i] = null_texture(program.array_textures & bit,program.cube_textures & bit,
                                                       program.srv_types[i]);
            } else if ((program.textures | program.loads) & bit) {
                const auto& view = get(textures[texture],ShaderView,ctx.device);
                const auto& resource = get(view.resource,KindCount,ctx.device);
                if (resource.kind != Texture) throw std::runtime_error("D3D11 texture dimension mismatch");
                if (!resource.maps.empty()) throw std::runtime_error("D3D11 mapped " + label("texture t",texture));
                if (bool(program.array_textures & bit) != view.range.array() ||
                    bool(program.cube_textures & bit) != view.range.cube())
                    throw std::runtime_error("D3D11 texture dimension mismatch");
                if (read_type(view.desc.format) != program.srv_types[i])
                    throw std::runtime_error("D3D11 incompatible " + label("texture t",texture));
                resources.textures[i] = view.texture;
                if (resource.desc.bind & depth_target) depths |= bit;
                else if (program.comparison_textures & bit)
                    throw std::runtime_error("D3D11 expected depth texture t" + std::to_string(texture));
            }
            if (program.samplers & bit) {
                if (!samplers[sampler]) resources.samplers[i] = default_sampler();
                else {
                    const auto& state = get(samplers[sampler],Sampler,ctx.device);
                    const bool compare = program.comparison_samplers & bit;
                    if (compare != bool(state.sampler->desc.filter & 0x80))
                        throw std::runtime_error(std::string("D3D11 expected ") +
                            (compare ? "comparison" : "ordinary") + " sampler s" + std::to_string(sampler));
                    resources.samplers[i] = state.sampler->state;
                }
            }
        }
        // DXBC declares the dimensions, while the actual view decides
        // whether Metal needs depth2d<float> or texture2d<float>. Cache
        // a bounded set of specializations with the translation.
        if (!depths) return code.shader;
        auto& variants = code.depth_variants;
        if (auto old = variants.find(depths); old != variants.end()) return old->second;
        auto fn = queue->compile("#define TM_DEPTH_MASK " + std::to_string(depths) + "u\n" + program.msl,
                                 metal_stage(shader.kind));
        if (variants.size() == 8) variants.erase(variants.begin());
        return variants.emplace(depths,std::move(fn)).first->second;
    }

    metal::StorageBinding storage_binding(Va device, Va id, dxbc::BufferType type, bool write, unsigned slot) {
        auto label = [&] { return std::string(write ? "compute UAV u" : "compute SRV t") + std::to_string(slot); };
        if (!id) {
            if (write) throw std::runtime_error("D3D11 unbound " + label());
            // A zero-length range causes the generated shader to return
            // zero for every lane without dereferencing any buffer memory.
            return {zero_buffer(),0,0,1};
        }
        const auto& view = get(id,write ? UnorderedView : ShaderView,device);
        const auto& buffer = get(view.resource,KindCount,device);
        const auto& desc = buffer.buffer_desc;
        if (buffer.kind != Buffer || type.raw != bool(desc.misc & raw_buffer) ||
            (!type.raw && type.stride != desc.stride))
            throw std::runtime_error("D3D11 incompatible " + label());
        if (!buffer.maps.empty()) throw std::runtime_error("D3D11 mapped " + label());
        if (type.raw) return {buffer.buffer,view.first_element,1,view.elements};
        return {buffer.buffer,view.first_element*(desc.stride/4),view.elements,desc.stride/4};
    }

    void dispatch_compute(Object& ctx, Call& c, bool indirect) {
        const auto& state = *ctx.bindings;
        metal::ComputeResources resources;
        if (indirect) {
            const auto& args = get(c.arg(1),Buffer,ctx.device);
            const auto offset = Dword(c.arg(2));
            if (!(args.buffer_desc.misc & draw_indirect_args) || !args.maps.empty() ||
                (offset & 3) || offset > args.buffer_desc.size || args.buffer_desc.size-offset < 12)
                throw std::runtime_error("D3D11 invalid indirect dispatch arguments");
            for (auto id : state.unordered)
                if (id && get(id).resource == c.arg(1))
                    throw std::runtime_error("D3D11 indirect dispatch buffer bound for writing");
            resources.indirect = args.buffer;
            resources.indirect_offset = offset;
            queue->read_buffer(args.buffer,std::as_writable_bytes(std::span(resources.groups)),offset);
        } else resources.groups = {Dword(c.arg(1)),Dword(c.arg(2)),Dword(c.arg(3))};
        for (auto groups : resources.groups)
            if (groups > 65535) throw std::runtime_error("D3D11 invalid dispatch group count");
        if (std::ranges::find(resources.groups,0u) != resources.groups.end()) return;
        if (!state.compute) throw std::runtime_error("D3D11.Dispatch has no compute shader");
        auto& shader = get(state.compute,ComputeShader,ctx.device);
        const auto& program = shader.code->program;
        resources.threads = program.threads;
        resources.texture_atomics = program.texture_atomics;
        bind_constants(ctx,program,state.compute_constants,resources.constants);
        auto fn = bind_textures(ctx,shader,state.compute_resources,state.compute_samplers,resources.input);
        for (unsigned i = 0; i < state.unordered.size(); ++i) {
            if (program.buffer_inputs[i].used) {
                const auto guest = program.resource_slots[i];
                resources.storage[i] = storage_binding(ctx.device,state.compute_resources[guest],
                                                       program.buffer_inputs[i],false,guest);
            }
            if (program.buffer_outputs[i].used) resources.storage[i+8] =
                storage_binding(ctx.device,state.unordered[i],program.buffer_outputs[i],true,i);
            const auto bit = 1u << i;
            if (!((program.stores | program.uav_loads | program.texture_atomics) & bit)) continue;
            if (!state.unordered[i]) throw std::runtime_error("D3D11 unbound compute UAV u" + std::to_string(i));
            const auto& view = get(state.unordered[i],UnorderedView,ctx.device);
            const auto type = view.desc.format == rgba8 ? dxbc::Component::Unorm : read_type(view.desc.format);
            if (!view.texture || type != program.uav_types[i])
                throw std::runtime_error("D3D11 incompatible compute UAV u" + std::to_string(i));
            resources.outputs[i] = view.texture;
        }
        queue->dispatch(fn,resources);
    }

    void draw(Object& ctx, Dword count, Dword first, bool indexed = false, std::int32_t base = 0,
              Dword instances = 1, Dword start_instance = 0,
              const metal::Vertices& indirect = {}, Dword indirect_offset = 0) {
        if (!count || !instances) return;
        auto& state = *ctx.bindings;
        const auto vp = state.viewport.value_or(metal::Viewport{});
        const auto first_target = std::ranges::find_if(state.targets,[](Va id) { return id != 0; });
        if (state.topology != 4 || first_target == state.targets.end() || !state.vertex || !state.pixel)
            throw std::runtime_error("D3D11.Draw needs a complete triangle-list pipeline");
        auto& target = get(*first_target,View,ctx.device);
        auto& vs = get(state.vertex);
        auto& ps = get(state.pixel);
        const auto& vertex = vs.code->program;
        const auto& pixel = ps.code->program;
        std::span<const metal::Attribute> attributes;
        if (!vertex.inputs.empty()) {
            if (!state.layout) throw std::runtime_error("D3D11.Draw vertex shader requires an input layout");
            const auto& layout = get(state.layout,Layout,ctx.device);
            if (!state.signatures_checked && layout.code != vs.code && layout.code->program.inputs != vertex.inputs)
                throw std::runtime_error("D3D11.Draw vertex shader and input signature differ");
            attributes = layout.attributes;
        }
        if (!(vp.left >= 0 && vp.top >= 0 && vp.width > 0 && vp.height > 0 &&
              vp.left + vp.width <= target.desc.width && vp.top + vp.height <= target.desc.height &&
              vp.near_z >= 0 && vp.near_z <= vp.far_z && vp.far_z <= 1))
            throw std::runtime_error("D3D11.Draw unsupported viewport");
        if (!state.signatures_checked) {
            for (const auto& input : pixel.inputs)
                if (std::ranges::find(vertex.outputs, input) == vertex.outputs.end())
                    throw std::runtime_error("D3D11.Draw unmatched shader varying");
            state.signatures_checked = true;
        }
        metal::DrawResources resources;
        resources.indirect = indirect;
        resources.indirect_offset = indirect_offset;
        if (state.rasterizer) {
            const auto& desc = *get(state.rasterizer, RasterState, ctx.device).raster_desc;
            resources.raster = raster::translate(desc, state.scissor, target.desc.width, target.desc.height);
        }
        if (state.depth_view) {
            resources.depth = get(get(state.depth_view, DepthView, ctx.device).resource).texture;
            if (state.depth) {
                const auto& desc = *get(state.depth, DepthState, ctx.device).depth_desc;
                resources.comparison = desc.enabled ? raster::comparison(desc.compare) : metal::Compare::Always;
                resources.depth_write = desc.enabled && desc.write;
            }
        }
        resources.instance_count = instances;
        resources.first_instance = start_instance;
        resources.generated_ids = vertex.generated_ids;
        for (const auto& input : attributes) {
            if (input.slot >= state.streams.size() || !state.streams[input.slot].buffer)
                throw std::runtime_error("D3D11.Draw requires vertex stream " + std::to_string(input.slot));
            auto& dst = resources.streams[input.slot];
            if (dst.buffer) continue;
            const auto& stream = state.streams[input.slot];
            auto& vb = get(stream.buffer, Buffer, ctx.device);
            if (!vb.maps.empty()) throw std::runtime_error("D3D11 mapped vertex buffer");
            dst = {vb.buffer, stream.stride, stream.offset};
        }
        bind_constants(ctx,vertex,state.vertex_constants,resources.vertex_constants);
        bind_constants(ctx,pixel,state.pixel_constants,resources.pixel_constants);
        const auto* blend = state.blend ? &*get(state.blend,BlendState,ctx.device).blend_desc : nullptr;
        resources.blend_color = state.blend_color;
        // Masking the sole sample suppresses color, depth and visibility.
        const bool covered = state.sample_mask & 1;
        if (!covered) resources.depth_write = false;
        std::array<unsigned,8> outputs{};
        if (covered) for (const auto& output : pixel.outputs) outputs[output.reg] = output.mask;
        for (unsigned i = 0; i < state.targets.size(); ++i) {
            if (!state.targets[i]) continue;
            resources.colors[i] = get(state.targets[i],View,ctx.device).texture;
            if (blend) resources.blends[i] = blending(blend->targets[blend->independent ? i : 0]);
            resources.blends[i].write_mask &= outputs[i];
        }
        if (indexed) {
            if (!state.indices) throw std::runtime_error("D3D11.DrawIndexed requires an index buffer");
            auto& indices = get(state.indices, Buffer, ctx.device);
            if (!indices.maps.empty()) throw std::runtime_error("D3D11 mapped index buffer");
            resources.indices = indices.buffer;
            resources.index_size = state.index_format == 57 ? 2 : 4;
            resources.index_offset = state.index_offset;
            resources.base_vertex = base;
        }
        auto vertex_fn = bind_textures(ctx,vs,state.vertex_resources,state.vertex_samplers,resources.vertex);
        auto pixel_fn = bind_textures(ctx,ps,state.resources,state.samplers,resources.pixel);
        std::uint64_t samples{};
        auto* counter = covered && !ctx.active_queries.empty() ? &samples : nullptr;
        queue->draw(target.texture, vertex_fn, pixel_fn,
            attributes, vp, first, count, resources, counter);
        for (auto id : ctx.active_queries) get(id).query_result += samples;
    }

    void draw_indirect(Object& ctx, Call& c, bool indexed) {
        auto& args = get(c.arg(1), Buffer, ctx.device);
        if (!(args.buffer_desc.misc & draw_indirect_args))
            throw std::runtime_error("D3D11 buffer lacks DRAWINDIRECT_ARGS");
        const auto offset = Dword(c.arg(2));
        const auto size = indexed ? 20u : 16u;
        if (!args.maps.empty() || (offset & 3) || offset > args.buffer_desc.size ||
            size > args.buffer_desc.size-offset)
            throw std::runtime_error("D3D11 invalid indirect argument range");
        // Validate vertex/index/instance fetches with the same bounds as a
        // direct draw. read_buffer drains GPU writers and subsequent CPU
        // updates drain any draws still consuming the argument record.
        std::array<Dword,5> words{};
        queue->read_buffer(args.buffer,std::as_writable_bytes(std::span(words)).first(size),offset);
        draw(ctx,words[0],words[2],indexed,indexed ? std::bit_cast<std::int32_t>(words[3]) : 0,
             words[1],words[indexed ? 4 : 3],args.buffer,offset);
    }

    void output_reference(Va out, Va id) {
        if (!out) return;
        memory.write(out, id);
        if (id) ++get(id).references;
    }

    template<class T>
    void get_raster_items(const std::optional<T>& item, Call& c) {
        constexpr Dword max_items = 16;
        const Dword bound = item.has_value();
        if (const auto out = c.arg(2)) {
            const auto requested = std::min(memory.read<Dword>(c.arg(1)), max_items);
            if (requested) {
                std::array<T, max_items> values{};
                if (bound) values[0] = *item;
                memory.write(out, values.data(), requested * sizeof(T));
            }
            memory.write(c.arg(1), std::min(bound, requested));
        } else {
            memory.write(c.arg(1), bound);
        }
    }

    void set_targets(Object& ctx, Call& c) {
        auto& state = *ctx.bindings;
        const auto count = Dword(c.arg(1));
        std::array<Va,8> colors{};
        if (count > colors.size()) throw std::runtime_error("D3D11 invalid render target count");
        if (count && c.arg(2)) memory.read(c.arg(2),colors.data(),count*sizeof(Va));
        const auto depth = c.arg(3);
        if (colors == state.targets && depth == state.depth_view) return;
        // Validate every view before changing any binding. Two slices of
        // the same array are legal, two views of the same slice are not.
        const auto z = depth ? get(depth,DepthView,ctx.device).resource : 0;
        const Description* size = nullptr;
        for (unsigned i = 0; i < count; ++i) {
            if (!colors[i]) continue;
            const auto& desc = get(colors[i],View,ctx.device).desc;
            if (size && (desc.width != size->width || desc.height != size->height))
                throw std::runtime_error("D3D11 color target sizes differ");
            size = &desc;
            for (unsigned j = 0; j < i; ++j)
                if (overlaps(colors[i],colors[j])) throw std::runtime_error("D3D11 overlapping color targets");
        }
        if (size && z && (get(z).desc.width != size->width || get(z).desc.height != size->height))
            throw std::runtime_error("D3D11 color and depth target sizes differ");
        // Retain every replacement first. The context can own the last
        // references to views whose slots are being exchanged.
        for (auto color : colors) if (color) ++get(color).references;
        for (auto old : std::exchange(state.targets,colors)) if (old) release(old);
        set(state.depth_view,depth,DepthView,ctx.device);
        if (depth) unbind_reads(ctx,depth);
        for (auto color : colors) {
            if (!color) continue;
            unbind_reads(ctx,color);
            for (auto& id : state.unordered)
                if (overlaps(id,color)) set(id,0,UnorderedView,ctx.device);
        }
    }

    Va pipeline(Name op, Object& ctx, Call& c) {
        auto& state = *ctx.bindings;
        if (op == "Draw") draw(ctx, Dword(c.arg(1)), Dword(c.arg(2)));
        else if (op == "DrawIndexed") draw(ctx, Dword(c.arg(1)), Dword(c.arg(2)), true, std::int32_t(c.arg(3)));
        else if (op == "DrawInstancedIndirect" || op == "DrawIndexedInstancedIndirect")
            draw_indirect(ctx, c, op == "DrawIndexedInstancedIndirect");
        else if (op == "DrawInstanced")
            draw(ctx, Dword(c.arg(1)), Dword(c.arg(3)), false, 0, Dword(c.arg(2)), Dword(c.arg(4)));
        else if (op == "DrawIndexedInstanced")
            draw(ctx, Dword(c.arg(1)), Dword(c.arg(3)), true, std::int32_t(c.arg(4)),
                 Dword(c.arg(2)), Dword(c.arg(5)));
        else if (op.ends_with("ConstantBuffers") || op.ends_with("ShaderResources") ||
                 op.ends_with("Samplers") || op.ends_with("UnorderedAccessViews")) shader_bindings(op,ctx,c);
        else if (op == "Dispatch" || op == "DispatchIndirect") dispatch_compute(ctx,c,op == "DispatchIndirect");
        else if (op == "ClearState") clear_state(ctx);
        else if (op == "IASetInputLayout") {
            if (state.layout != c.arg(1)) state.signatures_checked = false;
            set(state.layout, c.arg(1), Layout, ctx.device);
        }
        else if (op == "IASetPrimitiveTopology") state.topology = Dword(c.arg(1));
        else if (op == "IAGetPrimitiveTopology") memory.write(c.arg(1), state.topology);
        else if (op == "IAGetInputLayout") output_reference(c.arg(1), state.layout);
        else if (op == "IASetVertexBuffers" || op == "IAGetVertexBuffers")
            vertex_buffers(ctx, c, op == "IAGetVertexBuffers");
        else if (op == "IASetIndexBuffer") {
            auto index = c.arg(1);
            auto format = Dword(c.arg(2)), offset = Dword(c.arg(3));
            if (index && (!(get(index, Buffer, ctx.device).buffer_desc.bind & 2) ||
                          (format != 57 && format != 42) || offset % (format == 57 ? 2 : 4)))
                throw std::runtime_error("D3D11 requires an aligned R16_UINT or R32_UINT index buffer");
            set(state.indices, index, Buffer, ctx.device);
            state.index_format = format;
            state.index_offset = offset;
        } else if (op == "IAGetIndexBuffer") {
            if (c.arg(2)) memory.write(c.arg(2), state.index_format);
            if (c.arg(3)) memory.write(c.arg(3), state.index_offset);
            if (c.arg(1)) {
                memory.write(c.arg(1), state.indices);
                if (state.indices) ++get(state.indices).references;
            }
        } else if (op == "VSSetShader" || op == "PSSetShader" || op == "CSSetShader") {
            if (Dword(c.arg(3))) throw std::runtime_error("D3D11 shader class instances unsupported");
            if (op == "CSSetShader") set(state.compute, c.arg(1), ComputeShader, ctx.device);
            else {
                const bool vertex = op == "VSSetShader";
                auto& slot = vertex ? state.vertex : state.pixel;
                if (slot != c.arg(1)) state.signatures_checked = false;
                set(slot, c.arg(1), vertex ? VertexShader : PixelShader, ctx.device);
            }
        } else if (op == "GSSetShader" || op == "HSSetShader" || op == "DSSetShader") {
            if (c.arg(1)) throw std::runtime_error(std::string("D3D11 ") +
                (op == "GSSetShader" ? "geometry" : op == "HSSetShader" ? "hull" : "domain") + " shaders unsupported");
            if (Dword(c.arg(3))) throw std::runtime_error("D3D11 shader class instances unsupported");
        } else if (op == "VSGetShader" || op == "PSGetShader" || op == "CSGetShader" ||
                   op == "GSGetShader" || op == "HSGetShader" || op == "DSGetShader") {
            const auto shader = op == "VSGetShader" ? state.vertex :
                                op == "PSGetShader" ? state.pixel :
                                op == "CSGetShader" ? state.compute : Va{};
            if (c.arg(1)) memory.write(c.arg(1), shader);
            if (c.arg(3)) memory.write(c.arg(3), 0u);
            if (c.arg(1) && shader) ++get(shader).references;
        } else if (op == "RSSetState") {
            set(state.rasterizer, c.arg(1), RasterState, ctx.device);
        } else if (op == "RSGetState") {
            output_reference(c.arg(1), state.rasterizer);
        } else if (op == "RSSetScissorRects") {
            const auto count = Dword(c.arg(1));
            if (count > 1) throw std::runtime_error("D3D11 multiple scissors unsupported");
            if (!count) state.scissor.reset();
            else {
                const auto box = memory.read<raster::Rect>(c.arg(2));
                if (box.left > box.right || box.top > box.bottom)
                    throw std::runtime_error("D3D11 inverted scissor rectangle");
                state.scissor = box;
            }
        } else if (op == "RSGetScissorRects") {
            get_raster_items(state.scissor, c);
        } else if (op == "RSSetViewports") {
            const auto count = Dword(c.arg(1));
            if (count > 1) throw std::runtime_error("D3D11 multiple viewports unsupported");
            if (!count) state.viewport.reset();
            else state.viewport = memory.read<metal::Viewport>(c.arg(2));
        } else if (op == "RSGetViewports") {
            get_raster_items(state.viewport, c);
        } else if (op == "OMSetBlendState") {
            auto values = c.arg(2) ? memory.read<std::array<float,4>>(c.arg(2)) : std::array<float,4>{1,1,1,1};
            for (float v : values)
                if (!std::isfinite(v)) throw std::runtime_error("D3D11 non-finite blend coefficient");
            set(state.blend, c.arg(1), BlendState, ctx.device);
            state.blend_color = values;
            state.sample_mask = Dword(c.arg(3));
        } else if (op == "OMGetBlendState") {
            if (c.arg(2)) memory.write(c.arg(2), state.blend_color);
            if (c.arg(3)) memory.write(c.arg(3), state.sample_mask);
            output_reference(c.arg(1), state.blend);
        } else if (op == "OMSetDepthStencilState") {
            set(state.depth, c.arg(1), DepthState, ctx.device);
            state.stencil_ref = Dword(c.arg(2));
        } else if (op == "OMGetDepthStencilState") {
            if (c.arg(2)) memory.write(c.arg(2), state.stencil_ref);
            output_reference(c.arg(1), state.depth);
        } else if (op == "OMSetRenderTargets") {
            set_targets(ctx, c);
        } else if (op == "OMGetRenderTargets") {
            const auto count = Dword(c.arg(1));
            if (count > 8) throw std::runtime_error("D3D11 invalid render target count");
            if (count && c.arg(2)) memory.write(c.arg(2),state.targets.data(),count*sizeof(Va));
            if (c.arg(3)) memory.write(c.arg(3),state.depth_view);
            if (count && c.arg(2))
                for (auto id : std::span(state.targets).first(count))
                    if (id) ++get(id).references;
            if (c.arg(3) && state.depth_view) ++get(state.depth_view).references;
        } else return invalid;
        return 0;
    }

    void copy_buffer(Object& dst, Dword to, const Object& src, Dword from, Dword size) {
        queue->copy_buffer(dst.buffer,to,src.buffer,from,size);
    }

    Va copy_region(Object& ctx, Call& c) {
        auto& dst = get(c.arg(1), KindCount, ctx.device);
        if (dst.kind != Texture && dst.kind != Buffer) return invalid;
        const auto& src = get(c.arg(6), dst.kind, ctx.device);
        const bool buffer = dst.kind == Buffer;
        const auto to = Dword(c.arg(2)), from = Dword(c.arg(7));
        const auto x = Dword(c.arg(3)), y = Dword(c.arg(4)), z = Dword(c.arg(5));
        if (&src == &dst && from == to) throw std::runtime_error("D3D11 identical copy subresource");
        if (src.maps.contains(from) || dst.maps.contains(to))
            throw std::runtime_error("D3D11 mapped copy subresource");
        if (dst.read_only || (buffer ? dst.buffer_desc.usage : dst.desc.usage) == 1 ||
            (!buffer && type_family(dst.desc.format) != type_family(src.desc.format)))
            throw std::runtime_error("D3D11 incompatible copy resources");
        auto dimensions = [&](const Object& obj, Dword index) -> std::pair<Dword,Dword> {
            if (buffer ? index != 0 : index >= obj.desc.mips*obj.desc.layers)
                throw std::runtime_error("D3D11 invalid copy subresource index");
            if (buffer) return {obj.buffer_desc.size,1};
            const auto level = index % obj.desc.mips;
            return {obj.desc.mip_width(level),obj.desc.mip_height(level)};
        };
        const auto [sw,sh] = dimensions(src,from);
        const auto [dw,dh] = dimensions(dst,to);
        const auto box = c.arg(8) ? memory.read<Box>(c.arg(8)) : Box{0,0,0,sw,sh,1};
        if (box.left >= box.right || box.top >= box.bottom || box.front >= box.back) return 0;
        if (box.right > sw || box.bottom > sh || box.back > 1)
            throw std::runtime_error("D3D11 invalid copy source region");
        const auto width = box.right-box.left, height = box.bottom-box.top;
        if (x > dw || width > dw-x || y > dh || height > dh-y || z)
            throw std::runtime_error("D3D11 invalid copy destination region");
        if (buffer) {
            copy_buffer(dst,x,src,box.left,width);
        } else {
            const auto format = src.desc.encoding();
            if (!metal::aligned(format,box.left,box.right,sw) || !metal::aligned(format,box.top,box.bottom,sh) ||
                !metal::aligned(format,x,x+width,dw) || !metal::aligned(format,y,y+height,dh))
                throw std::runtime_error("D3D11 misaligned compressed texture copy");
            if (((src.desc.bind | dst.desc.bind) & depth_target) && (c.arg(8) || x || y || dw != sw || dh != sh))
                throw std::runtime_error("D3D11 depth copy requires a whole subresource");
            queue->copy_region(
                dst.texture,{to % dst.desc.mips,to / dst.desc.mips,x,y},
                src.texture,{from % src.desc.mips,from / src.desc.mips,box.left,box.top},width,height);
        }
        return 0;
    }

    Va capabilities(Name op, Call& c, Dword level) {
        const auto which = Dword(c.arg(1));
        if (op == "CheckMultisampleQualityLevels") {
            const auto samples = Dword(c.arg(2));
            if (!c.arg(3)) return invalid;
            memory.write(c.arg(3),0u);
            if (!samples || samples > 32) return invalid;
            if ((format_support(which,level,*queue) & 0x20) && samples == 1) memory.write(c.arg(3),1u);
            return 0;
        }
        const auto out = c.arg(2);
        if (!out) return invalid;
        if (op == "CheckFormatSupport") {
            memory.write(out,format_support(which,level,*queue));
            return 0;
        }
        const auto size = Dword(c.arg(3));
        switch (which) {
        case 0: // THREADING: serialized creation, no deferred command lists
            if (size != 8) return invalid;
            memory.write(out,Va{});
            break;
        case 1: case 4: // DOUBLES and D3D10_X_HARDWARE_OPTIONS
            if (size != 4) return invalid;
            memory.write(out,0u);
            break;
        case 2: case 3: { // FORMAT_SUPPORT and FORMAT_SUPPORT2
            if (size != 8) return invalid;
            const auto format = memory.read<Dword>(out);
            const auto flags = format_support(format,level,*queue);
            // Typed loads are limited to the D3D11.0 R32 family.
            // Only 32-bit integer texture UAVs support atomic operations.
            const auto access = format == rgba8 ? 0x80u : format == 41 ? 0xc0u : 0xffu;
            memory.write(out+4,which == 2 ? flags : (flags & typed_uav) ? access : 0u);
            break;
        }
        default: return invalid;
        }
        return 0;
    }

    Va create_query(Va device, Call& c, bool predicate) {
        const auto out = c.arg(2);
        if (out) memory.write(out,Va{});
        if (!c.arg(1)) return invalid;
        const auto desc = memory.read<QueryDesc>(c.arg(1));
        if (desc.kind > 15 || (desc.flags && (desc.kind != query_predicate || desc.flags != 1)))
            return invalid;
        if (predicate && desc.kind != query_predicate) return invalid;
        if (desc.kind != query_event && desc.kind != query_occlusion && desc.kind != query_predicate)
            return unsupported;
        if (desc.kind != query_event && !queue->supports_visibility()) return unsupported;
        if (!out) return 1;
        const auto id = create(predicate ? Predicate : Query,device);
        auto& obj = get(id);
        obj.query = desc;
        // Creation starts signaled. GetData drains pending work.
        obj.query_result = desc.kind == query_event;
        memory.write(out,id);
        return 0;
    }

    Va query_command(Name op, Object& ctx, Call& c) {
        auto& state = *ctx.bindings;
        const auto id = c.arg(1);
        if (op == "GetPredication") {
            if (c.arg(2)) memory.write(c.arg(2),state.predicate_value);
            output_reference(id,state.predicate);
            return 0;
        }
        auto& active = ctx.active_queries;
        const auto bracket = std::ranges::find(active,id);
        if (op == "SetPredication") {
            if (id && get(id,KindCount,ctx.device).kind != Predicate)
                throw std::runtime_error("D3D11 expected an occlusion predicate");
            if (bracket != active.end()) throw std::runtime_error("D3D11 active predicate cannot be bound");
            set(state.predicate,id,Predicate,ctx.device);
            state.predicate_value = Dword(c.arg(2)) != 0;
            return 0;
        }
        auto& obj = get(id,KindCount,ctx.device);
        if (obj.kind != Query && obj.kind != Predicate) return invalid;
        if (op == "GetData") {
            queue->flush();
            const auto out = c.arg(2);
            if (obj.query.flags || Dword(c.arg(4)) > 1 || Dword(c.arg(3)) != (out ? obj.query.size() : 0))
                return invalid;
            if (bracket != active.end()) return 1;
            if (out) {
                if (obj.query.kind == query_occlusion) memory.write(out,obj.query_result);
                else memory.write(out,Dword(obj.query_result != 0));
            }
            return 0;
        }
        if (state.predicate == id) throw std::runtime_error("D3D11 bound predicate cannot be issued");
        if (op == "Begin") {
            if (obj.query.kind == query_event) throw std::runtime_error("D3D11 event query cannot begin");
            if (bracket == active.end()) active.push_back(id);
            obj.query_result = 0;
        } else if (bracket != active.end()) {
            active.erase(bracket);
        } else {
            // End alone completes an event or an empty sample bracket.
            obj.query_result = obj.query.kind == query_event;
        }
        return 0;
    }

    Va commands(Name op, Object& ctx, Call& c) {
        if (op == "Begin" || op == "End" || op == "GetData" ||
            op == "SetPredication" || op == "GetPredication") return query_command(op,ctx,c);
        // D3D11.3 functional spec §20.2. State changes and Map/Unmap
        // remain active when rendering and transfers are predicated away.
        const auto& state = *ctx.bindings;
        if (state.predicate && (op.starts_with("Draw") || op.starts_with("Copy") || op.starts_with("Dispatch") ||
            op == "ClearRenderTargetView" || op == "ClearDepthStencilView" ||
            op == "UpdateSubresource" || op == "GenerateMips") &&
            bool(get(state.predicate).query_result) == bool(state.predicate_value)) return 0;
        if (op == "Flush") { queue->flush(); return 0; }
        if (op == "GetType" || op == "GetContextFlags") return 0;
        if (op == "ClearDepthStencilView") {
            auto& view = get(c.arg(1), DepthView, ctx.device);
            auto& target = get(view.resource, Texture, ctx.device);
            if (Dword(c.arg(2)) != 1) throw std::runtime_error("D3D11 D32_FLOAT only supports clearing depth");
            const auto z = c.fp<float>(3);
            if (std::isnan(z)) throw std::runtime_error("D3D11 NaN depth clear");
            queue->clear_depth(target.texture, std::clamp(z, 0.f, 1.f));
            return 0;
        }
        if (op == "ClearRenderTargetView") {
            auto& view = get(c.arg(1), View, ctx.device);
            auto color = memory.read<std::array<float, 4>>(c.arg(2));
            queue->clear(view.texture, color);
            return 0;
        }
        if (op == "GenerateMips") {
            auto& view = get(c.arg(1),ShaderView,ctx.device);
            if (!(view.desc.misc & generate_mips) || view.range.levels <= 1) return 0;
            queue->generate_mips(view.texture);
            return 0;
        }
        if (op == "UpdateSubresource") return update_subresource(ctx, c);
        if (op == "CopySubresourceRegion") return copy_region(ctx,c);
        if (op != "Map" && op != "Unmap" && op != "CopyResource") return pipeline(op, ctx, c);
        auto& dst = get(c.arg(1), KindCount, ctx.device);
        if (dst.kind != Texture && dst.kind != Buffer) return invalid;
        if (op == "Map") return map(dst, c);
        if (op == "Unmap") {
            unmap(dst,Dword(c.arg(2)));
            return 0;
        }
        if (op == "CopyResource") {
            auto& src = get(c.arg(2), dst.kind, ctx.device);
            if (dst.read_only || !src.maps.empty() || !dst.maps.empty() || &src == &dst) return invalid;
            if (dst.kind == Buffer) {
                if (src.buffer_desc.size != dst.buffer_desc.size || dst.buffer_desc.usage == 1) return invalid;
                copy_buffer(dst,0,src,0,dst.buffer_desc.size);
                return 0;
            }
            if (src.desc.width != dst.desc.width || src.desc.height != dst.desc.height ||
                src.desc.layers != dst.desc.layers || src.desc.mips != dst.desc.mips ||
                dst.desc.usage == 1 || type_family(src.desc.format) != type_family(dst.desc.format)) return invalid;
            queue->copy(dst.texture, src.texture);
            return 0;
        }
        return invalid;
    }

    Va method(Name op, Call& c) {
        const auto self = c.arg(0);
        auto& o = get(self);
        const auto identity = o.kind == DxgiDevice ? o.device : self;
        if (op == "Release") return release(identity);
        if (op == "AddRef") return ++get(identity).references - bound(identity);
        if (op == "QueryInterface") return query_interface(identity,c.arg(1),c.arg(2));
        if (op == "GetParent") return parent_of(o,c);
        if (o.kind == SwapChain) return chain_method(op, o, c);
        if (o.kind == DxgiFactory || o.kind == DxgiAdapter || o.kind == DxgiOutput || o.kind == DxgiDevice)
            return dxgi_method(op,self,o,c);
        if (op == "GetDevice" || op == "GetResource") {
            const auto target = op == "GetDevice" ? o.device : o.resource;
            if (!target) return invalid;
            memory.write(c.arg(1), target);
            ++get(target).references;
            return 0;
        }
        if (o.kind == Device) {
            if (op == "CreateQuery" || op == "CreatePredicate") return create_query(self,c,op == "CreatePredicate");
            if (op == "CheckFormatSupport" || op == "CheckMultisampleQualityLevels" || op == "CheckFeatureSupport")
                return capabilities(op,c,o.level);
            if (op == "GetFeatureLevel") return o.level;
            if (op == "GetCreationFlags") return o.flags;
            if (op == "GetDeviceRemovedReason") { queue->flush(); return 0; }
            if (op == "CreateTexture2D") return create_texture(self, c);
            if (op == "CreateBuffer") return create_buffer(self, c);
            if (op == "CreateInputLayout") return create_layout(self, c);
            if (op == "CreateVertexShader") return create_shader(self,c,VertexShader);
            if (op == "CreatePixelShader") return create_shader(self,c,PixelShader);
            if (op == "CreateComputeShader") return create_shader(self,c,ComputeShader);
            if (op == "CreateUnorderedAccessView") return create_view(self,c,UnorderedView);
            if (op == "CreateRenderTargetView") return create_view(self, c);
            if (op == "CreateDepthStencilView") return create_depth_view(self, c);
            if (op == "CreateDepthStencilState") return create_depth_state(self, c);
            if (op == "CreateRasterizerState") return create_raster_state(self, c);
            if (op == "CreateShaderResourceView") return create_shader_view(self, c);
            if (op == "CreateSamplerState") return create_sampler(self, c);
            if (op == "CreateBlendState") return create_blend(self, c);
            if (op == "GetImmediateContext") {
                memory.write(c.arg(1), Va{});
                memory.write(c.arg(1), immediate(self));
                return 0;
            }
        }
        if (o.kind == Context) return commands(op, o, c);
        if (o.kind == Query || o.kind == Predicate) {
            if (op == "GetDataSize") return o.query.size();
            if (op != "QueryDescription") return invalid;
            memory.write(c.arg(1),o.query);
            return 0;
        }
        if (o.kind == Texture && op == "TextureDescription") memory.write(c.arg(1), o.desc);
        else if (o.kind == Buffer && op == "BufferDescription") memory.write(c.arg(1), o.buffer_desc);
        else if (o.kind == Buffer && op == "ResourceType") memory.write(c.arg(1), 1u);
        else if (o.kind == Texture && op == "ResourceType") memory.write(c.arg(1), 3u);
        else if (o.kind == DepthView && op == "DepthViewDescription")
            memory.write(c.arg(1), std::array<Dword,6>{d32_float, dsv_texture2d, 0, 0, 0, 0});
        else if (o.kind == DepthState && op == "DepthDescription") memory.write(c.arg(1), *o.depth_desc);
        else if (o.kind == RasterState && op == "RasterDescription") memory.write(c.arg(1), *o.raster_desc);
        else if (o.kind == BlendState && op == "BlendDescription") memory.write(c.arg(1), *o.blend_desc);
        else if (o.kind == Sampler && op == "SamplerDescription") memory.write(c.arg(1), o.sampler->desc);
        else if (((o.kind == ShaderView && op == "ShaderViewDescription") ||
                  (o.kind == UnorderedView && op == "UnorderedViewDescription")) && get(o.resource).kind == Buffer) {
            const bool raw = get(o.resource).buffer_desc.misc & raw_buffer;
            const bool srv = o.kind == ShaderView;
            const std::array<Dword,6> desc{raw ? r32_typeless : 0u, raw && srv ? view_buffer_ex : view_buffer,
                o.first_element,o.elements,raw ? 1u : 0u,0};
            memory.write(c.arg(1),desc.data(),(srv ? 6 : 5)*sizeof(Dword));
        } else if (o.kind == ShaderView && op == "ShaderViewDescription") {
            const auto& range = o.range;
            const auto count = range.array() ? range.layers/(range.cube() ? 6u : 1u) : 0u;
            memory.write(c.arg(1),std::array<Dword,6>{o.desc.format,range.dimension,
                range.first_level,range.levels,range.first_layer,count});
        } else if ((o.kind == View && op == "ViewDescription") ||
                   (o.kind == UnorderedView && op == "UnorderedViewDescription")) {
            const auto array = get(o.resource,Texture).desc.layers > 1;
            memory.write(c.arg(1),std::array<Dword,5>{o.desc.format,array ? view_texture2d_array : view_texture2d,
                o.range.first_level,o.range.first_layer,array ? o.range.layers : 0});
        } else return invalid;
        return 0;
    }
};

Graphics::Graphics(Memory& memory, VirtualMemory& vm) : memory_(memory), vm_(vm) {}
Graphics::~Graphics() = default;

Graphics::Impl& Graphics::state() {
    if (!impl_) impl_ = std::make_unique<Impl>(*this);
    return *impl_;
}

void Graphics::bind(RegisterService register_service) {
    std::lock_guard lock(mutex_);
    register_service_ = std::move(register_service);
}

void Graphics::bind_present(Present present) {
    std::lock_guard lock(mutex_);
    present_ = std::move(present);
}

void Graphics::bind_events(CreateWaitableEvent create_event, BindEventSignal bind_signal) {
    std::lock_guard lock(mutex_);
    create_event_ = std::move(create_event);
    bind_signal_ = std::move(bind_signal);
}

bool Graphics::supports(Name name) {
    return name == "D3D11CreateDevice" || name == "D3D11CreateDeviceAndSwapChain" ||
           name == "CreateDXGIFactory" || name == "CreateDXGIFactory1" || name == "CreateDXGIFactory2" ||
           name == "DXGIGetDebugInterface1" ||
           d3d12::Runtime::exports(name) ||
           d3d10::Runtime::exports(name) ||
           d3d9::Runtime::exports(name) || d3d8::Runtime::exports(name) || ddraw::Runtime::exports(name);
}

Name Graphics::owner(Name name) {
    if (d3d12::Runtime::exports(name)) return "d3d12.dll";
    if (d3d8::Runtime::exports(name)) return "d3d8.dll";
    if (d3d9::Runtime::exports(name)) return "d3d9.dll";
    if (d3d10::Runtime::exports(name)) return d3d10::Runtime::owner(name);
    if (ddraw::Runtime::exports(name)) return "ddraw.dll";
    return (name.starts_with("CreateDXGIFactory") || name == "DXGIGetDebugInterface1") ? "dxgi.dll" : "d3d11.dll";
}

std::optional<Va> Graphics::dispatch(Name name, Call& call) {
    if (!supports(name) && !name.starts_with("D3D11.") && !name.starts_with("D3D12.") &&
        !name.starts_with("D3D10.") && !name.starts_with("D3D9.") && !name.starts_with("D3D8.") &&
        !name.starts_with("DDRAW."))
        return std::nullopt;
    std::lock_guard lock(mutex_);
    auto& impl = state();
    if (name.starts_with("D3D12.") || d3d12::Runtime::exports(name)) return impl.direct3d12().dispatch(name, call);
    if (name.starts_with("D3D9.") || d3d9::Runtime::exports(name)) return impl.direct3d9().dispatch(name, call);
    if (name.starts_with("DDRAW.") || ddraw::Runtime::exports(name)) return impl.direct_draw().dispatch(name, call);
    if (name.starts_with("D3D8.") || d3d8::Runtime::exports(name)) return impl.direct3d8().dispatch(name, call);
    try {
        if (name == "DXGIGetDebugInterface1") {
            if (call.arg(2)) impl.memory.write(call.arg(2), Va{});
            return no_interface;
        }
        if (name.starts_with("CreateDXGIFactory")) return impl.create_factory(name,call);
        if (name.starts_with("D3D10.") || d3d10::Runtime::exports(name)) return impl.direct3d10().dispatch(name, call);
        if (supports(name)) return impl.factory(call, name == "D3D11CreateDeviceAndSwapChain");
        return impl.method(name.substr(6), call);
    } catch (const Failure& error) {
        return error.code;
    } catch (const MemoryFault&) {
        return bad_pointer;
    } catch (const std::bad_alloc&) {
        return no_memory;
    }
}

std::vector<Graphics::ClassId> Graphics::classes() {
    std::vector<ClassId> out;
    for (const auto& id : ddraw::Runtime::classes()) out.push_back(std::bit_cast<ClassId>(id));
    return out;
}

unsigned Graphics::create(const ClassId& id, const ClassId& iid, Va out) {
    std::lock_guard lock(mutex_);
    return unsigned(state().direct_draw().create(std::bit_cast<d3d9::Guid>(id), std::bit_cast<d3d9::Guid>(iid), out));
}

GraphicsStats Graphics::statistics() const {
    std::lock_guard lock(mutex_);
    if (!impl_) return {};
    if (impl_->queue) impl_->queue->flush();
    auto result = impl_->stats;
    result.live_objects = impl_->objects.size() +
                          (impl_->d3d12 ? impl_->d3d12->live() : 0) +
                          (impl_->d3d9 ? impl_->d3d9->live() : 0) +
                          (impl_->ddraw ? impl_->ddraw->live() : 0);
    return result;
}

} // namespace transmute::win64
