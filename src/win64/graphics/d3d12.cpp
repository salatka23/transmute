#include "win64/graphics/d3d12.hpp"

#include "win64/graphics/dxbc.hpp"
#include "win64/graphics/dxgi.hpp"
#include "win64/graphics/raster.hpp"
#include "win64/graphics/upload.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace transmute::win64::d3d12 {
namespace {

using Dword = std::uint32_t;
using Name = std::string_view;

constexpr Dword hr_ok = 0x00000000u;
constexpr Dword hr_false = 0x00000001u;
constexpr Dword hr_not_impl = 0x80004001u;
constexpr Dword hr_no_interface = 0x80004002u;
constexpr Dword hr_pointer = 0x80004003u;
constexpr Dword hr_fail = 0x80004005u;
constexpr Dword hr_out_of_memory = 0x8007000eu;
constexpr Dword hr_invalid_arg = 0x80070057u;
constexpr Dword hr_not_found = 0x887a0002u;
constexpr Dword hr_more_data = 0x887a0003u;
constexpr Dword hr_unsupported = 0x887a0004u;

constexpr Va d3d12_budget = 512ull << 20;
constexpr std::size_t max_blob_bytes = 16u << 20;
constexpr std::size_t blob_header_bytes = 16;
constexpr Dword descriptor_stride = 32;
constexpr Va gpu_va_start = 0x400000000000ull;
constexpr Va cpu_heap_base = 0x100000000000ull;
constexpr Va gpu_heap_base = 0x200000000000ull;
constexpr Dword d3d12_default_swizzle = 0x1688u;
constexpr Dword r32_typeless = 39;
constexpr Dword d32_float = 40;
constexpr Dword rgba8 = 28;
constexpr Dword bgra8 = 87;

struct Failure { Dword code; };

struct Guid {
    Dword first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> last;
    bool operator==(const Guid&) const = default;
    bool operator<(const Guid& o) const { return std::memcmp(this, &o, sizeof(Guid)) < 0; }
};
static_assert(sizeof(Guid) == 16);

constexpr Guid iid_unknown{0x00000000u, 0x0000u, 0x0000u, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr Guid iid_object{0xc4fec28fu, 0x7966u, 0x4e95u, {0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8}};
constexpr Guid iid_device_child{0x905db94bu, 0xa00cu, 0x4140u, {0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57}};
constexpr Guid iid_pageable{0x63ee58fbu, 0x1268u, 0x4835u, {0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6}};
constexpr Guid iid_device{0x189819f1u, 0x1db6u, 0x4b57u, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
constexpr Guid iid_command_queue{0x0ec870a6u, 0x5d7eu, 0x4c22u, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
constexpr Guid iid_command_allocator{0x6102dee4u, 0xaf59u, 0x4b09u, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24}};
constexpr Guid iid_command_list{0x7116d91cu, 0xe7e4u, 0x47ceu, {0xb8, 0xc6, 0xec, 0x81, 0x68, 0xf4, 0x37, 0xe5}};
constexpr Guid iid_graphics_command_list{0x5b160d0fu, 0xac1bu, 0x4185u, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55}};
constexpr Guid iid_descriptor_heap{0x8efb471du, 0x616cu, 0x4f49u, {0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51}};
constexpr Guid iid_root_signature{0xc54a6b66u, 0x72dfu, 0x4ee8u, {0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14}};
constexpr Guid iid_pipeline_state{0x765a30f3u, 0xf624u, 0x4c6fu, {0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45}};
constexpr Guid iid_resource{0x696442beu, 0xa72eu, 0x4059u, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad}};
constexpr Guid iid_fence{0x0a753dcfu, 0xc4d8u, 0x4b91u, {0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76}};
constexpr Guid iid_blob{0x8ba5fb08u, 0x5195u, 0x40e2u, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};

enum Kind : unsigned {
    Device, CommandQueue, CommandAllocator, GraphicsCommandList,
    DescriptorHeap, RootSignature, PipelineState, Resource, Fence, Blob, KindCount
};

bool accepts(Kind kind, const Guid& id) {
    if (id == iid_unknown) return true;
    if (kind == Blob) return id == iid_blob;
    if (id == iid_object) return true;
    if (kind == Device) return id == iid_device;
    if (id == iid_device_child) return true;
    switch (kind) {
    case CommandQueue: return id == iid_pageable || id == iid_command_queue;
    case CommandAllocator: return id == iid_pageable || id == iid_command_allocator;
    case GraphicsCommandList: return id == iid_command_list || id == iid_graphics_command_list;
    case DescriptorHeap: return id == iid_pageable || id == iid_descriptor_heap;
    case RootSignature: return id == iid_root_signature;
    case PipelineState: return id == iid_pageable || id == iid_pipeline_state;
    case Resource: return id == iid_pageable || id == iid_resource;
    case Fence: return id == iid_pageable || id == iid_fence;
    default: return false;
    }
}

// Win64 x64 wire layouts (verified against mingw-w64 d3d12.h).
struct CommandQueueDesc {
    Dword type{}, priority{}, flags{}, node_mask{};
};
struct DescriptorHeapDesc {
    Dword type{}, num_descriptors{}, flags{}, node_mask{};
};
struct HeapProperties {
    Dword type{}, cpu_page_property{}, memory_pool_preference{}, creation_node_mask{}, visible_node_mask{};
};
struct SampleDesc {
    Dword count{1}, quality{};
};
struct ResourceDesc {
    Dword dimension{}, pad0{};
    std::uint64_t alignment{};
    std::uint64_t width{};
    Dword height{};
    std::uint16_t depth_or_array_size{};
    std::uint16_t mip_levels{};
    Dword format{};
    SampleDesc sample_desc{};
    Dword layout{}, flags{}, pad1{};
};
struct ResourceAllocationInfo {
    std::uint64_t size_in_bytes{};
    std::uint64_t alignment{};
};
struct SubresourceFootprint {
    Dword format, width, height, depth, row_pitch;
};
struct PlacedSubresourceFootprint {
    std::uint64_t offset;
    SubresourceFootprint footprint;
    Dword pad;
};
struct TextureCopyLocation {
    Va resource;
    Dword type, pad;
    union {
        PlacedSubresourceFootprint placed;
        Dword subresource_index;
    };
};
struct Box { Dword left{}, top{}, front{}, right{}, bottom{}, back{}; };
struct Range { Va begin{}, end{}; };
struct VertexBufferView { Va buffer_location{}; Dword size_in_bytes{}, stride_in_bytes{}; };
struct IndexBufferView { Va buffer_location{}; Dword size_in_bytes{}, format{}; };
struct DescriptorRange10Wire { Dword type{}, num{}, base_reg{}, space{}, offset{}; };
struct DescriptorRange11Wire { Dword type{}, num{}, base_reg{}, space{}, flags{}, offset{}; };
struct RootParameterWire {
    Dword type{}, pad0{};
    std::array<std::uint64_t, 2> payload{};
    Dword visibility{}, pad1{};
};
struct StaticSamplerWire {
    Dword filter{}, address_u{}, address_v{}, address_w{};
    float mip_lod_bias{};
    Dword max_anisotropy{}, comparison_func{}, border_color{};
    float min_lod{}, max_lod{};
    Dword shader_register{}, register_space{}, visibility{};
};
struct RootSignatureDescWire {
    Dword num_parameters{}, pad0{};
    Va parameters{};
    Dword num_static_samplers{}, pad1{};
    Va static_samplers{};
    Dword flags{}, pad2{};
};
struct VersionedRootSignatureDescWire {
    Dword version{}, pad0{};
    RootSignatureDescWire desc{};
};
struct ShaderBytecode { Va data{}; Va length{}; };
struct StreamOutputDesc {
    Va entries{};
    Dword num_entries{}, pad0{};
    Va strides{};
    Dword num_strides{}, rasterized_stream{};
};
struct RenderTargetBlendDesc {
    Dword blend_enable{}, logic_op_enable{};
    Dword src_blend{}, dest_blend{}, blend_op{};
    Dword src_blend_alpha{}, dest_blend_alpha{}, blend_op_alpha{};
    Dword logic_op{};
    std::uint8_t write_mask{};
    std::array<std::uint8_t, 3> pad{};
};
struct BlendDesc {
    Dword alpha_to_coverage{}, independent_blend{};
    std::array<RenderTargetBlendDesc, 8> targets{};
};
struct RasterizerDesc {
    Dword fill_mode{}, cull_mode{}, front_ccw{};
    std::int32_t depth_bias{};
    float depth_bias_clamp{}, slope_scaled_depth_bias{};
    Dword depth_clip_enable{}, multisample_enable{}, antialiased_line_enable{};
    Dword forced_sample_count{}, conservative_raster{};
};
struct InputLayoutDesc { Va elements{}; Dword num_elements{}, pad{}; };
struct InputElementDesc { Va name{}; Dword index{}, format{}, slot{}, offset{}, classification{}, step{}; };
struct CachedPso { Va blob{}; Va size{}; };
struct GraphicsPipelineStateDesc {
    Va root_signature{};
    ShaderBytecode vs{}, ps{}, ds{}, hs{}, gs{};
    StreamOutputDesc stream_output{};
    BlendDesc blend{};
    Dword sample_mask{};
    RasterizerDesc rasterizer{};
    raster::Depth depth_stencil{};
    Dword pad0{};
    InputLayoutDesc input_layout{};
    Dword ib_strip_cut_value{}, primitive_topology_type{}, num_render_targets{};
    std::array<Dword, 8> rtv_formats{};
    Dword dsv_format{};
    SampleDesc sample_desc{};
    Dword node_mask{}, pad1{};
    CachedPso cached_pso{};
    Dword flags{}, pad2{};
};
struct SrvDesc {
    Dword format{}, dimension{}, component_mapping{};
    std::array<Dword, 7> payload{};
};
struct RtvDesc {
    Dword format{}, dimension{};
    std::array<Dword, 4> payload{};
};
struct DsvDesc {
    Dword format{}, dimension{}, flags{};
    std::array<Dword, 3> payload{};
};
struct CbvDesc { Va buffer_location{}; Dword size_in_bytes{}, pad{}; };
struct SamplerDesc {
    Dword filter{}, u{}, v{}, w{};
    float bias{};
    Dword anisotropy{}, comparison{};
    std::array<float, 4> border{};
    float minimum{}, maximum{};
};
struct ResourceBarrier {
    Dword type{}, flags{};
    Va resource{};
    Dword subresource{}, state_before{}, state_after{}, pad{};
};

static_assert(sizeof(CommandQueueDesc) == 16);
static_assert(sizeof(DescriptorHeapDesc) == 16);
static_assert(sizeof(HeapProperties) == 20);
static_assert(sizeof(ResourceDesc) == 56);
static_assert(offsetof(ResourceDesc, width) == 16);
static_assert(offsetof(ResourceDesc, format) == 32);
static_assert(sizeof(ResourceAllocationInfo) == 16);
static_assert(sizeof(SubresourceFootprint) == 20);
static_assert(sizeof(PlacedSubresourceFootprint) == 32);
static_assert(sizeof(TextureCopyLocation) == 48);
static_assert(offsetof(TextureCopyLocation, placed) == 16);
static_assert(sizeof(Box) == 24 && sizeof(Range) == 16);
static_assert(sizeof(VertexBufferView) == 16 && sizeof(IndexBufferView) == 16);
static_assert(sizeof(DescriptorRange10Wire) == 20 && sizeof(DescriptorRange11Wire) == 24);
static_assert(sizeof(RootParameterWire) == 32 && sizeof(StaticSamplerWire) == 52);
static_assert(sizeof(RootSignatureDescWire) == 40 && sizeof(VersionedRootSignatureDescWire) == 48);
static_assert(sizeof(RenderTargetBlendDesc) == 40 && sizeof(BlendDesc) == 328);
static_assert(sizeof(RasterizerDesc) == 44 && sizeof(InputElementDesc) == 32);
static_assert(sizeof(GraphicsPipelineStateDesc) == 656);
static_assert(offsetof(GraphicsPipelineStateDesc, blend) == 120);
static_assert(offsetof(GraphicsPipelineStateDesc, rasterizer) == 452);
static_assert(offsetof(GraphicsPipelineStateDesc, depth_stencil) == 496);
static_assert(offsetof(GraphicsPipelineStateDesc, input_layout) == 552);
static_assert(offsetof(GraphicsPipelineStateDesc, num_render_targets) == 576);
static_assert(offsetof(GraphicsPipelineStateDesc, cached_pso) == 632);
static_assert(sizeof(SrvDesc) == 40 && sizeof(RtvDesc) == 24 && sizeof(DsvDesc) == 24);
static_assert(sizeof(CbvDesc) == 16 && sizeof(SamplerDesc) == 52 && sizeof(ResourceBarrier) == 32);

constexpr std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

struct TypeFamily { Dword parent, primary, alternate{}, third{}, fourth{}; };
constexpr TypeFamily texture_families[] = {
    {1, 2}, {9, 11, 10}, {15, 16}, {23, 24}, {27, rgba8, 29}, {33, 35, 34},
    {r32_typeless, 41, d32_float, 42, 43}, {48, 49}, {53, 56, 54}, {60, 61},
    {70, 71, 72}, {73, 74, 75}, {76, 77, 78}, {79, 80, 81}, {82, 83, 84},
    {90, bgra8, 91}, {97, 98, 99}
};

constexpr std::optional<metal::Format> texture_format(Dword format) {
    using F = metal::Format;
    for (const auto& f : texture_families)
        if (format == f.parent) format = f.primary;
    switch (format) {
    case 2: return F::Rgba32F;
    case 10: return F::Rgba16F;
    case 11: return F::Rgba16;
    case 16: return F::Rg32F;
    case 20: return F::Depth32Stencil8; // DXGI_FORMAT_D32_FLOAT_S8X24_UINT
    case 24: return F::Rgb10A2;
    case rgba8: return F::Rgba8;
    case 29: return F::Rgba8Srgb;
    case 34: return F::Rg16F;
    case 35: return F::Rg16;
    case d32_float: return F::Depth32;
    case 41: return F::R32F;
    case 42: return F::R32U;
    case 43: return F::R32I;
    case 45: return F::Depth32Stencil8; // DXGI_FORMAT_D24_UNORM_S8_UINT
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

constexpr bool is_depth_format(metal::Format format) {
    return format == metal::Format::Depth32 || format == metal::Format::Depth32Stencil8;
}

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

metal::Address translate_address(Dword mode) {
    switch (mode) {
    case 1: return metal::Address::Repeat;
    case 2: return metal::Address::Mirror;
    case 3: case 4: case 5: return metal::Address::Clamp;
    default: throw Failure{hr_invalid_arg};
    }
}

metal::Factor translate_blend_factor(Dword value, bool alpha) {
    using enum metal::Factor;
    if (alpha && (value == 3 || value == 4 || value == 9 || value == 10)) throw Failure{hr_invalid_arg};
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
    default: throw Failure{hr_unsupported};
    }
}

metal::Combine translate_blend_op(Dword value) {
    using enum metal::Combine;
    switch (value) {
    case 1: return Add;
    case 2: return Subtract;
    case 3: return ReverseSubtract;
    case 4: return Minimum;
    case 5: return Maximum;
    default: throw Failure{hr_invalid_arg};
    }
}

metal::Blend translate_blend(const RenderTargetBlendDesc& t) {
    if (t.logic_op_enable) throw Failure{hr_unsupported};
    if (t.write_mask & ~15u) throw Failure{hr_invalid_arg};
    metal::Blend b;
    b.write_mask = t.write_mask;
    if (!t.blend_enable) return b;
    b.enabled = true;
    b.source = translate_blend_factor(t.src_blend, false);
    b.destination = translate_blend_factor(t.dest_blend, false);
    b.source_alpha = translate_blend_factor(t.src_blend_alpha, true);
    b.destination_alpha = translate_blend_factor(t.dest_blend_alpha, true);
    b.color_op = translate_blend_op(t.blend_op);
    b.alpha_op = translate_blend_op(t.blend_op_alpha);
    return b;
}

metal::StencilOp translate_stencil_op(Dword op) {
    using enum metal::StencilOp;
    switch (op) {
    case 1: return Keep;
    case 2: return Zero;
    case 3: return Replace;
    case 4: return IncrementClamp;
    case 5: return DecrementClamp;
    case 6: return Invert;
    case 7: return IncrementWrap;
    case 8: return DecrementWrap;
    default: return Keep;
    }
}

metal::Sampling compile_sampler(metal::Queue& queue, Dword filter, Dword u, Dword v, Dword w,
                                Dword comparison_func, float min_lod, float max_lod) {
    const bool aniso = (filter & 0x40u) != 0;
    const bool min_lin = aniso || ((filter & 0x10u) != 0);
    const bool mag_lin = aniso || ((filter & 0x04u) != 0);
    const bool mip_lin = aniso || ((filter & 0x01u) != 0);
    const bool compare = (filter & 0x80u) != 0;
    if (compare && (comparison_func < 1 || comparison_func > 8)) throw Failure{hr_invalid_arg};
    if (!std::isfinite(min_lod) || !std::isfinite(max_lod) || min_lod > max_lod) throw Failure{hr_invalid_arg};
    const auto cmp = compare ? raster::comparison(comparison_func) : metal::Compare::Never;
    return queue.sampler(min_lin, mag_lin, translate_address(u), translate_address(v), translate_address(w),
                         mip_lin, min_lod, max_lod, cmp);
}

bool visible_to_stage(Dword visibility, dxbc::Stage stage) {
    if (visibility == 0) return true; // D3D12_SHADER_VISIBILITY_ALL
    if (stage == dxbc::Stage::Vertex) return visibility == 1;
    if (stage == dxbc::Stage::Pixel) return visibility == 5;
    return false;
}

// Binary codec helpers for our TMRS root signature container + DXBC RTS0 fallback.
constexpr Dword tmrs_magic = 0x53524d54u; // "TMRS"
constexpr Dword dxbc_magic = 0x43425844u; // "DXBC"
constexpr Dword rts0_magic = 0x30535452u; // "RTS0"

template<class T>
void append_pod(std::vector<std::byte>& out, const T& value) {
    const auto start = out.size();
    out.resize(start + sizeof(T));
    std::memcpy(out.data() + start, &value, sizeof(T));
}

template<class T>
bool read_pod(std::span<const std::byte> data, std::size_t& offset, T& out) {
    if (offset > data.size() || sizeof(T) > data.size() - offset) return false;
    std::memcpy(&out, data.data() + offset, sizeof(T));
    offset += sizeof(T);
    return true;
}

template<class T>
bool read_at(std::span<const std::byte> data, std::size_t offset, T& out) {
    if (offset > data.size() || sizeof(T) > data.size() - offset) return false;
    std::memcpy(&out, data.data() + offset, sizeof(T));
    return true;
}

std::optional<ParsedRootSignature> decode_rts0(std::span<const std::byte> chunk) {
    struct RtsHeader { Dword version, num_params, params_off, num_samplers, samplers_off, flags; };
    RtsHeader hdr{};
    if (!read_at(chunk, 0, hdr)) return std::nullopt;
    if ((hdr.version != 1 && hdr.version != 2) || hdr.num_params > 64 || hdr.num_samplers > 256)
        return std::nullopt;
    ParsedRootSignature sig;
    sig.version = hdr.version;
    sig.flags = hdr.flags;
    sig.parameters.reserve(hdr.num_params);
    for (Dword i = 0; i < hdr.num_params; ++i) {
        struct Entry { Dword type, visibility, offset; };
        Entry e{};
        if (!read_at(chunk, std::size_t(hdr.params_off) + std::size_t(i) * sizeof(Entry), e))
            return std::nullopt;
        RootParameter p;
        p.parameter_type = e.type;
        p.visibility = e.visibility;
        if (e.type == 0) { // DESCRIPTOR_TABLE
            struct TableHdr { Dword num_ranges, ranges_off; };
            TableHdr th{};
            if (!read_at(chunk, e.offset, th) || th.num_ranges > 1024) return std::nullopt;
            p.ranges.reserve(th.num_ranges);
            for (Dword r = 0; r < th.num_ranges; ++r) {
                if (hdr.version == 1) {
                    DescriptorRange10Wire w{};
                    if (!read_at(chunk, std::size_t(th.ranges_off) + std::size_t(r) * sizeof(w), w))
                        return std::nullopt;
                    p.ranges.push_back({w.type, w.num, w.base_reg, w.space, 0u, w.offset});
                } else {
                    DescriptorRange11Wire w{};
                    if (!read_at(chunk, std::size_t(th.ranges_off) + std::size_t(r) * sizeof(w), w))
                        return std::nullopt;
                    p.ranges.push_back({w.type, w.num, w.base_reg, w.space, w.flags, w.offset});
                }
            }
        } else if (e.type == 1) { // 32BIT_CONSTANTS
            struct Consts { Dword reg, space, num; };
            Consts c{};
            if (!read_at(chunk, e.offset, c)) return std::nullopt;
            p.shader_register = c.reg;
            p.register_space = c.space;
            p.num_32bit_values = c.num;
        } else if (e.type >= 2 && e.type <= 4) { // CBV/SRV/UAV
            struct Desc10 { Dword reg, space; };
            struct Desc11 { Dword reg, space, flags; };
            if (hdr.version == 1) {
                Desc10 d{};
                if (!read_at(chunk, e.offset, d)) return std::nullopt;
                p.shader_register = d.reg;
                p.register_space = d.space;
            } else {
                Desc11 d{};
                if (!read_at(chunk, e.offset, d)) return std::nullopt;
                p.shader_register = d.reg;
                p.register_space = d.space;
                p.descriptor_flags = d.flags;
            }
        } else return std::nullopt;
        sig.parameters.push_back(std::move(p));
    }
    sig.static_samplers.reserve(hdr.num_samplers);
    for (Dword i = 0; i < hdr.num_samplers; ++i) {
        StaticSamplerWire w{};
        if (!read_at(chunk, std::size_t(hdr.samplers_off) + std::size_t(i) * sizeof(w), w))
            return std::nullopt;
        sig.static_samplers.push_back({w.filter, w.address_u, w.address_v, w.address_w, w.mip_lod_bias,
                                       w.max_anisotropy, w.comparison_func, w.border_color, w.min_lod,
                                       w.max_lod, w.shader_register, w.register_space, w.visibility});
    }
    return sig;
}

// Vtable descriptors for D3D12 COM objects.
struct Slot { unsigned index; Name name; };
constexpr Slot unknown_slots[] = {{0, "QueryInterface"}, {1, "AddRef"}, {2, "Release"}};
constexpr Slot object_slots[] = {
    {3, "GetPrivateData"}, {4, "SetPrivateData"}, {5, "SetPrivateDataInterface"}, {6, "SetName"}
};
constexpr Slot child_slots[] = {{7, "GetDevice"}};

constexpr Slot device_slots[] = {
    {7, "GetNodeCount"}, {8, "CreateCommandQueue"}, {9, "CreateCommandAllocator"},
    {10, "CreateGraphicsPipelineState"}, {11, "CreateComputePipelineState"},
    {12, "CreateCommandList"}, {13, "CheckFeatureSupport"}, {14, "CreateDescriptorHeap"},
    {15, "GetDescriptorHandleIncrementSize"}, {16, "CreateRootSignature"},
    {17, "CreateConstantBufferView"}, {18, "CreateShaderResourceView"},
    {19, "CreateUnorderedAccessView"}, {20, "CreateRenderTargetView"},
    {21, "CreateDepthStencilView"}, {22, "CreateSampler"},
    {23, "CopyDescriptors"}, {24, "CopyDescriptorsSimple"},
    {25, "GetResourceAllocationInfo"}, {26, "GetCustomHeapProperties"},
    {27, "CreateCommittedResource"}, {36, "CreateFence"},
    {37, "GetDeviceRemovedReason"}, {38, "GetCopyableFootprints"},
    {43, "GetAdapterLuid"}
};
constexpr Slot queue_slots[] = {
    {10, "ExecuteCommandLists"}, {14, "QueueSignal"}, {15, "QueueWait"},
    {16, "GetTimestampFrequency"}, {18, "QueueGetDesc"}
};
constexpr Slot allocator_slots[] = {{8, "AllocatorReset"}};
constexpr Slot cmdlist_slots[] = {
    {8, "GetType"}, {9, "Close"}, {10, "ListReset"}, {11, "ClearState"},
    {12, "DrawInstanced"}, {13, "DrawIndexedInstanced"}, {14, "Dispatch"},
    {15, "CopyBufferRegion"}, {16, "CopyTextureRegion"}, {17, "CopyResource"},
    {20, "IASetPrimitiveTopology"}, {21, "RSSetViewports"}, {22, "RSSetScissorRects"},
    {23, "OMSetBlendFactor"}, {24, "OMSetStencilRef"}, {25, "SetPipelineState"},
    {26, "ResourceBarrier"}, {28, "SetDescriptorHeaps"},
    {29, "SetComputeRootSignature"}, {30, "SetGraphicsRootSignature"},
    {31, "SetComputeRootDescriptorTable"}, {32, "SetGraphicsRootDescriptorTable"},
    {33, "SetComputeRoot32BitConstant"}, {34, "SetGraphicsRoot32BitConstant"},
    {35, "SetComputeRoot32BitConstants"}, {36, "SetGraphicsRoot32BitConstants"},
    {37, "SetComputeRootConstantBufferView"}, {38, "SetGraphicsRootConstantBufferView"},
    {39, "SetComputeRootShaderResourceView"}, {40, "SetGraphicsRootShaderResourceView"},
    {41, "SetComputeRootUnorderedAccessView"}, {42, "SetGraphicsRootUnorderedAccessView"},
    {43, "IASetIndexBuffer"}, {44, "IASetVertexBuffers"},
    {46, "OMSetRenderTargets"}, {47, "ClearDepthStencilView"}, {48, "ClearRenderTargetView"},
    {49, "DiscardResource"}
};
constexpr Slot heap_slots[] = {
    {8, "HeapGetDesc"}, {9, "GetCPUDescriptorHandleForHeapStart"},
    {10, "GetGPUDescriptorHandleForHeapStart"}
};
constexpr Slot pso_slots[] = {{8, "GetCachedBlob"}};
constexpr Slot resource_slots[] = {
    {8, "Map"}, {9, "Unmap"}, {10, "ResourceGetDesc"}, {11, "GetGPUVirtualAddress"},
    {12, "WriteToSubresource"}, {13, "ReadFromSubresource"}, {14, "GetHeapProperties"}
};
constexpr Slot fence_slots[] = {
    {8, "GetCompletedValue"}, {9, "SetEventOnCompletion"}, {10, "FenceSignal"}
};
constexpr Slot blob_slots[] = {{3, "GetBufferPointer"}, {4, "GetBufferSize"}};

struct InterfaceSpec {
    Name name;
    unsigned count;
    bool is_d3d12_object;
    bool is_device_child;
    std::span<const Slot> slots;
};
constexpr InterfaceSpec vtable_specs[KindCount] = {
    {"ID3D12Device", 44, true, false, device_slots},
    {"ID3D12CommandQueue", 19, true, true, queue_slots},
    {"ID3D12CommandAllocator", 9, true, true, allocator_slots},
    {"ID3D12GraphicsCommandList", 60, true, true, cmdlist_slots},
    {"ID3D12DescriptorHeap", 11, true, true, heap_slots},
    {"ID3D12RootSignature", 8, true, true, {}},
    {"ID3D12PipelineState", 9, true, true, pso_slots},
    {"ID3D12Resource", 15, true, true, resource_slots},
    {"ID3D12Fence", 11, true, true, fence_slots},
    {"ID3DBlob", 5, false, false, blob_slots},
};

// Descriptor stored in a descriptor heap slot. Intentionally holds NO guest
// COM reference to the resource (matching D3D12 ownership semantics so
// ResizeBuffers and teardown succeed without clearing heaps).
struct DescriptorEntry {
    enum class Type : std::uint8_t { Empty, Rtv, Dsv, Srv, Cbv, Sampler };
    Type type{Type::Empty};
    Va resource_va{};
    std::uint64_t resource_gen{};
    Dword format{};
    Dword first_mip{}, mip_levels{1}, first_layer{}, layer_count{1};
    bool is_array{}, is_cube{};
    Dword swizzle{d3d12_default_swizzle};
    // CBV fields
    Va cbv_gpu_va{};
    Dword cbv_size{};
    // Dynamic sampler
    metal::Sampling sampler;
    bool sampler_comparison{};
};

struct ShaderCode {
    dxbc::Program program;
    metal::Shader shader;
    std::map<unsigned, metal::Shader> depth_variants;
};

struct CompiledRootSig {
    ParsedRootSignature parsed;
    struct CompiledStaticSampler {
        Dword shader_register{}, register_space{}, visibility{};
        metal::Sampling sampler;
        bool comparison{};
    };
    std::vector<CompiledStaticSampler> static_samplers;
};

struct CompiledPso {
    std::shared_ptr<CompiledRootSig> root_sig;
    std::shared_ptr<ShaderCode> vs;
    std::shared_ptr<ShaderCode> ps;
    std::vector<metal::Attribute> attributes;
    std::array<metal::Blend, 8> blends{};
    metal::Raster raster_base{};
    bool depth_enable{}, depth_write{};
    metal::Compare depth_compare{metal::Compare::Less};
    metal::Stencil stencil{};
    Dword sample_mask{UINT32_MAX};
    Dword num_render_targets{};
    std::array<Dword, 8> rtv_formats{};
    Dword dsv_format{};
};

// Recorded command list operations. All guest pointers are snapshotted into
// these value structs at record time.
struct CmdSetPipelineState { Va pso{}; };
struct CmdSetRootSignature { Va root_sig{}; };
struct CmdSetDescriptorHeaps { std::vector<Va> heaps; };
struct CmdSetRootTable { Dword param_index{}; Va gpu_handle{}; };
struct CmdSetRoot32BitConstants { Dword param_index{}, dest_offset{}; std::vector<Dword> values; };
struct CmdSetRootCbv { Dword param_index{}; Va gpu_va{}; };
struct CmdSetRootSrv { Dword param_index{}; Va gpu_va{}; };
struct CmdSetTopology { Dword topology{}; };
struct CmdSetViewports { std::vector<metal::Viewport> viewports; };
struct CmdSetScissorRects { std::vector<raster::Rect> rects; };
struct CmdSetBlendFactor { std::array<float, 4> color{0, 0, 0, 0}; };
struct CmdSetStencilRef { Dword ref{}; };
struct CmdSetVertexBuffers { Dword start_slot{}; std::vector<VertexBufferView> views; };
struct CmdSetIndexBuffer { std::optional<IndexBufferView> view; };
struct CmdSetRenderTargets { std::vector<Va> rtv_handles; std::optional<Va> dsv_handle; };
struct CmdClearRtv { Va rtv_handle{}; std::array<float, 4> color{}; std::vector<raster::Rect> rects; };
struct CmdClearDsv { Va dsv_handle{}; Dword flags{}; float depth{}; std::uint8_t stencil{}; std::vector<raster::Rect> rects; };
struct CmdDrawInstanced { Dword vertex_count{}, instance_count{}, start_vertex{}, start_instance{}; };
struct CmdDrawIndexedInstanced {
    Dword index_count{}, instance_count{}, start_index{};
    std::int32_t base_vertex{};
    Dword start_instance{};
};
struct CmdCopyBufferRegion { Va dst{}; Va dst_offset{}; Va src{}; Va src_offset{}; Va num_bytes{}; };
struct CmdCopyTextureRegion {
    TextureCopyLocation dst{};
    Dword dst_x{}, dst_y{}, dst_z{};
    TextureCopyLocation src{};
    std::optional<Box> src_box;
};
struct CmdCopyResource { Va dst{}, src{}; };
struct CmdClearState { Va pso{}; };

using Command = std::variant<
    CmdSetPipelineState, CmdSetRootSignature, CmdSetDescriptorHeaps,
    CmdSetRootTable, CmdSetRoot32BitConstants, CmdSetRootCbv, CmdSetRootSrv,
    CmdSetTopology, CmdSetViewports, CmdSetScissorRects,
    CmdSetBlendFactor, CmdSetStencilRef, CmdSetVertexBuffers, CmdSetIndexBuffer,
    CmdSetRenderTargets, CmdClearRtv, CmdClearDsv,
    CmdDrawInstanced, CmdDrawIndexedInstanced,
    CmdCopyBufferRegion, CmdCopyTextureRegion, CmdCopyResource, CmdClearState
>;

struct PendingFenceEvent {
    std::uint64_t value{};
    std::function<void()> signal;
};

struct Object {
    Kind kind{};
    Dword references{1};
    Va device{};
    std::uint64_t generation{};
    std::map<Guid, std::vector<std::byte>> private_data;

    // Device fields
    Dword feature_level{0xb000};

    // CommandQueue fields
    CommandQueueDesc queue_desc{};

    // CommandAllocator fields
    Dword allocator_type{};

    // GraphicsCommandList fields
    Dword list_type{};
    bool recording{};
    std::vector<Command> commands;

    // DescriptorHeap fields
    DescriptorHeapDesc heap_desc{};
    Va cpu_start{}, gpu_start{};
    std::vector<DescriptorEntry> descriptors;

    // RootSignature fields
    std::shared_ptr<CompiledRootSig> root_sig;

    // PipelineState fields
    std::shared_ptr<CompiledPso> pso;

    // Resource fields
    HeapProperties heap_props{};
    ResourceDesc res_desc{};
    metal::Image texture;
    metal::Vertices buffer;
    Va gpu_va{};
    Va mapped_va{};
    Dword map_count{};
    bool swapchain_buffer{};
    std::uint64_t byte_size{};

    // Fence fields
    std::uint64_t completed_value{};
    std::vector<PendingFenceEvent> pending_events;

    // Blob fields (guest memory payload sits at self + blob_header_bytes)
    std::size_t blob_size{};
    std::size_t blob_alloc{};
};

} // namespace

std::vector<std::byte> encode_root_signature(const ParsedRootSignature& sig) {
    std::vector<std::byte> out;
    out.reserve(64 + sig.parameters.size() * 32 + sig.static_samplers.size() * 52);
    append_pod(out, tmrs_magic);
    append_pod(out, sig.version);
    append_pod(out, sig.flags);
    append_pod(out, Dword(sig.parameters.size()));
    append_pod(out, Dword(sig.static_samplers.size()));
    for (const auto& p : sig.parameters) {
        append_pod(out, p.parameter_type);
        append_pod(out, p.visibility);
        append_pod(out, p.shader_register);
        append_pod(out, p.register_space);
        append_pod(out, p.num_32bit_values);
        append_pod(out, p.descriptor_flags);
        append_pod(out, Dword(p.ranges.size()));
        for (const auto& r : p.ranges) {
            append_pod(out, r.range_type);
            append_pod(out, r.num_descriptors);
            append_pod(out, r.base_register);
            append_pod(out, r.register_space);
            append_pod(out, r.flags);
            append_pod(out, r.offset_from_start);
        }
    }
    for (const auto& s : sig.static_samplers) {
        append_pod(out, s.filter);
        append_pod(out, s.address_u);
        append_pod(out, s.address_v);
        append_pod(out, s.address_w);
        append_pod(out, s.mip_lod_bias);
        append_pod(out, s.max_anisotropy);
        append_pod(out, s.comparison_func);
        append_pod(out, s.border_color);
        append_pod(out, s.min_lod);
        append_pod(out, s.max_lod);
        append_pod(out, s.shader_register);
        append_pod(out, s.register_space);
        append_pod(out, s.visibility);
    }
    return out;
}

std::optional<ParsedRootSignature> decode_root_signature(std::span<const std::byte> blob) {
    if (blob.size() < 20) return std::nullopt;
    Dword magic{};
    std::size_t off = 0;
    if (!read_pod(blob, off, magic)) return std::nullopt;
    if (magic == dxbc_magic) {
        // Parse DXBC container and locate RTS0 chunk.
        if (blob.size() < 32) return std::nullopt;
        Dword chunk_count{};
        if (!read_at(blob, 28, chunk_count) || chunk_count > 64) return std::nullopt;
        for (Dword i = 0; i < chunk_count; ++i) {
            Dword chunk_off{};
            if (!read_at(blob, 32 + std::size_t(i) * 4, chunk_off)) return std::nullopt;
            Dword tag{}, size{};
            if (!read_at(blob, chunk_off, tag) || !read_at(blob, std::size_t(chunk_off) + 4, size))
                return std::nullopt;
            const std::size_t data_off = std::size_t(chunk_off) + 8;
            if (data_off > blob.size() || size > blob.size() - data_off) return std::nullopt;
            if (tag == rts0_magic) return decode_rts0(blob.subspan(data_off, size));
        }
        return std::nullopt;
    }
    if (magic != tmrs_magic) return std::nullopt;
    ParsedRootSignature sig;
    Dword num_params{}, num_samplers{};
    if (!read_pod(blob, off, sig.version) || !read_pod(blob, off, sig.flags) ||
        !read_pod(blob, off, num_params) || !read_pod(blob, off, num_samplers))
        return std::nullopt;
    if ((sig.version != 1 && sig.version != 2) || num_params > 64 || num_samplers > 256)
        return std::nullopt;
    sig.parameters.reserve(num_params);
    for (Dword i = 0; i < num_params; ++i) {
        RootParameter p;
        Dword num_ranges{};
        if (!read_pod(blob, off, p.parameter_type) || !read_pod(blob, off, p.visibility) ||
            !read_pod(blob, off, p.shader_register) || !read_pod(blob, off, p.register_space) ||
            !read_pod(blob, off, p.num_32bit_values) || !read_pod(blob, off, p.descriptor_flags) ||
            !read_pod(blob, off, num_ranges))
            return std::nullopt;
        if (p.parameter_type > 4 || num_ranges > 1024) return std::nullopt;
        p.ranges.reserve(num_ranges);
        for (Dword r = 0; r < num_ranges; ++r) {
            DescriptorRange dr;
            if (!read_pod(blob, off, dr.range_type) || !read_pod(blob, off, dr.num_descriptors) ||
                !read_pod(blob, off, dr.base_register) || !read_pod(blob, off, dr.register_space) ||
                !read_pod(blob, off, dr.flags) || !read_pod(blob, off, dr.offset_from_start))
                return std::nullopt;
            if (dr.range_type > 3) return std::nullopt;
            p.ranges.push_back(dr);
        }
        sig.parameters.push_back(std::move(p));
    }
    sig.static_samplers.reserve(num_samplers);
    for (Dword i = 0; i < num_samplers; ++i) {
        StaticSampler s;
        if (!read_pod(blob, off, s.filter) || !read_pod(blob, off, s.address_u) ||
            !read_pod(blob, off, s.address_v) || !read_pod(blob, off, s.address_w) ||
            !read_pod(blob, off, s.mip_lod_bias) || !read_pod(blob, off, s.max_anisotropy) ||
            !read_pod(blob, off, s.comparison_func) || !read_pod(blob, off, s.border_color) ||
            !read_pod(blob, off, s.min_lod) || !read_pod(blob, off, s.max_lod) ||
            !read_pod(blob, off, s.shader_register) || !read_pod(blob, off, s.register_space) ||
            !read_pod(blob, off, s.visibility))
            return std::nullopt;
        sig.static_samplers.push_back(s);
    }
    if (off != blob.size()) return std::nullopt;
    return sig;
}

struct Runtime::Impl {
    Host host;
    std::array<Va, KindCount> tables{};
    std::unordered_map<Va, Object> objects;
    std::map<Va, Va> gpu_va_map;
    std::map<Va, Va> cpu_heap_map;
    std::map<Va, Va> gpu_heap_map;
    Va next_gpu_va{gpu_va_start};
    Va next_cpu_heap{cpu_heap_base};
    Va next_gpu_heap{gpu_heap_base};
    std::uint64_t next_generation{1};
    Va allocated_bytes{};

    struct Translation {
        std::vector<std::byte> bytes;
        std::shared_ptr<ShaderCode> code;
    };
    static constexpr std::size_t translation_slots = 32;
    std::unique_ptr<Translation[]> translations;
    std::array<metal::Image, 6> null_textures;
    metal::Sampling null_sampler;
    metal::Vertices null_buffer;

    explicit Impl(Host h) : host(std::move(h)) {}

    metal::Queue& queue() { return host.queue(); }

    Va allocate(std::size_t n) {
        const Va p = host.vm.allocate(n, true);
        if (!p) throw Failure{hr_out_of_memory};
        return p;
    }

    Va vtable(Kind kind) {
        if (tables[kind]) return tables[kind];
        if (!host.register_service) throw std::runtime_error("D3D12 service registry unavailable");
        const auto& spec = vtable_specs[kind];
        std::vector<Va> entries(spec.count);
        auto add = [&](Slot slot) {
            entries[slot.index] = host.register_service("D3D12." + std::string(slot.name));
        };
        for (auto s : unknown_slots) add(s);
        if (spec.is_d3d12_object) for (auto s : object_slots) add(s);
        if (spec.is_device_child) for (auto s : child_slots) add(s);
        for (auto s : spec.slots) add(s);
        for (unsigned i = 0; i < entries.size(); ++i) {
            if (!entries[i])
                entries[i] = host.register_service(std::string(spec.name) + ".slot" + std::to_string(i));
        }
        const Va ptr = allocate(entries.size() * sizeof(Va));
        host.memory.write(ptr, entries.data(), entries.size() * sizeof(Va));
        return tables[kind] = ptr;
    }

    Object& get(Va p, Kind kind = KindCount, Va owner = 0) {
        auto it = objects.find(p);
        if (it == objects.end() || (kind != KindCount && it->second.kind != kind) ||
            (owner && it->second.device != owner))
            throw Failure{hr_invalid_arg};
        return it->second;
    }

    const Object* find(Va p, Kind kind = KindCount) const {
        auto it = objects.find(p);
        if (it == objects.end() || (kind != KindCount && it->second.kind != kind)) return nullptr;
        return &it->second;
    }

    Va create_object(Kind kind, Va owner = 0) {
        const Va table = vtable(kind);
        const Va p = allocate(sizeof(Va));
        try {
            host.memory.write(p, table);
            auto [it, inserted] = objects.try_emplace(p);
            if (!inserted) throw Failure{hr_fail};
            auto& o = it->second;
            o.kind = kind;
            o.device = owner;
            o.generation = next_generation++;
            if (owner) ++get(owner, Device).references;
        } catch (...) {
            host.vm.release(p);
            throw;
        }
        return p;
    }

    Va create_blob(std::span<const std::byte> data) {
        if (data.size() > max_blob_bytes) throw Failure{hr_out_of_memory};
        const std::size_t payload_alloc = std::max<std::size_t>(data.size(), 1);
        const std::size_t total_alloc = blob_header_bytes + payload_alloc;
        const Va table = vtable(Blob);
        const Va p = allocate(total_alloc);
        try {
            const std::array<Va, 2> header{table, 0};
            host.memory.write(p, header.data(), sizeof(header));
            if (!data.empty()) host.memory.write(p + blob_header_bytes, data.data(), data.size());
            auto [it, inserted] = objects.try_emplace(p);
            if (!inserted) throw Failure{hr_fail};
            auto& o = it->second;
            o.kind = Blob;
            o.generation = next_generation++;
            o.blob_size = data.size();
            o.blob_alloc = total_alloc;
        } catch (...) {
            host.vm.release(p);
            throw;
        }
        return p;
    }

    void write_error_blob(Va pp_error_blob, std::string_view message) {
        if (!pp_error_blob || message.empty()) return;
        std::string text(message);
        const auto bytes = std::span(reinterpret_cast<const std::byte*>(text.c_str()), text.size() + 1);
        const Va blob = create_blob(bytes);
        host.memory.write(pp_error_blob, blob);
    }

    Dword release(Va p) {
        auto& o = get(p);
        if (o.references == 1 && (o.texture || o.buffer || o.kind == CommandQueue || o.kind == Device))
            if (host.flush) host.flush();
        if (--o.references) return o.references;
        const Va owner = o.device;
        if (o.kind == Resource) {
            if (o.gpu_va) gpu_va_map.erase(o.gpu_va);
            if (o.mapped_va) host.vm.release(o.mapped_va);
            allocated_bytes -= o.byte_size;
        } else if (o.kind == DescriptorHeap) {
            if (o.cpu_start) cpu_heap_map.erase(o.cpu_start);
            if (o.gpu_start) gpu_heap_map.erase(o.gpu_start);
        }
        objects.erase(p);
        host.vm.release(p);
        if (owner) release(owner);
        return 0;
    }

    Va query_interface(Va self, Va riid, Va ppv) {
        if (!ppv) return hr_pointer;
        host.memory.write(ppv, Va{0});
        if (!riid) return hr_pointer;
        const Guid id = host.memory.read<Guid>(riid);
        auto& o = get(self);
        if (!accepts(o.kind, id)) return hr_no_interface;
        host.memory.write(ppv, self);
        ++o.references;
        return hr_ok;
    }

    // Lookup helpers for synthetic CPU/GPU descriptor handles and buffer GPU VAs.
    struct HeapSlot {
        Object* heap{};
        Dword index{};
    };

    HeapSlot resolve_cpu_handle(Va handle) {
        auto it = cpu_heap_map.upper_bound(handle);
        if (it == cpu_heap_map.begin()) return {};
        --it;
        auto obj_it = objects.find(it->second);
        if (obj_it == objects.end()) return {};
        auto& h = obj_it->second;
        const Va delta = handle - h.cpu_start;
        if (delta % descriptor_stride != 0) return {};
        const Va index = delta / descriptor_stride;
        if (index >= h.descriptors.size()) return {};
        return {&h, Dword(index)};
    }

    HeapSlot resolve_gpu_handle(Va handle) {
        auto it = gpu_heap_map.upper_bound(handle);
        if (it == gpu_heap_map.begin()) return {};
        --it;
        auto obj_it = objects.find(it->second);
        if (obj_it == objects.end()) return {};
        auto& h = obj_it->second;
        const Va delta = handle - h.gpu_start;
        if (delta % descriptor_stride != 0) return {};
        const Va index = delta / descriptor_stride;
        if (index >= h.descriptors.size()) return {};
        return {&h, Dword(index)};
    }

    struct BufferAddress {
        Object* resource{};
        std::uint64_t offset{};
    };

    BufferAddress resolve_gpu_va(Va gpu_va) {
        auto it = gpu_va_map.upper_bound(gpu_va);
        if (it == gpu_va_map.begin()) return {};
        --it;
        auto obj_it = objects.find(it->second);
        if (obj_it == objects.end()) return {};
        auto& r = obj_it->second;
        const std::uint64_t offset = gpu_va - r.gpu_va;
        if (offset >= r.res_desc.width) return {};
        return {&r, offset};
    }

    static bool is_upload_heap(const HeapProperties& hp) {
        return hp.type == 2 || (hp.type == 4 && hp.cpu_page_property == 2); // UPLOAD or CUSTOM write-combine
    }

    static bool is_readback_heap(const HeapProperties& hp) {
        return hp.type == 3 || (hp.type == 4 && hp.cpu_page_property == 3); // READBACK or CUSTOM write-back
    }

    void sync_upload_buffer(Object& res, std::uint64_t begin = 0, std::uint64_t end = UINT64_MAX) {
        if (!res.mapped_va || !res.buffer || !is_upload_heap(res.heap_props)) return;
        const std::uint64_t size = res.res_desc.width;
        const std::uint64_t clamped_end = std::min(end, size);
        if (begin >= clamped_end) return;
        const std::size_t length = std::size_t(clamped_end - begin);
        std::vector<std::byte> scratch;
        const auto bytes = graphics::upload_bytes(host.memory, res.mapped_va + begin, length, scratch);
        queue().update_buffer(res.buffer, unsigned(begin), bytes);
    }

    void sync_all_mapped_uploads() {
        for (auto& [va, obj] : objects) {
            if (obj.kind == Resource && obj.map_count > 0 && obj.mapped_va && is_upload_heap(obj.heap_props)) {
                sync_upload_buffer(obj);
            }
        }
    }

    const metal::Image& null_texture(bool array, bool cube, dxbc::Component type) {
        const bool uint_view = type == dxbc::Component::Uint;
        const bool sint_view = type == dxbc::Component::Sint;
        auto& img = null_textures[uint_view ? 4 : sint_view ? 5 : (cube ? 2 : 0) + (array ? 1 : 0)];
        if (!img) {
            const unsigned layers = cube ? 6 : array ? 2 : 1;
            const auto enc = uint_view ? metal::Format::Rgba8U :
                             sint_view ? metal::Format::Rgba8I : metal::Format::Rgba8;
            auto blank = queue().texture(1, 1, enc, false, 1, layers);
            const std::array<std::byte, 4> zero{};
            for (unsigned i = 0; i < layers; ++i) queue().upload(blank, zero, 4, 0, i);
            img = cube ? queue().view(blank, 0, 1, 0, layers, array, true) : std::move(blank);
        }
        return img;
    }

    const metal::Sampling& default_sampler() {
        constexpr auto clamp = metal::Address::Clamp;
        if (!null_sampler) null_sampler = queue().sampler(true, true, clamp, clamp, clamp, true);
        return null_sampler;
    }

    const metal::Vertices& zero_buffer() {
        if (!null_buffer) null_buffer = queue().vertices(std::array<std::byte, 16>{});
        return null_buffer;
    }

    // Read guest root signature description (v1.0 or v1.1).
    ParsedRootSignature read_root_sig_desc(Va desc_va, Dword version) {
        if (!desc_va) throw Failure{hr_invalid_arg};
        const auto wire = host.memory.read<RootSignatureDescWire>(desc_va);
        if (wire.num_parameters > 64 || wire.num_static_samplers > 256) throw Failure{hr_invalid_arg};
        if (wire.num_parameters && !wire.parameters) throw Failure{hr_invalid_arg};
        if (wire.num_static_samplers && !wire.static_samplers) throw Failure{hr_invalid_arg};

        ParsedRootSignature sig;
        sig.version = version;
        sig.flags = wire.flags;
        sig.parameters.reserve(wire.num_parameters);
        for (Dword i = 0; i < wire.num_parameters; ++i) {
            const auto pw = host.memory.read<RootParameterWire>(wire.parameters + Va(i) * sizeof(RootParameterWire));
            RootParameter p;
            p.parameter_type = pw.type;
            p.visibility = pw.visibility;
            if (pw.type == 0) { // DESCRIPTOR_TABLE
                const Dword num_ranges = Dword(pw.payload[0] & 0xffffffffu);
                const Va ranges_va = pw.payload[1];
                if (num_ranges > 1024 || (num_ranges && !ranges_va)) throw Failure{hr_invalid_arg};
                p.ranges.reserve(num_ranges);
                for (Dword r = 0; r < num_ranges; ++r) {
                    if (version == 1) {
                        const auto rw = host.memory.read<DescriptorRange10Wire>(
                            ranges_va + Va(r) * sizeof(DescriptorRange10Wire));
                        if (rw.type > 3) throw Failure{hr_invalid_arg};
                        p.ranges.push_back({rw.type, rw.num, rw.base_reg, rw.space, 0u, rw.offset});
                    } else {
                        const auto rw = host.memory.read<DescriptorRange11Wire>(
                            ranges_va + Va(r) * sizeof(DescriptorRange11Wire));
                        if (rw.type > 3) throw Failure{hr_invalid_arg};
                        p.ranges.push_back({rw.type, rw.num, rw.base_reg, rw.space, rw.flags, rw.offset});
                    }
                }
            } else if (pw.type == 1) { // 32BIT_CONSTANTS
                p.shader_register = Dword(pw.payload[0] & 0xffffffffu);
                p.register_space = Dword(pw.payload[0] >> 32);
                p.num_32bit_values = Dword(pw.payload[1] & 0xffffffffu);
                if (p.num_32bit_values > 64) throw Failure{hr_invalid_arg};
            } else if (pw.type >= 2 && pw.type <= 4) { // CBV, SRV, UAV
                p.shader_register = Dword(pw.payload[0] & 0xffffffffu);
                p.register_space = Dword(pw.payload[0] >> 32);
                p.descriptor_flags = version >= 2 ? Dword(pw.payload[1] & 0xffffffffu) : 0u;
            } else {
                throw Failure{hr_invalid_arg};
            }
            sig.parameters.push_back(std::move(p));
        }
        sig.static_samplers.reserve(wire.num_static_samplers);
        for (Dword i = 0; i < wire.num_static_samplers; ++i) {
            const auto sw = host.memory.read<StaticSamplerWire>(
                wire.static_samplers + Va(i) * sizeof(StaticSamplerWire));
            sig.static_samplers.push_back({sw.filter, sw.address_u, sw.address_v, sw.address_w, sw.mip_lod_bias,
                                           sw.max_anisotropy, sw.comparison_func, sw.border_color, sw.min_lod,
                                           sw.max_lod, sw.shader_register, sw.register_space, sw.visibility});
        }
        return sig;
    }

    // Exported DLL entry points.
    Va create_device(Call& c) {
        const Va adapter = c.arg(0);
        const Dword min_level = Dword(c.arg(1));
        const Va riid = c.arg(2);
        const Va pp_device = c.arg(3);
        if (pp_device) host.memory.write(pp_device, Va{0});
        if (!riid) return hr_pointer;
        if (adapter && (!host.is_adapter || !host.is_adapter(adapter))) return hr_invalid_arg;
        if (min_level != 0xb000u && min_level != 0xb100u &&
            min_level != 0xc000u && min_level != 0xc100u && min_level != 0xc200u)
            return hr_unsupported;
        const Guid id = host.memory.read<Guid>(riid);
        if (!accepts(Device, id)) return hr_no_interface;
        if (!pp_device) return hr_false; // S_FALSE: probe succeeded without creating a device
        // Ensure Metal queue initializes eagerly so unsupported hardware fails here.
        (void)queue();
        const Va dev = create_object(Device);
        get(dev).feature_level = std::max(min_level, 0xb000u);
        host.memory.write(pp_device, dev);
        return hr_ok;
    }

    Va serialize_root_signature(Call& c, bool versioned) {
        const Va p_desc = c.arg(0);
        const Va pp_blob = c.arg(versioned ? 1 : 2);
        const Va pp_error = c.arg(versioned ? 2 : 3);
        if (pp_blob) host.memory.write(pp_blob, Va{0});
        if (pp_error) host.memory.write(pp_error, Va{0});
        if (!p_desc || !pp_blob) return hr_invalid_arg;

        Dword version{};
        Va inner_desc_va{};
        if (versioned) {
            const auto vwire = host.memory.read<VersionedRootSignatureDescWire>(p_desc);
            version = vwire.version;
            inner_desc_va = p_desc + offsetof(VersionedRootSignatureDescWire, desc);
        } else {
            version = Dword(c.arg(1));
            inner_desc_va = p_desc;
        }
        if (version != 1 && version != 2) {
            write_error_blob(pp_error, "D3D12SerializeRootSignature: unsupported root signature version\n");
            return hr_invalid_arg;
        }
        ParsedRootSignature sig;
        try {
            sig = read_root_sig_desc(inner_desc_va, version);
        } catch (const Failure& f) {
            write_error_blob(pp_error, "D3D12SerializeRootSignature: invalid root signature description\n");
            return f.code;
        }
        const auto encoded = encode_root_signature(sig);
        const Va blob = create_blob(encoded);
        host.memory.write(pp_blob, blob);
        return hr_ok;
    }

    // DXBC shader translation & compilation with caching.
    std::shared_ptr<ShaderCode> compile_shader(Va address, Va length, dxbc::Stage stage) {
        if (!address || !length || length > (4u << 20)) throw Failure{hr_invalid_arg};
        std::vector<std::byte> bytes;
        const auto input = graphics::upload_bytes(host.memory, address, std::size_t(length), bytes);
        const std::string_view key(reinterpret_cast<const char*>(input.data()), input.size());
        const auto slot_index = std::hash<std::string_view>{}(key) % translation_slots;
        if (translations) {
            const auto& slot = translations[slot_index];
            if (slot.code && slot.code->program.stage == stage && std::ranges::equal(slot.bytes, input))
                return slot.code;
        }
        if (bytes.empty()) bytes.assign(input.begin(), input.end());
        auto translated = dxbc::translate(bytes, stage);
        if (!translated) throw Failure{hr_invalid_arg};
        auto code = std::make_shared<ShaderCode>();
        code->program = std::move(*translated);
        const auto mstage = stage == dxbc::Stage::Vertex ? metal::Stage::Vertex :
                            stage == dxbc::Stage::Pixel ? metal::Stage::Fragment : metal::Stage::Compute;
        code->shader = queue().compile(code->program.msl, mstage);
        ++host.stats.translated_shaders;
        if (length <= 65536 && code->program.msl.capacity() <= (4u << 20) / translation_slots) {
            if (!translations) translations = std::make_unique<Translation[]>(translation_slots);
            translations[slot_index] = {std::move(bytes), code};
        }
        return code;
    }

    // ID3D12Device methods.
    Va create_command_queue(Va dev, Call& c) {
        const Va out = c.arg(3);
        if (out) host.memory.write(out, Va{0});
        if (!c.arg(1) || !c.arg(2) || !out) return hr_invalid_arg;
        const auto desc = host.memory.read<CommandQueueDesc>(c.arg(1));
        if (desc.type > 4 || (desc.flags & ~1u)) return hr_invalid_arg;
        if (!accepts(CommandQueue, host.memory.read<Guid>(c.arg(2)))) return hr_no_interface;
        const Va q = create_object(CommandQueue, dev);
        get(q).queue_desc = desc;
        host.memory.write(out, q);
        return hr_ok;
    }

    Va create_command_allocator(Va dev, Call& c) {
        const Va out = c.arg(3);
        if (out) host.memory.write(out, Va{0});
        const Dword type = Dword(c.arg(1));
        if (type > 4 || !c.arg(2) || !out) return hr_invalid_arg;
        if (!accepts(CommandAllocator, host.memory.read<Guid>(c.arg(2)))) return hr_no_interface;
        const Va a = create_object(CommandAllocator, dev);
        get(a).allocator_type = type;
        host.memory.write(out, a);
        return hr_ok;
    }

    Va create_command_list(Va dev, Call& c) {
        const Va out = c.arg(6);
        if (out) host.memory.write(out, Va{0});
        const Dword type = Dword(c.arg(2));
        const Va allocator = c.arg(3);
        const Va initial_pso = c.arg(4);
        if (type > 4 || !allocator || !c.arg(5) || !out) return hr_invalid_arg;
        const auto& alloc = get(allocator, CommandAllocator, dev);
        if (alloc.allocator_type != type) return hr_invalid_arg;
        if (initial_pso) get(initial_pso, PipelineState, dev);
        if (!accepts(GraphicsCommandList, host.memory.read<Guid>(c.arg(5)))) return hr_no_interface;
        const Va cl = create_object(GraphicsCommandList, dev);
        auto& o = get(cl);
        o.list_type = type;
        o.recording = true;
        if (initial_pso) o.commands.push_back(CmdSetPipelineState{initial_pso});
        host.memory.write(out, cl);
        return hr_ok;
    }

    Va create_descriptor_heap(Va dev, Call& c) {
        const Va out = c.arg(3);
        if (out) host.memory.write(out, Va{0});
        if (!c.arg(1) || !c.arg(2) || !out) return hr_invalid_arg;
        const auto desc = host.memory.read<DescriptorHeapDesc>(c.arg(1));
        if (desc.type >= 4 || !desc.num_descriptors || desc.num_descriptors > 1000000u || (desc.flags & ~1u))
            return hr_invalid_arg;
        if ((desc.flags & 1u) && desc.type != 0 && desc.type != 1) return hr_invalid_arg;
        if (!accepts(DescriptorHeap, host.memory.read<Guid>(c.arg(2)))) return hr_no_interface;
        const Va h = create_object(DescriptorHeap, dev);
        auto& o = get(h);
        o.heap_desc = desc;
        o.descriptors.resize(desc.num_descriptors);
        const Va span = align_up(Va(desc.num_descriptors) * descriptor_stride, 4096);
        o.cpu_start = next_cpu_heap;
        next_cpu_heap += span;
        cpu_heap_map.emplace(o.cpu_start, h);
        if (desc.flags & 1u) {
            o.gpu_start = next_gpu_heap;
            next_gpu_heap += span;
            gpu_heap_map.emplace(o.gpu_start, h);
        }
        host.memory.write(out, h);
        return hr_ok;
    }

    Va create_root_signature(Va dev, Call& c) {
        const Va blob_va = c.arg(2);
        const Va blob_len = c.arg(3);
        const Va riid = c.arg(4);
        const Va out = c.arg(5);
        if (out) host.memory.write(out, Va{0});
        if (!blob_va || !blob_len || blob_len > max_blob_bytes || !riid || !out) return hr_invalid_arg;
        if (!accepts(RootSignature, host.memory.read<Guid>(riid))) return hr_no_interface;
        std::vector<std::byte> raw(static_cast<std::size_t>(blob_len));
        host.memory.read(blob_va, raw.data(), raw.size());
        auto parsed = decode_root_signature(raw);
        if (!parsed) return hr_invalid_arg;

        auto compiled = std::make_shared<CompiledRootSig>();
        compiled->parsed = std::move(*parsed);
        compiled->static_samplers.reserve(compiled->parsed.static_samplers.size());
        for (const auto& s : compiled->parsed.static_samplers) {
            auto sampler = compile_sampler(queue(), s.filter, s.address_u, s.address_v, s.address_w,
                                           s.comparison_func, s.min_lod, s.max_lod);
            compiled->static_samplers.push_back({s.shader_register, s.register_space, s.visibility,
                                                 std::move(sampler), (s.filter & 0x80u) != 0});
        }
        const Va rs = create_object(RootSignature, dev);
        get(rs).root_sig = std::move(compiled);
        host.memory.write(out, rs);
        return hr_ok;
    }

    Va create_graphics_pso(Va dev, Call& c) {
        const Va desc_va = c.arg(1);
        const Va riid = c.arg(2);
        const Va out = c.arg(3);
        if (out) host.memory.write(out, Va{0});
        if (!desc_va || !riid || !out) return hr_invalid_arg;
        if (!accepts(PipelineState, host.memory.read<Guid>(riid))) return hr_no_interface;
        const auto desc = host.memory.read<GraphicsPipelineStateDesc>(desc_va);
        if (!desc.vs.data || !desc.vs.length) return hr_invalid_arg;
        if (desc.ds.data || desc.hs.data || desc.gs.data) return hr_unsupported;
        if (desc.num_render_targets > 8) return hr_invalid_arg;
        if (desc.blend.alpha_to_coverage) return hr_unsupported;

        auto compiled = std::make_shared<CompiledPso>();
        if (desc.root_signature) {
            compiled->root_sig = get(desc.root_signature, RootSignature, dev).root_sig;
        }
        compiled->vs = compile_shader(desc.vs.data, desc.vs.length, dxbc::Stage::Vertex);
        if (desc.ps.data && desc.ps.length) {
            compiled->ps = compile_shader(desc.ps.data, desc.ps.length, dxbc::Stage::Pixel);
            for (const auto& input : compiled->ps->program.inputs) {
                if (std::ranges::find(compiled->vs->program.outputs, input) == compiled->vs->program.outputs.end())
                    return hr_invalid_arg;
            }
        }

        // Input layout: match elements by case-insensitive semantic name + index.
        const auto& vs_inputs = compiled->vs->program.inputs;
        if (desc.input_layout.num_elements > 64 || (desc.input_layout.num_elements && !desc.input_layout.elements))
            return hr_invalid_arg;
        std::array<Dword, 32> slot_end{};
        compiled->attributes.reserve(desc.input_layout.num_elements);
        for (Dword i = 0; i < desc.input_layout.num_elements; ++i) {
            const auto el = host.memory.read<InputElementDesc>(
                desc.input_layout.elements + Va(i) * sizeof(InputElementDesc));
            const auto fmt = vertex_format(el.format);
            if (!fmt) return hr_unsupported;
            if (el.slot >= slot_end.size() || el.classification > 1 || (!el.classification && el.step))
                return hr_invalid_arg;
            if (!el.name) return hr_invalid_arg;
            std::string name;
            for (unsigned j = 0; j <= 64; ++j) {
                char ch = host.memory.read<char>(el.name + j);
                if (!ch) break;
                if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
                name.push_back(ch);
            }
            const auto offset = el.offset == UINT32_MAX ? slot_end[el.slot] : el.offset;
            const auto width = metal::vertex_width(*fmt);
            if (offset > 2048 - width || offset % 4) return hr_invalid_arg;
            slot_end[el.slot] = offset + width;
            auto match = std::ranges::find_if(vs_inputs, [&](const dxbc::Semantic& sem) {
                return sem.name == name && sem.index == el.index;
            });
            if (match == vs_inputs.end()) continue; // Extra unused layout element is legal in D3D12
            if (std::ranges::find(compiled->attributes, match->reg, &metal::Attribute::index) !=
                compiled->attributes.end())
                return hr_invalid_arg;
            compiled->attributes.push_back({match->reg, offset, el.slot, *fmt,
                                            el.classification != 0, el.step});
        }
        if (compiled->attributes.size() != vs_inputs.size()) return hr_invalid_arg;

        // Blend state (40-byte D3D12_RENDER_TARGET_BLEND_DESC).
        for (unsigned i = 0; i < 8; ++i) {
            const auto& src = desc.blend.targets[desc.blend.independent_blend ? i : 0];
            compiled->blends[i] = translate_blend(src);
        }

        // Rasterizer state (44-byte D3D12_RASTERIZER_DESC).
        const auto& rs = desc.rasterizer;
        const Dword fill = rs.fill_mode ? rs.fill_mode : 3u;
        const Dword cull = rs.cull_mode ? rs.cull_mode : 3u;
        if ((fill != 2 && fill != 3) || cull < 1 || cull > 3) return hr_invalid_arg;
        compiled->raster_base.wireframe = (fill == 2);
        compiled->raster_base.cull = cull == 1 ? metal::Cull::None :
                                     cull == 2 ? metal::Cull::Front : metal::Cull::Back;
        compiled->raster_base.counter_clockwise = rs.front_ccw != 0;
        compiled->raster_base.depth_clip = rs.depth_clip_enable != 0;
        compiled->raster_base.depth_bias = float(rs.depth_bias);
        compiled->raster_base.slope_bias = rs.slope_scaled_depth_bias;

        // Depth-stencil state.
        const auto& ds = desc.depth_stencil;
        compiled->depth_enable = ds.enabled != 0;
        compiled->depth_write = ds.enabled != 0 && ds.write != 0;
        compiled->depth_compare = (ds.enabled && ds.compare >= 1 && ds.compare <= 8)
                                      ? raster::comparison(ds.compare)
                                      : metal::Compare::Always;
        if (ds.stencil) {
            compiled->stencil.enabled = true;
            compiled->stencil.read_mask = ds.read_mask;
            compiled->stencil.write_mask = ds.write_mask;
            auto face = [](const std::array<Dword, 4>& f) {
                metal::StencilFace sf;
                sf.fail = translate_stencil_op(f[0]);
                sf.depth_fail = translate_stencil_op(f[1]);
                sf.pass = translate_stencil_op(f[2]);
                sf.compare = (f[3] >= 1 && f[3] <= 8) ? raster::comparison(f[3]) : metal::Compare::Always;
                return sf;
            };
            compiled->stencil.front = face(ds.front);
            compiled->stencil.back = face(ds.back);
        }

        compiled->sample_mask = desc.sample_mask ? desc.sample_mask : UINT32_MAX;
        compiled->num_render_targets = desc.num_render_targets;
        compiled->rtv_formats = desc.rtv_formats;
        compiled->dsv_format = desc.dsv_format;

        const Va pso = create_object(PipelineState, dev);
        get(pso).pso = std::move(compiled);
        host.memory.write(out, pso);
        return hr_ok;
    }

    Va create_committed_resource(Va dev, Call& c) {
        const Va heap_va = c.arg(1);
        const Va desc_va = c.arg(3);
        const Va riid = c.arg(6);
        const Va out = c.arg(7);
        if (out) host.memory.write(out, Va{0});
        if (!heap_va || !desc_va || !riid || !out) return hr_invalid_arg;
        if (!accepts(Resource, host.memory.read<Guid>(riid))) return hr_no_interface;
        const auto hp = host.memory.read<HeapProperties>(heap_va);
        auto desc = host.memory.read<ResourceDesc>(desc_va);
        if (hp.type < 1 || hp.type > 4) return hr_invalid_arg;

        if (desc.dimension == 1) { // BUFFER
            if (!desc.width || desc.width > d3d12_budget || desc.height != 1 || desc.depth_or_array_size != 1)
                return hr_invalid_arg;
            if (!desc.mip_levels) desc.mip_levels = 1;
            if (!desc.sample_desc.count) desc.sample_desc.count = 1;
            if (!desc.alignment) desc.alignment = 65536;
            if (allocated_bytes + desc.width > d3d12_budget) return hr_out_of_memory;

            auto buf = queue().zero_vertices(std::size_t(desc.width));
            const Va res = create_object(Resource, dev);
            auto& o = get(res);
            o.heap_props = hp;
            o.res_desc = desc;
            o.buffer = std::move(buf);
            o.byte_size = desc.width;
            allocated_bytes += o.byte_size;
            o.gpu_va = next_gpu_va;
            next_gpu_va += align_up(desc.width, 256);
            gpu_va_map.emplace(o.gpu_va, res);
            host.memory.write(out, res);
            return hr_ok;
        }

        if (desc.dimension == 3) { // TEXTURE2D
            if (!desc.width || !desc.height || desc.width > 16384 || desc.height > 16384 ||
                !desc.depth_or_array_size || desc.depth_or_array_size > 2048)
                return hr_invalid_arg;
            const auto max_mips = std::uint16_t(std::bit_width(std::max<std::uint64_t>(desc.width, desc.height)));
            if (!desc.mip_levels) desc.mip_levels = max_mips;
            if (desc.mip_levels > max_mips) return hr_invalid_arg;
            if (!desc.sample_desc.count) desc.sample_desc.count = 1;
            if (desc.sample_desc.count != 1 || desc.sample_desc.quality != 0) return hr_unsupported;
            if (!desc.alignment) desc.alignment = 65536;

            auto fmt = texture_format(desc.format);
            if (desc.format == r32_typeless && (desc.flags & 2u)) fmt = metal::Format::Depth32;
            if (!fmt) return hr_unsupported;
            if (metal::compressed(*fmt) && (!queue().supports_bc() || ((desc.width | desc.height) & 3)))
                return hr_unsupported;

            const bool rt = (desc.flags & 1u) != 0; // ALLOW_RENDER_TARGET
            const bool uav = (desc.flags & 4u) != 0; // ALLOW_UNORDERED_ACCESS
            std::uint64_t bytes = 0;
            for (unsigned m = 0; m < desc.mip_levels; ++m) {
                const unsigned mw = std::max<unsigned>(1, unsigned(desc.width >> m));
                const unsigned mh = std::max<unsigned>(1, desc.height >> m);
                bytes += std::uint64_t(metal::elements(*fmt, mw)) * metal::element_bytes(*fmt) *
                         metal::elements(*fmt, mh);
            }
            bytes *= desc.depth_or_array_size;
            if (allocated_bytes + bytes > d3d12_budget) return hr_out_of_memory;

            auto img = queue().texture(unsigned(desc.width), desc.height, *fmt, rt,
                                       desc.mip_levels, desc.depth_or_array_size, uav);
            const Va res = create_object(Resource, dev);
            auto& o = get(res);
            o.heap_props = hp;
            o.res_desc = desc;
            o.texture = std::move(img);
            o.byte_size = bytes;
            allocated_bytes += bytes;
            host.memory.write(out, res);
            return hr_ok;
        }

        return hr_unsupported;
    }

    Va create_fence(Va dev, Call& c) {
        const std::uint64_t initial = c.arg(1);
        const Va riid = c.arg(3);
        const Va out = c.arg(4);
        if (out) host.memory.write(out, Va{0});
        if (!riid || !out) return hr_invalid_arg;
        if (!accepts(Fence, host.memory.read<Guid>(riid))) return hr_no_interface;
        const Va f = create_object(Fence, dev);
        get(f).completed_value = initial;
        host.memory.write(out, f);
        return hr_ok;
    }

    void create_rtv(Va dev, Call& c) {
        const Va res_va = c.arg(1);
        const Va desc_va = c.arg(2);
        const Va dest_cpu = c.arg(3);
        auto slot = resolve_cpu_handle(dest_cpu);
        if (!slot.heap || slot.heap->heap_desc.type != 2) throw Failure{hr_invalid_arg};
        auto& entry = slot.heap->descriptors[slot.index];
        entry = {};
        if (!res_va) return;
        const auto& res = get(res_va, Resource, dev);
        if (res.res_desc.dimension != 3) throw Failure{hr_invalid_arg};
        entry.type = DescriptorEntry::Type::Rtv;
        entry.resource_va = res_va;
        entry.resource_gen = res.generation;
        entry.format = res.res_desc.format;
        entry.first_mip = 0;
        entry.mip_levels = 1;
        entry.first_layer = 0;
        entry.layer_count = 1;
        if (desc_va) {
            const auto d = host.memory.read<RtvDesc>(desc_va);
            if (d.format) entry.format = d.format;
            if (d.dimension == 4) { // TEXTURE2D
                entry.first_mip = d.payload[0];
            } else if (d.dimension == 5) { // TEXTURE2DARRAY
                entry.first_mip = d.payload[0];
                entry.first_layer = d.payload[1];
                entry.layer_count = d.payload[2] ? d.payload[2] : 1;
                entry.is_array = true;
            }
        }
    }

    void create_dsv(Va dev, Call& c) {
        const Va res_va = c.arg(1);
        const Va desc_va = c.arg(2);
        const Va dest_cpu = c.arg(3);
        auto slot = resolve_cpu_handle(dest_cpu);
        if (!slot.heap || slot.heap->heap_desc.type != 3) throw Failure{hr_invalid_arg};
        auto& entry = slot.heap->descriptors[slot.index];
        entry = {};
        if (!res_va) return;
        const auto& res = get(res_va, Resource, dev);
        if (res.res_desc.dimension != 3) throw Failure{hr_invalid_arg};
        entry.type = DescriptorEntry::Type::Dsv;
        entry.resource_va = res_va;
        entry.resource_gen = res.generation;
        entry.format = res.res_desc.format;
        if (desc_va) {
            const auto d = host.memory.read<DsvDesc>(desc_va);
            if (d.format) entry.format = d.format;
            if (d.dimension == 3 || d.dimension == 4) entry.first_mip = d.payload[0];
        }
    }

    void create_srv(Va dev, Call& c) {
        const Va res_va = c.arg(1);
        const Va desc_va = c.arg(2);
        const Va dest_cpu = c.arg(3);
        auto slot = resolve_cpu_handle(dest_cpu);
        if (!slot.heap || slot.heap->heap_desc.type != 0) throw Failure{hr_invalid_arg};
        auto& entry = slot.heap->descriptors[slot.index];
        entry = {};
        if (!res_va) return;
        const auto& res = get(res_va, Resource, dev);
        if (res.res_desc.dimension != 3) throw Failure{hr_unsupported};
        entry.type = DescriptorEntry::Type::Srv;
        entry.resource_va = res_va;
        entry.resource_gen = res.generation;
        entry.format = res.res_desc.format;
        entry.first_mip = 0;
        entry.mip_levels = res.res_desc.mip_levels;
        entry.first_layer = 0;
        entry.layer_count = res.res_desc.depth_or_array_size;
        entry.is_array = res.res_desc.depth_or_array_size > 1;
        entry.swizzle = d3d12_default_swizzle;
        if (desc_va) {
            const auto d = host.memory.read<SrvDesc>(desc_va);
            if (d.format) entry.format = d.format;
            entry.swizzle = d.component_mapping ? d.component_mapping : d3d12_default_swizzle;
            if (d.dimension == 4) { // TEXTURE2D
                entry.first_mip = d.payload[0];
                if (entry.first_mip >= res.res_desc.mip_levels) throw Failure{hr_invalid_arg};
                const Dword rem = res.res_desc.mip_levels - entry.first_mip;
                entry.mip_levels = (d.payload[1] == UINT32_MAX || d.payload[1] == 0) ? rem : std::min(d.payload[1], rem);
                entry.is_array = false;
                entry.is_cube = false;
                entry.layer_count = 1;
            } else if (d.dimension == 5) { // TEXTURE2DARRAY
                entry.first_mip = d.payload[0];
                entry.first_layer = d.payload[2];
                if (entry.first_mip >= res.res_desc.mip_levels || entry.first_layer >= res.res_desc.depth_or_array_size)
                    throw Failure{hr_invalid_arg};
                const Dword rem_m = res.res_desc.mip_levels - entry.first_mip;
                const Dword rem_l = res.res_desc.depth_or_array_size - entry.first_layer;
                entry.mip_levels = (d.payload[1] == UINT32_MAX || d.payload[1] == 0) ? rem_m : std::min(d.payload[1], rem_m);
                entry.layer_count = (d.payload[3] == UINT32_MAX || d.payload[3] == 0) ? rem_l : std::min(d.payload[3], rem_l);
                entry.is_array = true;
                entry.is_cube = false;
            } else if (d.dimension == 9) { // TEXTURECUBE
                entry.first_mip = d.payload[0];
                if (entry.first_mip >= res.res_desc.mip_levels || res.res_desc.depth_or_array_size < 6)
                    throw Failure{hr_invalid_arg};
                const Dword rem_m = res.res_desc.mip_levels - entry.first_mip;
                entry.mip_levels = (d.payload[1] == UINT32_MAX || d.payload[1] == 0) ? rem_m : std::min(d.payload[1], rem_m);
                entry.is_cube = true;
                entry.is_array = false;
                entry.layer_count = 6;
            } else if (d.dimension == 10) { // TEXTURECUBEARRAY
                entry.first_mip = d.payload[0];
                entry.first_layer = d.payload[2];
                if (entry.first_mip >= res.res_desc.mip_levels || entry.first_layer >= res.res_desc.depth_or_array_size)
                    throw Failure{hr_invalid_arg};
                const Dword rem_m = res.res_desc.mip_levels - entry.first_mip;
                entry.mip_levels = (d.payload[1] == UINT32_MAX || d.payload[1] == 0) ? rem_m : std::min(d.payload[1], rem_m);
                const Dword max_cubes = (res.res_desc.depth_or_array_size - entry.first_layer) / 6u;
                const Dword cubes = (d.payload[3] == UINT32_MAX || d.payload[3] == 0)
                                        ? max_cubes
                                        : std::min(d.payload[3], max_cubes);
                if (!cubes) throw Failure{hr_invalid_arg};
                entry.layer_count = cubes * 6u;
                entry.is_cube = true;
                entry.is_array = true;
            }
        }
    }

    void create_cbv(Call& c) {
        const Va desc_va = c.arg(1);
        const Va dest_cpu = c.arg(2);
        auto slot = resolve_cpu_handle(dest_cpu);
        if (!slot.heap || slot.heap->heap_desc.type != 0) throw Failure{hr_invalid_arg};
        auto& entry = slot.heap->descriptors[slot.index];
        entry = {};
        if (!desc_va) return;
        const auto d = host.memory.read<CbvDesc>(desc_va);
        entry.type = DescriptorEntry::Type::Cbv;
        entry.cbv_gpu_va = d.buffer_location;
        entry.cbv_size = d.size_in_bytes;
    }

    void create_sampler_desc(Call& c) {
        const Va desc_va = c.arg(1);
        const Va dest_cpu = c.arg(2);
        auto slot = resolve_cpu_handle(dest_cpu);
        if (!slot.heap || slot.heap->heap_desc.type != 1 || !desc_va) throw Failure{hr_invalid_arg};
        const auto d = host.memory.read<SamplerDesc>(desc_va);
        auto& entry = slot.heap->descriptors[slot.index];
        entry = {};
        entry.type = DescriptorEntry::Type::Sampler;
        entry.sampler = compile_sampler(queue(), d.filter, d.u, d.v, d.w, d.comparison, d.minimum, d.maximum);
        entry.sampler_comparison = (d.filter & 0x80u) != 0;
    }

    void copy_descriptors_simple(Call& c) {
        const Dword count = Dword(c.arg(1));
        const Va dst_start = c.arg(2);
        const Va src_start = c.arg(3);
        const Dword type = Dword(c.arg(4));
        if (!count) return;
        auto dst = resolve_cpu_handle(dst_start);
        auto src = resolve_cpu_handle(src_start);
        if (!dst.heap || !src.heap || dst.heap->heap_desc.type != type || src.heap->heap_desc.type != type ||
            dst.index + count > dst.heap->descriptors.size() || src.index + count > src.heap->descriptors.size())
            throw Failure{hr_invalid_arg};
        for (Dword i = 0; i < count; ++i)
            dst.heap->descriptors[dst.index + i] = src.heap->descriptors[src.index + i];
    }

    void copy_descriptors(Call& c) {
        const Dword num_dst = Dword(c.arg(1));
        const Va dst_starts_va = c.arg(2);
        const Va dst_sizes_va = c.arg(3);
        const Dword num_src = Dword(c.arg(4));
        const Va src_starts_va = c.arg(5);
        const Va src_sizes_va = c.arg(6);
        const Dword type = Dword(c.arg(7));
        if (!num_dst || !num_src) return;
        if (!dst_starts_va || !src_starts_va) throw Failure{hr_invalid_arg};

        std::vector<DescriptorEntry> linear;
        for (Dword s = 0; s < num_src; ++s) {
            const Va start = host.memory.read<Va>(src_starts_va + Va(s) * sizeof(Va));
            const Dword count = src_sizes_va ? host.memory.read<Dword>(src_sizes_va + Va(s) * sizeof(Dword)) : 1u;
            if (!count) continue;
            auto slot = resolve_cpu_handle(start);
            if (!slot.heap || slot.heap->heap_desc.type != type || slot.index + count > slot.heap->descriptors.size())
                throw Failure{hr_invalid_arg};
            for (Dword k = 0; k < count; ++k) linear.push_back(slot.heap->descriptors[slot.index + k]);
        }
        std::size_t cursor = 0;
        for (Dword d = 0; d < num_dst; ++d) {
            const Va start = host.memory.read<Va>(dst_starts_va + Va(d) * sizeof(Va));
            const Dword count = dst_sizes_va ? host.memory.read<Dword>(dst_sizes_va + Va(d) * sizeof(Dword)) : 1u;
            if (!count) continue;
            auto slot = resolve_cpu_handle(start);
            if (!slot.heap || slot.heap->heap_desc.type != type || slot.index + count > slot.heap->descriptors.size() ||
                cursor + count > linear.size())
                throw Failure{hr_invalid_arg};
            for (Dword k = 0; k < count; ++k) slot.heap->descriptors[slot.index + k] = linear[cursor++];
        }
    }

    void get_copyable_footprints(Call& c) {
        const Va desc_va = c.arg(1);
        const Dword first_sub = Dword(c.arg(2));
        const Dword num_sub = Dword(c.arg(3));
        const std::uint64_t base_offset = c.arg(4);
        const Va p_layouts = c.arg(5);
        const Va p_num_rows = c.arg(6);
        const Va p_row_size = c.arg(7);
        const Va p_total_bytes = c.arg(8);

        auto fail = [&] {
            if (p_total_bytes) host.memory.write(p_total_bytes, ~std::uint64_t{0});
        };
        if (!desc_va || !num_sub) { fail(); return; }
        const auto desc = host.memory.read<ResourceDesc>(desc_va);

        if (desc.dimension == 1) { // BUFFER
            if (first_sub != 0 || num_sub != 1) { fail(); return; }
            const std::uint64_t row_pitch = align_up(desc.width, 256);
            if (p_layouts) {
                PlacedSubresourceFootprint fp{};
                fp.offset = base_offset;
                fp.footprint = {0u, Dword(desc.width), 1u, 1u, Dword(row_pitch)};
                host.memory.write(p_layouts, fp);
            }
            if (p_num_rows) host.memory.write(p_num_rows, 1u);
            if (p_row_size) host.memory.write(p_row_size, desc.width);
            if (p_total_bytes) host.memory.write(p_total_bytes, desc.width);
            return;
        }

        if (desc.dimension != 3) { fail(); return; }
        const auto fmt = texture_format(desc.format);
        if (!fmt || !desc.width || !desc.height) { fail(); return; }
        const Dword mips = desc.mip_levels ? Dword(desc.mip_levels)
                                           : Dword(std::bit_width(std::max<std::uint64_t>(desc.width, desc.height)));
        const Dword layers = desc.depth_or_array_size ? Dword(desc.depth_or_array_size) : 1u;
        const Dword total_subs = mips * layers;
        if (first_sub >= total_subs || num_sub > total_subs - first_sub) { fail(); return; }

        std::uint64_t offset = base_offset;
        std::uint64_t total = 0;
        for (Dword i = 0; i < num_sub; ++i) {
            if (i > 0) offset = align_up(offset, 512);
            const Dword sub = first_sub + i;
            const Dword level = sub % mips;
            const Dword w = std::max<Dword>(1, Dword(desc.width >> level));
            const Dword h = std::max<Dword>(1, desc.height >> level);
            const std::uint64_t row_size = std::uint64_t(metal::elements(*fmt, w)) * metal::element_bytes(*fmt);
            const Dword rows = metal::elements(*fmt, h);
            const std::uint64_t row_pitch = align_up(row_size, 256);
            if (p_layouts) {
                PlacedSubresourceFootprint fp{};
                fp.offset = offset;
                fp.footprint = {desc.format, w, h, 1u, Dword(row_pitch)};
                host.memory.write(p_layouts + Va(i) * sizeof(PlacedSubresourceFootprint), fp);
            }
            if (p_num_rows) host.memory.write(p_num_rows + Va(i) * sizeof(Dword), rows);
            if (p_row_size) host.memory.write(p_row_size + Va(i) * sizeof(std::uint64_t), row_size);
            const std::uint64_t sub_bytes = rows ? (std::uint64_t(rows - 1) * row_pitch + row_size) : 0;
            if (i + 1 == num_sub) {
                total = (offset - base_offset) + sub_bytes;
            } else {
                offset += std::uint64_t(rows) * row_pitch;
            }
        }
        if (p_total_bytes) host.memory.write(p_total_bytes, total);
    }

    Va check_feature_support(Va dev, Call& c) {
        const Dword feature = Dword(c.arg(1));
        const Va data_va = c.arg(2);
        const Dword size = Dword(c.arg(3));
        if (!data_va) return hr_invalid_arg;
        switch (feature) {
        case 0: { // D3D12_FEATURE_D3D12_OPTIONS (60 bytes)
            if (size != 60) return hr_invalid_arg;
            std::array<Dword, 15> opts{};
            opts[4] = 2;  // ResourceBindingTier = TIER_2
            opts[9] = 40; // MaxGPUVirtualAddressBitsPerResource
            opts[14] = 2; // ResourceHeapTier = TIER_2
            host.memory.write(data_va, opts);
            return hr_ok;
        }
        case 1: { // D3D12_FEATURE_ARCHITECTURE (16 bytes)
            if (size != 16) return hr_invalid_arg;
            const Dword node = host.memory.read<Dword>(data_va);
            host.memory.write(data_va, std::array<Dword, 4>{node, 1u, 1u, 1u});
            return hr_ok;
        }
        case 16: { // D3D12_FEATURE_ARCHITECTURE1 (20 bytes)
            if (size != 20) return hr_invalid_arg;
            const Dword node = host.memory.read<Dword>(data_va);
            host.memory.write(data_va, std::array<Dword, 5>{node, 1u, 1u, 1u, 0u});
            return hr_ok;
        }
        case 2: { // D3D12_FEATURE_FEATURE_LEVELS (24 bytes)
            if (size != 24) return hr_invalid_arg;
            const Dword count = host.memory.read<Dword>(data_va);
            const Va arr = host.memory.read<Va>(data_va + 8);
            if (!count || count > 32 || !arr) return hr_invalid_arg;
            Dword best = 0;
            const Dword max_lvl = std::max(get(dev, Device).feature_level, 0xc100u);
            for (Dword i = 0; i < count; ++i) {
                const Dword lvl = host.memory.read<Dword>(arr + Va(i) * 4);
                if (lvl >= 0xb000u && lvl <= max_lvl) best = std::max(best, lvl);
            }
            if (!best) return hr_unsupported;
            host.memory.write(data_va + 16, best);
            return hr_ok;
        }
        case 3: { // D3D12_FEATURE_FORMAT_SUPPORT (12 bytes)
            if (size != 12) return hr_invalid_arg;
            const Dword fmt = host.memory.read<Dword>(data_va);
            Dword s1 = 0, s2 = 0;
            if (vertex_format(fmt)) s1 |= 0x3u; // BUFFER | IA_VERTEX_BUFFER
            if (fmt == 42 || fmt == 57) s1 |= 0x5u; // BUFFER | IA_INDEX_BUFFER
            if (const auto mf = texture_format(fmt)) {
                if (is_depth_format(*mf)) {
                    s1 |= 0x10020u; // TEXTURE2D | DEPTH_STENCIL
                } else if (metal::compressed(*mf)) {
                    if (queue().supports_bc()) s1 |= 0x13a0u; // TEXTURE2D | CUBE | SHADER_LOAD | SHADER_SAMPLE | MIP
                } else {
                    s1 |= 0xd3a0u; // TEXTURE2D | CUBE | LOAD | SAMPLE | MIP | RENDER_TARGET | BLENDABLE
                }
            }
            host.memory.write(data_va + 4, s1);
            host.memory.write(data_va + 8, s2);
            return hr_ok;
        }
        case 4: { // D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS (16 bytes)
            if (size != 16) return hr_invalid_arg;
            const Dword samples = host.memory.read<Dword>(data_va + 4);
            host.memory.write(data_va + 12, samples == 1 ? 1u : 0u);
            return hr_ok;
        }
        case 5: { // D3D12_FEATURE_FORMAT_INFO (8 bytes)
            if (size != 8) return hr_invalid_arg;
            host.memory.write<std::uint8_t>(data_va + 4, 1);
            return hr_ok;
        }
        case 6: { // D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT (8 bytes)
            if (size != 8) return hr_invalid_arg;
            host.memory.write(data_va, std::array<Dword, 2>{40u, 40u});
            return hr_ok;
        }
        case 7: { // D3D12_FEATURE_SHADER_MODEL (4 bytes)
            if (size != 4) return hr_invalid_arg;
            const Dword req = host.memory.read<Dword>(data_va);
            host.memory.write(data_va, std::min(req, 0x51u));
            return hr_ok;
        }
        case 12: { // D3D12_FEATURE_ROOT_SIGNATURE (4 bytes)
            if (size != 4) return hr_invalid_arg;
            const Dword req = host.memory.read<Dword>(data_va);
            host.memory.write(data_va, std::min(req, 2u));
            return hr_ok;
        }
        default:
            return hr_invalid_arg;
        }
    }

    // ID3D12Resource Map/Unmap.
    Va resource_map(Object& res, Call& c) {
        const Dword subresource = Dword(c.arg(1));
        const Va read_range_va = c.arg(2);
        const Va pp_data = c.arg(3);
        if (res.res_desc.dimension != 1 || subresource != 0) return hr_invalid_arg;
        if (!is_upload_heap(res.heap_props) && !is_readback_heap(res.heap_props)) return hr_invalid_arg;
        const std::size_t size = std::size_t(res.res_desc.width);

        if (res.map_count == 0) {
            const Va ptr = allocate(size);
            try {
                bool need_read = is_readback_heap(res.heap_props);
                if (!need_read && is_upload_heap(res.heap_props)) {
                    if (!read_range_va) {
                        need_read = true;
                    } else {
                        const auto r = host.memory.read<Range>(read_range_va);
                        need_read = r.end > r.begin;
                    }
                }
                if (need_read) {
                    std::vector<std::byte> host_bytes(size);
                    queue().read_buffer(res.buffer, host_bytes);
                    host.memory.write(ptr, host_bytes.data(), size);
                }
                res.mapped_va = ptr;
            } catch (...) {
                host.vm.release(ptr);
                throw;
            }
        }
        ++res.map_count;
        if (pp_data) host.memory.write(pp_data, res.mapped_va);
        return hr_ok;
    }

    void resource_unmap(Object& res, Call& c) {
        const Dword subresource = Dword(c.arg(1));
        const Va written_range_va = c.arg(2);
        if (res.res_desc.dimension != 1 || subresource != 0 || res.map_count == 0) return;
        if (is_upload_heap(res.heap_props) && res.mapped_va) {
            if (written_range_va) {
                const auto r = host.memory.read<Range>(written_range_va);
                if (r.end > r.begin) sync_upload_buffer(res, r.begin, r.end);
            } else {
                sync_upload_buffer(res);
            }
        }
        if (--res.map_count == 0 && res.mapped_va) {
            host.vm.release(res.mapped_va);
            res.mapped_va = 0;
        }
    }

    // Fence signaling helpers.
    void advance_fence(Object& fence, std::uint64_t value) {
        if (host.flush) host.flush();
        if (value > fence.completed_value) fence.completed_value = value;
        auto it = fence.pending_events.begin();
        while (it != fence.pending_events.end()) {
            if (it->value <= fence.completed_value) {
                auto sig = std::move(it->signal);
                it = fence.pending_events.erase(it);
                if (sig) sig();
            } else {
                ++it;
            }
        }
    }

    Va fence_set_event(Object& fence, std::uint64_t value, Va event_handle) {
        if (fence.completed_value >= value) {
            if (event_handle && host.bind_event_signal) {
                auto sig = host.bind_event_signal(event_handle);
                if (!sig) return hr_invalid_arg;
                sig();
            }
            return hr_ok;
        }
        if (!event_handle) {
            if (host.flush) host.flush();
            return hr_ok;
        }
        if (!host.bind_event_signal) return hr_ok;
        auto sig = host.bind_event_signal(event_handle);
        if (!sig) return hr_invalid_arg;
        fence.pending_events.push_back({value, std::move(sig)});
        return hr_ok;
    }

    // Resolve a descriptor entry into a Metal image view (creating views on demand).
    metal::Image resolve_descriptor_image(const DescriptorEntry& entry, bool& is_depth_out,
                                          Dword& out_w, Dword& out_h) {
        is_depth_out = false;
        out_w = out_h = 0;
        auto it = objects.find(entry.resource_va);
        if (it == objects.end() || it->second.kind != Resource || it->second.generation != entry.resource_gen)
            return {};
        const auto& res = it->second;
        if (!res.texture) return {};
        const Dword fmt_code = entry.format ? entry.format : res.res_desc.format;
        const auto mf = texture_format(fmt_code);
        out_w = std::max<Dword>(1, Dword(res.res_desc.width >> entry.first_mip));
        out_h = std::max<Dword>(1, res.res_desc.height >> entry.first_mip);
        if (mf && is_depth_format(*mf)) {
            is_depth_out = true;
            return res.texture;
        }
        if (entry.type == DescriptorEntry::Type::Srv && res.res_desc.format == r32_typeless &&
            (res.res_desc.flags & 2u)) {
            is_depth_out = true;
            return res.texture;
        }
        metal::Image view = queue().view(res.texture, entry.first_mip, entry.mip_levels,
                                         entry.first_layer, entry.layer_count,
                                         entry.is_array, entry.is_cube, mf);
        if (entry.type == DescriptorEntry::Type::Srv && (entry.swizzle & 0xfffu) != 0x688u) {
            const std::array<std::uint8_t, 4> sw{
                std::uint8_t(entry.swizzle & 7u),
                std::uint8_t((entry.swizzle >> 3) & 7u),
                std::uint8_t((entry.swizzle >> 6) & 7u),
                std::uint8_t((entry.swizzle >> 9) & 7u),
            };
            if (std::ranges::all_of(sw, [](std::uint8_t v) { return v <= 5; })) {
                view = queue().swizzle(view, sw);
            }
        }
        return view;
    }

    // Execution state for replaying one recorded GraphicsCommandList.
    struct RootBinding {
        enum class Kind : std::uint8_t { Empty, Table, Constants, Cbv, Srv };
        Kind kind{Kind::Empty};
        Va handle_or_va{};
        std::vector<Dword> constants;
    };

    struct ExecState {
        std::shared_ptr<CompiledPso> pso;
        std::shared_ptr<CompiledRootSig> root_sig;
        std::array<RootBinding, 64> root_bindings{};
        Dword topology{4}; // TRIANGLELIST
        std::optional<metal::Viewport> viewport;
        std::optional<raster::Rect> scissor;
        std::array<float, 4> blend_factor{0, 0, 0, 0};
        Dword stencil_ref{};
        std::array<VertexBufferView, 32> vbs{};
        std::optional<IndexBufferView> ib;
        std::vector<Va> rtvs;
        std::optional<Va> dsv;
    };

    void exec_copy_buffer(const CmdCopyBufferRegion& cmd, bool& wrote_readback) {
        auto dst_it = objects.find(cmd.dst);
        auto src_it = objects.find(cmd.src);
        if (dst_it == objects.end() || src_it == objects.end() || !cmd.num_bytes) return;
        auto& dst = dst_it->second;
        auto& src = src_it->second;
        if (dst.kind != Resource || src.kind != Resource || !dst.buffer || !src.buffer) return;
        if (src.map_count > 0 && is_upload_heap(src.heap_props)) sync_upload_buffer(src);
        queue().copy_buffer(dst.buffer, unsigned(cmd.dst_offset), src.buffer,
                            unsigned(cmd.src_offset), unsigned(cmd.num_bytes));
        if (is_readback_heap(dst.heap_props)) {
            wrote_readback = true;
            host.stats.readback_bytes += cmd.num_bytes;
            if (dst.mapped_va) {
                std::vector<std::byte> bytes(std::size_t(cmd.num_bytes));
                queue().read_buffer(dst.buffer, bytes, unsigned(cmd.dst_offset));
                host.memory.write(dst.mapped_va + cmd.dst_offset, bytes.data(), bytes.size());
            }
        }
    }

    void exec_copy_texture(const CmdCopyTextureRegion& cmd, bool& wrote_readback) {
        auto dst_it = objects.find(cmd.dst.resource);
        auto src_it = objects.find(cmd.src.resource);
        if (dst_it == objects.end() || src_it == objects.end()) return;
        auto& dst = dst_it->second;
        auto& src = src_it->second;
        if (dst.kind != Resource || src.kind != Resource) return;

        // Buffer (PLACED_FOOTPRINT) -> Texture (SUBRESOURCE_INDEX)
        if (cmd.src.type == 1 && cmd.dst.type == 0) {
            if (!src.buffer || !dst.texture) return;
            if (src.map_count > 0 && is_upload_heap(src.heap_props)) sync_upload_buffer(src);
            const auto& fp = cmd.src.placed;
            const Dword mips = dst.res_desc.mip_levels ? Dword(dst.res_desc.mip_levels) : 1u;
            const Dword level = cmd.dst.subresource_index % mips;
            const Dword layer = cmd.dst.subresource_index / mips;
            const auto fmt = texture_format(fp.footprint.format ? fp.footprint.format : dst.res_desc.format);
            if (!fmt) return;
            const Box box = cmd.src_box.value_or(Box{0, 0, 0, fp.footprint.width, fp.footprint.height,
                                                     std::max(1u, fp.footprint.depth)});
            if (box.left >= box.right || box.top >= box.bottom) return;
            const Dword w = box.right - box.left;
            const Dword h = box.bottom - box.top;
            const unsigned elem_bytes = metal::element_bytes(*fmt);
            const std::size_t row_bytes = std::size_t(metal::elements(*fmt, w)) * elem_bytes;
            const std::size_t rows = metal::elements(*fmt, h);
            const std::size_t src_x_bytes = std::size_t(metal::elements(*fmt, box.left)) * elem_bytes;
            const std::size_t src_y_rows = metal::elements(*fmt, box.top);
            const std::size_t pitch = fp.footprint.row_pitch;
            if (pitch < row_bytes || !rows) return;
            const std::uint64_t start_off = fp.offset + src_y_rows * pitch + src_x_bytes;
            const std::size_t span_bytes = (rows - 1) * pitch + row_bytes;
            if (start_off > src.res_desc.width || span_bytes > src.res_desc.width - start_off) return;

            std::vector<std::byte> raw(span_bytes);
            queue().read_buffer(src.buffer, raw, unsigned(start_off));
            if (pitch == row_bytes) {
                queue().upload_region(dst.texture, cmd.dst_x, cmd.dst_y, w, h, raw, level, layer);
            } else {
                std::vector<std::byte> packed(rows * row_bytes);
                for (std::size_t y = 0; y < rows; ++y) {
                    std::memcpy(packed.data() + y * row_bytes, raw.data() + y * pitch, row_bytes);
                }
                queue().upload_region(dst.texture, cmd.dst_x, cmd.dst_y, w, h, packed, level, layer);
            }
            return;
        }

        // Texture (SUBRESOURCE_INDEX) -> Buffer (PLACED_FOOTPRINT)
        if (cmd.src.type == 0 && cmd.dst.type == 1) {
            if (!src.texture || !dst.buffer) return;
            const auto& fp = cmd.dst.placed;
            const Dword mips = src.res_desc.mip_levels ? Dword(src.res_desc.mip_levels) : 1u;
            const Dword level = cmd.src.subresource_index % mips;
            const Dword layer = cmd.src.subresource_index / mips;
            const Dword sw = std::max<Dword>(1, Dword(src.res_desc.width >> level));
            const Dword sh = std::max<Dword>(1, src.res_desc.height >> level);
            const auto fmt = texture_format(src.res_desc.format);
            if (!fmt) return;
            const Box box = cmd.src_box.value_or(Box{0, 0, 0, sw, sh, 1});
            if (box.left >= box.right || box.top >= box.bottom || box.right > sw || box.bottom > sh) return;
            const Dword w = box.right - box.left;
            const Dword h = box.bottom - box.top;
            const unsigned elem_bytes = metal::element_bytes(*fmt);
            const std::size_t row_bytes = std::size_t(metal::elements(*fmt, w)) * elem_bytes;
            const std::size_t rows = metal::elements(*fmt, h);
            const std::size_t dst_x_bytes = std::size_t(metal::elements(*fmt, cmd.dst_x)) * elem_bytes;
            const std::size_t dst_y_rows = metal::elements(*fmt, cmd.dst_y);
            const std::size_t pitch = fp.footprint.row_pitch;
            if (pitch < row_bytes || !rows) return;
            const std::uint64_t dst_off = fp.offset + dst_y_rows * pitch + dst_x_bytes;
            const std::size_t span_bytes = (rows - 1) * pitch + row_bytes;
            if (dst_off > dst.res_desc.width || span_bytes > dst.res_desc.width - dst_off) return;

            std::vector<std::byte> staging(span_bytes);
            if (level == 0 && layer == 0) {
                queue().read_region(src.texture, box.left, box.top, w, h, staging, pitch);
            } else {
                const std::size_t full_row = std::size_t(metal::elements(*fmt, sw)) * elem_bytes;
                const std::size_t full_rows = metal::elements(*fmt, sh);
                std::vector<std::byte> full(full_row * full_rows);
                queue().read(src.texture, full, full_row, level, layer);
                const std::size_t sx = std::size_t(metal::elements(*fmt, box.left)) * elem_bytes;
                const std::size_t sy = metal::elements(*fmt, box.top);
                for (std::size_t y = 0; y < rows; ++y) {
                    std::memcpy(staging.data() + y * pitch, full.data() + (sy + y) * full_row + sx, row_bytes);
                }
            }
            host.stats.readback_bytes += rows * row_bytes;
            queue().update_buffer(dst.buffer, unsigned(dst_off), staging);
            if (is_readback_heap(dst.heap_props)) {
                wrote_readback = true;
                if (dst.mapped_va) {
                    host.memory.write(dst.mapped_va + dst_off, staging.data(), staging.size());
                }
            }
            return;
        }

        // Texture -> Texture
        if (cmd.src.type == 0 && cmd.dst.type == 0) {
            if (!src.texture || !dst.texture) return;
            const Dword smips = src.res_desc.mip_levels ? Dword(src.res_desc.mip_levels) : 1u;
            const Dword dmips = dst.res_desc.mip_levels ? Dword(dst.res_desc.mip_levels) : 1u;
            const Dword slevel = cmd.src.subresource_index % smips;
            const Dword slayer = cmd.src.subresource_index / smips;
            const Dword dlevel = cmd.dst.subresource_index % dmips;
            const Dword dlayer = cmd.dst.subresource_index / dmips;
            const Dword sw = std::max<Dword>(1, Dword(src.res_desc.width >> slevel));
            const Dword sh = std::max<Dword>(1, src.res_desc.height >> slevel);
            const Box box = cmd.src_box.value_or(Box{0, 0, 0, sw, sh, 1});
            if (box.left >= box.right || box.top >= box.bottom) return;
            queue().copy_region(dst.texture, {dlevel, dlayer, cmd.dst_x, cmd.dst_y},
                                src.texture, {slevel, slayer, box.left, box.top},
                                box.right - box.left, box.bottom - box.top);
        }
    }

    void exec_copy_resource(const CmdCopyResource& cmd, bool& wrote_readback) {
        auto dst_it = objects.find(cmd.dst);
        auto src_it = objects.find(cmd.src);
        if (dst_it == objects.end() || src_it == objects.end()) return;
        auto& dst = dst_it->second;
        auto& src = src_it->second;
        if (dst.kind != Resource || src.kind != Resource) return;
        if (dst.res_desc.dimension == 1 && src.res_desc.dimension == 1) {
            const std::uint64_t sz = std::min(dst.res_desc.width, src.res_desc.width);
            exec_copy_buffer({cmd.dst, 0, cmd.src, 0, sz}, wrote_readback);
        } else if (dst.res_desc.dimension == 3 && src.res_desc.dimension == 3 && dst.texture && src.texture) {
            queue().copy(dst.texture, src.texture);
        }
    }

    void exec_clear_rtv(const CmdClearRtv& cmd) {
        auto slot = resolve_cpu_handle(cmd.rtv_handle);
        if (!slot.heap || slot.heap->heap_desc.type != 2) return;
        const auto& entry = slot.heap->descriptors[slot.index];
        if (entry.type != DescriptorEntry::Type::Rtv) return;
        bool is_depth = false;
        Dword w = 0, h = 0;
        auto img = resolve_descriptor_image(entry, is_depth, w, h);
        if (!img) return;
        if (cmd.rects.empty()) {
            queue().clear(img, cmd.color);
        } else {
            for (const auto& r : cmd.rects) {
                const auto x = std::clamp(r.left, 0, std::int32_t(w));
                const auto y = std::clamp(r.top, 0, std::int32_t(h));
                const auto rw = std::clamp(r.right, x, std::int32_t(w)) - x;
                const auto rh = std::clamp(r.bottom, y, std::int32_t(h)) - y;
                if (rw > 0 && rh > 0) {
                    queue().clear_rect(img, {}, unsigned(x), unsigned(y), unsigned(rw), unsigned(rh),
                                       cmd.color, true, {}, {});
                }
            }
        }
    }

    void exec_clear_dsv(const CmdClearDsv& cmd) {
        auto slot = resolve_cpu_handle(cmd.dsv_handle);
        if (!slot.heap || slot.heap->heap_desc.type != 3) return;
        const auto& entry = slot.heap->descriptors[slot.index];
        if (entry.type != DescriptorEntry::Type::Dsv) return;
        bool is_depth = false;
        Dword w = 0, h = 0;
        auto img = resolve_descriptor_image(entry, is_depth, w, h);
        if (!img) return;
        const bool clear_d = (cmd.flags & 1u) != 0;
        const bool clear_s = (cmd.flags & 2u) != 0;
        if (!clear_d && !clear_s) return;
        const float z = std::clamp(cmd.depth, 0.0f, 1.0f);
        if (cmd.rects.empty() && clear_d && !clear_s) {
            queue().clear_depth(img, z);
        } else {
            std::vector<raster::Rect> rects = cmd.rects;
            if (rects.empty()) rects.push_back({0, 0, std::int32_t(w), std::int32_t(h)});
            for (const auto& r : rects) {
                const auto x = std::clamp(r.left, 0, std::int32_t(w));
                const auto y = std::clamp(r.top, 0, std::int32_t(h));
                const auto rw = std::clamp(r.right, x, std::int32_t(w)) - x;
                const auto rh = std::clamp(r.bottom, y, std::int32_t(h)) - y;
                if (rw > 0 && rh > 0) {
                    queue().clear_rect({}, img, unsigned(x), unsigned(y), unsigned(rw), unsigned(rh),
                                       {}, false, clear_d ? std::optional<float>(z) : std::nullopt,
                                       clear_s ? std::optional<std::uint8_t>(cmd.stencil) : std::nullopt);
                }
            }
        }
    }

    // Bind stage root constants, CBVs, SRVs, and static/dynamic samplers.
    metal::Shader bind_stage_resources(const ExecState& state, const CompiledRootSig* rs, ShaderCode& code,
                                       std::array<metal::Uniform, 8>& out_constants,
                                       std::array<std::vector<std::byte>, 8>& constant_storage,
                                       metal::TextureBindings& out_textures) {
        const auto& program = code.program;
        const dxbc::Stage stage = program.stage;

        // Collect guest register bindings for register space 0 visible to this stage.
        std::array<std::optional<std::vector<std::byte>>, 14> inline_cb{};
        std::array<metal::Vertices, 14> buffer_cb{};
        std::array<const DescriptorEntry*, 128> srvs{};
        std::array<metal::Sampling, 16> samplers{};

        if (rs) {
            for (const auto& ss : rs->static_samplers) {
                if (ss.register_space == 0 && ss.shader_register < samplers.size() &&
                    visible_to_stage(ss.visibility, stage)) {
                    samplers[ss.shader_register] = ss.sampler;
                }
            }
            const auto& params = rs->parsed.parameters;
            for (std::size_t idx = 0; idx < params.size() && idx < state.root_bindings.size(); ++idx) {
                const auto& p = params[idx];
                if (!visible_to_stage(p.visibility, stage)) continue;
                const auto& binding = state.root_bindings[idx];
                if (p.parameter_type == 1) { // 32BIT_CONSTANTS
                    if (p.register_space == 0 && p.shader_register < inline_cb.size()) {
                        const std::size_t padded_dwords = align_up(std::max<std::size_t>(p.num_32bit_values, 4), 4);
                        std::vector<std::byte> bytes(padded_dwords * 4, std::byte{0});
                        const std::size_t copy_dwords = std::min(binding.constants.size(), padded_dwords);
                        if (copy_dwords) {
                            std::memcpy(bytes.data(), binding.constants.data(), copy_dwords * 4);
                        }
                        inline_cb[p.shader_register] = std::move(bytes);
                    }
                } else if (p.parameter_type == 2 && binding.kind == RootBinding::Kind::Cbv) {
                    if (p.register_space == 0 && p.shader_register < buffer_cb.size()) {
                        auto resolved = resolve_gpu_va(binding.handle_or_va);
                        if (resolved.resource && resolved.resource->buffer) {
                            if (resolved.offset == 0) {
                                buffer_cb[p.shader_register] = resolved.resource->buffer;
                            } else {
                                const std::uint64_t avail = resolved.resource->res_desc.width - resolved.offset;
                                const std::size_t len = std::size_t(std::min<std::uint64_t>(avail, 65536));
                                const std::size_t padded = std::size_t(align_up(len, 16));
                                std::vector<std::byte> bytes(padded, std::byte{0});
                                queue().read_buffer(resolved.resource->buffer, std::span(bytes).first(len),
                                                    unsigned(resolved.offset));
                                inline_cb[p.shader_register] = std::move(bytes);
                            }
                        }
                    }
                } else if (p.parameter_type == 0 && binding.kind == RootBinding::Kind::Table) {
                    auto base = resolve_gpu_handle(binding.handle_or_va);
                    if (!base.heap) continue;
                    Dword running_offset = 0;
                    for (const auto& range : p.ranges) {
                        const Dword offset = range.offset_from_start == UINT32_MAX ? running_offset
                                                                                   : range.offset_from_start;
                        const Dword avail = base.index + offset < base.heap->descriptors.size()
                                                ? Dword(base.heap->descriptors.size() - (base.index + offset))
                                                : 0u;
                        const Dword count = range.num_descriptors == UINT32_MAX
                                                ? avail
                                                : std::min(range.num_descriptors, avail);
                        running_offset = offset + count;
                        if (range.register_space != 0) continue;
                        for (Dword k = 0; k < count; ++k) {
                            const auto& desc = base.heap->descriptors[base.index + offset + k];
                            const Dword reg = range.base_register + k;
                            if (range.range_type == 0 && reg < srvs.size()) {
                                srvs[reg] = &desc;
                            } else if (range.range_type == 3 && reg < samplers.size() &&
                                       desc.type == DescriptorEntry::Type::Sampler) {
                                samplers[reg] = desc.sampler;
                            } else if (range.range_type == 2 && reg < buffer_cb.size() &&
                                       desc.type == DescriptorEntry::Type::Cbv) {
                                auto resolved = resolve_gpu_va(desc.cbv_gpu_va);
                                if (resolved.resource && resolved.resource->buffer) {
                                    if (resolved.offset == 0 && desc.cbv_size == resolved.resource->res_desc.width) {
                                        buffer_cb[reg] = resolved.resource->buffer;
                                    } else {
                                        const std::uint64_t rem = resolved.resource->res_desc.width - resolved.offset;
                                        const std::size_t len = std::size_t(
                                            std::min<std::uint64_t>({rem, desc.cbv_size, 65536}));
                                        const std::size_t padded = std::size_t(align_up(std::max<std::size_t>(len, 16), 16));
                                        std::vector<std::byte> bytes(padded, std::byte{0});
                                        if (len) queue().read_buffer(resolved.resource->buffer,
                                                                     std::span(bytes).first(len),
                                                                     unsigned(resolved.offset));
                                        inline_cb[reg] = std::move(bytes);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // Bind constant buffers requested by DXBC.
        for (unsigned i = 0; i < out_constants.size(); ++i) {
            if (!program.constants[i]) continue;
            const unsigned guest = program.constant_slots[i];
            if (guest < inline_cb.size() && inline_cb[guest]) {
                constant_storage[i] = std::move(*inline_cb[guest]);
                out_constants[i] = {{}, constant_storage[i]};
            } else if (guest < buffer_cb.size() && buffer_cb[guest]) {
                out_constants[i] = {buffer_cb[guest], {}};
            } else {
                out_constants[i] = {zero_buffer(), {}};
            }
        }

        // Bind textures and samplers requested by DXBC.
        unsigned depths = 0;
        out_textures.loads = program.loads;
        for (unsigned used = program.textures | program.loads | program.samplers; used; used &= used - 1) {
            const unsigned i = std::countr_zero(used);
            const unsigned bit = 1u << i;
            if ((program.textures | program.loads) & bit) {
                const unsigned t_reg = program.resource_slots[i];
                metal::Image img;
                bool is_depth = false;
                if (t_reg < srvs.size() && srvs[t_reg] && srvs[t_reg]->type == DescriptorEntry::Type::Srv) {
                    Dword tw = 0, th = 0;
                    img = resolve_descriptor_image(*srvs[t_reg], is_depth, tw, th);
                }
                if (!img) {
                    out_textures.textures[i] = null_texture(program.array_textures & bit,
                                                            program.cube_textures & bit,
                                                            program.srv_types[i]);
                } else {
                    out_textures.textures[i] = std::move(img);
                    if (is_depth) depths |= bit;
                }
            }
            if (program.samplers & bit) {
                const unsigned s_reg = program.sampler_slots[i];
                if (s_reg < samplers.size() && samplers[s_reg]) out_textures.samplers[i] = samplers[s_reg];
                else out_textures.samplers[i] = default_sampler();
            }
        }

        if (!depths) return code.shader;
        auto& variants = code.depth_variants;
        if (auto it = variants.find(depths); it != variants.end()) return it->second;
        const auto mstage = stage == dxbc::Stage::Vertex ? metal::Stage::Vertex : metal::Stage::Fragment;
        auto fn = queue().compile("#define TM_DEPTH_MASK " + std::to_string(depths) + "u\n" + program.msl, mstage);
        if (variants.size() == 8) variants.erase(variants.begin());
        return variants.emplace(depths, std::move(fn)).first->second;
    }

    void exec_draw(const ExecState& state, Dword count, Dword first, bool indexed,
                   std::int32_t base_vertex, Dword instances, Dword start_instance) {
        if (!count || !instances || !state.pso || !state.pso->vs || !state.pso->ps) return;
        const auto& pso = *state.pso;
        const auto* rs = state.root_sig ? state.root_sig.get() : pso.root_sig.get();

        // Resolve render targets.
        metal::DrawResources resources;
        metal::Image primary_rt;
        Dword rt_w = 0, rt_h = 0;
        const bool covered = (pso.sample_mask & 1u) != 0;
        std::array<unsigned, 8> ps_outputs{};
        if (covered) {
            for (const auto& out : pso.ps->program.outputs)
                if (out.reg < ps_outputs.size()) ps_outputs[out.reg] = out.mask;
        }
        for (unsigned i = 0; i < state.rtvs.size() && i < 8; ++i) {
            auto slot = resolve_cpu_handle(state.rtvs[i]);
            if (!slot.heap || slot.heap->heap_desc.type != 2) continue;
            const auto& entry = slot.heap->descriptors[slot.index];
            if (entry.type != DescriptorEntry::Type::Rtv) continue;
            bool is_depth = false;
            Dword w = 0, h = 0;
            auto img = resolve_descriptor_image(entry, is_depth, w, h);
            if (!img) continue;
            if (!primary_rt) {
                primary_rt = img;
                rt_w = w;
                rt_h = h;
            }
            resources.colors[i] = std::move(img);
            resources.blends[i] = pso.blends[i];
            resources.blends[i].write_mask &= ps_outputs[i];
        }
        if (!primary_rt) return;

        // Resolve depth-stencil target.
        if (state.dsv) {
            auto slot = resolve_cpu_handle(*state.dsv);
            if (slot.heap && slot.heap->heap_desc.type == 3) {
                const auto& entry = slot.heap->descriptors[slot.index];
                if (entry.type == DescriptorEntry::Type::Dsv) {
                    bool is_depth = false;
                    Dword dw = 0, dh = 0;
                    resources.depth = resolve_descriptor_image(entry, is_depth, dw, dh);
                }
            }
        }
        resources.depth_test = pso.depth_enable;
        resources.comparison = pso.depth_compare;
        resources.depth_write = covered && pso.depth_write;
        resources.stencil = pso.stencil;
        resources.stencil.reference = std::uint8_t(state.stencil_ref & 0xffu);
        resources.blend_color = state.blend_factor;

        // Viewport & scissor (D3D12 always applies scissor when set).
        metal::Viewport vp = state.viewport.value_or(metal::Viewport{0, 0, float(rt_w), float(rt_h), 0, 1});
        if (vp.width <= 0 || vp.height <= 0) return;
        resources.raster = pso.raster_base;
        if (state.scissor) {
            const auto& box = *state.scissor;
            const auto x = std::clamp(box.left, 0, std::int32_t(rt_w));
            const auto y = std::clamp(box.top, 0, std::int32_t(rt_h));
            const auto rw = std::clamp(box.right, x, std::int32_t(rt_w)) - x;
            const auto rh = std::clamp(box.bottom, y, std::int32_t(rt_h)) - y;
            if (rw <= 0 || rh <= 0) return;
            resources.raster.scissor = true;
            resources.raster.x = unsigned(x);
            resources.raster.y = unsigned(y);
            resources.raster.width = unsigned(rw);
            resources.raster.height = unsigned(rh);
        }

        // Primitive topology.
        switch (state.topology) {
        case 1: resources.primitive = metal::Primitive::Points; break;
        case 2: resources.primitive = metal::Primitive::Lines; break;
        case 3: resources.primitive = metal::Primitive::LineStrip; break;
        case 4: resources.primitive = metal::Primitive::Triangles; break;
        case 5: resources.primitive = metal::Primitive::TriangleStrip; break;
        default: return;
        }

        // Vertex streams.
        resources.instance_count = instances;
        resources.first_instance = start_instance;
        resources.generated_ids = pso.vs->program.generated_ids;
        for (const auto& attr : pso.attributes) {
            if (attr.slot >= state.vbs.size()) return;
            auto& dst_stream = resources.streams[attr.slot];
            if (dst_stream.buffer) continue;
            const auto& vbv = state.vbs[attr.slot];
            auto resolved = resolve_gpu_va(vbv.buffer_location);
            if (!resolved.resource || !resolved.resource->buffer) return;
            dst_stream = {resolved.resource->buffer, vbv.stride_in_bytes, unsigned(resolved.offset)};
        }

        // Index buffer.
        if (indexed) {
            if (!state.ib) return;
            const auto& ibv = *state.ib;
            auto resolved = resolve_gpu_va(ibv.buffer_location);
            if (!resolved.resource || !resolved.resource->buffer) return;
            if (ibv.format != 57 && ibv.format != 42) return;
            resources.indices = resolved.resource->buffer;
            resources.index_size = ibv.format == 57 ? 2u : 4u;
            resources.index_offset = unsigned(resolved.offset);
            resources.base_vertex = base_vertex;
        }

        // Constant buffers, SRVs, and samplers.
        std::array<std::vector<std::byte>, 8> vs_cb_storage, ps_cb_storage;
        auto vs_fn = bind_stage_resources(state, rs, *pso.vs, resources.vertex_constants, vs_cb_storage, resources.vertex);
        auto ps_fn = bind_stage_resources(state, rs, *pso.ps, resources.pixel_constants, ps_cb_storage, resources.pixel);

        queue().draw(primary_rt, vs_fn, ps_fn, pso.attributes, vp, first, count, resources);
    }

    void execute_command_list(Object& cl, bool& wrote_readback) {
        if (cl.recording) return;
        ExecState state;
        for (const auto& cmd : cl.commands) {
            std::visit([&](const auto& op) {
                using T = std::decay_t<decltype(op)>;
                if constexpr (std::is_same_v<T, CmdSetPipelineState>) {
                    if (auto it = objects.find(op.pso); it != objects.end() && it->second.kind == PipelineState)
                        state.pso = it->second.pso;
                    else
                        state.pso.reset();
                } else if constexpr (std::is_same_v<T, CmdSetRootSignature>) {
                    if (auto it = objects.find(op.root_sig); it != objects.end() && it->second.kind == RootSignature)
                        state.root_sig = it->second.root_sig;
                    else
                        state.root_sig.reset();
                    // Preserve bound root arguments across compatible root signatures
                    // (e.g., Dear ImGui switching between linear and nearest static sampler
                    // root signatures without re-uploading root constants).
                } else if constexpr (std::is_same_v<T, CmdSetDescriptorHeaps>) {
                    // Handles already encode their heap base unambiguously.
                } else if constexpr (std::is_same_v<T, CmdSetRootTable>) {
                    if (op.param_index < state.root_bindings.size()) {
                        auto& b = state.root_bindings[op.param_index];
                        b.kind = RootBinding::Kind::Table;
                        b.handle_or_va = op.gpu_handle;
                    }
                } else if constexpr (std::is_same_v<T, CmdSetRoot32BitConstants>) {
                    if (op.param_index < state.root_bindings.size()) {
                        auto& b = state.root_bindings[op.param_index];
                        b.kind = RootBinding::Kind::Constants;
                        const std::size_t needed = std::size_t(op.dest_offset) + op.values.size();
                        if (b.constants.size() < needed) b.constants.resize(needed, 0);
                        std::copy(op.values.begin(), op.values.end(), b.constants.begin() + op.dest_offset);
                    }
                } else if constexpr (std::is_same_v<T, CmdSetRootCbv>) {
                    if (op.param_index < state.root_bindings.size()) {
                        auto& b = state.root_bindings[op.param_index];
                        b.kind = RootBinding::Kind::Cbv;
                        b.handle_or_va = op.gpu_va;
                    }
                } else if constexpr (std::is_same_v<T, CmdSetRootSrv>) {
                    if (op.param_index < state.root_bindings.size()) {
                        auto& b = state.root_bindings[op.param_index];
                        b.kind = RootBinding::Kind::Srv;
                        b.handle_or_va = op.gpu_va;
                    }
                } else if constexpr (std::is_same_v<T, CmdSetTopology>) {
                    state.topology = op.topology;
                } else if constexpr (std::is_same_v<T, CmdSetViewports>) {
                    if (!op.viewports.empty()) state.viewport = op.viewports.front();
                    else state.viewport.reset();
                } else if constexpr (std::is_same_v<T, CmdSetScissorRects>) {
                    if (!op.rects.empty()) state.scissor = op.rects.front();
                    else state.scissor.reset();
                } else if constexpr (std::is_same_v<T, CmdSetBlendFactor>) {
                    state.blend_factor = op.color;
                } else if constexpr (std::is_same_v<T, CmdSetStencilRef>) {
                    state.stencil_ref = op.ref;
                } else if constexpr (std::is_same_v<T, CmdSetVertexBuffers>) {
                    for (std::size_t i = 0; i < op.views.size() && op.start_slot + i < state.vbs.size(); ++i)
                        state.vbs[op.start_slot + i] = op.views[i];
                } else if constexpr (std::is_same_v<T, CmdSetIndexBuffer>) {
                    state.ib = op.view;
                } else if constexpr (std::is_same_v<T, CmdSetRenderTargets>) {
                    state.rtvs = op.rtv_handles;
                    state.dsv = op.dsv_handle;
                } else if constexpr (std::is_same_v<T, CmdClearRtv>) {
                    exec_clear_rtv(op);
                } else if constexpr (std::is_same_v<T, CmdClearDsv>) {
                    exec_clear_dsv(op);
                } else if constexpr (std::is_same_v<T, CmdDrawInstanced>) {
                    exec_draw(state, op.vertex_count, op.start_vertex, false, 0, op.instance_count, op.start_instance);
                } else if constexpr (std::is_same_v<T, CmdDrawIndexedInstanced>) {
                    exec_draw(state, op.index_count, op.start_index, true, op.base_vertex,
                              op.instance_count, op.start_instance);
                } else if constexpr (std::is_same_v<T, CmdCopyBufferRegion>) {
                    exec_copy_buffer(op, wrote_readback);
                } else if constexpr (std::is_same_v<T, CmdCopyTextureRegion>) {
                    exec_copy_texture(op, wrote_readback);
                } else if constexpr (std::is_same_v<T, CmdCopyResource>) {
                    exec_copy_resource(op, wrote_readback);
                } else if constexpr (std::is_same_v<T, CmdClearState>) {
                    state = ExecState{};
                    if (op.pso) {
                        if (auto it = objects.find(op.pso); it != objects.end() && it->second.kind == PipelineState)
                            state.pso = it->second.pso;
                    }
                }
            }, cmd);
        }
    }

    // CommandList method dispatcher (records into cl.commands).
    Va command_list_method(Name op, Object& cl, Call& c) {
        if (op == "GetType") return cl.list_type;
        if (op == "Close") {
            if (!cl.recording) return hr_fail;
            cl.recording = false;
            return hr_ok;
        }
        if (op == "ListReset") {
            if (cl.recording) return hr_fail;
            const Va allocator = c.arg(1);
            const Va initial_pso = c.arg(2);
            if (!allocator) return hr_invalid_arg;
            const auto& alloc = get(allocator, CommandAllocator, cl.device);
            if (alloc.allocator_type != cl.list_type) return hr_invalid_arg;
            if (initial_pso) get(initial_pso, PipelineState, cl.device);
            cl.commands.clear();
            cl.recording = true;
            if (initial_pso) cl.commands.push_back(CmdSetPipelineState{initial_pso});
            return hr_ok;
        }
        if (!cl.recording) return hr_ok; // Ignore recording calls on a closed list cleanly.

        if (op == "ClearState") {
            cl.commands.push_back(CmdClearState{c.arg(1)});
            return hr_ok;
        }
        if (op == "SetPipelineState") {
            cl.commands.push_back(CmdSetPipelineState{c.arg(1)});
            return hr_ok;
        }
        if (op == "SetGraphicsRootSignature") {
            cl.commands.push_back(CmdSetRootSignature{c.arg(1)});
            return hr_ok;
        }
        if (op == "SetComputeRootSignature" || op == "SetComputeRootDescriptorTable" ||
            op == "SetComputeRoot32BitConstant" || op == "SetComputeRoot32BitConstants" ||
            op == "SetComputeRootConstantBufferView" || op == "SetComputeRootShaderResourceView" ||
            op == "SetComputeRootUnorderedAccessView" || op == "SetGraphicsRootUnorderedAccessView" ||
            op == "Dispatch" || op == "DiscardResource") {
            return hr_ok;
        }
        if (op == "SetDescriptorHeaps") {
            const Dword count = Dword(c.arg(1));
            const Va arr = c.arg(2);
            std::vector<Va> heaps;
            if (count && arr && count <= 2) {
                heaps.resize(count);
                host.memory.read(arr, heaps.data(), count * sizeof(Va));
            }
            cl.commands.push_back(CmdSetDescriptorHeaps{std::move(heaps)});
            return hr_ok;
        }
        if (op == "SetGraphicsRootDescriptorTable") {
            cl.commands.push_back(CmdSetRootTable{Dword(c.arg(1)), c.arg(2)});
            return hr_ok;
        }
        if (op == "SetGraphicsRoot32BitConstant") {
            cl.commands.push_back(CmdSetRoot32BitConstants{Dword(c.arg(1)), Dword(c.arg(3)), {Dword(c.arg(2))}});
            return hr_ok;
        }
        if (op == "SetGraphicsRoot32BitConstants") {
            const Dword param = Dword(c.arg(1));
            const Dword count = Dword(c.arg(2));
            const Va src = c.arg(3);
            const Dword dest_off = Dword(c.arg(4));
            if (count && src && count <= 64) {
                std::vector<Dword> vals(count);
                host.memory.read(src, vals.data(), count * sizeof(Dword));
                cl.commands.push_back(CmdSetRoot32BitConstants{param, dest_off, std::move(vals)});
            }
            return hr_ok;
        }
        if (op == "SetGraphicsRootConstantBufferView") {
            cl.commands.push_back(CmdSetRootCbv{Dword(c.arg(1)), c.arg(2)});
            return hr_ok;
        }
        if (op == "SetGraphicsRootShaderResourceView") {
            cl.commands.push_back(CmdSetRootSrv{Dword(c.arg(1)), c.arg(2)});
            return hr_ok;
        }
        if (op == "IASetPrimitiveTopology") {
            cl.commands.push_back(CmdSetTopology{Dword(c.arg(1))});
            return hr_ok;
        }
        if (op == "RSSetViewports") {
            const Dword count = Dword(c.arg(1));
            const Va arr = c.arg(2);
            std::vector<metal::Viewport> vps;
            if (count && arr && count <= 16) {
                vps.resize(count);
                host.memory.read(arr, vps.data(), count * sizeof(metal::Viewport));
            }
            cl.commands.push_back(CmdSetViewports{std::move(vps)});
            return hr_ok;
        }
        if (op == "RSSetScissorRects") {
            const Dword count = Dword(c.arg(1));
            const Va arr = c.arg(2);
            std::vector<raster::Rect> rects;
            if (count && arr && count <= 16) {
                rects.resize(count);
                host.memory.read(arr, rects.data(), count * sizeof(raster::Rect));
            }
            cl.commands.push_back(CmdSetScissorRects{std::move(rects)});
            return hr_ok;
        }
        if (op == "OMSetBlendFactor") {
            const auto color = c.arg(1) ? host.memory.read<std::array<float, 4>>(c.arg(1))
                                        : std::array<float, 4>{0, 0, 0, 0};
            cl.commands.push_back(CmdSetBlendFactor{color});
            return hr_ok;
        }
        if (op == "OMSetStencilRef") {
            cl.commands.push_back(CmdSetStencilRef{Dword(c.arg(1))});
            return hr_ok;
        }
        if (op == "IASetVertexBuffers") {
            const Dword start = Dword(c.arg(1));
            const Dword count = Dword(c.arg(2));
            const Va arr = c.arg(3);
            std::vector<VertexBufferView> views;
            if (count && arr && count <= 32) {
                views.resize(count);
                host.memory.read(arr, views.data(), count * sizeof(VertexBufferView));
            }
            cl.commands.push_back(CmdSetVertexBuffers{start, std::move(views)});
            return hr_ok;
        }
        if (op == "IASetIndexBuffer") {
            std::optional<IndexBufferView> view;
            if (c.arg(1)) view = host.memory.read<IndexBufferView>(c.arg(1));
            cl.commands.push_back(CmdSetIndexBuffer{view});
            return hr_ok;
        }
        if (op == "OMSetRenderTargets") {
            const Dword count = std::min(Dword(c.arg(1)), 8u);
            const Va rtv_ptr = c.arg(2);
            const bool single_range = c.arg(3) != 0;
            const Va dsv_ptr = c.arg(4);
            std::vector<Va> rtvs;
            if (count && rtv_ptr) {
                rtvs.reserve(count);
                if (single_range) {
                    const Va base = host.memory.read<Va>(rtv_ptr);
                    for (Dword i = 0; i < count; ++i) rtvs.push_back(base + Va(i) * descriptor_stride);
                } else {
                    rtvs.resize(count);
                    host.memory.read(rtv_ptr, rtvs.data(), count * sizeof(Va));
                }
            }
            std::optional<Va> dsv;
            if (dsv_ptr) dsv = host.memory.read<Va>(dsv_ptr);
            cl.commands.push_back(CmdSetRenderTargets{std::move(rtvs), dsv});
            return hr_ok;
        }
        if (op == "ClearRenderTargetView") {
            const Va rtv = c.arg(1); // D3D12_CPU_DESCRIPTOR_HANDLE passed by value in RDX
            const Va color_va = c.arg(2);
            const Dword num_rects = Dword(c.arg(3));
            const Va rects_va = c.arg(4);
            if (!color_va) return hr_ok;
            const auto color = host.memory.read<std::array<float, 4>>(color_va);
            std::vector<raster::Rect> rects;
            if (num_rects && rects_va && num_rects <= 64) {
                rects.resize(num_rects);
                host.memory.read(rects_va, rects.data(), num_rects * sizeof(raster::Rect));
            }
            cl.commands.push_back(CmdClearRtv{rtv, color, std::move(rects)});
            return hr_ok;
        }
        if (op == "ClearDepthStencilView") {
            const Va dsv = c.arg(1); // D3D12_CPU_DESCRIPTOR_HANDLE passed by value in RDX
            const Dword flags = Dword(c.arg(2));
            const float depth = c.fp<float>(3);
            const std::uint8_t stencil = std::uint8_t(c.arg(4) & 0xffu);
            const Dword num_rects = Dword(c.arg(5));
            const Va rects_va = c.arg(6);
            std::vector<raster::Rect> rects;
            if (num_rects && rects_va && num_rects <= 64) {
                rects.resize(num_rects);
                host.memory.read(rects_va, rects.data(), num_rects * sizeof(raster::Rect));
            }
            cl.commands.push_back(CmdClearDsv{dsv, flags, depth, stencil, std::move(rects)});
            return hr_ok;
        }
        if (op == "DrawInstanced") {
            cl.commands.push_back(CmdDrawInstanced{Dword(c.arg(1)), Dword(c.arg(2)),
                                                   Dword(c.arg(3)), Dword(c.arg(4))});
            return hr_ok;
        }
        if (op == "DrawIndexedInstanced") {
            cl.commands.push_back(CmdDrawIndexedInstanced{Dword(c.arg(1)), Dword(c.arg(2)),
                                                          Dword(c.arg(3)), std::int32_t(c.arg(4)),
                                                          Dword(c.arg(5))});
            return hr_ok;
        }
        if (op == "CopyBufferRegion") {
            cl.commands.push_back(CmdCopyBufferRegion{c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5)});
            return hr_ok;
        }
        if (op == "CopyTextureRegion") {
            const Va dst_va = c.arg(1);
            const Dword dst_x = Dword(c.arg(2));
            const Dword dst_y = Dword(c.arg(3));
            const Dword dst_z = Dword(c.arg(4));
            const Va src_va = c.arg(5);
            const Va box_va = c.arg(6);
            if (!dst_va || !src_va) return hr_ok;
            const auto dst = host.memory.read<TextureCopyLocation>(dst_va);
            const auto src = host.memory.read<TextureCopyLocation>(src_va);
            std::optional<Box> box;
            if (box_va) box = host.memory.read<Box>(box_va);
            cl.commands.push_back(CmdCopyTextureRegion{dst, dst_x, dst_y, dst_z, src, box});
            return hr_ok;
        }
        if (op == "CopyResource") {
            cl.commands.push_back(CmdCopyResource{c.arg(1), c.arg(2)});
            return hr_ok;
        }
        if (op == "ResourceBarrier") {
            // Metal automatically orders blit/render hazards across encoders; validate pointer only.
            const Dword count = Dword(c.arg(1));
            const Va ptr = c.arg(2);
            if (count && ptr) (void)host.memory.read<ResourceBarrier>(ptr);
            return hr_ok;
        }
        return hr_ok;
    }

    Va method(Name op, Call& c) {
        const Va self = c.arg(0);
        auto& o = get(self);

        // IUnknown methods.
        if (op == "QueryInterface") return query_interface(self, c.arg(1), c.arg(2));
        if (op == "AddRef") return ++o.references;
        if (op == "Release") return release(self);

        // ID3DBlob methods.
        if (o.kind == Blob) {
            if (op == "GetBufferPointer") return self + blob_header_bytes;
            if (op == "GetBufferSize") return Va(o.blob_size);
            return hr_not_impl;
        }

        // ID3D12Object methods.
        if (op == "SetName") return hr_ok;
        if (op == "GetPrivateData") {
            const Va guid_va = c.arg(1);
            const Va size_va = c.arg(2);
            const Va data_va = c.arg(3);
            if (!guid_va || !size_va) return hr_invalid_arg;
            const auto guid = host.memory.read<Guid>(guid_va);
            auto it = o.private_data.find(guid);
            if (it == o.private_data.end()) {
                host.memory.write(size_va, 0u);
                return hr_not_found;
            }
            const Dword cap = host.memory.read<Dword>(size_va);
            const Dword len = Dword(it->second.size());
            host.memory.write(size_va, len);
            if (!data_va) return hr_ok;
            if (cap < len) return hr_more_data;
            if (len) host.memory.write(data_va, it->second.data(), len);
            return hr_ok;
        }
        if (op == "SetPrivateData") {
            const Va guid_va = c.arg(1);
            const Dword size = Dword(c.arg(2));
            const Va data_va = c.arg(3);
            if (!guid_va || size > 65536u) return hr_invalid_arg;
            const auto guid = host.memory.read<Guid>(guid_va);
            if (!size || !data_va) {
                o.private_data.erase(guid);
                return hr_ok;
            }
            std::vector<std::byte> buf(size);
            host.memory.read(data_va, buf.data(), size);
            o.private_data[guid] = std::move(buf);
            return hr_ok;
        }
        if (op == "SetPrivateDataInterface") return hr_ok;

        // ID3D12DeviceChild::GetDevice
        if (op == "GetDevice") {
            if (!o.device) return hr_invalid_arg;
            return query_interface(o.device, c.arg(1), c.arg(2));
        }

        // Per-interface methods.
        if (o.kind == Device) {
            if (op == "GetNodeCount") return 1;
            if (op == "CreateCommandQueue") return create_command_queue(self, c);
            if (op == "CreateCommandAllocator") return create_command_allocator(self, c);
            if (op == "CreateGraphicsPipelineState") return create_graphics_pso(self, c);
            if (op == "CreateComputePipelineState") {
                if (c.arg(3)) host.memory.write(c.arg(3), Va{0});
                return hr_unsupported;
            }
            if (op == "CreateCommandList") return create_command_list(self, c);
            if (op == "CheckFeatureSupport") return check_feature_support(self, c);
            if (op == "CreateDescriptorHeap") return create_descriptor_heap(self, c);
            if (op == "GetDescriptorHandleIncrementSize") {
                return Dword(c.arg(1)) < 4 ? descriptor_stride : 0u;
            }
            if (op == "CreateRootSignature") return create_root_signature(self, c);
            if (op == "CreateConstantBufferView") { create_cbv(c); return hr_ok; }
            if (op == "CreateShaderResourceView") { create_srv(self, c); return hr_ok; }
            if (op == "CreateUnorderedAccessView") return hr_ok;
            if (op == "CreateRenderTargetView") { create_rtv(self, c); return hr_ok; }
            if (op == "CreateDepthStencilView") { create_dsv(self, c); return hr_ok; }
            if (op == "CreateSampler") { create_sampler_desc(c); return hr_ok; }
            if (op == "CopyDescriptors") { copy_descriptors(c); return hr_ok; }
            if (op == "CopyDescriptorsSimple") { copy_descriptors_simple(c); return hr_ok; }
            if (op == "GetResourceAllocationInfo") {
                // Hidden sret in RDX (arg 1); returns sret in RAX.
                const Va sret = c.arg(1);
                const Dword count = Dword(c.arg(3));
                const Va arr = c.arg(4);
                std::uint64_t total = 0;
                for (Dword i = 0; i < count && arr; ++i) {
                    const auto d = host.memory.read<ResourceDesc>(arr + Va(i) * sizeof(ResourceDesc));
                    if (d.dimension == 1) total += align_up(d.width, 65536);
                    else if (d.dimension == 3) {
                        const auto mf = texture_format(d.format);
                        const unsigned eb = mf ? metal::element_bytes(*mf) : 4u;
                        total += align_up(d.width * d.height * eb * std::max<Dword>(1, d.depth_or_array_size), 65536);
                    }
                }
                if (sret) host.memory.write(sret, ResourceAllocationInfo{total, 65536});
                return sret;
            }
            if (op == "GetCustomHeapProperties") {
                // Hidden sret in RDX (arg 1); returns sret in RAX.
                const Va sret = c.arg(1);
                const Dword heap_type = Dword(c.arg(3));
                HeapProperties hp{4u, 1u, 1u, 1u, 1u};
                if (heap_type == 2) hp.cpu_page_property = 2u; // WRITE_COMBINE
                else if (heap_type == 3) hp.cpu_page_property = 3u; // WRITE_BACK
                if (sret) host.memory.write(sret, hp);
                return sret;
            }
            if (op == "CreateCommittedResource") return create_committed_resource(self, c);
            if (op == "CreateFence") return create_fence(self, c);
            if (op == "GetDeviceRemovedReason") {
                if (host.flush) host.flush();
                return hr_ok;
            }
            if (op == "GetCopyableFootprints") { get_copyable_footprints(c); return hr_ok; }
            if (op == "GetAdapterLuid") {
                // Hidden sret in RDX (arg 1); returns sret in RAX.
                const Va sret = c.arg(1);
                if (sret) host.memory.write(sret, dxgi::AdapterDesc{}.luid);
                return sret;
            }
        }

        if (o.kind == CommandQueue) {
            if (op == "ExecuteCommandLists") {
                const Dword count = Dword(c.arg(1));
                const Va lists_va = c.arg(2);
                if (!count || !lists_va) return hr_ok;
                sync_all_mapped_uploads();
                bool wrote_readback = false;
                for (Dword i = 0; i < count; ++i) {
                    const Va cl_va = host.memory.read<Va>(lists_va + Va(i) * sizeof(Va));
                    if (auto it = objects.find(cl_va); it != objects.end() && it->second.kind == GraphicsCommandList) {
                        execute_command_list(it->second, wrote_readback);
                    }
                }
                if (wrote_readback && host.flush) host.flush();
                return hr_ok;
            }
            if (op == "QueueSignal") {
                auto& fence = get(c.arg(1), Fence, o.device);
                advance_fence(fence, c.arg(2));
                return hr_ok;
            }
            if (op == "QueueWait") {
                (void)get(c.arg(1), Fence, o.device);
                if (host.flush) host.flush();
                return hr_ok;
            }
            if (op == "GetTimestampFrequency") {
                if (!c.arg(1)) return hr_invalid_arg;
                host.memory.write<std::uint64_t>(c.arg(1), 1000000000ull);
                return hr_ok;
            }
            if (op == "QueueGetDesc") {
                // Hidden sret in RDX (arg 1); returns sret in RAX.
                const Va sret = c.arg(1);
                if (sret) host.memory.write(sret, o.queue_desc);
                return sret;
            }
        }

        if (o.kind == CommandAllocator) {
            if (op == "AllocatorReset") return hr_ok;
        }

        if (o.kind == GraphicsCommandList) {
            return command_list_method(op, o, c);
        }

        if (o.kind == DescriptorHeap) {
            // All 3 methods return structs by value in C++ COM and use hidden
            // sret in RDX (arg 1), returning sret in RAX (verified against
            // llvm-mingw x64 disassembly of example_dx12.o).
            const Va sret = c.arg(1);
            if (op == "HeapGetDesc") {
                if (sret) host.memory.write(sret, o.heap_desc);
                return sret;
            }
            if (op == "GetCPUDescriptorHandleForHeapStart") {
                if (sret) host.memory.write(sret, o.cpu_start);
                return sret;
            }
            if (op == "GetGPUDescriptorHandleForHeapStart") {
                if (sret) host.memory.write(sret, o.gpu_start);
                return sret;
            }
        }

        if (o.kind == PipelineState) {
            if (op == "GetCachedBlob") {
                if (c.arg(1)) host.memory.write(c.arg(1), Va{0});
                return hr_not_impl;
            }
        }

        if (o.kind == Resource) {
            if (op == "Map") return resource_map(o, c);
            if (op == "Unmap") { resource_unmap(o, c); return hr_ok; }
            if (op == "ResourceGetDesc") {
                // Hidden sret in RDX (arg 1); returns sret in RAX.
                const Va sret = c.arg(1);
                if (sret) host.memory.write(sret, o.res_desc);
                return sret;
            }
            if (op == "GetGPUVirtualAddress") {
                return o.gpu_va; // Scalar UINT64 returned directly in RAX.
            }
            if (op == "GetHeapProperties") {
                if (c.arg(1)) host.memory.write(c.arg(1), o.heap_props);
                if (c.arg(2)) host.memory.write(c.arg(2), 0u);
                return hr_ok;
            }
            if (op == "WriteToSubresource" || op == "ReadFromSubresource") return hr_unsupported;
        }

        if (o.kind == Fence) {
            if (op == "GetCompletedValue") {
                if (host.flush) host.flush();
                return o.completed_value; // Scalar UINT64 returned directly in RAX.
            }
            if (op == "SetEventOnCompletion") return fence_set_event(o, c.arg(1), c.arg(2));
            if (op == "FenceSignal") {
                advance_fence(o, c.arg(1));
                return hr_ok;
            }
        }

        return hr_not_impl;
    }
};

Runtime::Runtime(Host host) : impl_(std::make_unique<Impl>(std::move(host))) {}
Runtime::~Runtime() = default;

bool Runtime::exports(std::string_view name) {
    return name == "D3D12CreateDevice" || name == "D3D12SerializeRootSignature" ||
           name == "D3D12SerializeVersionedRootSignature" || name == "D3D12GetDebugInterface";
}

Va Runtime::dispatch(std::string_view name, Call& call) {
    try {
        if (name == "D3D12GetDebugInterface") {
            if (call.arg(1)) impl_->host.memory.write(call.arg(1), Va{0});
            return hr_no_interface;
        }
        if (name == "D3D12CreateDevice") return impl_->create_device(call);
        if (name == "D3D12SerializeRootSignature") return impl_->serialize_root_signature(call, false);
        if (name == "D3D12SerializeVersionedRootSignature") return impl_->serialize_root_signature(call, true);
        if (name.starts_with("D3D12.")) return impl_->method(name.substr(6), call);
        return hr_not_impl;
    } catch (const Failure& e) {
        return e.code;
    } catch (const MemoryFault&) {
        return hr_pointer;
    } catch (const std::bad_alloc&) {
        return hr_out_of_memory;
    }
}

std::size_t Runtime::live() const {
    return impl_->objects.size();
}

bool Runtime::is_command_queue(Va object) const {
    return impl_->find(object, CommandQueue) != nullptr;
}

Va Runtime::command_queue_device(Va queue_object) const {
    const auto* q = impl_->find(queue_object, CommandQueue);
    return q ? q->device : 0;
}

Va Runtime::create_swapchain_buffer(Va queue_object, unsigned width, unsigned height, std::uint32_t dxgi_format) {
    const auto* q = impl_->find(queue_object, CommandQueue);
    const auto mf = texture_format(dxgi_format);
    if (!q || !mf || !width || !height || width > 16384 || height > 16384) return 0;
    const std::uint64_t bytes = std::uint64_t(width) * height * metal::element_bytes(*mf);
    if (impl_->allocated_bytes + bytes > d3d12_budget) throw std::bad_alloc();

    auto img = impl_->queue().texture(width, height, *mf, true, 1, 1, false);
    const Va res = impl_->create_object(Resource, q->device);
    auto& o = impl_->get(res);
    o.heap_props = {1u, 0u, 0u, 1u, 1u}; // DEFAULT
    o.res_desc.dimension = 3u;           // TEXTURE2D
    o.res_desc.alignment = 65536u;
    o.res_desc.width = width;
    o.res_desc.height = height;
    o.res_desc.depth_or_array_size = 1u;
    o.res_desc.mip_levels = 1u;
    o.res_desc.format = dxgi_format;
    o.res_desc.sample_desc = {1u, 0u};
    o.res_desc.layout = 0u;
    o.res_desc.flags = 1u; // ALLOW_RENDER_TARGET
    o.texture = std::move(img);
    o.swapchain_buffer = true;
    o.byte_size = bytes;
    impl_->allocated_bytes += bytes;
    return res;
}

bool Runtime::is_exclusive(Va resource_object) const {
    const auto* r = impl_->find(resource_object, Resource);
    return r && r->references == 1;
}

metal::Image Runtime::swapchain_buffer_image(Va resource_object) const {
    const auto* r = impl_->find(resource_object, Resource);
    return r ? r->texture : metal::Image{};
}

Va Runtime::query_interface(Va object, Va iid_va, Va out_va) {
    try {
        return impl_->query_interface(object, iid_va, out_va);
    } catch (const Failure& e) {
        return e.code;
    } catch (const MemoryFault&) {
        return hr_pointer;
    }
}

void Runtime::add_ref(Va object) {
    ++impl_->get(object).references;
}

std::uint32_t Runtime::release_object(Va object) {
    return impl_->release(object);
}

} // namespace transmute::win64::d3d12
