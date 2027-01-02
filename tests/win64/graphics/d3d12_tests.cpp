#include "win64/abi/call.hpp"
#include "win64/graphics/d3d12.hpp"
#include "win64/graphics/dxbc.hpp"
#include "win64/graphics/graphics.hpp"
#include "win64/graphics/metal.hpp"
#include "win64/graphics/raster.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace transmute::win64;

namespace {

using Dword = std::uint32_t;

constexpr Va arena_base = 0x10000;
constexpr Va arena_size = 0x40000;
constexpr Va scratch_out = 0x10000;
constexpr Va scratch_desc = 0x11000;
constexpr Va scratch_arr = 0x13000;
constexpr Va scratch_vs = 0x16000;
constexpr Va scratch_ps = 0x18000;
constexpr Va scratch_str = 0x1a000;
constexpr Va scratch_sret = 0x1b000;

constexpr Dword hr_ok = 0x00000000u;
constexpr Dword hr_false = 0x00000001u;
constexpr Dword hr_no_interface = 0x80004002u;
constexpr Dword hr_invalid_arg = 0x80070057u;
constexpr Dword hr_invalid_call = 0x887a0001u;
constexpr Dword hr_unsupported = 0x887a0004u;

struct Guid {
    Dword first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> last;
};
static_assert(sizeof(Guid) == 16);

constexpr Guid iid_unknown{0x00000000u, 0x0000u, 0x0000u, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr Guid iid_blob{0x8ba5fb08u, 0x5195u, 0x40e2u, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};
constexpr Guid iid_d3d12_device{0x189819f1u, 0x1db6u, 0x4b57u, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
constexpr Guid iid_d3d12_queue{0x0ec870a6u, 0x5d7eu, 0x4c22u, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
constexpr Guid iid_d3d12_alloc{0x6102dee4u, 0xaf59u, 0x4b09u, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24}};
constexpr Guid iid_d3d12_cmdlist{0x5b160d0fu, 0xac1bu, 0x4185u, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55}};
constexpr Guid iid_d3d12_heap{0x8efb471du, 0x616cu, 0x4f49u, {0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51}};
constexpr Guid iid_d3d12_rootsig{0xc54a6b66u, 0x72dfu, 0x4ee8u, {0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14}};
constexpr Guid iid_d3d12_pso{0x765a30f3u, 0xf624u, 0x4c6fu, {0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45}};
constexpr Guid iid_d3d12_resource{0x696442beu, 0xa72eu, 0x4059u, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad}};
constexpr Guid iid_d3d12_fence{0x0a753dcfu, 0xc4d8u, 0x4b91u, {0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76}};
constexpr Guid iid_dxgi_factory5{0x7632e1f5u, 0xee65u, 0x4dcau, {0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d}};
constexpr Guid iid_dxgi_swapchain3{0x94d99bdbu, 0xf1f8u, 0x4ab0u, {0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1}};

// Wire structs matching Win64 x64 d3d12.h / dxgi1_5.h.
struct QueueDesc { Dword type{}, priority{}, flags{}, node_mask{}; };
struct HeapDesc { Dword type{}, num{}, flags{}, node_mask{}; };
struct HeapProps { Dword type{}, cpu_page{}, pool{}, create_mask{}, vis_mask{}; };
struct ResDesc {
    Dword dimension{}, pad0{};
    std::uint64_t alignment{}, width{};
    Dword height{};
    std::uint16_t depth_or_array{}, mip_levels{};
    Dword format{}, sample_count{}, sample_quality{}, layout{}, flags{}, pad1{};
};
struct SubFootprint { Dword format, width, height, depth, row_pitch; };
struct PlacedFootprint { std::uint64_t offset; SubFootprint fp; Dword pad; };
struct CopyLoc {
    Va res;
    Dword type, pad;
    union { PlacedFootprint placed; Dword subresource; };
};
struct Box { Dword left{}, top{}, front{}, right{}, bottom{}, back{}; };
struct Range { Va begin{}, end{}; };
struct Vbv { Va loc{}; Dword size{}, stride{}; };
struct Ibv { Va loc{}; Dword size{}, format{}; };
struct Range10 { Dword type{}, num{}, base_reg{}, space{}, offset{}; };
struct Range11 { Dword type{}, num{}, base_reg{}, space{}, flags{}, offset{}; };
struct RootParam { Dword type{}, pad0{}; std::array<std::uint64_t, 2> payload{}; Dword vis{}, pad1{}; };
struct StaticSamplerDesc {
    Dword filter{}, u{}, v{}, w{};
    float bias{};
    Dword max_aniso{}, cmp{}, border{};
    float min_lod{}, max_lod{};
    Dword reg{}, space{}, vis{};
};
struct RootSigDesc {
    Dword num_params{}, pad0{};
    Va params{};
    Dword num_samplers{}, pad1{};
    Va samplers{};
    Dword flags{}, pad2{};
};
struct VersionedRootSigDesc { Dword version{}, pad0{}; RootSigDesc desc{}; };
struct RtBlend {
    Dword enable{}, logic_enable{}, src{}, dst{}, op{}, src_a{}, dst_a{}, op_a{}, logic_op{};
    std::uint8_t mask{};
    std::array<std::uint8_t, 3> pad{};
};
struct BlendState { Dword a2c{}, indep{}; std::array<RtBlend, 8> rt{}; };
struct RasterState {
    Dword fill{}, cull{}, ccw{};
    std::int32_t bias{};
    float bias_clamp{}, slope{};
    Dword depth_clip{}, msaa{}, aa_line{}, forced_samples{}, conservative{};
};
struct InputEl { Va name{}; Dword index{}, format{}, slot{}, offset{}, cls{}, step{}; };
struct PsoDesc {
    Va root_sig{};
    Va vs_data{}, vs_len{}, ps_data{}, ps_len{};
    Va ds_data{}, ds_len{}, hs_data{}, hs_len{}, gs_data{}, gs_len{};
    Va so_decl{}; Dword so_num{}, so_pad{}; Va so_strides{}; Dword so_nstrides{}, so_stream{};
    BlendState blend{};
    Dword sample_mask{};
    RasterState raster{};
    raster::Depth depth{};
    Dword pad0{};
    Va il_elems{}; Dword il_count{}, il_pad{};
    Dword ib_cut{}, topo_type{}, num_rts{};
    std::array<Dword, 8> rtv_formats{};
    Dword dsv_format{}, sample_count{}, sample_quality{}, node_mask{}, pad1{};
    Va cached_blob{}, cached_size{};
    Dword flags{}, pad2{};
};
struct SrvDesc { Dword format{}, dim{}, mapping{}; std::array<Dword, 7> payload{}; };
struct Barrier { Dword type{}, flags{}; Va res{}; Dword sub{}, before{}, after{}, pad{}; };
struct ChainDesc1 {
    Dword width{}, height{}, format{}, stereo{}, samples{}, quality{}, usage{}, buffers{};
    Dword scaling{}, effect{}, alpha{}, flags{};
};

static_assert(sizeof(ResDesc) == 56 && sizeof(CopyLoc) == 48 && sizeof(PsoDesc) == 656);
static_assert(sizeof(RootSigDesc) == 40 && sizeof(VersionedRootSigDesc) == 48);

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

// DXBC builder helpers (unsigned SM5 test containers).
struct SigEntry {
    std::string name;
    Dword index{}, system{}, type{3}, reg{}, mask{0xf}, rw_mask{};
};

void append_u32(std::vector<std::byte>& dst, Dword v) {
    const auto base = dst.size();
    dst.resize(base + 4);
    std::memcpy(dst.data() + base, &v, 4);
}

void write_u32(std::vector<std::byte>& dst, std::size_t off, Dword v) {
    std::memcpy(dst.data() + off, &v, 4);
}

std::vector<std::byte> build_sig(const std::vector<SigEntry>& entries) {
    std::vector<std::byte> out;
    append_u32(out, Dword(entries.size()));
    append_u32(out, 8u);
    const std::size_t table_start = out.size();
    out.resize(table_start + entries.size() * 24, std::byte{});
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const auto name_off = Dword(out.size());
        for (char c : e.name) out.push_back(static_cast<std::byte>(c));
        out.push_back(std::byte{0});
        const std::size_t at = table_start + i * 24;
        write_u32(out, at + 0, name_off);
        write_u32(out, at + 4, e.index);
        write_u32(out, at + 8, e.system);
        write_u32(out, at + 12, e.type);
        write_u32(out, at + 16, e.reg);
        write_u32(out, at + 20, (e.mask & 0xfu) | ((e.rw_mask & 0xfu) << 8));
    }
    while (out.size() & 3u) out.push_back(std::byte{0});
    return out;
}

std::vector<std::byte> build_dxbc(const std::vector<SigEntry>& inputs,
                                  const std::vector<SigEntry>& outputs,
                                  Dword shader_tag, Dword version,
                                  const std::vector<Dword>& body) {
    const auto isgn = build_sig(inputs);
    const auto osgn = build_sig(outputs);
    std::vector<std::byte> shdr;
    append_u32(shdr, version);
    append_u32(shdr, Dword(2 + body.size()));
    for (Dword w : body) append_u32(shdr, w);

    struct Chunk { Dword tag; std::vector<std::byte> data; };
    const std::vector<Chunk> chunks{{0x4e475349u, isgn}, {0x4e47534fu, osgn}, {shader_tag, shdr}};

    std::vector<std::byte> out;
    append_u32(out, 0x43425844u); // DXBC
    for (int i = 0; i < 4; ++i) append_u32(out, 0u);
    append_u32(out, 1u);
    append_u32(out, 0u); // size patched below
    append_u32(out, Dword(chunks.size()));
    const std::size_t off_table = out.size();
    for (std::size_t i = 0; i < chunks.size(); ++i) append_u32(out, 0u);
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        write_u32(out, off_table + i * 4, Dword(out.size()));
        append_u32(out, chunks[i].tag);
        append_u32(out, Dword(chunks[i].data.size()));
        out.insert(out.end(), chunks[i].data.begin(), chunks[i].data.end());
    }
    write_u32(out, 24, Dword(out.size()));
    return out;
}

// Dear ImGui-equivalent SM5 vertex shader:
//   cb0[4] ProjectionMatrix; inputs: v0=POSITION.xy, v1=COLOR0.xyzw, v2=TEXCOORD0.xy
//   outputs: o0=SV_Position.xyzw, o1=COLOR0.xyzw, o2=TEXCOORD0.xy
std::vector<std::byte> make_imgui_vs() {
    const std::vector<SigEntry> ins{
        {"POSITION", 0, 0, 3, 0, 0x3, 0x3},
        {"COLOR",    0, 0, 3, 1, 0xf, 0xf},
        {"TEXCOORD", 0, 0, 3, 2, 0x3, 0x3},
    };
    const std::vector<SigEntry> outs{
        {"SV_POSITION", 0, 1, 3, 0, 0xf, 0x0},
        {"COLOR",       0, 0, 3, 1, 0xf, 0x0},
        {"TEXCOORD",    0, 0, 3, 2, 0x3, 0x0},
    };
    const std::vector<Dword> body{
        0x04000059u, 0x00208e46u, 0u, 4u,                         // dcl_constantbuffer cb0[4], immediateIndexed
        0x0300005fu, 0x00101032u, 0u,                             // dcl_input v0.xy
        0x0300005fu, 0x001010f2u, 1u,                             // dcl_input v1.xyzw
        0x0300005fu, 0x00101032u, 2u,                             // dcl_input v2.xy
        0x04000067u, 0x001020f2u, 0u, 1u,                         // dcl_output_siv o0.xyzw, position
        0x03000065u, 0x001020f2u, 1u,                             // dcl_output o1.xyzw
        0x03000065u, 0x00102032u, 2u,                             // dcl_output o2.xy
        0x02000068u, 1u,                                          // dcl_temps 1
        // mul r0.xyzw, v0.xxxx, cb0[0].xyzw
        0x08000038u, 0x001000f2u, 0u, 0x00101006u, 0u, 0x00208e46u, 0u, 0u,
        // mad r0.xyzw, v0.yyyy, cb0[1].xyzw, r0.xyzw
        0x0a000032u, 0x001000f2u, 0u, 0x00101556u, 0u, 0x00208e46u, 0u, 1u, 0x00100e46u, 0u,
        // add o0.xyzw, r0.xyzw, cb0[3].xyzw
        0x08000000u, 0x001020f2u, 0u, 0x00100e46u, 0u, 0x00208e46u, 0u, 3u,
        // mov o1.xyzw, v1.xyzw
        0x05000036u, 0x001020f2u, 1u, 0x00101e46u, 1u,
        // mov o2.xy, v2.xy
        0x05000036u, 0x00102032u, 2u, 0x00101e46u, 2u,
        0x0100003eu,                                              // ret
    };
    return build_dxbc(ins, outs, 0x58454853u, 0x00010050u, body);
}

// Dear ImGui-equivalent SM5 pixel shader:
//   samples t0 with s0 at v2.xy and multiplies by v1.xyzw -> SV_Target.
std::vector<std::byte> make_imgui_ps() {
    const std::vector<SigEntry> ins{
        {"SV_POSITION", 0, 1, 3, 0, 0xf, 0x0},
        {"COLOR",       0, 0, 3, 1, 0xf, 0xf},
        {"TEXCOORD",    0, 0, 3, 2, 0x3, 0x3},
    };
    const std::vector<SigEntry> outs{
        {"SV_TARGET", 0, 64, 3, 0, 0xf, 0x0},
    };
    const std::vector<Dword> body{
        0x0300005au, 0x00106000u, 0u,                             // dcl_sampler s0, mode_default
        0x04001858u, 0x00107000u, 0u, 0x5555u,                    // dcl_resource_texture2d (float,float,float,float) t0
        0x04002064u, 0x001010f2u, 0u, 1u,                         // dcl_input_ps_siv linear noperspective v0.xyzw, position
        0x03001062u, 0x001010f2u, 1u,                             // dcl_input_ps linear v1.xyzw
        0x03001062u, 0x00101032u, 2u,                             // dcl_input_ps linear v2.xy
        0x03000065u, 0x001020f2u, 0u,                             // dcl_output o0.xyzw
        0x02000068u, 1u,                                          // dcl_temps 1
        // sample r0.xyzw, v2.xyxx, t0.xyzw, s0
        0x09000045u, 0x001000f2u, 0u, 0x00101046u, 2u, 0x00107e46u, 0u, 0x00106000u, 0u,
        // mul o0.xyzw, r0.xyzw, v1.xyzw
        0x07000038u, 0x001020f2u, 0u, 0x00100e46u, 0u, 0x00101e46u, 1u,
        0x0100003eu,                                              // ret
    };
    return build_dxbc(ins, outs, 0x58454853u, 0x00000050u, body);
}

struct Harness {
    Memory memory;
    VirtualMemory vm{memory};
    Graphics gfx{memory, vm};
    std::map<Va, std::string> symbols;
    Va valid_window{0x12340};
    unsigned window_w{32}, window_h{32};
    std::vector<std::byte> last_presented;
    unsigned last_present_w{}, last_present_h{};
    Va next_event_handle{0x500};
    std::map<Va, unsigned> event_signals;

    Harness() {
        memory.map(arena_base, arena_size, Read | Write);
        gfx.bind([&](std::string_view, std::string_view name) {
            const auto token = service_base + 16 * symbols.size();
            symbols.emplace(token, std::string(name));
            return token;
        });
        gfx.bind_present([&](Va hwnd, unsigned& w, unsigned& h, bool, std::span<const std::byte> data) {
            if (hwnd != valid_window) return false;
            if (data.empty()) {
                w = window_w;
                h = window_h;
            } else {
                last_present_w = w;
                last_present_h = h;
                last_presented.assign(data.begin(), data.end());
            }
            return true;
        });
        gfx.bind_events(
            [&]() -> Va {
                const Va handle = next_event_handle;
                next_event_handle += 4;
                event_signals[handle] = 1; // waitable event starts signaled
                return handle;
            },
            [&](Va handle) -> std::function<void()> {
                if (!event_signals.contains(handle)) return {};
                return [this, handle] { ++event_signals[handle]; };
            });
    }

    Va make_event() {
        const Va handle = next_event_handle;
        next_event_handle += 4;
        event_signals[handle] = 0;
        return handle;
    }

    Va service(std::string_view name, std::initializer_list<Va> args) {
        Call c(memory, {args.begin(), args.size()});
        auto r = gfx.dispatch(name, c);
        check(bool(r), "unhandled export");
        return *r;
    }

    std::string_view slot_name(Va p, unsigned slot) {
        const auto token = memory.read<Va>(memory.read<Va>(p) + 8 * slot);
        return symbols.at(token);
    }

    Va method(Va p, unsigned slot, std::initializer_list<Va> args = {}) {
        std::vector<Va> values{p};
        values.insert(values.end(), args);
        Call c(memory, values);
        auto r = gfx.dispatch(slot_name(p, slot), c);
        check(bool(r), "unhandled COM method");
        return *r;
    }

    Dword release(Va p) { return Dword(method(p, 2)); }
};

void test_root_signature_codec() {
    d3d12::ParsedRootSignature sig;
    sig.version = 2;
    sig.flags = 0x1u | 0x4u | 0x8u | 0x10u;

    d3d12::RootParameter p0;
    p0.parameter_type = 1; // 32BIT_CONSTANTS
    p0.visibility = 1;     // VERTEX
    p0.shader_register = 0;
    p0.register_space = 0;
    p0.num_32bit_values = 16;
    sig.parameters.push_back(p0);

    d3d12::RootParameter p1;
    p1.parameter_type = 0; // DESCRIPTOR_TABLE
    p1.visibility = 5;     // PIXEL
    p1.ranges.push_back({0u, 1u, 0u, 0u, 0x2u, 0u});
    sig.parameters.push_back(p1);

    d3d12::StaticSampler ss{};
    ss.filter = 0x15u;
    ss.address_u = ss.address_v = ss.address_w = 3u;
    ss.comparison_func = 8u;
    ss.max_lod = 3.402823466e+38f;
    ss.shader_register = 0u;
    ss.visibility = 5u;
    sig.static_samplers.push_back(ss);

    const auto encoded = d3d12::encode_root_signature(sig);
    const auto decoded = d3d12::decode_root_signature(encoded);
    check(decoded.has_value() && *decoded == sig, "root signature round-trip mismatch");

    // Truncated blobs must fail cleanly.
    for (std::size_t n = 0; n < encoded.size(); ++n) {
        check(!d3d12::decode_root_signature(std::span(encoded).first(n)), "truncated root sig accepted");
    }

    // Standard DXBC + RTS0 container decoding.
    std::vector<std::byte> rts0;
    append_u32(rts0, 1u); // version 1.0
    append_u32(rts0, 1u); // 1 param
    append_u32(rts0, 24u); // params offset
    append_u32(rts0, 0u); // 0 static samplers
    append_u32(rts0, 0u);
    append_u32(rts0, 1u); // flags = ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
    // Param 0 entry: type=1 (32BIT_CONSTANTS), visibility=1 (VS), payload offset=36
    append_u32(rts0, 1u);
    append_u32(rts0, 1u);
    append_u32(rts0, 36u);
    // Constants payload: reg=0, space=0, num=16
    append_u32(rts0, 0u);
    append_u32(rts0, 0u);
    append_u32(rts0, 16u);

    std::vector<std::byte> dxbc_rts;
    append_u32(dxbc_rts, 0x43425844u); // DXBC
    for (int i = 0; i < 4; ++i) append_u32(dxbc_rts, 0u);
    append_u32(dxbc_rts, 1u);
    append_u32(dxbc_rts, Dword(36 + 8 + rts0.size()));
    append_u32(dxbc_rts, 1u);  // 1 chunk
    append_u32(dxbc_rts, 36u); // chunk offset
    append_u32(dxbc_rts, 0x30535452u); // RTS0
    append_u32(dxbc_rts, Dword(rts0.size()));
    dxbc_rts.insert(dxbc_rts.end(), rts0.begin(), rts0.end());

    const auto parsed_rts = d3d12::decode_root_signature(dxbc_rts);
    check(parsed_rts && parsed_rts->version == 1 && parsed_rts->flags == 1 &&
          parsed_rts->parameters.size() == 1 && parsed_rts->parameters[0].num_32bit_values == 16,
          "DXBC RTS0 root signature decode failed");
}

void test_exports_and_debug_interfaces(Harness& h) {
    check(Graphics::supports("D3D12CreateDevice") && Graphics::owner("D3D12CreateDevice") == "d3d12.dll",
          "D3D12CreateDevice export metadata");
    check(Graphics::supports("D3D12SerializeRootSignature") &&
          Graphics::owner("D3D12SerializeRootSignature") == "d3d12.dll",
          "D3D12SerializeRootSignature export metadata");
    check(Graphics::supports("D3D12SerializeVersionedRootSignature") &&
          Graphics::owner("D3D12SerializeVersionedRootSignature") == "d3d12.dll",
          "D3D12SerializeVersionedRootSignature export metadata");
    check(Graphics::supports("D3D12GetDebugInterface") &&
          Graphics::owner("D3D12GetDebugInterface") == "d3d12.dll",
          "D3D12GetDebugInterface export metadata");
    check(Graphics::supports("DXGIGetDebugInterface1") &&
          Graphics::owner("DXGIGetDebugInterface1") == "dxgi.dll",
          "DXGIGetDebugInterface1 export metadata");

    h.memory.write(scratch_desc, iid_d3d12_device);
    h.memory.write(scratch_out, Va{0xdeadbeef});
    check(h.service("D3D12GetDebugInterface", {scratch_desc, scratch_out}) == hr_no_interface &&
          h.memory.read<Va>(scratch_out) == 0,
          "D3D12GetDebugInterface must return E_NOINTERFACE and null out");

    h.memory.write(scratch_out, Va{0xdeadbeef});
    check(h.service("DXGIGetDebugInterface1", {0, scratch_desc, scratch_out}) == hr_no_interface &&
          h.memory.read<Va>(scratch_out) == 0,
          "DXGIGetDebugInterface1 must return E_NOINTERFACE and null out");

    // Null ppDevice probe returns S_FALSE without creating an object.
    check(h.service("D3D12CreateDevice", {0, 0xb000u, scratch_desc, 0}) == hr_false &&
          h.gfx.statistics().live_objects == 0,
          "D3D12CreateDevice null probe failed");
    check(h.service("D3D12CreateDevice", {0, 0x9100u, scratch_desc, scratch_out}) == hr_unsupported,
          "D3D12CreateDevice accepted invalid feature level");

    // Versioned root signature serialization (v1.1) + error blob on invalid version.
    VersionedRootSigDesc vrsd{};
    vrsd.version = 2u; // D3D_ROOT_SIGNATURE_VERSION_1_1
    vrsd.desc.flags = 1u;
    h.memory.write(scratch_desc, vrsd);
    check(h.service("D3D12SerializeVersionedRootSignature", {scratch_desc, scratch_out, scratch_out + 8}) == hr_ok,
          "D3D12SerializeVersionedRootSignature v1.1 failed");
    const Va vblob = h.memory.read<Va>(scratch_out);
    check(vblob != 0 && h.memory.read<Va>(scratch_out + 8) == 0, "v1.1 root sig outputs");
    h.memory.write(scratch_desc + 0x80, iid_unknown);
    check(h.method(vblob, 0, {scratch_desc + 0x80, scratch_out + 16}) == hr_ok &&
          h.memory.read<Va>(scratch_out + 16) == vblob,
          "ID3DBlob::QueryInterface(IUnknown)");
    check(h.release(vblob) == 1 && h.release(vblob) == 0, "v1.1 blob release");

    vrsd.version = 99u;
    h.memory.write(scratch_desc, vrsd);
    check(h.service("D3D12SerializeVersionedRootSignature", {scratch_desc, scratch_out, scratch_out + 8}) == hr_invalid_arg,
          "invalid versioned root sig accepted");
    const Va err_blob = h.memory.read<Va>(scratch_out + 8);
    check(h.memory.read<Va>(scratch_out) == 0 && err_blob != 0 && h.method(err_blob, 4) > 1,
          "expected non-empty error blob");
    check(h.release(err_blob) == 0, "error blob release");
    check(h.gfx.statistics().live_objects == 0, "export test leaked objects");
}

void test_descriptor_heaps_and_sret_abi(Harness& h) {
    auto& m = h.memory;
    m.write(scratch_desc, iid_d3d12_device);
    check(h.service("D3D12CreateDevice", {0, 0xb000u, scratch_desc, scratch_out}) == hr_ok, "create device");
    const Va dev = m.read<Va>(scratch_out);

    const Dword inc_rtv = Dword(h.method(dev, 15, {2u}));
    const Dword inc_srv = Dword(h.method(dev, 15, {0u}));
    check(inc_rtv > 0 && inc_srv > 0, "descriptor increment sizes");

    m.write(scratch_desc, HeapDesc{0u, 64u, 1u, 1u}); // CBV_SRV_UAV, SHADER_VISIBLE
    m.write(scratch_desc + 0x40, iid_d3d12_heap);
    check(h.method(dev, 14, {scratch_desc, scratch_desc + 0x40, scratch_out}) == hr_ok, "create SRV heap");
    const Va srv_heap = m.read<Va>(scratch_out);

    // Verify Win64 x64 hidden sret convention: RDX=sret AND RAX==sret!
    m.write(scratch_sret, HeapDesc{});
    check(h.method(srv_heap, 8, {scratch_sret}) == scratch_sret, "Heap::GetDesc did not return sret in RAX");
    const auto got_desc = m.read<HeapDesc>(scratch_sret);
    check(got_desc.type == 0u && got_desc.num == 64u && got_desc.flags == 1u, "Heap::GetDesc content mismatch");

    m.write(scratch_sret, Va{0});
    check(h.method(srv_heap, 9, {scratch_sret}) == scratch_sret, "GetCPUDescriptorHandleForHeapStart sret RAX");
    const Va cpu_start = m.read<Va>(scratch_sret);

    m.write(scratch_sret + 8, Va{0});
    check(h.method(srv_heap, 10, {scratch_sret + 8}) == scratch_sret + 8, "GetGPUDescriptorHandleForHeapStart sret RAX");
    const Va gpu_start = m.read<Va>(scratch_sret + 8);
    check(cpu_start != 0 && gpu_start != 0 && cpu_start != gpu_start, "heap handle starts invalid");

    // Verify ImGui ExampleDescriptorHeapAllocator index arithmetic holds identically.
    const Va cpu_slot7 = cpu_start + 7 * inc_srv;
    const Va gpu_slot7 = gpu_start + 7 * inc_srv;
    check((cpu_slot7 - cpu_start) / inc_srv == 7 && (gpu_slot7 - gpu_start) / inc_srv == 7,
          "descriptor handle arithmetic");

    check(!h.release(srv_heap) && !h.release(dev), "descriptor heap cleanup");
    check(h.gfx.statistics().live_objects == 0, "descriptor heap leaked objects");
}

void test_resources_copy_and_readback(Harness& h) {
    auto& m = h.memory;
    m.write(scratch_desc, iid_d3d12_device);
    check(h.service("D3D12CreateDevice", {0, 0xb000u, scratch_desc, scratch_out}) == hr_ok, "create device");
    const Va dev = m.read<Va>(scratch_out);

    m.write(scratch_desc, QueueDesc{0u, 0u, 0u, 1u});
    m.write(scratch_desc + 0x40, iid_d3d12_queue);
    check(h.method(dev, 8, {scratch_desc, scratch_desc + 0x40, scratch_out}) == hr_ok, "create queue");
    const Va queue = m.read<Va>(scratch_out);

    m.write(scratch_desc + 0x40, iid_d3d12_alloc);
    check(h.method(dev, 9, {0u, scratch_desc + 0x40, scratch_out}) == hr_ok, "create allocator");
    const Va alloc = m.read<Va>(scratch_out);

    m.write(scratch_desc + 0x40, iid_d3d12_cmdlist);
    check(h.method(dev, 12, {0u, 0u, alloc, 0u, scratch_desc + 0x40, scratch_out}) == hr_ok, "create cmdlist");
    const Va cmd = m.read<Va>(scratch_out);
    check(h.method(cmd, 9) == hr_ok, "initial Close");

    // Create 16x8 DEFAULT RGBA8 texture.
    HeapProps hp_default{1u, 0u, 0u, 1u, 1u};
    ResDesc tex_desc{};
    tex_desc.dimension = 3u;
    tex_desc.width = 16;
    tex_desc.height = 8;
    tex_desc.depth_or_array = 1;
    tex_desc.mip_levels = 1;
    tex_desc.format = 28u;
    tex_desc.sample_count = 1;
    m.write(scratch_desc, hp_default);
    m.write(scratch_desc + 0x40, tex_desc);
    m.write(scratch_desc + 0x100, iid_d3d12_resource);
    check(h.method(dev, 27, {scratch_desc, 0u, scratch_desc + 0x40, 0x400u, 0u, scratch_desc + 0x100, scratch_out}) == hr_ok,
          "create texture");
    const Va tex = m.read<Va>(scratch_out);

    // Resource::GetDesc sret ABI check.
    m.write(scratch_sret, ResDesc{});
    check(h.method(tex, 10, {scratch_sret}) == scratch_sret, "Resource::GetDesc sret RAX");
    const auto got_res = m.read<ResDesc>(scratch_sret);
    check(got_res.dimension == 3u && got_res.width == 16 && got_res.height == 8 && got_res.format == 28u,
          "Resource::GetDesc mismatch");

    // GetCopyableFootprints check.
    const Va fp_va = scratch_arr;
    const Va rows_va = scratch_arr + 0x40;
    const Va row_sz_va = scratch_arr + 0x48;
    const Va total_va = scratch_arr + 0x50;
    h.method(dev, 38, {scratch_sret, 0u, 1u, 0u, fp_va, rows_va, row_sz_va, total_va});
    const auto fp = m.read<PlacedFootprint>(fp_va);
    const Dword num_rows = m.read<Dword>(rows_va);
    const std::uint64_t row_sz = m.read<std::uint64_t>(row_sz_va);
    const std::uint64_t total_bytes = m.read<std::uint64_t>(total_va);
    check(num_rows == 8 && row_sz == 64 && fp.fp.row_pitch == 256 && total_bytes == 7 * 256 + 64,
          "GetCopyableFootprints layout mismatch");

    // Create UPLOAD and READBACK buffers of total_bytes.
    auto make_buf = [&](Dword heap_type, std::uint64_t sz) {
        HeapProps hp{heap_type, 0u, 0u, 1u, 1u};
        ResDesc bd{};
        bd.dimension = 1u;
        bd.width = sz;
        bd.height = 1;
        bd.depth_or_array = 1;
        bd.mip_levels = 1;
        bd.sample_count = 1;
        bd.layout = 1u;
        m.write(scratch_desc, hp);
        m.write(scratch_desc + 0x40, bd);
        check(h.method(dev, 27, {scratch_desc, 0u, scratch_desc + 0x40, 0u, 0u, scratch_desc + 0x100, scratch_out}) == hr_ok,
              "create buffer");
        return m.read<Va>(scratch_out);
    };
    const Va upload = make_buf(2u, total_bytes);
    const Va readback = make_buf(3u, total_bytes);

    const Va gpu_u = h.method(upload, 11);
    const Va gpu_r = h.method(readback, 11);
    check(gpu_u != 0 && gpu_r != 0 && gpu_u != gpu_r, "GetGPUVirtualAddress must be non-zero and unique");

    // Persistently map UPLOAD buffer (like imgui_impl_dx12.cpp) and write pattern.
    m.write(scratch_desc, Range{0, total_bytes});
    check(h.method(upload, 8, {0u, scratch_desc, scratch_out}) == hr_ok, "Map upload");
    const Va up_ptr = m.read<Va>(scratch_out);
    for (Dword y = 0; y < 8; ++y) {
        for (Dword x = 0; x < 16; ++x) {
            const Dword px = (0xffu << 24) | ((y * 31u) << 16) | ((x * 15u) << 8) | (x + y * 16u);
            m.write(up_ptr + y * fp.fp.row_pitch + x * 4, px);
        }
    }

    // Record CopyTextureRegion(upload -> tex) then CopyTextureRegion(tex -> readback), keeping upload MAPPED.
    check(h.method(alloc, 8) == hr_ok && h.method(cmd, 10, {alloc, 0u}) == hr_ok, "Reset for copy");
    CopyLoc dst_tex{}; dst_tex.res = tex; dst_tex.type = 0u; dst_tex.subresource = 0u;
    CopyLoc src_up{}; src_up.res = upload; src_up.type = 1u; src_up.placed = fp;
    m.write(scratch_desc, dst_tex);
    m.write(scratch_desc + 0x40, src_up);
    h.method(cmd, 16, {scratch_desc, 0u, 0u, 0u, scratch_desc + 0x40, 0u});

    CopyLoc dst_rb{}; dst_rb.res = readback; dst_rb.type = 1u; dst_rb.placed = fp;
    CopyLoc src_tex{}; src_tex.res = tex; src_tex.type = 0u; src_tex.subresource = 0u;
    m.write(scratch_desc + 0x80, dst_rb);
    m.write(scratch_desc + 0xc0, src_tex);
    h.method(cmd, 16, {scratch_desc + 0x80, 0u, 0u, 0u, scratch_desc + 0xc0, 0u});
    check(h.method(cmd, 9) == hr_ok, "Close copy list");

    m.write(scratch_arr, cmd);
    h.method(queue, 10, {1u, scratch_arr}); // ExecuteCommandLists

    // Map readback and verify every pixel.
    m.write(scratch_desc, Range{0, total_bytes});
    check(h.method(readback, 8, {0u, scratch_desc, scratch_out}) == hr_ok, "Map readback");
    const Va rb_ptr = m.read<Va>(scratch_out);
    for (Dword y = 0; y < 8; ++y) {
        for (Dword x = 0; x < 16; ++x) {
            const Dword expected = (0xffu << 24) | ((y * 31u) << 16) | ((x * 15u) << 8) | (x + y * 16u);
            const Dword actual = m.read<Dword>(rb_ptr + y * fp.fp.row_pitch + x * 4);
            check(actual == expected, "CopyTextureRegion upload->readback pixel mismatch");
        }
    }
    m.write(scratch_desc, Range{0, 0});
    h.method(readback, 9, {0u, scratch_desc}); // Unmap readback
    h.method(upload, 9, {0u, 0u});             // Unmap upload

    check(!h.release(readback) && !h.release(upload) && !h.release(tex) &&
          !h.release(cmd) && !h.release(alloc) && !h.release(queue) && !h.release(dev),
          "copy/readback cleanup");
    check(h.gfx.statistics().live_objects == 0, "copy/readback leaked objects");
}

void test_fence_and_events(Harness& h) {
    auto& m = h.memory;
    m.write(scratch_desc, iid_d3d12_device);
    check(h.service("D3D12CreateDevice", {0, 0xb000u, scratch_desc, scratch_out}) == hr_ok, "create device");
    const Va dev = m.read<Va>(scratch_out);

    m.write(scratch_desc, QueueDesc{0u, 0u, 0u, 1u});
    m.write(scratch_desc + 0x40, iid_d3d12_queue);
    check(h.method(dev, 8, {scratch_desc, scratch_desc + 0x40, scratch_out}) == hr_ok, "create queue");
    const Va queue = m.read<Va>(scratch_out);

    m.write(scratch_desc + 0x40, iid_d3d12_fence);
    check(h.method(dev, 36, {0u, 0u, scratch_desc + 0x40, scratch_out}) == hr_ok, "create fence");
    const Va fence = m.read<Va>(scratch_out);

    check(h.method(fence, 8) == 0, "initial fence value");
    const Va ev1 = h.make_event();
    const Va ev2 = h.make_event();

    check(h.method(fence, 9, {2u, ev1}) == hr_ok, "SetEventOnCompletion(2) deferred");
    check(h.event_signals[ev1] == 0, "ev1 signaled prematurely");

    check(h.method(queue, 14, {fence, 1u}) == hr_ok, "Queue::Signal(1)");
    check(h.method(fence, 8) == 1 && h.event_signals[ev1] == 0, "ev1 signaled at value 1");

    check(h.method(queue, 14, {fence, 2u}) == hr_ok, "Queue::Signal(2)");
    check(h.method(fence, 8) == 2 && h.event_signals[ev1] == 1, "ev1 not signaled at value 2");

    // Setting an event for an already-completed value signals immediately.
    check(h.method(fence, 9, {1u, ev2}) == hr_ok && h.event_signals[ev2] == 1,
          "SetEventOnCompletion on completed fence did not signal immediately");

    // Fence::Signal from CPU.
    check(h.method(fence, 10, {5u}) == hr_ok && h.method(fence, 8) == 5, "Fence::Signal(5)");

    check(!h.release(fence) && !h.release(queue) && !h.release(dev), "fence cleanup");
    check(h.gfx.statistics().live_objects == 0, "fence test leaked objects");
}

void test_dxgi15_swapchain3_and_imgui_pipeline(Harness& h) {
    auto& m = h.memory;
    h.window_w = 32;
    h.window_h = 32;

    // 1. CreateDXGIFactory1(IID_IDXGIFactory5) + CheckFeatureSupport(ALLOW_TEARING).
    m.write(scratch_desc, iid_dxgi_factory5);
    check(h.service("CreateDXGIFactory1", {scratch_desc, scratch_out}) == hr_ok, "CreateDXGIFactory1(Factory5)");
    const Va factory = m.read<Va>(scratch_out);

    m.write(scratch_desc, 1u);
    check(h.method(factory, 28, {0u, scratch_desc, 4u}) == hr_ok && m.read<Dword>(scratch_desc) == 0u,
          "IDXGIFactory5::CheckFeatureSupport(ALLOW_TEARING)");

    // 2. D3D12 device, queue, allocators, command list, RTV + SRV heaps, fence.
    m.write(scratch_desc, iid_d3d12_device);
    check(h.service("D3D12CreateDevice", {0, 0xb000u, scratch_desc, scratch_out}) == hr_ok, "D3D12CreateDevice");
    const Va dev = m.read<Va>(scratch_out);

    m.write(scratch_desc, QueueDesc{0u, 0u, 0u, 1u});
    m.write(scratch_desc + 0x40, iid_d3d12_queue);
    check(h.method(dev, 8, {scratch_desc, scratch_desc + 0x40, scratch_out}) == hr_ok, "CreateCommandQueue");
    const Va queue = m.read<Va>(scratch_out);

    m.write(scratch_desc + 0x40, iid_d3d12_alloc);
    check(h.method(dev, 9, {0u, scratch_desc + 0x40, scratch_out}) == hr_ok, "CreateCommandAllocator");
    const Va alloc = m.read<Va>(scratch_out);

    m.write(scratch_desc + 0x40, iid_d3d12_cmdlist);
    check(h.method(dev, 12, {0u, 0u, alloc, 0u, scratch_desc + 0x40, scratch_out}) == hr_ok, "CreateCommandList");
    const Va cmd = m.read<Va>(scratch_out);
    check(h.method(cmd, 9) == hr_ok, "Close");

    m.write(scratch_desc, HeapDesc{2u, 2u, 0u, 1u}); // RTV heap (2 backbuffers)
    m.write(scratch_desc + 0x40, iid_d3d12_heap);
    check(h.method(dev, 14, {scratch_desc, scratch_desc + 0x40, scratch_out}) == hr_ok, "RTV heap");
    const Va rtv_heap = m.read<Va>(scratch_out);
    const Dword rtv_inc = Dword(h.method(dev, 15, {2u}));
    h.method(rtv_heap, 9, {scratch_sret});
    const Va rtv0 = m.read<Va>(scratch_sret);
    const Va rtv1 = rtv0 + rtv_inc;

    m.write(scratch_desc, HeapDesc{0u, 8u, 1u, 1u}); // SRV heap (shader-visible)
    check(h.method(dev, 14, {scratch_desc, scratch_desc + 0x40, scratch_out}) == hr_ok, "SRV heap");
    const Va srv_heap = m.read<Va>(scratch_out);
    h.method(srv_heap, 9, {scratch_sret});
    const Va srv_cpu0 = m.read<Va>(scratch_sret);
    h.method(srv_heap, 10, {scratch_sret + 8});
    const Va srv_gpu0 = m.read<Va>(scratch_sret + 8);

    // 3. CreateSwapChainForHwnd(cmdQueue, ...) -> QI(IDXGISwapChain3) + waitable object.
    ChainDesc1 sd{};
    sd.buffers = 2;
    sd.format = 28u;
    sd.flags = 0x40u; // DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
    sd.usage = 0x20u;
    sd.samples = 1;
    sd.effect = 4u;   // FLIP_DISCARD
    m.write(scratch_desc, sd);
    check(h.method(factory, 15, {queue, h.valid_window, scratch_desc, 0u, 0u, scratch_out}) == hr_ok,
          "CreateSwapChainForHwnd(ID3D12CommandQueue)");
    const Va sc1 = m.read<Va>(scratch_out);

    m.write(scratch_desc, iid_dxgi_swapchain3);
    check(h.method(sc1, 0, {scratch_desc, scratch_out}) == hr_ok, "QI(IDXGISwapChain3)");
    const Va sc3 = m.read<Va>(scratch_out);
    h.release(sc1);

    check(h.method(sc3, 31, {2u}) == hr_ok, "SetMaximumFrameLatency(2)");
    check(h.method(sc3, 32, {scratch_out}) == hr_ok && m.read<Dword>(scratch_out) == 2u, "GetMaximumFrameLatency");
    const Va waitable = h.method(sc3, 33);
    check(waitable != 0 && h.event_signals[waitable] == 1, "GetFrameLatencyWaitableObject");
    check(h.method(sc3, 36) == 0u, "initial GetCurrentBackBufferIndex == 0");

    // GetBuffer(0, 1) and CreateRenderTargetView.
    m.write(scratch_desc, iid_d3d12_resource);
    check(h.method(sc3, 9, {0u, scratch_desc, scratch_out}) == hr_ok, "GetBuffer(0)");
    const Va bb0 = m.read<Va>(scratch_out);
    check(h.method(sc3, 9, {1u, scratch_desc, scratch_out}) == hr_ok, "GetBuffer(1)");
    const Va bb1 = m.read<Va>(scratch_out);
    h.method(dev, 20, {bb0, 0u, rtv0});
    h.method(dev, 20, {bb1, 0u, rtv1});

    // 4. Serialize & create linear and nearest root signatures (exact ImGui layout).
    auto make_root_sig = [&](Dword filter) {
        Range10 range{0u, 1u, 0u, 0u, 0u}; // SRV t0
        m.write(scratch_arr, range);
        std::array<RootParam, 2> params{};
        params[0].type = 1u; // 32BIT_CONSTANTS b0 (16 dwords, VS)
        params[0].payload = {0u, 16u};
        params[0].vis = 1u;
        params[1].type = 0u; // DESCRIPTOR_TABLE (PS)
        params[1].payload = {1u, scratch_arr};
        params[1].vis = 5u;
        m.write(scratch_arr + 0x40, params);

        StaticSamplerDesc ss{};
        ss.filter = filter;
        ss.u = ss.v = ss.w = 3u; // CLAMP
        ss.cmp = 8u;             // ALWAYS
        ss.max_lod = 3.402823466e+38f;
        ss.vis = 5u;
        m.write(scratch_arr + 0xc0, ss);

        RootSigDesc rsd{};
        rsd.num_params = 2;
        rsd.params = scratch_arr + 0x40;
        rsd.num_samplers = 1;
        rsd.samplers = scratch_arr + 0xc0;
        rsd.flags = 1u | 4u | 8u | 16u;
        m.write(scratch_desc, rsd);
        check(h.service("D3D12SerializeRootSignature", {scratch_desc, 1u, scratch_out, 0u}) == hr_ok,
              "D3D12SerializeRootSignature");
        const Va blob = m.read<Va>(scratch_out);
        const Va ptr = h.method(blob, 3);
        const Va sz = h.method(blob, 4);
        check(ptr != 0 && sz > 0, "ID3DBlob pointer/size");

        // Verify ID3DBlob::QueryInterface(IID_ID3DBlob)
        m.write(scratch_desc + 0x80, iid_blob);
        check(h.method(blob, 0, {scratch_desc + 0x80, scratch_out + 8}) == hr_ok, "Blob QI");
        h.release(m.read<Va>(scratch_out + 8));

        m.write(scratch_desc + 0x80, iid_d3d12_rootsig);
        check(h.method(dev, 16, {0u, ptr, sz, scratch_desc + 0x80, scratch_out}) == hr_ok, "CreateRootSignature");
        const Va rs = m.read<Va>(scratch_out);
        check(h.release(blob) == 0, "blob release");
        return rs;
    };
    const Va rs_linear = make_root_sig(0x15u);
    const Va rs_nearest = make_root_sig(0x00u);

    // 5. CreateGraphicsPipelineState (linear + nearest) with ImGui VS/PS + out-of-order InputLayout.
    const auto vs_bytes = make_imgui_vs();
    const auto ps_bytes = make_imgui_ps();
    check(dxbc::translate(vs_bytes, dxbc::Stage::Vertex).has_value(), "test VS DXBC must translate");
    check(dxbc::translate(ps_bytes, dxbc::Stage::Pixel).has_value(), "test PS DXBC must translate");
    m.write(scratch_vs, vs_bytes.data(), vs_bytes.size());
    m.write(scratch_ps, ps_bytes.data(), ps_bytes.size());

    const Va s_pos = scratch_str;
    const Va s_uv = scratch_str + 16;
    const Va s_col = scratch_str + 32;
    m.write(s_pos, "POSITION", 9);
    m.write(s_uv, "TEXCOORD", 9);
    m.write(s_col, "COLOR", 6);
    const std::array<InputEl, 3> il{
        InputEl{s_pos, 0u, 16u, 0u, 0u, 0u, 0u},  // R32G32_FLOAT @ 0
        InputEl{s_uv,  0u, 16u, 0u, 8u, 0u, 0u},  // R32G32_FLOAT @ 8
        InputEl{s_col, 0u, 28u, 0u, 16u, 0u, 0u}, // R8G8B8A8_UNORM @ 16
    };
    m.write(scratch_arr, il);

    PsoDesc pso_desc{};
    pso_desc.root_sig = rs_linear;
    pso_desc.vs_data = scratch_vs;
    pso_desc.vs_len = vs_bytes.size();
    pso_desc.ps_data = scratch_ps;
    pso_desc.ps_len = ps_bytes.size();
    pso_desc.blend.rt[0].enable = 1u;
    pso_desc.blend.rt[0].src = 5u;   // SRC_ALPHA
    pso_desc.blend.rt[0].dst = 6u;   // INV_SRC_ALPHA
    pso_desc.blend.rt[0].op = 1u;    // ADD
    pso_desc.blend.rt[0].src_a = 2u; // ONE
    pso_desc.blend.rt[0].dst_a = 6u; // INV_SRC_ALPHA
    pso_desc.blend.rt[0].op_a = 1u;
    pso_desc.blend.rt[0].mask = 0x0fu;
    pso_desc.sample_mask = UINT32_MAX;
    pso_desc.raster.fill = 3u;       // SOLID
    pso_desc.raster.cull = 1u;       // NONE
    pso_desc.raster.depth_clip = 1u;
    pso_desc.depth.enabled = 0u;
    pso_desc.depth.write = 1u;
    pso_desc.depth.compare = 8u;
    pso_desc.il_elems = scratch_arr;
    pso_desc.il_count = 3u;
    pso_desc.topo_type = 3u;         // TRIANGLE
    pso_desc.num_rts = 1u;
    pso_desc.rtv_formats[0] = 28u;
    pso_desc.sample_count = 1u;
    pso_desc.node_mask = 1u;

    m.write(scratch_desc, pso_desc);
    m.write(scratch_desc + 0x400, iid_d3d12_pso);
    check(h.method(dev, 10, {scratch_desc, scratch_desc + 0x400, scratch_out}) == hr_ok, "CreatePSO linear");
    const Va pso_linear = m.read<Va>(scratch_out);
    pso_desc.root_sig = rs_nearest;
    m.write(scratch_desc, pso_desc);
    check(h.method(dev, 10, {scratch_desc, scratch_desc + 0x400, scratch_out}) == hr_ok, "CreatePSO nearest");
    const Va pso_nearest = m.read<Va>(scratch_out);

    // 6. Create 4x4 white RGBA8 texture + SRV, upload via persistently-mapped upload buffer.
    HeapProps hp_def{1u, 0u, 0u, 1u, 1u};
    ResDesc tdesc{};
    tdesc.dimension = 3u; tdesc.width = 4; tdesc.height = 4; tdesc.depth_or_array = 1;
    tdesc.mip_levels = 1; tdesc.format = 28u; tdesc.sample_count = 1;
    m.write(scratch_desc, hp_def);
    m.write(scratch_desc + 0x40, tdesc);
    m.write(scratch_desc + 0x100, iid_d3d12_resource);
    check(h.method(dev, 27, {scratch_desc, 0u, scratch_desc + 0x40, 0x400u, 0u, scratch_desc + 0x100, scratch_out}) == hr_ok,
          "font texture");
    const Va font_tex = m.read<Va>(scratch_out);

    SrvDesc srvd{};
    srvd.format = 28u; srvd.dim = 4u; srvd.mapping = 0x1688u; srvd.payload[1] = 1u;
    m.write(scratch_desc, srvd);
    h.method(dev, 18, {font_tex, scratch_desc, srv_cpu0});

    auto make_buf = [&](Dword heap_type, std::uint64_t sz) {
        HeapProps hp{heap_type, 0u, 0u, 1u, 1u};
        ResDesc bd{}; bd.dimension = 1u; bd.width = sz; bd.height = 1; bd.depth_or_array = 1;
        bd.mip_levels = 1; bd.sample_count = 1; bd.layout = 1u;
        m.write(scratch_desc, hp);
        m.write(scratch_desc + 0x40, bd);
        m.write(scratch_desc + 0x100, iid_d3d12_resource);
        check(h.method(dev, 27, {scratch_desc, 0u, scratch_desc + 0x40, 0u, 0u, scratch_desc + 0x100, scratch_out}) == hr_ok,
              "buffer");
        return m.read<Va>(scratch_out);
    };
    const Va tex_up = make_buf(2u, 4 * 256);
    check(h.method(tex_up, 8, {0u, 0u, scratch_out}) == hr_ok, "Map tex upload");
    const Va tex_up_ptr = m.read<Va>(scratch_out);
    for (Dword y = 0; y < 4; ++y)
        for (Dword x = 0; x < 4; ++x)
            m.write(tex_up_ptr + y * 256 + x * 4, 0xffffffffu);

    // Upload VB (4 ImDrawVert = 80 bytes) & IB (6 uint16 = 12 bytes) for full-screen quad [0..32]x[0..32] in green.
    struct Vert { float x, y, u, v; Dword col; };
    static_assert(sizeof(Vert) == 20);
    const std::array<Vert, 4> verts{
        Vert{ 0.f,  0.f, 0.f, 0.f, 0xff00ff00u},
        Vert{32.f,  0.f, 1.f, 0.f, 0xff00ff00u},
        Vert{32.f, 32.f, 1.f, 1.f, 0xff00ff00u},
        Vert{ 0.f, 32.f, 0.f, 1.f, 0xff00ff00u},
    };
    const std::array<std::uint16_t, 6> idxs{0, 1, 2, 0, 2, 3};
    const Va vb = make_buf(2u, sizeof(verts));
    const Va ib = make_buf(2u, sizeof(idxs));
    check(h.method(vb, 8, {0u, 0u, scratch_out}) == hr_ok, "Map VB");
    m.write(m.read<Va>(scratch_out), verts);
    h.method(vb, 9, {0u, 0u});
    check(h.method(ib, 8, {0u, 0u, scratch_out}) == hr_ok, "Map IB");
    m.write(m.read<Va>(scratch_out), idxs);
    h.method(ib, 9, {0u, 0u});

    // 7. Record frame 0: upload texture, clear bb0 red, draw green quad clipped to [8..24)x[8..24), readback!
    check(h.method(alloc, 8) == hr_ok && h.method(cmd, 10, {alloc, 0u}) == hr_ok, "Reset frame 0");
    CopyLoc dst_f{}; dst_f.res = font_tex; dst_f.type = 0u;
    CopyLoc src_f{}; src_f.res = tex_up; src_f.type = 1u; src_f.placed = {0, {28u, 4, 4, 1, 256}, 0};
    m.write(scratch_desc, dst_f);
    m.write(scratch_desc + 0x40, src_f);
    h.method(cmd, 16, {scratch_desc, 0u, 0u, 0u, scratch_desc + 0x40, 0u});

    m.write(scratch_desc, std::array<float, 4>{1.0f, 0.0f, 0.0f, 1.0f});
    h.method(cmd, 48, {rtv0, scratch_desc, 0u, 0u}); // ClearRenderTargetView(red)
    m.write(scratch_desc, rtv0);
    h.method(cmd, 46, {1u, scratch_desc, 0u, 0u});   // OMSetRenderTargets
    m.write(scratch_desc, srv_heap);
    h.method(cmd, 28, {1u, scratch_desc});            // SetDescriptorHeaps
    m.write(scratch_desc, metal::Viewport{0.f, 0.f, 32.f, 32.f, 0.f, 1.f});
    h.method(cmd, 21, {1u, scratch_desc});            // RSSetViewports
    m.write(scratch_desc, Vbv{h.method(vb, 11), Dword(sizeof(verts)), Dword(sizeof(Vert))});
    h.method(cmd, 44, {0u, 1u, scratch_desc});        // IASetVertexBuffers
    m.write(scratch_desc, Ibv{h.method(ib, 11), Dword(sizeof(idxs)), 57u}); // R16_UINT
    h.method(cmd, 43, {scratch_desc});                // IASetIndexBuffer
    h.method(cmd, 20, {4u});                          // TRIANGLELIST
    h.method(cmd, 25, {pso_linear});                  // SetPipelineState
    h.method(cmd, 30, {rs_linear});                   // SetGraphicsRootSignature

    // Orthographic projection matrix mapping [0..32]x[0..32] -> NDC [-1..1]x[1..-1].
    const float L = 0.f, R = 32.f, T = 0.f, B = 32.f;
    const std::array<float, 16> mvp{
        2.f/(R-L), 0.f,       0.f, 0.f,
        0.f,       2.f/(T-B), 0.f, 0.f,
        0.f,       0.f,       0.5f, 0.f,
        (R+L)/(L-R), (T+B)/(B-T), 0.5f, 1.f,
    };
    m.write(scratch_desc, mvp);
    h.method(cmd, 36, {0u, 16u, scratch_desc, 0u});   // SetGraphicsRoot32BitConstants
    m.write(scratch_desc, std::array<float, 4>{0.f, 0.f, 0.f, 0.f});
    h.method(cmd, 23, {scratch_desc});                // OMSetBlendFactor
    m.write(scratch_desc, raster::Rect{8, 8, 24, 24});
    h.method(cmd, 22, {1u, scratch_desc});            // RSSetScissorRects
    h.method(cmd, 32, {1u, srv_gpu0});                // SetGraphicsRootDescriptorTable
    h.method(cmd, 13, {6u, 1u, 0u, 0u, 0u});          // DrawIndexedInstanced

    // Switch to nearest PSO + root signature WITHOUT re-setting root constants (ImGui callback path).
    h.method(cmd, 25, {pso_nearest});
    h.method(cmd, 30, {rs_nearest});
    m.write(scratch_desc, raster::Rect{24, 24, 28, 28});
    h.method(cmd, 22, {1u, scratch_desc});
    h.method(cmd, 13, {6u, 1u, 0u, 0u, 0u});

    // dx12_readback_block() sequence on bb0.
    h.method(bb0, 10, {scratch_sret});
    const auto bb_desc = m.read<ResDesc>(scratch_sret);
    check(bb_desc.width == 32 && bb_desc.height == 32 && bb_desc.format == 28u, "bb0 GetDesc");
    const Va rb_fp_va = scratch_arr;
    const Va rb_rows_va = scratch_arr + 0x40;
    const Va rb_rsz_va = scratch_arr + 0x48;
    const Va rb_tot_va = scratch_arr + 0x50;
    h.method(dev, 38, {scratch_sret, 0u, 1u, 0u, rb_fp_va, rb_rows_va, rb_rsz_va, rb_tot_va});
    const auto rb_fp = m.read<PlacedFootprint>(rb_fp_va);
    const auto rb_tot = m.read<std::uint64_t>(rb_tot_va);
    const Va rb_buf = make_buf(3u, rb_tot);

    Barrier b{}; b.type = 0u; b.res = bb0; b.sub = UINT32_MAX; b.before = 4u; b.after = 0x800u;
    m.write(scratch_desc, b);
    h.method(cmd, 26, {1u, scratch_desc}); // ResourceBarrier
    CopyLoc rb_dst{}; rb_dst.res = rb_buf; rb_dst.type = 1u; rb_dst.placed = rb_fp;
    CopyLoc rb_src{}; rb_src.res = bb0; rb_src.type = 0u; rb_src.subresource = 0u;
    m.write(scratch_desc, rb_dst);
    m.write(scratch_desc + 0x40, rb_src);
    h.method(cmd, 16, {scratch_desc, 0u, 0u, 0u, scratch_desc + 0x40, 0u});
    check(h.method(cmd, 9) == hr_ok, "Close frame 0");

    m.write(scratch_arr + 0x80, cmd);
    h.method(queue, 10, {1u, scratch_arr + 0x80}); // ExecuteCommandLists

    // Verify readback buffer contents (background red at (2,2), green inside scissor [8..24) and [24..28)).
    check(h.method(rb_buf, 8, {0u, 0u, scratch_out}) == hr_ok, "Map readback");
    const Va rb_va = m.read<Va>(scratch_out);
    const Dword bg_px = m.read<Dword>(rb_va + rb_fp.offset + 2 * rb_fp.fp.row_pitch + 2 * 4);
    const Dword q1_px = m.read<Dword>(rb_va + rb_fp.offset + 16 * rb_fp.fp.row_pitch + 16 * 4);
    const Dword q2_px = m.read<Dword>(rb_va + rb_fp.offset + 26 * rb_fp.fp.row_pitch + 26 * 4);
    check(bg_px == 0xff0000ffu, "readback background pixel not red");
    check(q1_px == 0xff00ff00u, "readback linear scissor quad pixel not green");
    check(q2_px == 0xff00ff00u, "readback nearest scissor quad pixel not green (root constants lost?)");
    h.method(rb_buf, 9, {0u, 0u});
    check(!h.release(rb_buf), "release rb_buf");

    // 8. Present frame 0 -> rotates back buffer index 0 -> 1; Present frame 1 -> rotates 1 -> 0.
    check(h.method(sc3, 8, {1u, 0u}) == hr_ok, "Present 0");
    check(h.method(sc3, 36) == 1u, "GetCurrentBackBufferIndex after Present 0 != 1");
    check(h.last_present_w == 32 && h.last_present_h == 32 && h.last_presented.size() == 32 * 32 * 4,
          "Present 0 frame size");
    Dword presented_px = 0;
    std::memcpy(&presented_px, h.last_presented.data() + (16 * 32 + 16) * 4, 4);
    check(presented_px == 0xff00ff00u, "Presented frame pixel mismatch");

    // Clear bb1 to blue and Present 1.
    check(h.method(alloc, 8) == hr_ok && h.method(cmd, 10, {alloc, 0u}) == hr_ok, "Reset frame 1");
    m.write(scratch_desc, std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f});
    h.method(cmd, 48, {rtv1, scratch_desc, 0u, 0u});
    check(h.method(cmd, 9) == hr_ok, "Close frame 1");
    m.write(scratch_arr + 0x80, cmd);
    h.method(queue, 10, {1u, scratch_arr + 0x80});
    check(h.method(sc3, 8, {1u, 0u}) == hr_ok, "Present 1");
    check(h.method(sc3, 36) == 0u, "GetCurrentBackBufferIndex after Present 1 != 0");
    std::memcpy(&presented_px, h.last_presented.data(), 4);
    check(presented_px == 0xffff0000u, "Present 1 blue clear mismatch");

    // 9. ResizeBuffers fails while backbuffers held; succeeds after releasing them (RTV heap untouched!).
    check(h.method(sc3, 13, {0u, 64u, 48u, 28u, 0x40u}) == hr_invalid_call,
          "ResizeBuffers succeeded with live backbuffer refs");
    check(h.release(bb0) == 1 && h.release(bb1) == 1, "release app backbuffer refs");
    check(h.method(sc3, 13, {0u, 64u, 48u, 28u, 0x40u}) == hr_ok, "ResizeBuffers after releasing backbuffers");
    check(h.method(sc3, 18, {scratch_desc}) == hr_ok, "GetDesc1 after resize");
    const auto resized = m.read<ChainDesc1>(scratch_desc);
    check(resized.width == 64 && resized.height == 48 && h.method(sc3, 36) == 0u, "resized desc mismatch");

    // 10. Clean teardown -> zero leaked objects!
    h.method(tex_up, 9, {0u, 0u});
    check(!h.release(tex_up) && !h.release(vb) && !h.release(ib) && !h.release(font_tex) &&
          !h.release(pso_nearest) && !h.release(pso_linear) &&
          !h.release(rs_nearest) && !h.release(rs_linear) &&
          !h.release(sc3) && !h.release(factory) &&
          !h.release(srv_heap) && !h.release(rtv_heap) &&
          !h.release(cmd) && !h.release(alloc) && !h.release(queue) && !h.release(dev),
          "full ImGui D3D12 teardown refcounts");
    check(h.gfx.statistics().live_objects == 0, "full ImGui D3D12 test leaked objects");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    test_root_signature_codec();
    { Harness h; test_exports_and_debug_interfaces(h); }
    { Harness h; test_descriptor_heaps_and_sret_abi(h); }
    { Harness h; test_resources_copy_and_readback(h); }
    { Harness h; test_fence_and_events(h); }
    { Harness h; test_dxgi15_swapchain3_and_imgui_pipeline(h); }
    std::printf("d3d12_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "d3d12_tests: %s\n", e.what());
    return 1;
}
