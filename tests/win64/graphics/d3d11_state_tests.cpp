#include "win64/abi/call.hpp"
#include "win64/graphics/graphics.hpp"
#include "win64/graphics/metal.hpp"
#include "win64/graphics/raster.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <chrono>
#include <cmath>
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
constexpr Va arena_size = 0x10000;
constexpr Va unmapped = 0x30000;
constexpr Va straddling = arena_base + arena_size - 1;

constexpr Va scratch_out = 0x10000;
constexpr Va scratch_desc = 0x11000;
constexpr Va scratch_arr = 0x12000;
constexpr Va scratch_arr2 = 0x13000;
constexpr Va scratch_vs = 0x14000;
constexpr Va scratch_ps = 0x15000;
constexpr Va scratch_str = 0x16000;
constexpr Va scratch_backup = 0x17000;

constexpr Dword s_ok = 0;
constexpr Dword bad_pointer = 0x80004003u;
constexpr Dword unsupported = 0x887a0004u;

constexpr Dword allow_mode_switch = 2;

struct Guid {
    Dword first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> last;
};
static_assert(sizeof(Guid) == 16);

constexpr Guid factory2_iid{0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};

struct ChainDesc {
    Dword width{}, height{}, numerator{}, denominator{}, format{}, scanline{}, scaling{};
    Dword samples{}, quality{}, usage{}, buffers{}, pad{};
    Va window{};
    Dword windowed{}, effect{}, flags{}, tail{};
};
struct ChainDesc1 {
    Dword width{}, height{}, format{}, stereo{}, samples{}, quality{}, usage{}, buffers{};
    Dword scaling{}, effect{}, alpha{}, flags{};
};
struct FullscreenDesc {
    Dword numerator{}, denominator{}, scanline{}, scaling{}, windowed{};
};
struct InputElement {
    Va name{};
    Dword index{}, format{}, slot{}, offset{}, classification{}, step{};
};
struct BufferDesc {
    Dword size{}, usage{}, bind{}, cpu{}, misc{}, stride{};
};
struct BlendTarget {
    Dword enabled{}, src{}, dst{}, op{}, alpha_src{}, alpha_dst{}, alpha_op{};
    std::uint8_t mask{};
    std::array<std::uint8_t, 3> pad{};
};
struct BlendDesc {
    Dword coverage{}, independent{};
    std::array<BlendTarget, 8> targets{};
};
struct SamplerDesc {
    Dword filter{}, u{}, v{}, w{};
    float bias{};
    Dword anisotropy{}, comparison{};
    std::array<float, 4> border{};
    float minimum{}, maximum{};
};
static_assert(sizeof(ChainDesc) == 72 && sizeof(ChainDesc1) == 48 && sizeof(FullscreenDesc) == 20);
static_assert(sizeof(InputElement) == 32 && sizeof(BufferDesc) == 24 && sizeof(BlendDesc) == 264);
static_assert(sizeof(SamplerDesc) == 52);

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

template<class Fn>
void expect_throw(Fn&& fn, std::string_view expected_substr, const char* message) {
    try {
        fn();
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).find(expected_substr) == std::string_view::npos) {
            throw std::runtime_error(std::string(message) + " (unexpected error: " + e.what() + ")");
        }
        return;
    }
    throw std::runtime_error(std::string(message) + " (did not throw)");
}

// Valid SM4 vertex shader: reads float4 POSITION (v0) and writes SV_Position (o0).
std::vector<Dword> make_vertex_shader() {
    std::vector<Dword> b(128, 0);
    b[0] = 0x43425844; // DXBC
    b[5] = 1;
    b[7] = 3;
    Dword pos = 11;

    auto write_sig = [&](Dword fourcc, const char* sem, Dword sys, Dword mask) {
        const Dword start = pos;
        b[pos++] = fourcc;
        const Dword size_idx = pos++;
        const Dword data_start = pos;
        b[pos++] = 1; // count
        b[pos++] = 8; // offset
        const Dword name_off = 8 + 24;
        b[pos++] = name_off;
        b[pos++] = 0;   // semantic index
        b[pos++] = sys; // system value
        b[pos++] = 3;   // float32
        b[pos++] = 0;   // register
        b[pos++] = mask;
        const std::size_t len = std::strlen(sem) + 1;
        const Dword words = Dword((len + 3) / 4);
        std::memcpy(b.data() + pos, sem, len);
        pos += words;
        b[size_idx] = (pos - data_start) * 4;
        return start * 4;
    };

    b[8] = write_sig(0x4e475349, "POSITION", 0, 0x0f0f);
    b[9] = write_sig(0x4e47534f, "SV_Position", 1, 0x000f);
    b[10] = pos * 4;
    const std::array<Dword, 16> shdr{
        0x10040, 16,
        0x0300005f, 0x1010f2, 0,       // dcl_input v0.xyzw
        0x04000067, 0x1020f2, 0, 1,    // dcl_output_siv o0.xyzw, position
        0x05000036, 0x1020f2, 0, 0x101e46, 0, // mov o0.xyzw, v0.xyzw
        0x0100003e,                    // ret
        0
    };
    // Exact word count is 15 (drop trailing zero).
    b[pos++] = 0x52444853; // SHDR
    b[pos++] = 15 * 4;
    b[pos++] = 0x10040;
    b[pos++] = 15;
    for (std::size_t i = 2; i < 15; ++i) b[pos++] = shdr[i];
    b[6] = pos * 4;
    b.resize(pos);
    return b;
}

// Valid SM4 pixel shader: outputs constant float4(1, 0, 0, 1) to SV_Target.
std::vector<Dword> make_pixel_shader() {
    return {
        0x43425844, 0, 0, 0, 0, 1, 176, 3, 44, 60, 112,
        0x4e475349, 8, 0, 8,
        0x4e47534f, 44, 1, 8, 32, 0, 64, 3, 0, 15, 0x545f5653, 0x65677261, 0x74,
        0x52444853, 56, 0x40, 14, 0x03000065, 0x1020f2, 0,
        0x08000036, 0x1020f2, 0, 0x4002, 0x3f800000, 0, 0, 0x3f800000, 0x0100003e
    };
}

struct Harness {
    Memory memory;
    VirtualMemory vm{memory};
    Graphics gfx{memory, vm};
    std::map<Va, std::string> symbols;
    Va valid_window{0x12340};
    unsigned window_w{1280}, window_h{800};

    Harness() {
        memory.map(arena_base, arena_size, Read | Write);
        gfx.bind([&](std::string_view, std::string_view name) {
            const auto token = service_base + 16 * symbols.size();
            symbols.emplace(token, std::string(name));
            return token;
        });
        gfx.bind_present([&](Va hwnd, unsigned& w, unsigned& h, bool, std::span<const std::byte>) {
            if (hwnd != valid_window) return false;
            w = window_w;
            h = window_h;
            return true;
        });
    }

    Va service(std::string_view name, std::initializer_list<Va> args) {
        Call c(memory, {args.begin(), args.size()});
        return gfx.dispatch(name, c).value();
    }

    std::string_view slot_name(Va p, unsigned slot) {
        const auto token = memory.read<Va>(memory.read<Va>(p) + 8 * slot);
        return symbols.at(token);
    }

    Va method(Va p, unsigned slot, std::initializer_list<Va> args = {}) {
        std::vector<Va> values{p};
        values.insert(values.end(), args);
        const auto name = slot_name(p, slot);
        Call c(memory, values);
        auto result = gfx.dispatch(name, c);
        check(bool(result), "unregistered COM method");
        return *result;
    }

    Dword release(Va p) { return Dword(method(p, 2)); }
    Dword add_ref(Va p) { return Dword(method(p, 1)); }
    Dword ref_count(Va p) {
        add_ref(p);
        return release(p);
    }
};

void test_swap_chain_allow_mode_switch(Harness& h) {
    auto& m = h.memory;
    const Va chain_out = scratch_out;
    const Va dev_out = scratch_out + 8;
    const Va lvl_out = scratch_out + 16;
    const Va ctx_out = scratch_out + 24;
    const Va desc_va = scratch_desc;
    const Va out_desc_va = scratch_desc + 0x100;

    ChainDesc sd{};
    sd.width = 0;
    sd.height = 0;
    sd.numerator = 60;
    sd.denominator = 1;
    sd.format = 28; // DXGI_FORMAT_R8G8B8A8_UNORM
    sd.samples = 1;
    sd.quality = 0;
    sd.usage = 0x20; // DXGI_USAGE_RENDER_TARGET_OUTPUT
    sd.buffers = 2;
    sd.window = h.valid_window;
    sd.windowed = 1;
    sd.effect = 0; // DXGI_SWAP_EFFECT_DISCARD
    sd.flags = allow_mode_switch;

    // Fullscreen with ALLOW_MODE_SWITCH must still be rejected.
    sd.windowed = 0;
    m.write(desc_va, sd);
    check(h.service("D3D11CreateDeviceAndSwapChain",
                    {0, 1, 0, 0, 0, 0, 7, desc_va, chain_out, dev_out, lvl_out, ctx_out}) == unsupported,
          "fullscreen swap chain with ALLOW_MODE_SWITCH accepted");
    check(!m.read<Va>(chain_out) && !m.read<Va>(dev_out) && !m.read<Va>(ctx_out) &&
          h.gfx.statistics().live_objects == 0,
          "failed fullscreen swap chain leaked objects");

    // Unsupported flag bits must still be rejected (alone or combined with ALLOW_MODE_SWITCH).
    sd.windowed = 1;
    for (Dword bad_flags : {1u, 4u, 3u, 6u, 64u, 2048u, 0xffffffffu}) {
        sd.flags = bad_flags;
        m.write(desc_va, sd);
        check(h.service("D3D11CreateDeviceAndSwapChain",
                        {0, 1, 0, 0, 0, 0, 7, desc_va, chain_out, dev_out, lvl_out, ctx_out}) == unsupported,
              "unsupported swap chain flag accepted");
        check(!m.read<Va>(chain_out) && h.gfx.statistics().live_objects == 0,
              "failed swap chain flag check leaked objects");
    }

    // Windowed ImGui-style swap chain with ALLOW_MODE_SWITCH must succeed.
    sd.flags = allow_mode_switch;
    m.write(desc_va, sd);
    check(h.service("D3D11CreateDeviceAndSwapChain",
                    {0, 1, 0, 0, 0, 0, 7, desc_va, chain_out, dev_out, lvl_out, ctx_out}) == s_ok,
          "windowed swap chain with ALLOW_MODE_SWITCH rejected");
    const Va chain = m.read<Va>(chain_out);
    const Va dev = m.read<Va>(dev_out);
    const Va ctx = m.read<Va>(ctx_out);
    check(chain && dev && ctx && m.read<Dword>(lvl_out) == 0xb000, "swap chain outputs invalid");

    // GetDesc (slot 12) preserves Flags == ALLOW_MODE_SWITCH and resolves window size.
    check(h.method(chain, 12, {out_desc_va}) == s_ok, "GetDesc failed");
    auto actual = m.read<ChainDesc>(out_desc_va);
    check(actual.width == 1280 && actual.height == 800 && actual.buffers == 2 &&
          actual.windowed == 1 && actual.flags == allow_mode_switch,
          "GetDesc did not preserve ALLOW_MODE_SWITCH or resolved extent");

    // Fullscreen transition stays rejected even when ALLOW_MODE_SWITCH is set.
    check(h.method(chain, 10, {1, 0}) == unsupported, "SetFullscreenState(TRUE) accepted");
    m.write(scratch_arr, 1u);
    m.write(scratch_arr + 8, Va{0xdeadbeef});
    check(h.method(chain, 11, {scratch_arr, scratch_arr + 8}) == s_ok, "GetFullscreenState failed");
    check(m.read<Dword>(scratch_arr) == 0 && m.read<Va>(scratch_arr + 8) == 0, "GetFullscreenState not windowed");

    // ResizeBuffers (slot 13): clearing to 0, re-enabling ALLOW_MODE_SWITCH, rejecting bad flags.
    check(h.method(chain, 13, {0, 640, 480, 0, 0}) == s_ok, "ResizeBuffers(..., flags=0) failed");
    check(h.method(chain, 12, {out_desc_va}) == s_ok, "GetDesc after resize 0 failed");
    actual = m.read<ChainDesc>(out_desc_va);
    check(actual.width == 640 && actual.height == 480 && actual.flags == 0, "ResizeBuffers flags=0 mismatch");

    check(h.method(chain, 13, {0, 800, 600, 0, allow_mode_switch}) == s_ok,
          "ResizeBuffers(..., flags=ALLOW_MODE_SWITCH) failed");
    check(h.method(chain, 12, {out_desc_va}) == s_ok, "GetDesc after resize 2 failed");
    actual = m.read<ChainDesc>(out_desc_va);
    check(actual.width == 800 && actual.height == 600 && actual.flags == allow_mode_switch,
          "ResizeBuffers flags=ALLOW_MODE_SWITCH mismatch");

    check(h.method(chain, 13, {0, 320, 240, 0, 4}) == unsupported,
          "ResizeBuffers accepted unsupported GDI_COMPATIBLE flag");
    check(h.method(chain, 12, {out_desc_va}) == s_ok, "GetDesc after rejected resize failed");
    actual = m.read<ChainDesc>(out_desc_va);
    check(actual.width == 800 && actual.height == 600 && actual.flags == allow_mode_switch,
          "rejected ResizeBuffers modified swap chain desc");

    check(!h.release(chain) && !h.release(ctx) && !h.release(dev), "swap chain cleanup refcounts");
    check(h.gfx.statistics().live_objects == 0, "swap chain test leaked objects");

    // Also verify IDXGIFactory2::CreateSwapChainForHwnd with flip model + ALLOW_MODE_SWITCH.
    m.write(desc_va, factory2_iid);
    check(h.service("CreateDXGIFactory2", {0, desc_va, scratch_out}) == s_ok, "CreateDXGIFactory2 failed");
    const Va factory = m.read<Va>(scratch_out);
    check(h.service("D3D11CreateDevice", {0, 1, 0, 0, 0, 0, 7, dev_out, 0, 0}) == s_ok, "D3D11CreateDevice failed");
    const Va dev2 = m.read<Va>(dev_out);

    ChainDesc1 d1{};
    d1.format = 28;
    d1.samples = 1;
    d1.usage = 0x20;
    d1.buffers = 2;
    d1.effect = 4; // DXGI_SWAP_EFFECT_FLIP_DISCARD
    d1.flags = allow_mode_switch;
    FullscreenDesc fs{};
    fs.windowed = 1;
    m.write(desc_va, d1);
    m.write(desc_va + 0x80, fs);
    check(h.method(factory, 15, {dev2, h.valid_window, desc_va, desc_va + 0x80, 0, chain_out}) == s_ok,
          "CreateSwapChainForHwnd with ALLOW_MODE_SWITCH failed");
    const Va chain2 = m.read<Va>(chain_out);
    check(h.method(chain2, 18, {out_desc_va}) == s_ok, "GetDesc1 failed");
    const auto got1 = m.read<ChainDesc1>(out_desc_va);
    check(got1.flags == allow_mode_switch && got1.effect == 4, "GetDesc1 flags mismatch");

    // Verify unsupported flags rejected on CreateSwapChainForHwnd as well.
    d1.flags = allow_mode_switch | 2048u;
    m.write(desc_va, d1);
    check(h.method(factory, 15, {dev2, h.valid_window, desc_va, desc_va + 0x80, 0, scratch_out + 32}) == unsupported,
          "CreateSwapChainForHwnd accepted ALLOW_TEARING");

    check(!h.release(chain2) && !h.release(dev2) && !h.release(factory), "DXGI factory2 cleanup refcounts");
    check(h.gfx.statistics().live_objects == 0, "DXGI factory2 test leaked objects");
}

void test_vtable_slots_and_unsupported_shaders(Harness& h) {
    auto& m = h.memory;
    check(h.service("D3D11CreateDevice", {0, 1, 0, 0, 0, 0, 7, scratch_out, 0, scratch_out + 8}) == s_ok,
          "device creation failed");
    const Va dev = m.read<Va>(scratch_out);
    const Va ctx = m.read<Va>(scratch_out + 8);

    // Exact Windows SDK ID3D11DeviceContext vtable slot indices.
    check(h.slot_name(ctx, 23) == "D3D11.GSSetShader", "slot 23 is not GSSetShader");
    check(h.slot_name(ctx, 60) == "D3D11.HSSetShader", "slot 60 is not HSSetShader");
    check(h.slot_name(ctx, 64) == "D3D11.DSSetShader", "slot 64 is not DSSetShader");
    check(h.slot_name(ctx, 82) == "D3D11.GSGetShader", "slot 82 is not GSGetShader");
    check(h.slot_name(ctx, 95) == "D3D11.RSGetViewports", "slot 95 is not RSGetViewports");
    check(h.slot_name(ctx, 98) == "D3D11.HSGetShader", "slot 98 is not HSGetShader");
    check(h.slot_name(ctx, 102) == "D3D11.DSGetShader", "slot 102 is not DSGetShader");

    // Null unbinds with 0 class instances succeed, even when unused ppClassInstances is non-null.
    for (unsigned slot : {23u, 60u, 64u}) {
        check(h.method(ctx, slot, {0, 0, 0}) == s_ok, "null shader unbind failed");
        check(h.method(ctx, slot, {0, scratch_arr, 0}) == s_ok, "null shader unbind with nonnull unused array failed");
        check(h.method(ctx, slot, {0, unmapped, 0}) == s_ok, "null shader unbind dereferenced unused array");
    }

    // Nonnull GS/HS/DS shaders MUST fail with explicit unsupported errors.
    expect_throw([&] { h.method(ctx, 23, {0x1234, 0, 0}); }, "geometry shaders unsupported", "GSSetShader nonnull");
    expect_throw([&] { h.method(ctx, 60, {0x1234, 0, 0}); }, "hull shaders unsupported", "HSSetShader nonnull");
    expect_throw([&] { h.method(ctx, 64, {0x1234, 0, 0}); }, "domain shaders unsupported", "DSSetShader nonnull");
    // Even passing a real COM object from the same device must fail as unsupported.
    expect_throw([&] { h.method(ctx, 23, {dev, 0, 0}); }, "geometry shaders unsupported", "GSSetShader COM object");
    expect_throw([&] { h.method(ctx, 60, {dev, 0, 0}); }, "hull shaders unsupported", "HSSetShader COM object");
    expect_throw([&] { h.method(ctx, 64, {dev, 0, 0}); }, "domain shaders unsupported", "DSSetShader COM object");

    // Nonzero class instance counts MUST fail even with null shader.
    for (unsigned slot : {9u, 11u, 23u, 60u, 64u, 69u}) {
        expect_throw([&] { h.method(ctx, slot, {0, scratch_arr, 1}); },
                     "shader class instances unsupported", "nonzero class instances accepted");
    }

    // GSGetShader (82), HSGetShader (98), DSGetShader (102).
    for (unsigned slot : {82u, 98u, 102u}) {
        const Va shader_out = scratch_arr;
        const Va inst_arr = scratch_arr + 0x40;
        const Va count_out = scratch_arr + 0x200;
        m.write(shader_out, Va{0xdeadbeefcafebabeull});
        m.write(inst_arr, Va{0x1122334455667788ull});
        m.write(count_out, 256u);
        check(h.method(ctx, slot, {shader_out, inst_arr, count_out}) == s_ok, "GetShader failed");
        check(m.read<Va>(shader_out) == 0, "GetShader did not write nullptr");
        check(m.read<Dword>(count_out) == 0, "GetShader did not zero class instance count");
        check(m.read<Va>(inst_arr) == 0x1122334455667788ull, "GetShader unexpectedly clobbered unused instance array");

        // Optional nullptr outputs.
        m.write(count_out, 77u);
        check(h.method(ctx, slot, {0, 0, count_out}) == s_ok && m.read<Dword>(count_out) == 0,
              "GetShader(nullptr, nullptr, &count) failed");
        m.write(shader_out, Va{0x5555});
        check(h.method(ctx, slot, {shader_out, 0, 0}) == s_ok && m.read<Va>(shader_out) == 0,
              "GetShader(&shader, nullptr, nullptr) failed");
        check(h.method(ctx, slot, {0, 0, 0}) == s_ok, "GetShader(0,0,0) failed");

        // Memory validity checks on unmapped output addresses.
        m.write(count_out, 99u);
        check(h.method(ctx, slot, {unmapped, 0, count_out}) == bad_pointer, "GetShader accepted unmapped ppShader");
        check(m.read<Dword>(count_out) == 99u, "GetShader modified count after ppShader fault");
        check(h.method(ctx, slot, {shader_out, 0, unmapped}) == bad_pointer,
              "GetShader accepted unmapped pNumClassInstances");
    }

    check(!h.release(ctx) && !h.release(dev), "shader test cleanup refcounts");
    check(h.gfx.statistics().live_objects == 0, "shader test leaked objects");
}

void test_viewports_and_scissors(Harness& h) {
    auto& m = h.memory;
    check(h.service("D3D11CreateDevice", {0, 1, 0, 0, 0, 0, 7, scratch_out, 0, scratch_out + 8}) == s_ok,
          "device creation failed");
    const Va dev = m.read<Va>(scratch_out);
    const Va ctx = m.read<Va>(scratch_out + 8);

    const Va count_va = scratch_arr;
    const Va vps_va = scratch_arr + 0x40;
    const Va rects_va = scratch_arr2;

    // 1. Fresh context has 0 viewports and 0 scissor rects.
    m.write(count_va, 99u);
    check(h.method(ctx, 95, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 0,
          "initial RSGetViewports(&n, nullptr) != 0");
    m.write(count_va, 99u);
    check(h.method(ctx, 96, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 0,
          "initial RSGetScissorRects(&n, nullptr) != 0");

    // 2. Querying 16 slots when 0 are bound sets count=0 and zero-fills all 16 entries (ImGui backup pattern).
    std::array<std::uint8_t, 16 * sizeof(metal::Viewport) + 24> vp_buf;
    vp_buf.fill(0xaa);
    m.write(vps_va, vp_buf.data(), vp_buf.size());
    m.write(count_va, 16u);
    check(h.method(ctx, 95, {count_va, vps_va}) == s_ok, "empty RSGetViewports(16) failed");
    check(m.read<Dword>(count_va) == 0, "empty RSGetViewports(16) count != 0");
    m.read(vps_va, vp_buf.data(), vp_buf.size());
    for (std::size_t i = 0; i < 16 * sizeof(metal::Viewport); ++i)
        check(vp_buf[i] == 0, "empty RSGetViewports(16) did not zero unused slots");
    for (std::size_t i = 16 * sizeof(metal::Viewport); i < vp_buf.size(); ++i)
        check(vp_buf[i] == 0xaa, "RSGetViewports(16) wrote past 16 slots");

    std::array<std::uint8_t, 16 * sizeof(raster::Rect) + 16> rc_buf;
    rc_buf.fill(0xbb);
    m.write(rects_va, rc_buf.data(), rc_buf.size());
    m.write(count_va, 16u);
    check(h.method(ctx, 96, {count_va, rects_va}) == s_ok, "empty RSGetScissorRects(16) failed");
    check(m.read<Dword>(count_va) == 0, "empty RSGetScissorRects(16) count != 0");
    m.read(rects_va, rc_buf.data(), rc_buf.size());
    for (std::size_t i = 0; i < 16 * sizeof(raster::Rect); ++i)
        check(rc_buf[i] == 0, "empty RSGetScissorRects(16) did not zero unused slots");
    for (std::size_t i = 16 * sizeof(raster::Rect); i < rc_buf.size(); ++i)
        check(rc_buf[i] == 0xbb, "RSGetScissorRects(16) wrote past 16 slots");

    // 3. Bind 1 viewport and 1 scissor, verify count queries, exact round-trip, zero-fill, truncation, clamping.
    const metal::Viewport vp{10.5f, 20.25f, 640.0f, 480.0f, 0.125f, 0.875f};
    const raster::Rect rc{-4, 8, 300, 200};
    m.write(scratch_desc, vp);
    m.write(scratch_desc + 0x40, rc);
    check(h.method(ctx, 44, {1, scratch_desc}) == s_ok, "RSSetViewports(1) failed");
    check(h.method(ctx, 45, {1, scratch_desc + 0x40}) == s_ok, "RSSetScissorRects(1) failed");

    m.write(count_va, 0u);
    check(h.method(ctx, 95, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 1,
          "RSGetViewports(&n, nullptr) != 1");
    m.write(count_va, 0u);
    check(h.method(ctx, 96, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 1,
          "RSGetScissorRects(&n, nullptr) != 1");

    // Query with count=16: slot 0 gets bound value, slots 1..15 zeroed, count becomes 1.
    vp_buf.fill(0xcc);
    m.write(vps_va, vp_buf.data(), vp_buf.size());
    m.write(count_va, 16u);
    check(h.method(ctx, 95, {count_va, vps_va}) == s_ok && m.read<Dword>(count_va) == 1,
          "bound RSGetViewports(16) count != 1");
    const auto got_vp = m.read<metal::Viewport>(vps_va);
    check(got_vp.left == vp.left && got_vp.top == vp.top && got_vp.width == vp.width &&
          got_vp.height == vp.height && got_vp.near_z == vp.near_z && got_vp.far_z == vp.far_z,
          "RSGetViewports(16) slot 0 mismatch");
    m.read(vps_va, vp_buf.data(), vp_buf.size());
    for (std::size_t i = sizeof(metal::Viewport); i < 16 * sizeof(metal::Viewport); ++i)
        check(vp_buf[i] == 0, "RSGetViewports(16) did not zero slots 1..15");

    rc_buf.fill(0xdd);
    m.write(rects_va, rc_buf.data(), rc_buf.size());
    m.write(count_va, 16u);
    check(h.method(ctx, 96, {count_va, rects_va}) == s_ok && m.read<Dword>(count_va) == 1,
          "bound RSGetScissorRects(16) count != 1");
    const auto got_rc = m.read<raster::Rect>(rects_va);
    check(got_rc.left == rc.left && got_rc.top == rc.top && got_rc.right == rc.right && got_rc.bottom == rc.bottom,
          "RSGetScissorRects(16) slot 0 mismatch");
    m.read(rects_va, rc_buf.data(), rc_buf.size());
    for (std::size_t i = sizeof(raster::Rect); i < 16 * sizeof(raster::Rect); ++i)
        check(rc_buf[i] == 0, "RSGetScissorRects(16) did not zero slots 1..15");

    // Query with count=1 only writes slot 0, never touches slot 1.
    vp_buf.fill(0xee);
    m.write(vps_va, vp_buf.data(), vp_buf.size());
    m.write(count_va, 1u);
    check(h.method(ctx, 95, {count_va, vps_va}) == s_ok && m.read<Dword>(count_va) == 1,
          "RSGetViewports(1) failed");
    m.read(vps_va, vp_buf.data(), vp_buf.size());
    check(vp_buf[sizeof(metal::Viewport)] == 0xee, "RSGetViewports(1) touched slot 1");

    // Query with count=0 and non-null pointer writes nothing (even if pointer is unmapped) and outputs 0.
    m.write(count_va, 0u);
    check(h.method(ctx, 95, {count_va, unmapped}) == s_ok && m.read<Dword>(count_va) == 0,
          "RSGetViewports(0, nonnull) touched buffer");
    m.write(count_va, 0u);
    check(h.method(ctx, 96, {count_va, unmapped}) == s_ok && m.read<Dword>(count_va) == 0,
          "RSGetScissorRects(0, nonnull) touched buffer");

    // Query with count > 16 clamps writes to 16 elements.
    vp_buf.fill(0x77);
    m.write(vps_va, vp_buf.data(), vp_buf.size());
    m.write(count_va, 64u);
    check(h.method(ctx, 95, {count_va, vps_va}) == s_ok && m.read<Dword>(count_va) == 1,
          "RSGetViewports(64) failed");
    m.read(vps_va, vp_buf.data(), vp_buf.size());
    check(vp_buf[16 * sizeof(metal::Viewport)] == 0x77, "RSGetViewports(64) wrote past 16 slots");

    // 4. All-zero viewport still counts as 1 bound viewport (distinct from unbound).
    const metal::Viewport zero_vp{};
    m.write(scratch_desc, zero_vp);
    check(h.method(ctx, 44, {1, scratch_desc}) == s_ok, "RSSetViewports(1, zero) failed");
    m.write(count_va, 0u);
    check(h.method(ctx, 95, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 1,
          "zero-valued bound viewport reported as unbound");

    // 5. Validation & memory faults preserve prior bound state.
    m.write(scratch_desc, vp);
    check(h.method(ctx, 44, {1, scratch_desc}) == s_ok, "re-bind viewport failed");
    expect_throw([&] { h.method(ctx, 44, {2, scratch_desc}); }, "multiple viewports unsupported",
                 "RSSetViewports(2)");
    expect_throw([&] { h.method(ctx, 45, {2, scratch_desc + 0x40}); }, "multiple scissors unsupported",
                 "RSSetScissorRects(2)");
    check(h.method(ctx, 44, {1, 0}) == bad_pointer, "RSSetViewports(1, nullptr) did not fault");
    check(h.method(ctx, 44, {1, unmapped}) == bad_pointer, "RSSetViewports(1, unmapped) did not fault");
    check(h.method(ctx, 44, {1, straddling}) == bad_pointer, "RSSetViewports(1, straddling) did not fault");
    check(h.method(ctx, 95, {0, 0}) == bad_pointer, "RSGetViewports(nullptr, nullptr) did not fault");
    check(h.method(ctx, 95, {unmapped, 0}) == bad_pointer, "RSGetViewports(unmapped, nullptr) did not fault");
    m.write(count_va, 16u);
    check(h.method(ctx, 95, {count_va, unmapped}) == bad_pointer && m.read<Dword>(count_va) == 16u,
          "RSGetViewports(16, unmapped) clobbered count");
    check(h.method(ctx, 96, {count_va, unmapped}) == bad_pointer && m.read<Dword>(count_va) == 16u,
          "RSGetScissorRects(16, unmapped) clobbered count");

    // Bound viewport must still be intact after failed calls.
    m.write(count_va, 1u);
    check(h.method(ctx, 95, {count_va, vps_va}) == s_ok && m.read<Dword>(count_va) == 1 &&
          m.read<metal::Viewport>(vps_va).width == 640.0f,
          "failed viewport calls corrupted bound viewport");

    // 6. Unbind via count=0 with non-null (even unmapped) pointer, and via ClearState.
    check(h.method(ctx, 44, {0, unmapped}) == s_ok, "RSSetViewports(0, unmapped) failed");
    check(h.method(ctx, 45, {0, unmapped}) == s_ok, "RSSetScissorRects(0, unmapped) failed");
    m.write(count_va, 9u);
    check(h.method(ctx, 95, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 0,
          "RSSetViewports(0) did not unbind");
    m.write(count_va, 9u);
    check(h.method(ctx, 96, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 0,
          "RSSetScissorRects(0) did not unbind");

    check(h.method(ctx, 44, {1, scratch_desc}) == s_ok, "re-bind viewport before ClearState");
    check(h.method(ctx, 45, {1, scratch_desc + 0x40}) == s_ok, "re-bind scissor before ClearState");
    check(h.method(ctx, 110) == s_ok, "ClearState failed");
    m.write(count_va, 9u);
    check(h.method(ctx, 95, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 0,
          "ClearState did not reset viewport");
    m.write(count_va, 9u);
    check(h.method(ctx, 96, {count_va, 0}) == s_ok && m.read<Dword>(count_va) == 0,
          "ClearState did not reset scissor");

    check(!h.release(ctx) && !h.release(dev), "viewport test cleanup refcounts");
    check(h.gfx.statistics().live_objects == 0, "viewport test leaked objects");
}

struct PipelineObjects {
    Va vs{}, ps{}, layout{}, vb{}, ib{}, cb{}, tex{}, srv{}, sampler{}, blend{}, depth{}, rs{};
};

PipelineObjects create_pipeline_objects(Harness& h, Va dev, float sampler_max_lod, Dword cull_mode,
                                        bool blend_enable, Dword depth_cmp) {
    auto& m = h.memory;
    PipelineObjects p{};

    const auto vs_bytes = make_vertex_shader();
    const auto ps_bytes = make_pixel_shader();
    m.write(scratch_vs, vs_bytes.data(), vs_bytes.size() * sizeof(Dword));
    m.write(scratch_ps, ps_bytes.data(), ps_bytes.size() * sizeof(Dword));
    check(h.method(dev, 12, {scratch_vs, vs_bytes.size() * 4, 0, scratch_out}) == s_ok, "CreateVertexShader");
    p.vs = m.read<Va>(scratch_out);
    check(h.method(dev, 15, {scratch_ps, ps_bytes.size() * 4, 0, scratch_out}) == s_ok, "CreatePixelShader");
    p.ps = m.read<Va>(scratch_out);

    const char sem[] = "POSITION";
    m.write(scratch_str, sem, sizeof(sem));
    InputElement elem{scratch_str, 0, 2, 0, 0, 0, 0}; // R32G32B32A32_FLOAT
    m.write(scratch_desc, elem);
    check(h.method(dev, 11, {scratch_desc, 1, scratch_vs, vs_bytes.size() * 4, scratch_out}) == s_ok,
          "CreateInputLayout");
    p.layout = m.read<Va>(scratch_out);

    BufferDesc vb_desc{64, 2, 1, 0x10000, 0, 0};
    m.write(scratch_desc, vb_desc);
    check(h.method(dev, 3, {scratch_desc, 0, scratch_out}) == s_ok, "CreateBuffer VB");
    p.vb = m.read<Va>(scratch_out);

    BufferDesc ib_desc{64, 2, 2, 0x10000, 0, 0};
    m.write(scratch_desc, ib_desc);
    check(h.method(dev, 3, {scratch_desc, 0, scratch_out}) == s_ok, "CreateBuffer IB");
    p.ib = m.read<Va>(scratch_out);

    BufferDesc cb_desc{64, 2, 4, 0x10000, 0, 0};
    m.write(scratch_desc, cb_desc);
    check(h.method(dev, 3, {scratch_desc, 0, scratch_out}) == s_ok, "CreateBuffer CB");
    p.cb = m.read<Va>(scratch_out);

    std::array<Dword, 11> tex_desc{4, 4, 1, 1, 28, 1, 0, 0, 8, 0, 0};
    m.write(scratch_desc, tex_desc);
    check(h.method(dev, 5, {scratch_desc, 0, scratch_out}) == s_ok, "CreateTexture2D");
    p.tex = m.read<Va>(scratch_out);
    check(h.method(dev, 7, {p.tex, 0, scratch_out}) == s_ok, "CreateShaderResourceView");
    p.srv = m.read<Va>(scratch_out);

    SamplerDesc sdesc{};
    sdesc.filter = 0x15;
    sdesc.u = sdesc.v = sdesc.w = 3;
    sdesc.comparison = 8;
    sdesc.minimum = 0.0f;
    sdesc.maximum = sampler_max_lod;
    m.write(scratch_desc, sdesc);
    check(h.method(dev, 23, {scratch_desc, scratch_out}) == s_ok, "CreateSamplerState");
    p.sampler = m.read<Va>(scratch_out);

    BlendDesc bdesc{};
    bdesc.targets[0].enabled = blend_enable ? 1u : 0u;
    bdesc.targets[0].src = 5;
    bdesc.targets[0].dst = 6;
    bdesc.targets[0].op = 1;
    bdesc.targets[0].alpha_src = 2;
    bdesc.targets[0].alpha_dst = 6;
    bdesc.targets[0].alpha_op = 1;
    bdesc.targets[0].mask = 0xf;
    m.write(scratch_desc, bdesc);
    check(h.method(dev, 20, {scratch_desc, scratch_out}) == s_ok, "CreateBlendState");
    p.blend = m.read<Va>(scratch_out);

    raster::Depth ddesc{};
    ddesc.enabled = 0;
    ddesc.write = 1;
    ddesc.compare = depth_cmp;
    ddesc.front = {1, 1, 1, 8};
    ddesc.back = ddesc.front;
    m.write(scratch_desc, ddesc);
    check(h.method(dev, 21, {scratch_desc, scratch_out}) == s_ok, "CreateDepthStencilState");
    p.depth = m.read<Va>(scratch_out);

    raster::State rdesc{};
    rdesc.fill = 3;
    rdesc.cull = cull_mode;
    rdesc.depth_clip = 1;
    rdesc.scissor = 1;
    m.write(scratch_desc, rdesc);
    check(h.method(dev, 22, {scratch_desc, scratch_out}) == s_ok, "CreateRasterizerState");
    p.rs = m.read<Va>(scratch_out);

    return p;
}

void release_all(Harness& h, const PipelineObjects& p) {
    for (Va obj : {p.vs, p.ps, p.layout, p.vb, p.ib, p.cb, p.srv, p.tex, p.sampler, p.blend, p.depth, p.rs}) {
        if (obj) h.release(obj);
    }
}

// Mirrors ImGui_ImplDX11_RenderDrawData's BACKUP_DX11_STATE + SetupRenderState + Restore sequence.
struct ImGuiBackup {
    Dword scissor_count{}, viewport_count{};
    std::array<raster::Rect, 16> scissors{};
    std::array<metal::Viewport, 16> viewports{};
    Va rs{}, blend{}, depth{}, ps_srv{}, ps_sampler{}, ps{}, vs{}, gs{}, vs_cb{}, ib{}, vb{}, layout{};
    std::array<float, 4> blend_factor{};
    Dword sample_mask{}, stencil_ref{}, ps_inst_count{}, vs_inst_count{}, gs_inst_count{};
    Dword topology{}, ib_format{}, ib_offset{}, vb_stride{}, vb_offset{};
};

ImGuiBackup run_imgui_backup(Harness& h, Va ctx) {
    auto& m = h.memory;
    ImGuiBackup b{};
    const Va cnt_va = scratch_backup;
    const Va rect_va = scratch_backup + 0x10;
    const Va vp_va = scratch_backup + 0x120;
    const Va ptr_va = scratch_backup + 0x2c0;
    const Va aux_va = scratch_backup + 0x300;
    const Va inst_va = scratch_backup + 0x340;

    m.write(cnt_va, 16u);
    check(h.method(ctx, 96, {cnt_va, rect_va}) == s_ok, "backup RSGetScissorRects");
    b.scissor_count = m.read<Dword>(cnt_va);
    m.read(rect_va, b.scissors.data(), sizeof(b.scissors));

    m.write(cnt_va, 16u);
    check(h.method(ctx, 95, {cnt_va, vp_va}) == s_ok, "backup RSGetViewports");
    b.viewport_count = m.read<Dword>(cnt_va);
    m.read(vp_va, b.viewports.data(), sizeof(b.viewports));

    check(h.method(ctx, 94, {ptr_va}) == s_ok, "backup RSGetState");
    b.rs = m.read<Va>(ptr_va);

    check(h.method(ctx, 91, {ptr_va, aux_va, aux_va + 16}) == s_ok, "backup OMGetBlendState");
    b.blend = m.read<Va>(ptr_va);
    b.blend_factor = m.read<std::array<float, 4>>(aux_va);
    b.sample_mask = m.read<Dword>(aux_va + 16);

    check(h.method(ctx, 92, {ptr_va, aux_va}) == s_ok, "backup OMGetDepthStencilState");
    b.depth = m.read<Va>(ptr_va);
    b.stencil_ref = m.read<Dword>(aux_va);

    check(h.method(ctx, 73, {0, 1, ptr_va}) == s_ok, "backup PSGetShaderResources");
    b.ps_srv = m.read<Va>(ptr_va);

    check(h.method(ctx, 75, {0, 1, ptr_va}) == s_ok, "backup PSGetSamplers");
    b.ps_sampler = m.read<Va>(ptr_va);

    m.write(cnt_va, 256u);
    check(h.method(ctx, 74, {ptr_va, inst_va, cnt_va}) == s_ok, "backup PSGetShader");
    b.ps = m.read<Va>(ptr_va);
    b.ps_inst_count = m.read<Dword>(cnt_va);

    m.write(cnt_va, 256u);
    check(h.method(ctx, 76, {ptr_va, inst_va, cnt_va}) == s_ok, "backup VSGetShader");
    b.vs = m.read<Va>(ptr_va);
    b.vs_inst_count = m.read<Dword>(cnt_va);

    check(h.method(ctx, 72, {0, 1, ptr_va}) == s_ok, "backup VSGetConstantBuffers");
    b.vs_cb = m.read<Va>(ptr_va);

    m.write(cnt_va, 256u);
    check(h.method(ctx, 82, {ptr_va, inst_va, cnt_va}) == s_ok, "backup GSGetShader");
    b.gs = m.read<Va>(ptr_va);
    b.gs_inst_count = m.read<Dword>(cnt_va);

    check(h.method(ctx, 83, {aux_va}) == s_ok, "backup IAGetPrimitiveTopology");
    b.topology = m.read<Dword>(aux_va);

    check(h.method(ctx, 80, {ptr_va, aux_va, aux_va + 4}) == s_ok, "backup IAGetIndexBuffer");
    b.ib = m.read<Va>(ptr_va);
    b.ib_format = m.read<Dword>(aux_va);
    b.ib_offset = m.read<Dword>(aux_va + 4);

    check(h.method(ctx, 79, {0, 1, ptr_va, aux_va, aux_va + 4}) == s_ok, "backup IAGetVertexBuffers");
    b.vb = m.read<Va>(ptr_va);
    b.vb_stride = m.read<Dword>(aux_va);
    b.vb_offset = m.read<Dword>(aux_va + 4);

    check(h.method(ctx, 78, {ptr_va}) == s_ok, "backup IAGetInputLayout");
    b.layout = m.read<Va>(ptr_va);

    return b;
}

void run_imgui_setup(Harness& h, Va ctx, const PipelineObjects& p) {
    auto& m = h.memory;
    const metal::Viewport vp{0, 0, 1280, 800, 0, 1};
    const raster::Rect sc{0, 0, 1280, 800};
    m.write(scratch_arr, vp);
    check(h.method(ctx, 44, {1, scratch_arr}) == s_ok, "setup RSSetViewports");
    check(h.method(ctx, 17, {p.layout}) == s_ok, "setup IASetInputLayout");
    m.write(scratch_arr, p.vb);
    m.write(scratch_arr + 8, 20u);
    m.write(scratch_arr + 12, 0u);
    check(h.method(ctx, 18, {0, 1, scratch_arr, scratch_arr + 8, scratch_arr + 12}) == s_ok,
          "setup IASetVertexBuffers");
    check(h.method(ctx, 19, {p.ib, 57, 0}) == s_ok, "setup IASetIndexBuffer");
    check(h.method(ctx, 24, {4}) == s_ok, "setup IASetPrimitiveTopology");
    check(h.method(ctx, 11, {p.vs, 0, 0}) == s_ok, "setup VSSetShader");
    m.write(scratch_arr, p.cb);
    check(h.method(ctx, 7, {0, 1, scratch_arr}) == s_ok, "setup VSSetConstantBuffers");
    check(h.method(ctx, 9, {p.ps, 0, 0}) == s_ok, "setup PSSetShader");
    m.write(scratch_arr, p.sampler);
    check(h.method(ctx, 10, {0, 1, scratch_arr}) == s_ok, "setup PSSetSamplers");
    check(h.method(ctx, 23, {0, 0, 0}) == s_ok, "setup GSSetShader(nullptr)");
    check(h.method(ctx, 60, {0, 0, 0}) == s_ok, "setup HSSetShader(nullptr)");
    check(h.method(ctx, 64, {0, 0, 0}) == s_ok, "setup DSSetShader(nullptr)");
    check(h.method(ctx, 69, {0, 0, 0}) == s_ok, "setup CSSetShader(nullptr)");
    m.write(scratch_arr, std::array<float, 4>{0, 0, 0, 0});
    check(h.method(ctx, 35, {p.blend, scratch_arr, 0xffffffffu}) == s_ok, "setup OMSetBlendState");
    check(h.method(ctx, 36, {p.depth, 0}) == s_ok, "setup OMSetDepthStencilState");
    check(h.method(ctx, 43, {p.rs}) == s_ok, "setup RSSetState");
    m.write(scratch_arr, sc);
    check(h.method(ctx, 45, {1, scratch_arr}) == s_ok, "setup RSSetScissorRects");
    m.write(scratch_arr, p.srv);
    check(h.method(ctx, 8, {0, 1, scratch_arr}) == s_ok, "setup PSSetShaderResources");
}

void run_imgui_restore(Harness& h, Va ctx, const ImGuiBackup& b) {
    auto& m = h.memory;
    const Va rect_va = scratch_backup + 0x10;
    const Va vp_va = scratch_backup + 0x120;
    const Va ptr_va = scratch_backup + 0x2c0;
    const Va aux_va = scratch_backup + 0x300;
    const Va inst_va = scratch_backup + 0x340;

    m.write(rect_va, b.scissors.data(), sizeof(b.scissors));
    check(h.method(ctx, 45, {b.scissor_count, rect_va}) == s_ok, "restore RSSetScissorRects");

    m.write(vp_va, b.viewports.data(), sizeof(b.viewports));
    check(h.method(ctx, 44, {b.viewport_count, vp_va}) == s_ok, "restore RSSetViewports");

    check(h.method(ctx, 43, {b.rs}) == s_ok, "restore RSSetState");
    if (b.rs) h.release(b.rs);

    m.write(aux_va, b.blend_factor);
    check(h.method(ctx, 35, {b.blend, aux_va, b.sample_mask}) == s_ok, "restore OMSetBlendState");
    if (b.blend) h.release(b.blend);

    check(h.method(ctx, 36, {b.depth, b.stencil_ref}) == s_ok, "restore OMSetDepthStencilState");
    if (b.depth) h.release(b.depth);

    m.write(ptr_va, b.ps_srv);
    check(h.method(ctx, 8, {0, 1, ptr_va}) == s_ok, "restore PSSetShaderResources");
    if (b.ps_srv) h.release(b.ps_srv);

    m.write(ptr_va, b.ps_sampler);
    check(h.method(ctx, 10, {0, 1, ptr_va}) == s_ok, "restore PSSetSamplers");
    if (b.ps_sampler) h.release(b.ps_sampler);

    check(h.method(ctx, 9, {b.ps, inst_va, b.ps_inst_count}) == s_ok, "restore PSSetShader");
    if (b.ps) h.release(b.ps);

    check(h.method(ctx, 11, {b.vs, inst_va, b.vs_inst_count}) == s_ok, "restore VSSetShader");
    if (b.vs) h.release(b.vs);

    m.write(ptr_va, b.vs_cb);
    check(h.method(ctx, 7, {0, 1, ptr_va}) == s_ok, "restore VSSetConstantBuffers");
    if (b.vs_cb) h.release(b.vs_cb);

    check(h.method(ctx, 23, {b.gs, inst_va, b.gs_inst_count}) == s_ok, "restore GSSetShader");
    if (b.gs) h.release(b.gs);

    check(h.method(ctx, 24, {b.topology}) == s_ok, "restore IASetPrimitiveTopology");

    check(h.method(ctx, 19, {b.ib, b.ib_format, b.ib_offset}) == s_ok, "restore IASetIndexBuffer");
    if (b.ib) h.release(b.ib);

    m.write(ptr_va, b.vb);
    m.write(aux_va, b.vb_stride);
    m.write(aux_va + 4, b.vb_offset);
    check(h.method(ctx, 18, {0, 1, ptr_va, aux_va, aux_va + 4}) == s_ok, "restore IASetVertexBuffers");
    if (b.vb) h.release(b.vb);

    check(h.method(ctx, 17, {b.layout}) == s_ok, "restore IASetInputLayout");
    if (b.layout) h.release(b.layout);
}

void test_imgui_backup_setup_restore(Harness& h) {
    auto& m = h.memory;
    check(h.service("D3D11CreateDevice", {0, 1, 0, 0, 0, 0, 7, scratch_out, 0, scratch_out + 8}) == s_ok,
          "device creation failed");
    const Va dev = m.read<Va>(scratch_out);
    const Va ctx = m.read<Va>(scratch_out + 8);

    const auto imgui = create_pipeline_objects(h, dev, 0.0f, 1, true, 8);
    const auto app = create_pipeline_objects(h, dev, 4.0f, 3, false, 2);

    // Round-trip 1: Empty initial context (matches example_dx11.cpp frame 1).
    {
        const auto backed = run_imgui_backup(h, ctx);
        check(backed.scissor_count == 0 && backed.viewport_count == 0 &&
              backed.ps_inst_count == 0 && backed.vs_inst_count == 0 && backed.gs_inst_count == 0 &&
              !backed.rs && !backed.blend && !backed.depth && !backed.ps_srv && !backed.ps_sampler &&
              !backed.ps && !backed.vs && !backed.gs && !backed.vs_cb && !backed.ib && !backed.vb &&
              !backed.layout && backed.topology == 0 && backed.sample_mask == 0xffffffffu &&
              backed.blend_factor == std::array<float, 4>{1, 1, 1, 1},
              "empty backup did not match default D3D11 state");
        run_imgui_setup(h, ctx, imgui);
        run_imgui_restore(h, ctx, backed);

        // Verify everything is cleanly restored to empty initial state and ImGui objects kept refcount 1.
        const auto after = run_imgui_backup(h, ctx);
        check(after.scissor_count == 0 && after.viewport_count == 0 &&
              !after.rs && !after.blend && !after.depth && !after.ps_srv && !after.ps_sampler &&
              !after.ps && !after.vs && !after.gs && !after.vs_cb && !after.ib && !after.vb &&
              !after.layout && after.topology == 0 && after.sample_mask == 0xffffffffu,
              "empty restore left stale bindings");
        check(h.ref_count(imgui.vs) == 1 && h.ref_count(imgui.ps) == 1 && h.ref_count(imgui.rs) == 1 &&
              h.ref_count(imgui.vb) == 1 && h.ref_count(imgui.ib) == 1 && h.ref_count(imgui.srv) == 1,
              "empty restore leaked COM references on ImGui objects");
    }

    // Round-trip 2: Populated app state where the context owns the SOLE reference to app objects.
    {
        const metal::Viewport app_vp{12, 34, 512, 256, 0.25f, 0.75f};
        const raster::Rect app_sc{5, 6, 120, 90};
        const std::array<float, 4> app_factor{0.25f, 0.5f, 0.75f, 1.0f};
        m.write(scratch_arr, app_vp);
        check(h.method(ctx, 44, {1, scratch_arr}) == s_ok, "app RSSetViewports");
        m.write(scratch_arr, app_sc);
        check(h.method(ctx, 45, {1, scratch_arr}) == s_ok, "app RSSetScissorRects");
        check(h.method(ctx, 43, {app.rs}) == s_ok, "app RSSetState");
        m.write(scratch_arr, app_factor);
        check(h.method(ctx, 35, {app.blend, scratch_arr, 0x55aau}) == s_ok, "app OMSetBlendState");
        check(h.method(ctx, 36, {app.depth, 42u}) == s_ok, "app OMSetDepthStencilState");
        m.write(scratch_arr, app.srv);
        check(h.method(ctx, 8, {0, 1, scratch_arr}) == s_ok, "app PSSetShaderResources");
        m.write(scratch_arr, app.sampler);
        check(h.method(ctx, 10, {0, 1, scratch_arr}) == s_ok, "app PSSetSamplers");
        check(h.method(ctx, 9, {app.ps, 0, 0}) == s_ok, "app PSSetShader");
        check(h.method(ctx, 11, {app.vs, 0, 0}) == s_ok, "app VSSetShader");
        m.write(scratch_arr, app.cb);
        check(h.method(ctx, 7, {0, 1, scratch_arr}) == s_ok, "app VSSetConstantBuffers");
        check(h.method(ctx, 24, {5}) == s_ok, "app IASetPrimitiveTopology");
        check(h.method(ctx, 19, {app.ib, 42, 8}) == s_ok, "app IASetIndexBuffer");
        m.write(scratch_arr, app.vb);
        m.write(scratch_arr + 8, 32u);
        m.write(scratch_arr + 12, 16u);
        check(h.method(ctx, 18, {0, 1, scratch_arr, scratch_arr + 8, scratch_arr + 12}) == s_ok,
              "app IASetVertexBuffers");
        check(h.method(ctx, 17, {app.layout}) == s_ok, "app IASetInputLayout");

        // Drop caller's own references to all app objects; context holds the sole reference to each.
        release_all(h, app);
        check(h.ref_count(app.vs) == 1 && h.ref_count(app.ps) == 1 && h.ref_count(app.rs) == 1 &&
              h.ref_count(app.blend) == 1 && h.ref_count(app.depth) == 1 && h.ref_count(app.srv) == 1 &&
              h.ref_count(app.sampler) == 1 && h.ref_count(app.cb) == 1 && h.ref_count(app.ib) == 1 &&
              h.ref_count(app.vb) == 1 && h.ref_count(app.layout) == 1,
              "context does not hold sole reference to app objects");

        // Full ImGui backup -> setup -> restore.
        const auto backed = run_imgui_backup(h, ctx);
        check(backed.viewport_count == 1 && backed.scissor_count == 1 &&
              backed.vs == app.vs && backed.ps == app.ps && !backed.gs &&
              backed.rs == app.rs && backed.blend == app.blend && backed.depth == app.depth &&
              backed.ps_srv == app.srv && backed.ps_sampler == app.sampler && backed.vs_cb == app.cb &&
              backed.ib == app.ib && backed.vb == app.vb && backed.layout == app.layout,
              "populated backup mismatch");
        run_imgui_setup(h, ctx, imgui);
        run_imgui_restore(h, ctx, backed);

        // Re-query and verify every field and COM refcount returned identically.
        const auto verify = run_imgui_backup(h, ctx);
        check(verify.viewport_count == 1 && verify.viewports[0].left == 12 && verify.viewports[0].width == 512 &&
              verify.scissor_count == 1 && verify.scissors[0].left == 5 && verify.scissors[0].bottom == 90 &&
              verify.rs == app.rs && verify.blend == app.blend && verify.blend_factor == app_factor &&
              verify.sample_mask == 0x55aau && verify.depth == app.depth && verify.stencil_ref == 42u &&
              verify.ps_srv == app.srv && verify.ps_sampler == app.sampler && verify.ps == app.ps &&
              verify.vs == app.vs && !verify.gs && verify.vs_cb == app.cb && verify.topology == 5 &&
              verify.ib == app.ib && verify.ib_format == 42 && verify.ib_offset == 8 &&
              verify.vb == app.vb && verify.vb_stride == 32 && verify.vb_offset == 16 &&
              verify.layout == app.layout,
              "populated restore mismatch");
        run_imgui_restore(h, ctx, verify);
        check(h.ref_count(app.vs) == 1 && h.ref_count(app.ps) == 1 && h.ref_count(app.srv) == 1 &&
              h.ref_count(app.vb) == 1 && h.ref_count(app.ib) == 1 && h.ref_count(app.layout) == 1,
              "populated restore unbalanced COM refcounts");
    }

    // ClearState drops the sole references to app objects cleanly.
    check(h.method(ctx, 110) == s_ok, "ClearState failed");
    release_all(h, imgui);
    check(!h.release(ctx) && !h.release(dev), "ImGui round-trip cleanup refcounts");
    check(h.gfx.statistics().live_objects == 0, "ImGui round-trip leaked objects");
}

void test_zero_counts_null_outputs_and_fault_refcounts(Harness& h) {
    auto& m = h.memory;
    check(h.service("D3D11CreateDevice", {0, 1, 0, 0, 0, 0, 7, scratch_out, 0, scratch_out + 8}) == s_ok,
          "device creation failed");
    const Va dev = m.read<Va>(scratch_out);
    const Va ctx = m.read<Va>(scratch_out + 8);

    // Create an RTV and shaders/CB/SRV/sampler to test fault safety and null optional pointers.
    std::array<Dword, 11> rt_desc{16, 16, 1, 1, 28, 1, 0, 0, 0x20, 0, 0};
    m.write(scratch_desc, rt_desc);
    check(h.method(dev, 5, {scratch_desc, 0, scratch_out}) == s_ok, "CreateTexture2D RT");
    const Va rt = m.read<Va>(scratch_out);
    check(h.method(dev, 9, {rt, 0, scratch_out}) == s_ok, "CreateRenderTargetView");
    const Va rtv = m.read<Va>(scratch_out);
    const auto p = create_pipeline_objects(h, dev, 0.0f, 1, true, 8);

    // Bind VS, PS, CB, SRV, Sampler, RTV.
    check(h.method(ctx, 11, {p.vs, 0, 0}) == s_ok, "VSSetShader");
    check(h.method(ctx, 9, {p.ps, 0, 0}) == s_ok, "PSSetShader");
    m.write(scratch_arr, p.cb);
    check(h.method(ctx, 7, {0, 1, scratch_arr}) == s_ok, "VSSetConstantBuffers");
    m.write(scratch_arr, p.srv);
    check(h.method(ctx, 8, {0, 1, scratch_arr}) == s_ok, "PSSetShaderResources");
    m.write(scratch_arr, p.sampler);
    check(h.method(ctx, 10, {0, 1, scratch_arr}) == s_ok, "PSSetSamplers");
    m.write(scratch_arr, rtv);
    check(h.method(ctx, 33, {1, scratch_arr, 0}) == s_ok, "OMSetRenderTargets");

    // Unused zero counts never touch non-null/unmapped array pointers.
    check(h.method(ctx, 7, {0, 0, unmapped}) == s_ok, "VSSetConstantBuffers count=0");
    check(h.method(ctx, 72, {0, 0, unmapped}) == s_ok, "VSGetConstantBuffers count=0");
    check(h.method(ctx, 8, {0, 0, unmapped}) == s_ok, "PSSetShaderResources count=0");
    check(h.method(ctx, 73, {0, 0, unmapped}) == s_ok, "PSGetShaderResources count=0");
    check(h.method(ctx, 10, {0, 0, unmapped}) == s_ok, "PSSetSamplers count=0");
    check(h.method(ctx, 75, {0, 0, unmapped}) == s_ok, "PSGetSamplers count=0");
    check(h.method(ctx, 18, {0, 0, unmapped, unmapped, unmapped}) == s_ok, "IASetVertexBuffers count=0");
    check(h.method(ctx, 79, {0, 0, unmapped, unmapped, unmapped}) == s_ok, "IAGetVertexBuffers count=0");
    check(h.method(ctx, 89, {0, unmapped, 0}) == s_ok, "OMGetRenderTargets count=0");

    // Optional null output arrays on shader_bindings Get do not fault or leak refcounts.
    const Dword cb_refs = h.ref_count(p.cb);
    const Dword srv_refs = h.ref_count(p.srv);
    const Dword smp_refs = h.ref_count(p.sampler);
    check(h.method(ctx, 72, {0, 1, 0}) == s_ok && h.ref_count(p.cb) == cb_refs,
          "VSGetConstantBuffers(nullptr) leaked ref");
    check(h.method(ctx, 73, {0, 1, 0}) == s_ok && h.ref_count(p.srv) == srv_refs,
          "PSGetShaderResources(nullptr) leaked ref");
    check(h.method(ctx, 75, {0, 1, 0}) == s_ok && h.ref_count(p.sampler) == smp_refs,
          "PSGetSamplers(nullptr) leaked ref");

    // Faulting GetShader on unmapped pNumClassInstances must NOT leak a COM reference on bound VS/PS.
    const Dword vs_refs = h.ref_count(p.vs);
    const Dword ps_refs = h.ref_count(p.ps);
    check(h.method(ctx, 76, {scratch_out, 0, unmapped}) == bad_pointer && h.ref_count(p.vs) == vs_refs,
          "VSGetShader fault leaked VS ref");
    check(h.method(ctx, 74, {scratch_out, 0, unmapped}) == bad_pointer && h.ref_count(p.ps) == ps_refs,
          "PSGetShader fault leaked PS ref");

    // Faulting OMGetRenderTargets on unmapped ppDepthStencilView must NOT leak a COM reference on bound RTV.
    const Dword rtv_refs = h.ref_count(rtv);
    check(h.method(ctx, 89, {1, scratch_out, unmapped}) == bad_pointer && h.ref_count(rtv) == rtv_refs,
          "OMGetRenderTargets fault leaked RTV ref");

    // OMSetRenderTargets(1, nullptr, nullptr) cleanly unbinds color targets; count=0 with unmapped ptr also unbinds.
    check(h.method(ctx, 33, {1, 0, 0}) == s_ok, "OMSetRenderTargets(1, nullptr, nullptr) failed");
    check(h.ref_count(rtv) == rtv_refs - 1, "OMSetRenderTargets(1, nullptr, nullptr) did not unbind RTV");
    m.write(scratch_arr, rtv);
    check(h.method(ctx, 33, {1, scratch_arr, 0}) == s_ok, "re-bind RTV");
    check(h.method(ctx, 33, {0, unmapped, 0}) == s_ok, "OMSetRenderTargets(0, unmapped, nullptr) failed");
    check(h.ref_count(rtv) == rtv_refs - 1, "OMSetRenderTargets(0) did not unbind RTV");

    check(h.method(ctx, 110) == s_ok, "ClearState failed");
    release_all(h, p);
    check(!h.release(rtv) && !h.release(rt) && !h.release(ctx) && !h.release(dev),
          "fault/null test cleanup refcounts");
    check(h.gfx.statistics().live_objects == 0, "fault/null test leaked objects");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    {
        Harness h;
        test_swap_chain_allow_mode_switch(h);
        test_vtable_slots_and_unsupported_shaders(h);
        test_viewports_and_scissors(h);
        test_imgui_backup_setup_restore(h);
        test_zero_counts_null_outputs_and_fault_refcounts(h);
    }
    std::printf("d3d11_state_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "d3d11_state_tests: %s\n", e.what());
    return 1;
}
