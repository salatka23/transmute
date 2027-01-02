#include "win64/abi/call.hpp"
#include "win64/graphics/graphics.hpp"
#include "win64/graphics/raster.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace transmute::win64;

namespace {

using Dword = std::uint32_t;
using Name = std::string_view;

constexpr Va arena_base = 0x10000, arena_size = 0x10000;
constexpr Va unmapped = 0x30000, straddling = arena_base + arena_size - 1;
constexpr Va scratch_out = 0x10000, scratch_desc = 0x11000, scratch_arr = 0x12000, scratch_code = 0x14000;
constexpr Va scratch_str = 0x16000, scratch_backup = 0x17000;
constexpr Va garbage = 0xdeadbeefcafebabe;

constexpr Dword s_ok = 0, s_false = 1;
constexpr Dword invalid = 0x80070057, no_interface = 0x80004002, bad_pointer = 0x80004003;
constexpr Dword unsupported = 0x887a0004, invalid_call = 0x887a0001;
constexpr Dword sdk10 = 29, sdk10_1 = 0x20, level_10_0 = 0xa000, level_10_1 = 0xa100;
constexpr Dword rgba8 = 28, d32_float = 40, r16_uint = 57, r32_uint = 42;
constexpr Dword map_read = 1, map_write_discard = 4, map_no_overwrite = 5;

struct Guid {
    Dword first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> last;
};
// The IIDs of d3d10.h numbered within one family.
constexpr Guid numbered(Dword first) { return {first, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}}; }
constexpr Guid iid_unknown{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid iid_child = numbered(0x9b7e4c00), iid_resource = numbered(0x9b7e4c01), iid_buffer = numbered(0x9b7e4c02);
constexpr Guid iid_texture2d = numbered(0x9b7e4c04), iid_srv = numbered(0x9b7e4c07), iid_rtv = numbered(0x9b7e4c08);
constexpr Guid iid_dsv = numbered(0x9b7e4c09), iid_vs = numbered(0x9b7e4c0a), iid_layout = numbered(0x9b7e4c0b);
constexpr Guid iid_sampler = numbered(0x9b7e4c0c), iid_async = numbered(0x9b7e4c0d), iid_query = numbered(0x9b7e4c0e);
constexpr Guid iid_device = numbered(0x9b7e4c0f), iid_srv1 = numbered(0x9b7e4c87), iid_device1 = numbered(0x9b7e4c8f);
constexpr Guid iid_view{0xc902b03f, 0x60a7, 0x49ba, {0x99, 0x36, 0x2a, 0x3a, 0xb3, 0x7a, 0x7e, 0x33}};
constexpr Guid iid_ps{0x4968b601, 0x9d00, 0x4cde, {0x83, 0x46, 0x8e, 0x7f, 0x67, 0x58, 0x19, 0xb6}};
constexpr Guid iid_blend{0xedad8d19, 0x8a35, 0x4d6d, {0x85, 0x66, 0x2e, 0xa2, 0x76, 0xcd, 0xe1, 0x61}};
constexpr Guid iid_blend1{0xedad8d99, 0x8a35, 0x4d6d, {0x85, 0x66, 0x2e, 0xa2, 0x76, 0xcd, 0xe1, 0x61}};
constexpr Guid iid_depth{0x2b4b1cc8, 0xa4ad, 0x41f8, {0x83, 0x22, 0xca, 0x86, 0xfc, 0x3e, 0xc6, 0x75}};
constexpr Guid iid_raster{0xa2a07292, 0x89af, 0x4345, {0xbe, 0x2e, 0xc5, 0x3d, 0x9f, 0xbb, 0x6e, 0x9f}};
constexpr Guid iid_dxgi_device{0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
constexpr Guid iid_dxgi_adapter{0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};
constexpr Guid iid_dxgi_factory{0x7b7166ec, 0x21c7, 0x44ae, {0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69}};
constexpr Guid iid_device11{0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
constexpr Guid iid_texture11{0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};

struct ChainDesc {
    Dword width{}, height{}, numerator{60}, denominator{1}, format{rgba8}, scanline{}, scaling{};
    Dword samples{1}, quality{}, usage{0x20}, buffers{2}, pad{};
    Va window{};
    Dword windowed{1}, effect{}, flags{2}, tail{};
};
struct TextureDesc {
    Dword width{}, height{}, mips{1}, layers{1}, format{rgba8}, samples{1}, quality{}, usage{}, bind{}, cpu{}, misc{};
    bool operator==(const TextureDesc&) const = default;
};
struct BufferDesc {
    Dword size{}, usage{}, bind{}, cpu{}, misc{};
    bool operator==(const BufferDesc&) const = default;
};
struct InputElement {
    Va name{};
    Dword index{}, format{}, slot{}, offset{}, classification{}, step{};
};
struct Viewport {
    std::int32_t left{}, top{};
    Dword width{}, height{};
    float near_z{}, far_z{};
    bool operator==(const Viewport&) const = default;
};
struct BlendDesc {
    Dword coverage{};
    std::array<Dword, 8> enabled{};
    Dword source{}, destination{}, operation{}, alpha_source{}, alpha_destination{}, alpha_operation{};
    std::array<std::uint8_t, 8> mask{};
    bool operator==(const BlendDesc&) const = default;
};
struct BlendTarget {
    Dword enabled{}, source{}, destination{}, operation{}, alpha_source{}, alpha_destination{}, alpha_operation{};
    std::uint8_t mask{};
    std::array<std::uint8_t, 3> pad{};
};
struct BlendDesc1 {
    Dword coverage{}, independent{};
    std::array<BlendTarget, 8> targets{};
};
struct SamplerDesc {
    Dword filter{0x15}, u{3}, v{3}, w{3};
    float bias{};
    Dword anisotropy{}, comparison{8};
    std::array<float, 4> border{};
    float minimum{}, maximum{};
};
struct MappedTexture {
    Va data{};
    Dword pitch{}, pad{};
};
static_assert(sizeof(ChainDesc) == 72 && sizeof(TextureDesc) == 44 && sizeof(BufferDesc) == 20);
static_assert(sizeof(InputElement) == 32 && sizeof(Viewport) == 24 && sizeof(SamplerDesc) == 52);
static_assert(sizeof(BlendDesc) == 68 && offsetof(BlendDesc, source) == 36 && offsetof(BlendDesc, mask) == 60);
static_assert(sizeof(BlendDesc1) == 264 && sizeof(MappedTexture) == 16);

// Vtables in the order of the Windows SDK (d3d10.h, d3d10_1.h). A leading
// '-' marks a method that is registered by its interface and slot number.
constexpr Name device_slots[] = {
    "QueryInterface", "AddRef", "Release",
    "VSSetConstantBuffers", "PSSetShaderResources", "PSSetShader", "PSSetSamplers", "VSSetShader", "DrawIndexed",
    "Draw", "PSSetConstantBuffers", "IASetInputLayout", "IASetVertexBuffers", "IASetIndexBuffer",
    "DrawIndexedInstanced", "DrawInstanced", "GSSetConstantBuffers", "GSSetShader", "IASetPrimitiveTopology",
    "VSSetShaderResources", "VSSetSamplers", "SetPredication", "GSSetShaderResources", "GSSetSamplers",
    "OMSetRenderTargets", "OMSetBlendState", "OMSetDepthStencilState", "-SOSetTargets", "-DrawAuto", "RSSetState",
    "RSSetViewports", "RSSetScissorRects", "CopySubresourceRegion", "CopyResource", "UpdateSubresource",
    "ClearRenderTargetView", "ClearDepthStencilView", "GenerateMips", "-ResolveSubresource", "VSGetConstantBuffers",
    "PSGetShaderResources", "PSGetShader", "PSGetSamplers", "VSGetShader", "PSGetConstantBuffers",
    "IAGetInputLayout", "IAGetVertexBuffers", "IAGetIndexBuffer", "GSGetConstantBuffers", "GSGetShader",
    "IAGetPrimitiveTopology", "VSGetShaderResources", "VSGetSamplers", "GetPredication", "GSGetShaderResources",
    "GSGetSamplers", "OMGetRenderTargets", "OMGetBlendState", "OMGetDepthStencilState", "-SOGetTargets",
    "RSGetState", "RSGetViewports", "RSGetScissorRects", "GetDeviceRemovedReason", "-SetExceptionMode",
    "-GetExceptionMode", "-GetPrivateData", "-SetPrivateData", "-SetPrivateDataInterface", "ClearState", "Flush",
    "CreateBuffer", "-CreateTexture1D", "CreateTexture2D", "-CreateTexture3D", "CreateShaderResourceView",
    "CreateRenderTargetView", "CreateDepthStencilView", "CreateInputLayout", "CreateVertexShader",
    "-CreateGeometryShader", "-CreateGeometryShaderWithStreamOutput", "CreatePixelShader", "CreateBlendState",
    "CreateDepthStencilState", "CreateRasterizerState", "CreateSamplerState", "CreateQuery", "CreatePredicate",
    "-CreateCounter", "CheckFormatSupport", "CheckMultisampleQualityLevels", "-CheckCounterInfo", "-CheckCounter",
    "GetCreationFlags", "-OpenSharedResource", "-SetTextFilterSize", "-GetTextFilterSize",
    "CreateShaderResourceView1", "CreateBlendState1", "GetFeatureLevel"
};
static_assert(std::size(device_slots) == 101);
constexpr Name child_slots[] = {
    "QueryInterface", "AddRef", "Release", "GetDevice", "-GetPrivateData", "-SetPrivateData", "-SetPrivateDataInterface"
};
constexpr unsigned get_device = 3, get_type = 7, resource_map = 10, resource_unmap = 11, resource_desc = 12;
constexpr unsigned get_resource = 7, view_desc = 8, view_desc1 = 9, state_desc = 7, state_desc1 = 8;

void check(bool valid, const std::string& message) {
    if (!valid) throw std::runtime_error(message);
}

template<class Fn>
void expect_throw(Fn&& fn, Name expected, const std::string& message) {
    try {
        fn();
    } catch (const std::runtime_error& e) {
        check(Name(e.what()).find(expected) != Name::npos, message + " (unexpected error: " + e.what() + ")");
        return;
    }
    throw std::runtime_error(message + " (did not throw)");
}

// SM4: mov o0.xyzw (SV_Position), v0.xyzw (POSITION).
constexpr Dword vertex_shader[] = {
    0x43425844, 0, 0, 0, 0, 1, 216, 3, 44, 96, 148,
    0x4e475349, 44, 1, 8, 32, 0, 0, 3, 0, 0xf0f, 0x49534f50, 0x4e4f4954, 0,
    0x4e47534f, 44, 1, 8, 32, 0, 1, 3, 0, 15, 0x505f5653, 0x7469736f, 0x6e6f69,
    0x52444853, 60, 0x10040, 15, 0x0300005f, 0x1010f2, 0, 0x04000067, 0x1020f2, 0, 1,
    0x05000036, 0x1020f2, 0, 0x101e46, 0, 0x0100003e
};
// SM4: mov o0.xyzw (SV_Target), l(1, 0, 0, 1).
constexpr Dword pixel_shader[] = {
    0x43425844, 0, 0, 0, 0, 1, 176, 3, 44, 60, 112,
    0x4e475349, 8, 0, 8,
    0x4e47534f, 44, 1, 8, 32, 0, 64, 3, 0, 15, 0x545f5653, 0x65677261, 0x74,
    0x52444853, 56, 0x40, 14, 0x03000065, 0x1020f2, 0,
    0x08000036, 0x1020f2, 0, 0x4002, 0x3f800000, 0, 0, 0x3f800000, 0x0100003e
};
constexpr Dword red = 0xff0000ff, blue = 0xffff0000;

struct Harness {
    Memory memory;
    VirtualMemory vm{memory};
    Graphics gfx{memory, vm};
    std::map<Va, std::string> symbols;
    std::map<std::string, std::string> libraries;
    Va window{0x12340};
    unsigned window_w{64}, window_h{48};
    std::vector<std::byte> frame;

    Harness() {
        memory.map(arena_base, arena_size, Read | Write);
        gfx.bind([&](Name library, Name name) {
            const auto token = service_base + 16 * symbols.size();
            symbols.emplace(token, std::string(name));
            libraries.emplace(std::string(name), std::string(library));
            return token;
        });
        gfx.bind_present([&](Va hwnd, unsigned& w, unsigned& h, bool, std::span<const std::byte> bytes) {
            if (hwnd != window) return false;
            w = window_w;
            h = window_h;
            if (!bytes.empty()) frame.assign(bytes.begin(), bytes.end());
            return true;
        });
    }

    Dword service(Name name, std::vector<Va> args) {
        Call c(memory, args);
        return Dword(gfx.dispatch(name, c).value());
    }

    const std::string& slot_name(Va p, unsigned slot) {
        return symbols.at(memory.read<Va>(memory.read<Va>(p) + 8 * slot));
    }

    Dword method(Va p, unsigned slot, std::vector<Va> args = {}) {
        args.insert(args.begin(), p);
        Call c(memory, args);
        const auto& name = slot_name(p, slot);
        const auto result = gfx.dispatch(name, c);
        check(result.has_value(), "unimplemented COM method " + name);
        return Dword(*result);
    }

    // A device method by its name in the table of the SDK.
    Dword device(Va dev, Name name, std::vector<Va> args = {}) {
        for (unsigned i = 0; i < std::size(device_slots); ++i)
            if (device_slots[i] == name) return method(dev, i, std::move(args));
        throw std::logic_error("no device method " + std::string(name));
    }

    Dword query(Va p, const Guid& id) {
        memory.write(scratch_str, id);
        memory.write(scratch_out, garbage);
        return method(p, 0, {scratch_str, scratch_out});
    }

    Dword release(Va p) { return method(p, 2); }
    Dword ref_count(Va p) {
        const auto count = method(p, 1);
        check(release(p) == count - 1, "AddRef and Release disagree");
        return count - 1;
    }
    Va live() { return gfx.statistics().live_objects; }

    template<class T> Va put(const T& value, Va where = scratch_desc) {
        memory.write(where, value);
        return where;
    }
    Va out() { return memory.read<Va>(scratch_out); }
    // A device method whose last argument receives the new object.
    Va create(Va dev, Name name, std::vector<Va> args) {
        memory.write(scratch_out, garbage);
        args.push_back(scratch_out);
        const auto result = device(dev, name, std::move(args));
        check(result == s_ok && out() && out() != garbage, std::string(name) + " failed");
        return out();
    }
    Va texture(Va dev, const TextureDesc& desc) { return create(dev, "CreateTexture2D", {put(desc), 0}); }
    Va buffer(Va dev, const BufferDesc& desc) { return create(dev, "CreateBuffer", {put(desc), 0}); }
};

Va create_device(Harness& h) {
    check(h.service("D3D10CreateDevice", {0, 0, 0, 0, sdk10, scratch_out}) == s_ok, "D3D10CreateDevice failed");
    return h.out();
}

struct Screen { Va dev, chain; };
Screen create_screen(Harness& h) {
    ChainDesc desc;
    desc.window = h.window;
    check(h.service("D3D10CreateDeviceAndSwapChain",
                    {0, 0, 0, 0, sdk10, h.put(desc), scratch_out + 8, scratch_out}) == s_ok,
          "D3D10CreateDeviceAndSwapChain failed");
    return {h.out(), h.memory.read<Va>(scratch_out + 8)};
}

Va back_buffer(Harness& h, Va chain) {
    check(h.method(chain, 9, {0, h.put(iid_texture2d, scratch_str), scratch_out}) == s_ok, "GetBuffer(ID3D10Texture2D)");
    return h.out();
}

// dx_readback() of scripts/imgui/examples.py for dx10.
std::vector<Dword> read_back(Harness& h, Va dev, Va source) {
    auto& m = h.memory;
    h.method(source, resource_desc, {scratch_desc});
    auto desc = m.read<TextureDesc>(scratch_desc);
    desc.usage = 3;       // STAGING
    desc.bind = desc.misc = 0;
    desc.cpu = 0x20000;   // CPU_ACCESS_READ
    const Va copy = h.texture(dev, desc);
    h.device(dev, "CopyResource", {copy, source});
    m.write(scratch_arr, std::array<Dword, 4>{~0u, ~0u, ~0u, 0xa5a5a5a5u});
    check(h.method(copy, resource_map, {0, map_read, 0, scratch_arr}) == s_ok, "ID3D10Texture2D::Map for reading");
    const auto mapped = m.read<MappedTexture>(scratch_arr);
    check(mapped.data && mapped.pitch >= desc.width * 4 && mapped.pad == 0xa5a5a5a5u,
          "D3D10_MAPPED_TEXTURE2D has an address and a row pitch only");
    std::vector<Dword> pixels(Va{desc.width} * desc.height);
    for (Dword y = 0; y < desc.height; ++y)
        m.read(mapped.data + Va{y} * mapped.pitch, pixels.data() + Va{y} * desc.width, desc.width * 4);
    h.method(copy, resource_unmap, {0});
    check(!h.release(copy), "staging texture leaked");
    return pixels;
}

void test_exports_and_creation(Harness& h) {
    auto& m = h.memory;
    check(Graphics::owner("D3D10CreateDevice") == "d3d10.dll" &&
          Graphics::owner("D3D10CreateDeviceAndSwapChain") == "d3d10.dll" &&
          Graphics::owner("D3D10CreateDevice1") == "d3d10_1.dll" &&
          Graphics::owner("D3D10CreateDeviceAndSwapChain1") == "d3d10_1.dll" &&
          Graphics::owner("D3D11CreateDevice") == "d3d11.dll", "exporting DLL");
    for (Name name : {"D3D10CreateDevice", "D3D10CreateDeviceAndSwapChain", "D3D10CreateDevice1",
                      "D3D10CreateDeviceAndSwapChain1"})
        check(Graphics::supports(name), "missing export " + std::string(name));
    check(!Graphics::supports("D3D10CreateBlob") && !Graphics::supports("D3D10.Device.Draw"), "unexpected export");

    auto refused = [&](Name name, std::vector<Va> args, Dword expected, const char* what) {
        m.write(scratch_out, garbage);
        check(h.service(name, std::move(args)) == expected && !h.out() && !h.live(), what);
    };
    refused("D3D10CreateDevice", {0, 0, 0, 0, 7, scratch_out}, invalid, "D3D11_SDK_VERSION accepted");
    refused("D3D10CreateDevice", {0, 0, 0, 0, sdk10_1, scratch_out}, invalid, "D3D10_1_SDK_VERSION accepted");
    refused("D3D10CreateDevice1", {0, 0, 0, 0, level_10_1, sdk10, scratch_out}, invalid, "D3D10_SDK_VERSION accepted");
    refused("D3D10CreateDevice1", {0, 0, 0, 0, 0x9300, sdk10_1, scratch_out}, unsupported, "feature level 9_3 accepted");
    for (Dword driver : {1u, 2u, 3u, 5u}) // REFERENCE, NULL, SOFTWARE, WARP
        refused("D3D10CreateDevice", {0, driver, 0, 0, sdk10, scratch_out}, unsupported, "non-hardware driver accepted");
    check(h.service("D3D10CreateDevice", {0, 0, 0, 0, sdk10, unmapped}) == bad_pointer && !h.live(),
          "unmapped device output leaked");

    // A swap chain that cannot be created leaves no device behind.
    ChainDesc bad;
    bad.window = h.window + 1;
    m.write(scratch_out + 8, garbage);
    refused("D3D10CreateDeviceAndSwapChain", {0, 0, 0, 0, sdk10, h.put(bad), scratch_out + 8, scratch_out},
            invalid_call, "swap chain for an unknown window");
    check(!m.read<Va>(scratch_out + 8), "failed swap chain output not cleared");

    Va dev = create_device(h);
    check(h.device(dev, "GetFeatureLevel") == level_10_0 && !h.device(dev, "GetCreationFlags") &&
          h.device(dev, "GetDeviceRemovedReason") == s_ok, "Direct3D 10.0 device properties");
    check(!h.release(dev) && !h.live(), "device leaked");

    for (Dword level : {level_10_0, level_10_1}) {
        check(h.service("D3D10CreateDevice1", {0, 0, 0, 0x20, level, sdk10_1, scratch_out}) == s_ok, "D3D10CreateDevice1");
        dev = h.out();
        check(h.device(dev, "GetFeatureLevel") == level && h.device(dev, "GetCreationFlags") == 0x20,
              "Direct3D 10.1 device properties");
        check(!h.release(dev) && !h.live(), "10.1 device leaked");
    }

    ChainDesc desc;
    desc.window = h.window;
    check(h.service("D3D10CreateDeviceAndSwapChain1", {0, 0, 0, 0, level_10_1, sdk10_1, h.put(desc), scratch_out + 8,
                                                       scratch_out}) == s_ok, "D3D10CreateDeviceAndSwapChain1");
    dev = h.out();
    check(!h.release(m.read<Va>(scratch_out + 8)) && !h.release(dev) && !h.live(), "10.1 swap chain leaked");

    // An explicit adapter goes with the hardware driver type here, not UNKNOWN.
    check(h.service("CreateDXGIFactory", {h.put(iid_dxgi_factory), scratch_out}) == s_ok, "CreateDXGIFactory");
    const Va factory = h.out();
    check(h.method(factory, 7, {0, scratch_out}) == s_ok, "EnumAdapters");
    const Va adapter = h.out();
    check(h.service("D3D10CreateDevice", {adapter, 1, 0, 0, sdk10, scratch_out}) == invalid && !h.out(),
          "adapter with the reference driver");
    check(h.service("D3D10CreateDevice", {adapter, 0, 0, 0, sdk10, scratch_out}) == s_ok, "device on an adapter");
    dev = h.out();
    // Secondary ImGui viewports create their swap chains this way.
    check(h.method(factory, 10, {dev, h.put(desc), scratch_out}) == s_ok, "IDXGIFactory::CreateSwapChain");
    const Va chain = h.out();
    check(!h.release(chain) && !h.release(dev), "device on an adapter leaked");
    h.release(adapter);
    h.release(factory);
    check(!h.live(), "explicit adapter leaked objects");
}

template<std::size_t N>
void check_vtable(Harness& h, Va object, const std::string& type, std::span<const Name> base, const Name (&own)[N]) {
    std::vector<Name> names(base.begin(), base.end());
    for (auto name : own) if (!name.empty()) names.push_back(name);
    for (unsigned i = 0; i < names.size(); ++i) {
        const auto expected = names[i].starts_with('-') ? "ID3D10" + type + ".slot" + std::to_string(i)
                                                        : "D3D10." + type + "." + std::string(names[i]);
        check(h.slot_name(object, i) == expected, "slot " + std::to_string(i) + " is " + h.slot_name(object, i) +
                                                  ", not " + expected);
        check(h.libraries.at(expected) == "d3d10.dll", expected + " belongs to another DLL");
    }
}

// IUnknown, the given interfaces and the device; nothing of Direct3D 11.
void check_identity(Harness& h, Va dev, Va object, std::initializer_list<Guid> ids, const std::string& what) {
    const auto references = h.ref_count(object), device_references = h.ref_count(dev);
    for (const auto& id : ids) {
        check(h.query(object, id) == s_ok && h.out() == object, what + " lacks an interface");
        check(h.release(object) == references, what + " QueryInterface reference");
    }
    for (const auto& id : {iid_device11, iid_texture11, iid_device, Guid{}})
        check(h.query(object, id) == no_interface && !h.out(), what + " has a foreign interface");
    check(h.method(object, 0, {scratch_str, 0}) == bad_pointer, what + " QueryInterface without an output");
    h.method(object, get_device, {scratch_out});
    check(h.out() == dev && h.ref_count(dev) == device_references + 1, what + " GetDevice");
    h.release(dev);
}

struct Pipeline { Va vs, ps, layout, vb, ib, cb, tex, srv, sampler, blend, depth, rs; };

// The objects of ImGui_ImplDX10_CreateDeviceObjects and a font texture. A
// second set with other parameters stands for the application's state.
Pipeline create_pipeline(Harness& h, Va dev, bool imgui) {
    auto& m = h.memory;
    Pipeline p{};
    m.write(scratch_code, vertex_shader);
    p.vs = h.create(dev, "CreateVertexShader", {scratch_code, sizeof(vertex_shader)});
    m.write(scratch_str, std::array<char, 9>{"POSITION"});
    p.layout = h.create(dev, "CreateInputLayout", {h.put(InputElement{scratch_str, 0, 2, 0, 0, 0, 0}), 1, scratch_code,
                                                   sizeof(vertex_shader)});
    m.write(scratch_code, pixel_shader);
    p.ps = h.create(dev, "CreatePixelShader", {scratch_code, sizeof(pixel_shader)});
    p.vb = h.buffer(dev, {64, 2, 1, 0x10000, 0});
    p.ib = h.buffer(dev, {64, 2, 2, 0x10000, 0});
    p.cb = h.buffer(dev, {64, 2, 4, 0x10000, 0});
    p.tex = h.texture(dev, {.width = 4, .height = 4, .bind = 8});
    p.srv = h.create(dev, "CreateShaderResourceView", {p.tex, h.put(std::array<Dword, 6>{rgba8, 4, 0, 1}), });
    SamplerDesc sampler;
    sampler.maximum = imgui ? 0.0f : 4.0f;
    p.sampler = h.create(dev, "CreateSamplerState", {h.put(sampler)});
    BlendDesc blend{0, {Dword(imgui)}, 5, 6, 1, 2, 6, 1, {0xf}};
    p.blend = h.create(dev, "CreateBlendState", {h.put(blend)});
    raster::Depth depth{};
    depth.write = 1;
    depth.compare = imgui ? 8 : 2;
    depth.front = depth.back = {1, 1, 1, 8};
    p.depth = h.create(dev, "CreateDepthStencilState", {h.put(depth)});
    raster::State rs{};
    rs.fill = 3;
    rs.cull = imgui ? 1 : 3;
    rs.depth_clip = rs.scissor = 1;
    p.rs = h.create(dev, "CreateRasterizerState", {h.put(rs)});
    return p;
}

void release_pipeline(Harness& h, const Pipeline& p) {
    for (Va object : {p.vs, p.ps, p.layout, p.vb, p.ib, p.cb, p.srv, p.tex, p.sampler, p.blend, p.depth, p.rs})
        check(!h.release(object), "pipeline object leaked");
}

void test_vtables_and_interfaces(Harness& h) {
    auto& m = h.memory;
    const Va dev = create_device(h);
    const auto p = create_pipeline(h, dev, true);
    const Va target = h.texture(dev, {.width = 16, .height = 16, .bind = 0x20});
    const Va rtv = h.create(dev, "CreateRenderTargetView", {target, 0});
    const Va zbuffer = h.texture(dev, {.width = 16, .height = 16, .format = d32_float, .bind = 0x40});
    const Va dsv = h.create(dev, "CreateDepthStencilView", {zbuffer, 0});
    const Va query = h.create(dev, "CreateQuery", {h.put(std::array<Dword, 2>{})});

    const std::span<const Name> none, child(child_slots);
    check_vtable(h, dev, "Device", none, device_slots);
    constexpr Name resource_slots[] = {
        "GetType", "-SetEvictionPriority", "-GetEvictionPriority", "Map", "Unmap", "GetDesc"
    };
    check_vtable(h, p.vb, "Buffer", child, resource_slots);
    check_vtable(h, p.tex, "Texture2D", child, resource_slots);
    check_vtable(h, p.srv, "ShaderResourceView", child, {"GetResource", "GetDesc", "GetDesc1"});
    check_vtable(h, rtv, "RenderTargetView", child, {"GetResource", "GetDesc"});
    check_vtable(h, dsv, "DepthStencilView", child, {"GetResource", "GetDesc"});
    check_vtable(h, p.vs, "VertexShader", child, {""});
    check_vtable(h, p.ps, "PixelShader", child, {""});
    check_vtable(h, p.layout, "InputLayout", child, {""});
    check_vtable(h, p.sampler, "SamplerState", child, {"GetDesc"});
    check_vtable(h, p.blend, "BlendState", child, {"GetDesc", "GetDesc1"});
    check_vtable(h, p.depth, "DepthStencilState", child, {"GetDesc"});
    check_vtable(h, p.rs, "RasterizerState", child, {"GetDesc"});
    constexpr Name query_slots[] = {"Begin", "End", "GetData", "GetDataSize", "GetDesc"};
    check_vtable(h, query, "Query", child, query_slots);
    // Occlusion predicates need a GPU that counts visible samples.
    if (h.device(dev, "CreatePredicate", {h.put(std::array<Dword, 2>{5, 0}), scratch_out}) != unsupported) {
        const Va predicate = h.out();
        check_vtable(h, predicate, "Predicate", child, query_slots);
        check_identity(h, dev, predicate, {iid_unknown, numbered(0x9b7e4c10), iid_query, iid_async, iid_child}, "predicate");
        h.device(dev, "SetPredication", {predicate, 1});
        m.write(scratch_arr, 0u);
        h.device(dev, "GetPredication", {scratch_out, scratch_arr});
        check(h.out() == predicate && m.read<Dword>(scratch_arr) == 1 && h.release(predicate) == 1 && !h.release(predicate),
              "bound predicate");
        h.device(dev, "GetPredication", {scratch_out, scratch_arr});
        check(!h.out(), "released predicate still bound");
    }

    check_identity(h, dev, p.vb, {iid_unknown, iid_buffer, iid_resource, iid_child}, "buffer");
    check_identity(h, dev, p.tex, {iid_unknown, iid_texture2d, iid_resource, iid_child}, "texture");
    check_identity(h, dev, p.srv, {iid_unknown, iid_srv, iid_srv1, iid_view, iid_child}, "shader resource view");
    check_identity(h, dev, rtv, {iid_unknown, iid_rtv, iid_view, iid_child}, "render target view");
    check_identity(h, dev, dsv, {iid_unknown, iid_dsv, iid_view, iid_child}, "depth stencil view");
    check_identity(h, dev, p.vs, {iid_unknown, iid_vs, iid_child}, "vertex shader");
    check_identity(h, dev, p.ps, {iid_unknown, iid_ps, iid_child}, "pixel shader");
    check_identity(h, dev, p.layout, {iid_unknown, iid_layout, iid_child}, "input layout");
    check_identity(h, dev, p.sampler, {iid_unknown, iid_sampler, iid_child}, "sampler state");
    check_identity(h, dev, p.blend, {iid_unknown, iid_blend, iid_blend1, iid_child}, "blend state");
    check_identity(h, dev, p.depth, {iid_unknown, iid_depth, iid_child}, "depth stencil state");
    check_identity(h, dev, p.rs, {iid_unknown, iid_raster, iid_child}, "rasterizer state");
    check_identity(h, dev, query, {iid_unknown, iid_query, iid_async, iid_child}, "query");

    h.method(p.vb, get_type, {scratch_out});
    check(m.read<Dword>(scratch_out) == 1, "buffer dimension");
    h.method(p.tex, get_type, {scratch_out});
    check(m.read<Dword>(scratch_out) == 3, "texture dimension");
    for (const auto& [view, resource] : std::array<std::pair<Va, Va>, 3>{{{p.srv, p.tex}, {rtv, target}, {dsv, zbuffer}}}) {
        h.method(view, get_resource, {scratch_out});
        check(h.out() == resource, "view GetResource");
        h.release(resource);
    }

    for (Va object : {query, dsv, zbuffer, rtv, target}) check(!h.release(object), "vtable test object leaked");
    release_pipeline(h, p);
    check(!h.release(dev) && !h.live(), "vtable test leaked objects");
}

// ImGui_ImplDX10_Init walks from the device to its factory.
void test_dxgi_parents(Harness& h) {
    const Va dev = create_device(h);
    for (const auto& id : {iid_unknown, iid_device, iid_device1}) {
        check(h.query(dev, id) == s_ok && h.out() == dev, "device interface");
        h.release(dev);
    }
    check(h.query(dev, iid_device11) == no_interface && h.query(dev, iid_child) == no_interface,
          "device has a foreign interface");

    check(h.query(dev, iid_dxgi_device) == s_ok, "IDXGIDevice");
    const Va dxgi = h.out();
    check(h.method(dxgi, 6, {h.put(iid_dxgi_adapter), scratch_out}) == s_ok, "IDXGIDevice::GetParent(IDXGIAdapter)");
    const Va adapter = h.out();
    check(h.method(adapter, 6, {h.put(iid_dxgi_factory), scratch_out}) == s_ok, "IDXGIAdapter::GetParent(IDXGIFactory)");
    const Va factory = h.out();
    check(h.query(dxgi, iid_device) == s_ok && h.out() == dev, "IDXGIDevice back to ID3D10Device");
    h.release(dev);
    h.release(factory);
    h.release(adapter);
    h.release(dxgi);
    check(!h.release(dev) && !h.live(), "DXGI parents leaked");
}

void test_swap_chain(Harness& h) {
    auto& m = h.memory;
    const auto screen = create_screen(h);
    const Va dev = screen.dev, chain = screen.chain;
    check(h.slot_name(chain, 9) == "D3D11.GetBuffer", "DXGI methods are shared by all versions");
    check(h.method(chain, 7, {h.put(iid_device), scratch_out}) == s_ok && h.out() == dev, "swap chain GetDevice");
    h.release(dev);
    check(h.method(chain, 9, {0, h.put(iid_texture11), scratch_out}) == no_interface && !h.out(),
          "GetBuffer(ID3D11Texture2D) on a Direct3D 10 device");
    check(h.method(chain, 9, {0, h.put(iid_resource), scratch_out}) == s_ok, "GetBuffer(ID3D10Resource)");
    h.release(h.out());

    const Va back = back_buffer(h, chain);
    check(h.slot_name(back, resource_desc) == "D3D10.Texture2D.GetDesc", "back buffer vtable");
    h.method(back, resource_desc, {scratch_desc});
    check(m.read<TextureDesc>(scratch_desc) == TextureDesc{.width = 64, .height = 48, .bind = 0x20}, "back buffer desc");
    const Va rtv = h.create(dev, "CreateRenderTargetView", {back, 0});
    h.method(rtv, view_desc, {scratch_desc});
    check(m.read<std::array<Dword, 3>>(scratch_desc) == std::array<Dword, 3>{rgba8, 4, 0}, "render target view desc");
    h.release(back);

    h.device(dev, "OMSetRenderTargets", {1, h.put(rtv, scratch_arr), 0});
    h.device(dev, "ClearRenderTargetView", {rtv, h.put(std::array<float, 4>{0, 0, 1, 1}, scratch_arr)});
    check(h.method(chain, 8, {0, 0}) == s_ok && h.frame.size() == 64 * 48 * 4, "Present");
    for (std::size_t i = 0; i < h.frame.size(); i += 4) {
        Dword pixel;
        std::memcpy(&pixel, h.frame.data() + i, 4);
        check(pixel == blue, "presented pixel");
    }

    // The sample releases its view and resizes without unbinding anything.
    check(h.method(chain, 13, {0, 32, 24, 0, 2}) == invalid_call, "ResizeBuffers with a live view");
    check(!h.release(rtv), "a bound view keeps no reference");
    check(h.method(chain, 13, {0, 32, 24, 0, 2}) == s_ok, "ResizeBuffers after releasing the bound view");
    h.device(dev, "OMGetRenderTargets", {1, scratch_out, 0});
    check(!h.out(), "released view still bound");
    const Va resized = back_buffer(h, chain);
    h.method(resized, resource_desc, {scratch_desc});
    check(m.read<TextureDesc>(scratch_desc) == TextureDesc{.width = 32, .height = 24, .bind = 0x20}, "resized back buffer");

    // At exit too, the last view goes while it is bound.
    const Va last = h.create(dev, "CreateRenderTargetView", {resized, 0});
    h.release(resized);
    h.device(dev, "OMSetRenderTargets", {1, h.put(last, scratch_arr), 0});
    check(!h.release(last) && !h.release(chain) && !h.release(dev) && !h.live(), "swap chain test leaked objects");
}

void test_descriptions(Harness& h) {
    auto& m = h.memory;
    check(h.service("D3D10CreateDevice1", {0, 0, 0, 0, level_10_1, sdk10_1, scratch_out}) == s_ok, "10.1 device");
    const Va dev = h.out(), dev10 = create_device(h);

    // Only the fields of each Direct3D 10 structure are written.
    auto guarded = [&](Va object, unsigned slot, std::size_t size) {
        std::array<std::uint8_t, 320> bytes;
        bytes.fill(0xa5);
        m.write(scratch_desc, bytes);
        h.method(object, slot, {scratch_desc});
        m.read(scratch_desc, bytes.data(), bytes.size());
        for (std::size_t i = size; i < bytes.size(); ++i) check(bytes[i] == 0xa5, "GetDesc wrote past its structure");
    };

    const BufferDesc dynamic{48, 2, 1, 0x10000, 0};
    const Va buffer = h.buffer(dev, dynamic);
    guarded(buffer, resource_desc, sizeof(BufferDesc));
    check(m.read<BufferDesc>(scratch_desc) == dynamic, "D3D10_BUFFER_DESC");
    check(!h.release(buffer), "described buffer leaked");
    // These flags are other ones in Direct3D 11: indirect arguments and raw views.
    for (Dword misc : {2u, 0x10u, 0x20u, 0x40u}) {
        m.write(scratch_out, garbage);
        check(h.device(dev, "CreateBuffer", {h.put(BufferDesc{64, 0, 1, 0, misc}), 0, scratch_out}) == unsupported &&
              !h.out(), "buffer with misc flags accepted");
    }
    m.write(scratch_out, garbage);
    check(h.device(dev, "CreateBuffer", {0, 0, scratch_out}) == invalid && !h.out(), "buffer without a description");
    check(h.device(dev, "CreateBuffer", {h.put(dynamic), 0, 0}) == s_false, "buffer validation only");

    // D3D10_BLEND_DESC: enables and masks for each target, factors for all.
    BlendDesc per_target{0, {1, 0, 1, 0, 0, 0, 0, 1}, 5, 6, 1, 2, 6, 1, {15, 7, 0, 1, 2, 4, 8, 15}};
    BlendDesc uniform{0, {}, 2, 1, 1, 2, 1, 1, {}};
    uniform.enabled.fill(1);
    uniform.mask.fill(15);
    for (Va device : {dev, dev10})
        for (const auto& desc : {per_target, uniform, BlendDesc{0, {1}, 5, 6, 1, 2, 6, 1, {15}}}) {
            const Va blend = h.create(device, "CreateBlendState", {h.put(desc)});
            guarded(blend, state_desc, sizeof(BlendDesc));
            check(m.read<BlendDesc>(scratch_desc) == desc, "D3D10_BLEND_DESC round trip");
            guarded(blend, state_desc1, sizeof(BlendDesc1));
            const auto expanded = m.read<BlendDesc1>(scratch_desc);
            check(expanded.targets[0].source == desc.source && expanded.targets[0].alpha_destination == desc.alpha_destination &&
                  expanded.targets[0].enabled == desc.enabled[0] && expanded.targets[0].mask == desc.mask[0],
                  "D3D10_BLEND_DESC1 of a 10.0 state");
            check(h.create(device, "CreateBlendState", {h.put(desc)}) == blend && h.release(blend) == 1,
                  "equal blend states are one object");
            check(!h.release(blend), "blend state leaked");
        }
    m.write(scratch_out, garbage);
    check(h.device(dev, "CreateBlendState", {0, scratch_out}) == invalid && !h.out(), "blend state without a description");
    per_target.mask[3] = 16;
    check(h.device(dev, "CreateBlendState", {h.put(per_target), scratch_out}) == invalid, "blend mask out of range");

    BlendDesc1 independent{0, 1, {}};
    for (auto& target : independent.targets) target = {1, 2, 1, 1, 2, 1, 1, 15, {}};
    independent.targets[1].source = 5;
    const Va blend1 = h.create(dev, "CreateBlendState1", {h.put(independent)});
    h.method(blend1, state_desc1, {scratch_desc});
    check(m.read<BlendDesc1>(scratch_desc).targets[1].source == 5, "D3D10_BLEND_DESC1 round trip");
    check(!h.release(blend1), "blend state 1 leaked");
    m.write(scratch_out, garbage);
    check(h.device(dev10, "CreateBlendState1", {h.put(independent), scratch_out}) == unsupported && !h.out(),
          "independent factors need feature level 10_1");

    // D3D10_DEPTH_STENCIL_VIEW_DESC has no flags between dimension and mip.
    const Va zbuffer = h.texture(dev, {.width = 8, .height = 8, .format = d32_float, .bind = 0x40});
    const std::array<Dword, 5> depth_desc{d32_float, 3, 0, garbage & 0xffffffff, 7};
    const Va dsv = h.create(dev, "CreateDepthStencilView", {zbuffer, h.put(depth_desc)});
    guarded(dsv, view_desc, sizeof(depth_desc));
    check(m.read<std::array<Dword, 3>>(scratch_desc) == std::array<Dword, 3>{d32_float, 3, 0}, "depth view desc");
    m.write(scratch_out, garbage);
    check(h.device(dev, "CreateDepthStencilView",
                   {zbuffer, h.put(std::array<Dword, 5>{d32_float, 3, 1}), scratch_out}) == invalid && !h.out(),
          "depth view of a missing mip level");
    // The depth is the fourth argument, in XMM3.
    h.device(dev, "ClearDepthStencilView", {dsv, 1, std::bit_cast<Dword>(0.25f), 0});
    expect_throw([&] { h.device(dev, "ClearDepthStencilView", {dsv, 1, std::bit_cast<Dword>(std::nanf("")), 0}); },
                 "NaN depth", "ClearDepthStencilView passes its depth on");
    check(!h.release(dsv) && !h.release(zbuffer), "depth view leaked");

    // Views and samplers share their layout with Direct3D 11.
    const Va texture = h.texture(dev, {.width = 8, .height = 8, .mips = 4, .bind = 8});
    const std::array<Dword, 6> srv_desc{rgba8, 4, 1, 2, 0, 0};
    for (Name name : {"CreateShaderResourceView", "CreateShaderResourceView1"}) {
        const Va srv = h.create(dev, name, {texture, h.put(srv_desc)});
        for (unsigned slot : {view_desc, view_desc1}) {
            guarded(srv, slot, sizeof(srv_desc));
            check(m.read<std::array<Dword, 6>>(scratch_desc) == srv_desc, "shader resource view desc");
        }
        check(!h.release(srv), "shader resource view leaked");
    }
    check(!h.release(texture), "view texture leaked");

    // An event query, the kind every GPU has.
    const Va query = h.create(dev, "CreateQuery", {h.put(std::array<Dword, 2>{})});
    check(h.method(query, 10) == 4, "GetDataSize");
    h.method(query, 8);
    m.write(scratch_arr, 0u);
    check(h.method(query, 9, {scratch_arr, 4, 0}) == s_ok && m.read<Dword>(scratch_arr) == 1, "event query data");
    check(h.method(query, 9, {scratch_arr, 8, 0}) == invalid, "query data of a wrong size");
    expect_throw([&] { h.method(query, 7); }, "event query cannot begin", "ID3D10Query::Begin reaches the query");
    guarded(query, 11, 8);
    check(!h.release(query), "query leaked");

    m.write(scratch_arr, 0u);
    check(h.device(dev, "CheckFormatSupport", {rgba8, scratch_arr}) == s_ok && (m.read<Dword>(scratch_arr) & 0x4020) == 0x4020,
          "CheckFormatSupport");
    check(h.device(dev, "CheckMultisampleQualityLevels", {rgba8, 1, scratch_arr}) == s_ok && m.read<Dword>(scratch_arr) == 1,
          "CheckMultisampleQualityLevels");

    check(!h.release(dev10) && !h.release(dev) && !h.live(), "description test leaked objects");
}

void test_viewports_and_scissors(Harness& h) {
    auto& m = h.memory;
    const Va dev = create_device(h);
    const Va count = scratch_arr, items = scratch_arr + 0x40;

    m.write(count, 99u);
    h.device(dev, "RSGetViewports", {count, 0});
    check(m.read<Dword>(count) == 0, "a new device has no viewport");

    // D3D10_VIEWPORT holds integers, with the depth range as floats.
    const Viewport viewport{-3, 7, 640, 480, 0.25f, 0.75f};
    check(h.device(dev, "RSSetViewports", {1, h.put(viewport)}) == s_ok, "RSSetViewports");
    h.device(dev, "RSGetViewports", {count, 0});
    check(m.read<Dword>(count) == 1, "viewport count");
    for (Dword requested : {1u, 16u, 64u}) {
        std::array<std::uint8_t, 18 * sizeof(Viewport)> bytes;
        bytes.fill(0xa5);
        m.write(items, bytes);
        m.write(count, requested);
        check(h.device(dev, "RSGetViewports", {count, items}) == s_ok && m.read<Dword>(count) == 1, "RSGetViewports");
        check(m.read<Viewport>(items) == viewport, "integer viewport round trip");
        m.read(items, bytes.data(), bytes.size());
        const auto written = std::min(requested, 16u) * sizeof(Viewport);
        for (std::size_t i = sizeof(Viewport); i < bytes.size(); ++i)
            check(bytes[i] == (i < written ? 0 : 0xa5), "RSGetViewports past the bound viewport");
    }
    m.write(count, 0u);
    check(h.device(dev, "RSGetViewports", {count, unmapped}) == s_ok && !m.read<Dword>(count), "RSGetViewports of none");

    // Failures change neither the state nor the count.
    for (Va bad : {Va{0}, unmapped, straddling})
        check(h.device(dev, "RSSetViewports", {1, bad}) == bad_pointer, "RSSetViewports fault");
    expect_throw([&] { h.device(dev, "RSSetViewports", {2, scratch_desc}); }, "multiple viewports", "RSSetViewports(2)");
    for (const auto& bad : {Viewport{-40000, 0, 1, 1}, Viewport{0, 40000, 1, 1}, Viewport{0, 0, ~0u, 1}})
        expect_throw([&] { h.device(dev, "RSSetViewports", {1, h.put(bad)}); }, "out of range", "viewport range");
    m.write(count, 16u);
    check(h.device(dev, "RSGetViewports", {count, unmapped}) == bad_pointer && m.read<Dword>(count) == 16,
          "RSGetViewports fault changed the count");
    check(h.device(dev, "RSGetViewports", {unmapped, items}) == bad_pointer, "RSGetViewports count fault");
    m.write(count, 1u);
    h.device(dev, "RSGetViewports", {count, items});
    check(m.read<Viewport>(items) == viewport, "failed calls changed the viewport");

    const raster::Rect scissor{-4, 8, 300, 200};
    h.device(dev, "RSSetScissorRects", {1, h.put(scissor)});
    m.write(count, 16u);
    h.device(dev, "RSGetScissorRects", {count, items});
    const auto got = m.read<raster::Rect>(items);
    check(m.read<Dword>(count) == 1 && got.left == -4 && got.top == 8 && got.right == 300 && got.bottom == 200, "scissor");

    h.device(dev, "RSSetViewports", {0, unmapped});
    h.device(dev, "RSGetViewports", {count, 0});
    check(!m.read<Dword>(count), "RSSetViewports(0) did not unbind");
    h.device(dev, "RSSetViewports", {1, h.put(viewport)});
    h.device(dev, "ClearState");
    for (Name name : {"RSGetViewports", "RSGetScissorRects"}) {
        m.write(count, 9u);
        h.device(dev, name, {count, 0});
        check(!m.read<Dword>(count), "ClearState left a viewport or scissor");
    }
    check(!h.release(dev) && !h.live(), "viewport test leaked objects");
}

void test_maps_and_copies(Harness& h) {
    auto& m = h.memory;
    const Va dev = create_device(h);

    // ID3D10Buffer::Map(type, flags, void**): the address only.
    const Va vertices = h.buffer(dev, {32, 2, 1, 0x10000, 0});
    m.write(scratch_arr, std::array<Va, 2>{garbage, garbage});
    check(h.method(vertices, resource_map, {map_write_discard, 0, scratch_arr}) == s_ok, "ID3D10Buffer::Map");
    Va data = m.read<Va>(scratch_arr);
    check(data && data != garbage && m.read<Va>(scratch_arr + 8) == garbage, "ID3D10Buffer::Map writes one pointer");
    std::array<Dword, 8> words{1, 2, 3, 4, 5, 6, 7, 8};
    m.write(data, words);
    check(h.method(vertices, resource_map, {map_write_discard, 0, scratch_arr}) == invalid_call && !m.read<Va>(scratch_arr),
          "nested Map");
    h.method(vertices, resource_unmap);
    check(h.method(vertices, resource_map, {map_no_overwrite, 0, scratch_arr}) == s_ok, "Map(WRITE_NO_OVERWRITE)");
    check(m.read<std::array<Dword, 8>>(m.read<Va>(scratch_arr)) == words, "buffer contents");
    h.method(vertices, resource_unmap);
    // A bad output leaves the buffer unmapped, so it can be mapped again.
    for (Va bad : {unmapped, straddling})
        check(h.method(vertices, resource_map, {map_write_discard, 0, bad}) == bad_pointer, "Map output fault");
    check(h.method(vertices, resource_map, {map_write_discard, 0, 0}) == invalid, "Map without an output");
    check(h.method(vertices, resource_map, {map_read, 0, scratch_arr}) == invalid, "dynamic buffer mapped for reading");
    check(h.method(vertices, resource_map, {map_write_discard, 0, scratch_arr}) == s_ok, "Map after failures");
    h.method(vertices, resource_unmap);

    const Va plain = h.buffer(dev, {32, 0, 1, 0, 0}), staging = h.buffer(dev, {32, 3, 0, 0x30000, 0});
    check(h.method(plain, resource_map, {map_read, 0, scratch_arr}) == invalid, "default buffer mapped");
    h.device(dev, "UpdateSubresource", {plain, 0, 0, h.put(words), 0, 0});
    h.device(dev, "CopyResource", {staging, plain});
    const std::array<Dword, 6> box{0, 0, 0, 8, 1, 1};
    h.device(dev, "CopySubresourceRegion", {staging, 0, 24, 0, 0, plain, 0, h.put(box)});
    check(h.method(staging, resource_map, {map_read, 0, scratch_arr}) == s_ok, "staging buffer");
    words = {1, 2, 3, 4, 5, 6, 1, 2};
    check(m.read<std::array<Dword, 8>>(m.read<Va>(scratch_arr)) == words, "buffer copies");
    h.method(staging, resource_unmap);

    // Each mip level of a staging texture maps on its own.
    const Va texture = h.texture(dev, {.width = 4, .height = 4, .mips = 2, .usage = 3, .cpu = 0x30000});
    for (Dword level : {0u, 1u}) {
        check(h.method(texture, resource_map, {level, 2, 0, scratch_arr}) == s_ok, "ID3D10Texture2D::Map for writing");
        const auto mapped = m.read<MappedTexture>(scratch_arr);
        for (Dword y = 0; y < 4 >> level; ++y)
            for (Dword x = 0; x < 4 >> level; ++x) m.write(mapped.data + y * mapped.pitch + x * 4, level << 16 | y << 8 | x);
    }
    h.method(texture, resource_unmap, {1});
    h.method(texture, resource_unmap, {0});
    check(h.method(texture, resource_map, {1, map_read, 0, scratch_arr}) == s_ok, "ID3D10Texture2D::Map of a mip level");
    const auto mapped = m.read<MappedTexture>(scratch_arr);
    check(m.read<Dword>(mapped.data + mapped.pitch + 4) == 0x10101, "mip level contents");
    h.method(texture, resource_unmap, {1});
    m.write(scratch_arr, garbage);
    check(h.method(texture, resource_map, {2, map_read, 0, scratch_arr}) == invalid && !m.read<Va>(scratch_arr),
          "Map of a missing subresource");
    check(h.method(texture, resource_map, {0, map_read, 0, arena_base + arena_size - 8}) == bad_pointer,
          "texture Map output fault");
    check(h.method(texture, resource_map, {0, map_read, 0, scratch_arr}) == s_ok, "texture Map after a fault");
    h.method(texture, resource_unmap, {0});

    for (Va object : {texture, staging, plain, vertices}) check(!h.release(object), "mapped resource leaked");
    check(!h.release(dev) && !h.live(), "map test leaked objects");
}

// The pipeline holds no references: see "The method will not hold a
// reference to the interfaces passed in" in the documentation of each Set.
void test_bindings_hold_no_references(Harness& h) {
    auto& m = h.memory;
    const Va dev = create_device(h);
    const Va empty = h.live();
    const Va target = h.texture(dev, {.width = 16, .height = 16, .bind = 0x28});
    const Va zbuffer = h.texture(dev, {.width = 16, .height = 16, .format = d32_float, .bind = 0x40});
    const Va textures = h.live();

    auto gone = [&](Name get, std::vector<Va> args, const std::string& what) {
        m.write(scratch_out, garbage);
        h.device(dev, get, std::move(args));
        check(!h.out(), what + " still bound after its last release");
        check(h.live() == textures, what + " leaked");
    };
    // A slot for one object; `rest` are the further arguments of its Set.
    auto single = [&](std::string set, std::string get, Va object, std::vector<Va> rest = {}) {
        rest.insert(rest.begin(), object);
        h.device(dev, set, std::move(rest));
        check(h.ref_count(object) == 1, set + " took a reference");
        m.write(scratch_out, garbage);
        h.device(dev, get, {scratch_out, 0, 0});
        check(h.out() == object && h.release(object) == 1, get + " returns a reference");
        const auto before = h.live();
        check(!h.release(object) && h.live() == before - 1, set + " held a reference");
        m.write(scratch_out, garbage);
        h.device(dev, get, {scratch_out, 0, 0});
        check(!h.out(), set + " kept a released object");
    };
    const auto p = create_pipeline(h, dev, true);
    for (Va object : {p.srv, p.tex, p.cb, p.vb, p.sampler}) h.release(object);
    single("IASetInputLayout", "IAGetInputLayout", p.layout);
    single("IASetIndexBuffer", "IAGetIndexBuffer", p.ib, {r16_uint, 0});
    single("VSSetShader", "VSGetShader", p.vs);
    single("PSSetShader", "PSGetShader", p.ps);
    single("RSSetState", "RSGetState", p.rs);
    single("OMSetBlendState", "OMGetBlendState", p.blend, {0, ~0u});
    single("OMSetDepthStencilState", "OMGetDepthStencilState", p.depth, {0});
    check(h.live() == textures, "released pipeline objects leaked");

    // Ranges of every stage, with the object in two slots at once.
    for (Name stage : {"VS", "PS", "GS"})
        for (Name kind : {"ConstantBuffers", "ShaderResources", "Samplers"}) {
            const Va object = kind == "ConstantBuffers" ? h.buffer(dev, {64, 2, 4, 0x10000, 0}) :
                              kind == "Samplers" ? h.create(dev, "CreateSamplerState", {h.put(SamplerDesc{})}) :
                                                   h.create(dev, "CreateShaderResourceView", {target, 0});
            const auto set = std::string(stage) + "Set" + std::string(kind);
            const auto get = std::string(stage) + "Get" + std::string(kind);
            h.device(dev, set, {3, 2, h.put(std::array<Va, 2>{object, object}, scratch_arr)});
            check(h.ref_count(object) == 1, set + " took references");
            m.write(scratch_out, std::array<Va, 3>{garbage, garbage, garbage});
            h.device(dev, get, {2, 3, scratch_out});
            check(m.read<std::array<Va, 3>>(scratch_out) == std::array<Va, 3>{0, object, object}, get + " slots");
            check(h.release(object) == 2 && h.release(object) == 1, get + " returns references");
            // Other stages do not see it.
            h.device(dev, std::string(stage == "GS" ? "PS" : "GS") + "Get" + std::string(kind), {3, 1, scratch_out});
            check(!h.out(), set + " changed another stage");
            check(!h.release(object), set + " held a reference");
            gone(get, {3, 1, scratch_out}, set);
            gone(get, {4, 1, scratch_out}, set);
        }

    const Va stream = h.buffer(dev, {64, 2, 1, 0x10000, 0});
    m.write(scratch_arr, stream);
    m.write(scratch_arr + 8, std::array<Dword, 2>{20, 4});
    h.device(dev, "IASetVertexBuffers", {1, 1, scratch_arr, scratch_arr + 8, scratch_arr + 12});
    check(h.ref_count(stream) == 1 && !h.release(stream), "IASetVertexBuffers held a reference");
    gone("IAGetVertexBuffers", {1, 1, scratch_out, scratch_arr + 8, scratch_arr + 12}, "vertex buffer");

    // A bound view keeps its resource, but nothing keeps the view.
    const Va rtv = h.create(dev, "CreateRenderTargetView", {target, 0});
    const Va dsv = h.create(dev, "CreateDepthStencilView", {zbuffer, 0});
    h.device(dev, "OMSetRenderTargets", {1, h.put(rtv, scratch_arr), dsv});
    check(h.ref_count(rtv) == 1 && h.ref_count(dsv) == 1, "OMSetRenderTargets took references");
    check(!h.release(rtv) && !h.release(dsv), "OMSetRenderTargets held references");
    m.write(scratch_out + 8, garbage);
    gone("OMGetRenderTargets", {1, scratch_out, scratch_out + 8}, "render target view");
    check(!m.read<Va>(scratch_out + 8), "depth view still bound");

    // Replacing and clearing give nothing back to the application either.
    const Va first = h.create(dev, "CreateVertexShader", {h.put(vertex_shader, scratch_code), sizeof(vertex_shader)});
    const Va second = h.create(dev, "CreateVertexShader", {scratch_code, sizeof(vertex_shader)});
    h.device(dev, "VSSetShader", {first});
    h.device(dev, "VSSetShader", {second});
    check(h.ref_count(first) == 1 && h.ref_count(second) == 1, "replaced shader references");
    h.device(dev, "ClearState");
    check(h.ref_count(second) == 1, "ClearState references");
    single("VSSetShader", "VSGetShader", first);
    check(!h.release(second), "cleared shader leaked");

    check(!h.release(target) && !h.release(zbuffer) && h.live() == empty, "binding test textures");
    check(!h.release(dev) && !h.live(), "binding test leaked objects");
}

// BACKUP_DX10_STATE of ImGui_ImplDX10_RenderDrawData.
struct Backup {
    Dword scissors{}, viewports{};
    std::array<raster::Rect, 16> scissor{};
    std::array<Viewport, 16> viewport{};
    Va rs{}, blend{};
    std::array<float, 4> factor{};
    Dword sample_mask{}, stencil{};
    Va depth{}, srv{}, sampler{}, ps{}, vs{}, gs{};
    Dword topology{};
    Va ib{}, vb{}, cb{};
    Dword ib_offset{}, stride{}, vb_offset{}, ib_format{};
    Va layout{};
};

Backup imgui_backup(Harness& h, Va dev) {
    auto& m = h.memory;
    Backup b;
    const Va count = scratch_backup, items = scratch_backup + 0x10, words = scratch_backup + 0x200;
    auto object = [&](Name get, std::vector<Va> rest = {}) {
        m.write(scratch_out, garbage);
        rest.insert(rest.begin(), scratch_out);
        h.device(dev, get, std::move(rest));
        return h.out();
    };
    auto first = [&](Name get) {
        m.write(scratch_out, garbage);
        h.device(dev, get, {0, 1, scratch_out});
        return h.out();
    };
    m.write(count, 16u);
    h.device(dev, "RSGetScissorRects", {count, items});
    b.scissors = m.read<Dword>(count);
    b.scissor = m.read<std::array<raster::Rect, 16>>(items);
    m.write(count, 16u);
    h.device(dev, "RSGetViewports", {count, items});
    b.viewports = m.read<Dword>(count);
    b.viewport = m.read<std::array<Viewport, 16>>(items);
    b.rs = object("RSGetState");
    b.blend = object("OMGetBlendState", {words, words + 16});
    b.factor = m.read<std::array<float, 4>>(words);
    b.sample_mask = m.read<Dword>(words + 16);
    b.depth = object("OMGetDepthStencilState", {words});
    b.stencil = m.read<Dword>(words);
    b.srv = first("PSGetShaderResources");
    b.sampler = first("PSGetSamplers");
    b.ps = object("PSGetShader");
    b.vs = object("VSGetShader");
    b.cb = first("VSGetConstantBuffers");
    b.gs = object("GSGetShader");
    h.device(dev, "IAGetPrimitiveTopology", {words});
    b.topology = m.read<Dword>(words);
    b.ib = object("IAGetIndexBuffer", {words, words + 4});
    b.ib_format = m.read<Dword>(words);
    b.ib_offset = m.read<Dword>(words + 4);
    m.write(scratch_out, garbage);
    h.device(dev, "IAGetVertexBuffers", {0, 1, scratch_out, words, words + 4});
    b.vb = h.out();
    b.stride = m.read<Dword>(words);
    b.vb_offset = m.read<Dword>(words + 4);
    b.layout = object("IAGetInputLayout");
    return b;
}

void imgui_restore(Harness& h, Va dev, const Backup& b) {
    const Va list = scratch_backup, words = scratch_backup + 0x200;
    auto done = [&](Va object) { if (object) h.release(object); };
    h.device(dev, "RSSetScissorRects", {b.scissors, h.put(b.scissor, list)});
    h.device(dev, "RSSetViewports", {b.viewports, h.put(b.viewport, list)});
    h.device(dev, "RSSetState", {b.rs}); done(b.rs);
    h.device(dev, "OMSetBlendState", {b.blend, h.put(b.factor, words), b.sample_mask}); done(b.blend);
    h.device(dev, "OMSetDepthStencilState", {b.depth, b.stencil}); done(b.depth);
    h.device(dev, "PSSetShaderResources", {0, 1, h.put(b.srv, list)}); done(b.srv);
    h.device(dev, "PSSetSamplers", {0, 1, h.put(b.sampler, list)}); done(b.sampler);
    h.device(dev, "PSSetShader", {b.ps}); done(b.ps);
    h.device(dev, "VSSetShader", {b.vs}); done(b.vs);
    h.device(dev, "GSSetShader", {b.gs}); done(b.gs);
    h.device(dev, "VSSetConstantBuffers", {0, 1, h.put(b.cb, list)}); done(b.cb);
    h.device(dev, "IASetPrimitiveTopology", {b.topology});
    h.device(dev, "IASetIndexBuffer", {b.ib, b.ib_format, b.ib_offset}); done(b.ib);
    h.device(dev, "IASetVertexBuffers", {0, 1, h.put(b.vb, list), h.put(b.stride, words), h.put(b.vb_offset, words + 4)});
    done(b.vb);
    h.device(dev, "IASetInputLayout", {b.layout}); done(b.layout);
}

// ImGui_ImplDX10_SetupRenderState.
void imgui_setup(Harness& h, Va dev, const Pipeline& p, Dword width, Dword height) {
    h.device(dev, "RSSetViewports", {1, h.put(Viewport{0, 0, width, height, 0, 1}, scratch_arr)});
    h.device(dev, "IASetInputLayout", {p.layout});
    h.memory.write(scratch_arr + 8, std::array<Dword, 2>{16, 0});
    h.device(dev, "IASetVertexBuffers", {0, 1, h.put(p.vb, scratch_arr), scratch_arr + 8, scratch_arr + 12});
    h.device(dev, "IASetIndexBuffer", {p.ib, r16_uint, 0});
    h.device(dev, "IASetPrimitiveTopology", {4});
    h.device(dev, "VSSetShader", {p.vs});
    h.device(dev, "VSSetConstantBuffers", {0, 1, h.put(p.cb, scratch_arr)});
    h.device(dev, "PSSetShader", {p.ps});
    h.device(dev, "PSSetSamplers", {0, 1, h.put(p.sampler, scratch_arr)});
    h.device(dev, "GSSetShader", {0});
    h.device(dev, "OMSetBlendState", {p.blend, h.put(std::array<float, 4>{}, scratch_arr), 0xffffffff});
    h.device(dev, "OMSetDepthStencilState", {p.depth, 0});
    h.device(dev, "RSSetState", {p.rs});
}

template<class T>
void upload(Harness& h, Va buffer, const T& values) {
    check(h.method(buffer, resource_map, {map_write_discard, 0, scratch_arr}) == s_ok, "upload Map");
    h.memory.write(h.memory.read<Va>(scratch_arr), values);
    h.method(buffer, resource_unmap);
}

// One frame of example_win32_directx10: backup, upload, setup, a scissored
// indexed draw and restore, then the readback of scripts/imgui/examples.py.
void test_imgui_frame(Harness& h) {
    auto& m = h.memory;
    const auto screen = create_screen(h);
    const Va dev = screen.dev, chain = screen.chain;
    const Va back = back_buffer(h, chain);
    const Va rtv = h.create(dev, "CreateRenderTargetView", {back, 0});
    h.release(back);
    const auto imgui = create_pipeline(h, dev, true), app = create_pipeline(h, dev, false);

    auto render = [&](const raster::Rect& clip) {
        h.device(dev, "OMSetRenderTargets", {1, h.put(rtv, scratch_arr), 0});
        h.device(dev, "ClearRenderTargetView", {rtv, h.put(std::array<float, 4>{0, 0, 1, 1}, scratch_arr)});
        // A triangle that covers the whole target.
        upload(h, imgui.vb, std::array<float, 12>{-1, -1, 0.5f, 1, -1, 3, 0.5f, 1, 3, -1, 0.5f, 1});
        upload(h, imgui.ib, std::array<std::uint16_t, 4>{0, 1, 2, 0});
        upload(h, imgui.cb, std::array<float, 16>{1});
        const auto saved = imgui_backup(h, dev);
        imgui_setup(h, dev, imgui, 64, 48);
        h.device(dev, "RSSetScissorRects", {1, h.put(clip, scratch_arr)});
        h.device(dev, "PSSetShaderResources", {0, 1, h.put(imgui.srv, scratch_arr)});
        h.device(dev, "DrawIndexed", {3, 0, 0});
        imgui_restore(h, dev, saved);
        return saved;
    };
    auto check_pixels = [&](const raster::Rect& clip) {
        const Va buffer = back_buffer(h, chain);
        const auto pixels = read_back(h, dev, buffer);
        h.release(buffer);
        check(pixels.size() == 64 * 48, "readback size");
        for (int y = 0; y < 48; ++y)
            for (int x = 0; x < 64; ++x) {
                const bool inside = x >= clip.left && x < clip.right && y >= clip.top && y < clip.bottom;
                check(pixels[std::size_t(y) * 64 + x] == (inside ? red : blue),
                      "pixel " + std::to_string(x) + "," + std::to_string(y));
            }
    };

    // The first frame finds and leaves an empty pipeline, except for the target.
    const raster::Rect clip{8, 4, 40, 30};
    const auto none = render(clip);
    check(!none.scissors && !none.viewports && !none.rs && !none.blend && !none.depth && !none.srv && !none.sampler &&
          !none.ps && !none.vs && !none.gs && !none.cb && !none.ib && !none.vb && !none.layout && !none.topology &&
          none.sample_mask == 0xffffffff && none.factor == std::array<float, 4>{1, 1, 1, 1}, "state of a new device");
    check_pixels(clip);
    for (Va object : {imgui.vs, imgui.ps, imgui.layout, imgui.vb, imgui.ib, imgui.cb, imgui.srv, imgui.sampler,
                      imgui.blend, imgui.depth, imgui.rs})
        check(h.ref_count(object) == 1, "a frame changed a reference count");

    // Then with state of the application's own, which survives the frame.
    const Viewport app_viewport{12, 34, 512, 256, 0.25f, 0.75f};
    const raster::Rect app_scissor{5, 6, 120, 90};
    const std::array<float, 4> app_factor{0.25f, 0.5f, 0.75f, 1};
    h.device(dev, "RSSetViewports", {1, h.put(app_viewport)});
    h.device(dev, "RSSetScissorRects", {1, h.put(app_scissor)});
    h.device(dev, "RSSetState", {app.rs});
    h.device(dev, "OMSetBlendState", {app.blend, h.put(app_factor), 0x55aa});
    h.device(dev, "OMSetDepthStencilState", {app.depth, 42});
    h.device(dev, "PSSetShaderResources", {0, 1, h.put(app.srv)});
    h.device(dev, "PSSetSamplers", {0, 1, h.put(app.sampler)});
    h.device(dev, "PSSetShader", {app.ps});
    h.device(dev, "VSSetShader", {app.vs});
    h.device(dev, "VSSetConstantBuffers", {0, 1, h.put(app.cb)});
    h.device(dev, "IASetPrimitiveTopology", {5});
    h.device(dev, "IASetIndexBuffer", {app.ib, r32_uint, 8});
    m.write(scratch_desc + 8, std::array<Dword, 2>{32, 16});
    h.device(dev, "IASetVertexBuffers", {0, 1, h.put(app.vb), scratch_desc + 8, scratch_desc + 12});
    h.device(dev, "IASetInputLayout", {app.layout});
    auto application = [&](const Backup& b) {
        return b.viewports == 1 && b.viewport[0] == app_viewport && b.scissors == 1 && b.scissor[0].left == 5 &&
               b.scissor[0].bottom == 90 && b.rs == app.rs && b.blend == app.blend && b.factor == app_factor &&
               b.sample_mask == 0x55aa && b.depth == app.depth && b.stencil == 42 && b.srv == app.srv &&
               b.sampler == app.sampler && b.ps == app.ps && b.vs == app.vs && !b.gs && b.cb == app.cb && b.topology == 5 &&
               b.ib == app.ib && b.ib_format == r32_uint && b.ib_offset == 8 && b.vb == app.vb && b.stride == 32 &&
               b.vb_offset == 16 && b.layout == app.layout;
    };
    const raster::Rect whole{0, 0, 64, 48};
    check(application(render(whole)), "backup of the application's state");
    check_pixels(whole);
    const auto after = imgui_backup(h, dev);
    check(application(after), "restored state of the application");
    imgui_restore(h, dev, after);
    for (Va object : {app.vs, app.ps, app.layout, app.vb, app.ib, app.cb, app.srv, app.sampler, app.blend, app.depth, app.rs})
        check(h.ref_count(object) == 1, "restoring changed a reference count");

    // Cleanup of the sample: everything goes while it is still bound.
    release_pipeline(h, app);
    release_pipeline(h, imgui);
    check(!h.release(rtv) && !h.release(chain) && !h.release(dev) && !h.live(), "ImGui frame leaked objects");
}

void test_nulls_and_faults(Harness& h) {
    auto& m = h.memory;
    const Va dev = create_device(h);
    const auto p = create_pipeline(h, dev, true);
    const Va target = h.texture(dev, {.width = 16, .height = 16, .bind = 0x20});
    const Va rtv = h.create(dev, "CreateRenderTargetView", {target, 0});

    h.device(dev, "VSSetShader", {p.vs});
    h.device(dev, "PSSetShader", {p.ps});
    h.device(dev, "VSSetConstantBuffers", {0, 1, h.put(p.cb, scratch_arr)});
    h.device(dev, "PSSetShaderResources", {0, 1, h.put(p.srv, scratch_arr)});
    h.device(dev, "PSSetSamplers", {0, 1, h.put(p.sampler, scratch_arr)});
    h.device(dev, "OMSetRenderTargets", {1, h.put(rtv, scratch_arr), 0});

    // No items: the arrays are not read or written.
    for (Name name : {"VSSetConstantBuffers", "VSGetConstantBuffers", "PSSetShaderResources", "PSGetShaderResources",
                      "PSSetSamplers", "PSGetSamplers", "GSSetConstantBuffers", "GSGetShaderResources"})
        check(h.device(dev, name, {0, 0, unmapped}) == s_ok, std::string(name) + " of none");
    for (Name name : {"IASetVertexBuffers", "IAGetVertexBuffers"})
        check(h.device(dev, name, {0, 0, unmapped, unmapped, unmapped}) == s_ok, std::string(name) + " of none");
    check(h.device(dev, "OMGetRenderTargets", {0, unmapped, 0}) == s_ok, "OMGetRenderTargets of none");

    // Outputs that are null or fault return no references.
    h.device(dev, "VSGetConstantBuffers", {0, 1, 0});
    h.device(dev, "PSGetShaderResources", {0, 1, 0});
    h.device(dev, "PSGetSamplers", {0, 1, 0});
    for (Name name : {"VSGetShader", "PSGetShader", "GSGetShader"}) {
        check(h.device(dev, name, {0}) == s_ok, std::string(name) + " without an output");
        check(h.device(dev, name, {unmapped}) == bad_pointer, std::string(name) + " fault");
    }
    check(h.device(dev, "OMGetRenderTargets", {1, scratch_out, unmapped}) == bad_pointer, "OMGetRenderTargets fault");
    check(h.device(dev, "VSGetConstantBuffers", {0, 1, straddling}) == bad_pointer, "VSGetConstantBuffers fault");
    for (Va object : {p.vs, p.ps, p.cb, p.srv, p.sampler, rtv})
        check(h.ref_count(object) == 1, "a failed Get returned a reference");

    // Creation with outputs or descriptions that fault leaves nothing behind.
    const auto live = h.live();
    m.write(scratch_code, vertex_shader);
    check(h.device(dev, "CreateVertexShader", {scratch_code, sizeof(vertex_shader), unmapped}) == bad_pointer &&
          h.device(dev, "CreateVertexShader", {scratch_code, sizeof(vertex_shader), 0}) == s_false &&
          h.device(dev, "CreatePixelShader", {scratch_code, sizeof(vertex_shader), scratch_out}) == invalid && !h.out() &&
          h.device(dev, "CreateBuffer", {unmapped, 0, scratch_out}) == bad_pointer && !h.out() &&
          h.device(dev, "CreateBlendState", {straddling, scratch_out}) == bad_pointer && !h.out() &&
          h.device(dev, "CreateDepthStencilView", {target, unmapped, scratch_out}) == bad_pointer && !h.out() &&
          h.device(dev, "CreateRenderTargetView", {p.tex, 0, scratch_out}) == invalid && !h.out() && h.live() == live,
          "failed creation");

    // Geometry shaders cannot exist, but unbinding one is routine.
    check(h.device(dev, "GSSetShader", {0}) == s_ok, "GSSetShader(nullptr)");
    expect_throw([&] { h.device(dev, "GSSetShader", {p.vs}); }, "geometry shaders unsupported", "GSSetShader");

    // Objects of another device, or of Direct3D 11, are not this device's.
    const Va other = create_device(h);
    check(h.device(other, "VSSetShader", {p.vs}) == invalid, "shader of another device");
    check(h.ref_count(p.vs) == 1 && !h.release(other), "other device");
    check(h.service("D3D11CreateDevice", {0, 1, 0, 0, 0, 0, 7, scratch_out, 0, scratch_out + 8}) == s_ok, "D3D11 device");
    const Va dev11 = h.out(), context11 = m.read<Va>(scratch_out + 8);
    check(h.slot_name(dev11, 0) == "D3D11.QueryInterface" && h.query(dev11, iid_device) == no_interface &&
          h.query(dev11, iid_device11) == s_ok, "a Direct3D 11 device beside it keeps its own interfaces");
    h.release(dev11);
    check(!h.release(context11) && !h.release(dev11), "D3D11 device leaked");

    h.device(dev, "OMSetRenderTargets", {1, 0, 0});
    h.device(dev, "OMGetRenderTargets", {1, scratch_out, 0});
    check(!h.out(), "OMSetRenderTargets(1, nullptr, nullptr)");
    check(h.device(dev, "Flush") == s_ok, "Flush");
    check(!h.release(rtv) && !h.release(target), "fault test target");
    release_pipeline(h, p);
    check(!h.release(dev) && !h.live(), "fault test leaked objects");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    Harness h;
    test_exports_and_creation(h);
    test_vtables_and_interfaces(h);
    test_dxgi_parents(h);
    test_swap_chain(h);
    test_descriptions(h);
    test_viewports_and_scissors(h);
    test_maps_and_copies(h);
    test_bindings_hold_no_references(h);
    test_imgui_frame(h);
    test_nulls_and_faults(h);
    std::printf("d3d10_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "d3d10_tests: %s\n", e.what());
    return 1;
}
