#include "win64/graphics/d3d9.hpp"

#include "win64/abi/call.hpp"
#include "win64/graphics/d3d9_shader.hpp"
#include "win64/graphics/vertex_processing.hpp"
#include "win64/graphics/upload.hpp"
#include "win64/gui/display.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace transmute::win64::d3d9 {
namespace {

using Name = std::string_view;

// HRESULTs.
constexpr Dword ok = 0, not_implemented = 0x80004001, no_interface = 0x80004002;
constexpr Dword invalid_call = 0x8876086c, not_available = 0x8876086a, not_found = 0x88760866;
constexpr Dword device_lost = 0x88760868, device_not_reset = 0x88760869;
constexpr Dword more_data = 0x88760867;
constexpr Dword no_autogen = 0x0876086f, out_of_memory = 0x8007000e;

struct Error { Dword code; };

constexpr Dword fourcc(char a, char b, char c, char d) {
    return Dword(std::uint8_t(a)) | Dword(std::uint8_t(b)) << 8 | Dword(std::uint8_t(c)) << 16 | Dword(std::uint8_t(d)) << 24;
}

// D3DFORMAT values used here.
enum : Dword {
    Unknown = 0, R8G8B8 = 20, A8R8G8B8 = 21, X8R8G8B8 = 22, R5G6B5 = 23, X1R5G5B5 = 24, A1R5G5B5 = 25,
    A4R4G4B4 = 26, R3G3B2 = 27, A8 = 28, X4R4G4B4 = 30, A2B10G10R10 = 31, A8B8G8R8 = 32, X8B8G8R8 = 33,
    G16R16 = 34, A2R10G10B10 = 35, A16B16G16R16 = 36, L8 = 50, A8L8 = 51, A4L4 = 52, V8U8 = 60,
    L6V5U5 = 61, X8L8V8U8 = 62, Q8W8V8U8 = 63, V16U16 = 64, D16Lockable = 70, D32 = 71, D15S1 = 73, D24S8 = 75, D24X8 = 77,
    D24X4S4 = 79, D16 = 80, L16 = 81, D32FLockable = 82, D24FS8 = 83, VertexData = 100, Index16 = 101,
    Index32 = 102, R16F = 111, G16R16F = 112, A16B16G16R16F = 113, R32F = 114, G32R32F = 115, A32B32G32R32F = 116
};
constexpr Dword DXT1 = fourcc('D','X','T','1'), DXT2 = fourcc('D','X','T','2'), DXT3 = fourcc('D','X','T','3');
constexpr Dword DXT4 = fourcc('D','X','T','4'), DXT5 = fourcc('D','X','T','5');
constexpr Dword YUY2 = fourcc('Y','U','Y','2'), UYVY = fourcc('U','Y','V','Y');
constexpr Dword NV12 = fourcc('N','V','1','2'), YV12 = fourcc('Y','V','1','2');

enum class Convert : std::uint8_t { None, R5G6B5, X1R5G5B5, A1R5G5B5, A4R4G4B4, X4R4G4B4, R8G8B8, A8, A4L4, R3G3B2, X8L8V8U8, L6V5U5 };
enum FormatFlag : std::uint8_t {
    RenderTarget = 1, DepthFormat = 2, StencilFormat = 4, Block = 8, Display = 16, LockableDepth = 32,
    Packed = 64, // 4:2:2 video, two pixels in four bytes; kept in guest memory and sampled as black
    Planar = 128 // 4:2:0 video, a plane of luminance and one or two of half the size; kept the same way
};

struct FormatInfo {
    Dword code;
    metal::Format storage;
    Convert convert;
    std::uint8_t bytes;                 // per pixel in the D3D layout, per 4x4 block when Block
    std::array<std::uint8_t,4> swizzle; // 0-3 channels, 4 zero, 5 one
    std::uint8_t flags;
};
constexpr std::array<std::uint8_t,4> rgba{0,1,2,3}, rgb1{0,1,2,5}, r111{0,5,5,5}, rg11{0,1,5,5};
constexpr std::array<std::uint8_t,4> rrr1{0,0,0,5}, rrrg{0,0,0,1};
constexpr FormatInfo formats[] = {
    {A8R8G8B8, metal::Format::Bgra8, Convert::None, 4, rgba, RenderTarget},
    {X8R8G8B8, metal::Format::Bgra8, Convert::None, 4, rgb1, RenderTarget | Display},
    {R5G6B5, metal::Format::Bgra8, Convert::R5G6B5, 2, rgb1, RenderTarget | Display},
    {X1R5G5B5, metal::Format::Bgra8, Convert::X1R5G5B5, 2, rgb1, RenderTarget | Display},
    {A1R5G5B5, metal::Format::Bgra8, Convert::A1R5G5B5, 2, rgba, RenderTarget},
    {A4R4G4B4, metal::Format::Bgra8, Convert::A4R4G4B4, 2, rgba, RenderTarget},
    {X4R4G4B4, metal::Format::Bgra8, Convert::X4R4G4B4, 2, rgb1, RenderTarget},
    {R3G3B2, metal::Format::Bgra8, Convert::R3G3B2, 1, rgb1, 0},
    {R8G8B8, metal::Format::Bgra8, Convert::R8G8B8, 3, rgb1, 0},
    {A8, metal::Format::Bgra8, Convert::A8, 1, rgba, 0},
    {A2B10G10R10, metal::Format::Rgb10A2, Convert::None, 4, rgba, RenderTarget},
    {A8B8G8R8, metal::Format::Rgba8, Convert::None, 4, rgba, RenderTarget},
    {X8B8G8R8, metal::Format::Rgba8, Convert::None, 4, rgb1, RenderTarget},
    {G16R16, metal::Format::Rg16, Convert::None, 4, rg11, RenderTarget},
    {A2R10G10B10, metal::Format::Bgr10A2, Convert::None, 4, rgba, RenderTarget | Display},
    {A16B16G16R16, metal::Format::Rgba16, Convert::None, 8, rgba, RenderTarget},
    {L8, metal::Format::R8, Convert::None, 1, rrr1, 0},
    {A8L8, metal::Format::Rg8, Convert::None, 2, rrrg, 0},
    {A4L4, metal::Format::Rg8, Convert::A4L4, 1, rrrg, 0},
    {L16, metal::Format::R16, Convert::None, 2, rrr1, 0},
    {V8U8, metal::Format::Rg8Snorm, Convert::None, 2, rg11, 0},
    {L6V5U5, metal::Format::Rgba16F, Convert::L6V5U5, 2, rgba, 0},
    {X8L8V8U8, metal::Format::Rgba16F, Convert::X8L8V8U8, 4, rgba, 0},
    {Q8W8V8U8, metal::Format::Rgba8Snorm, Convert::None, 4, rgba, 0},
    {V16U16, metal::Format::Rg16Snorm, Convert::None, 4, rg11, 0},
    {DXT1, metal::Format::Bc1, Convert::None, 8, rgba, Block},
    {DXT2, metal::Format::Bc2, Convert::None, 16, rgba, Block},
    {DXT3, metal::Format::Bc2, Convert::None, 16, rgba, Block},
    {DXT4, metal::Format::Bc3, Convert::None, 16, rgba, Block},
    {DXT5, metal::Format::Bc3, Convert::None, 16, rgba, Block},
    {R16F, metal::Format::R16F, Convert::None, 2, r111, RenderTarget},
    {G16R16F, metal::Format::Rg16F, Convert::None, 4, rg11, RenderTarget},
    {A16B16G16R16F, metal::Format::Rgba16F, Convert::None, 8, rgba, RenderTarget},
    {R32F, metal::Format::R32F, Convert::None, 4, r111, RenderTarget},
    {G32R32F, metal::Format::Rg32F, Convert::None, 8, rg11, RenderTarget},
    {A32B32G32R32F, metal::Format::Rgba32F, Convert::None, 16, rgba, RenderTarget},
    {D16Lockable, metal::Format::Depth32, Convert::None, 2, rgba, DepthFormat | LockableDepth},
    {D32, metal::Format::Depth32, Convert::None, 4, rgba, DepthFormat},
    {D15S1, metal::Format::Depth32Stencil8, Convert::None, 2, rgba, DepthFormat | StencilFormat},
    {D24S8, metal::Format::Depth32Stencil8, Convert::None, 4, rgba, DepthFormat | StencilFormat},
    {D24X8, metal::Format::Depth32, Convert::None, 4, rgba, DepthFormat},
    {D24X4S4, metal::Format::Depth32Stencil8, Convert::None, 4, rgba, DepthFormat | StencilFormat},
    {D16, metal::Format::Depth32, Convert::None, 2, rgba, DepthFormat},
    {D32FLockable, metal::Format::Depth32, Convert::None, 4, rgba, DepthFormat | LockableDepth},
    {D24FS8, metal::Format::Depth32Stencil8, Convert::None, 4, rgba, DepthFormat | StencilFormat},
    {YUY2, metal::Format::Bgra8, Convert::None, 2, rgba, Packed},
    {UYVY, metal::Format::Bgra8, Convert::None, 2, rgba, Packed},
    {NV12, metal::Format::Bgra8, Convert::None, 1, rgba, Planar},
    {YV12, metal::Format::Bgra8, Convert::None, 1, rgba, Planar},
};

const FormatInfo* format_info(Dword code) {
    static constexpr auto by_code = [] {
        std::array<const FormatInfo*, A32B32G32R32F + 1> table{};
        for (const auto& f : formats) if (f.code < table.size()) table[f.code] = &f;
        return table;
    }();
    if (code < by_code.size()) return by_code[code];
    // FOURCC values are sparse.
    for (const auto& f : formats) if (f.code == code) return &f;
    return nullptr;
}

bool is_depth(Dword code) {
    const auto* f = format_info(code);
    return f && (f->flags & DepthFormat);
}

// Pitch and rows of one subresource in the D3D layout.
Dword row_pitch(const FormatInfo& f, Dword width) {
    if (f.flags & Block) return ((width + 3) / 4) * f.bytes;
    if (f.flags & Packed) return ((width + 1) / 2) * 4;
    if (f.flags & Planar) return (width + 7) & ~7u; // so that half of it is one of four bytes
    return (width * f.bytes + 3) & ~3u;
}
Dword row_count(const FormatInfo& f, Dword height) {
    return (f.flags & Block) ? (height + 3) / 4 : (f.flags & Planar) ? height + (height + 1) / 2 : height;
}
Dword storage_pitch(const FormatInfo& f, Dword width) {
    if (f.flags & Block) return ((width + 3) / 4) * metal::element_bytes(f.storage);
    return width * metal::element_bytes(f.storage);
}

std::uint8_t expand_bits(unsigned value, unsigned bits) {
    const unsigned max = (1u << bits) - 1;
    return std::uint8_t((value * 255 + max / 2) / max);
}
unsigned reduce_bits(std::uint8_t value, unsigned bits) {
    const unsigned max = (1u << bits) - 1;
    return (unsigned(value) * max + 127) / 255;
}

// Converts `width` pixels of one row between the D3D layout and storage.
void to_storage(const FormatInfo& f, const std::byte* src, std::byte* dst, Dword width) {
    if (f.convert == Convert::None) {
        std::memcpy(dst, src, storage_pitch(f, width));
        return;
    }
    auto* out = reinterpret_cast<std::uint8_t*>(dst);
    const auto* in = reinterpret_cast<const std::uint8_t*>(src);
    if (f.convert == Convert::X8L8V8U8 || f.convert == Convert::L6V5U5) {
        // Two signed channels and an unsigned luminance, as half floats.
        auto part = [](int v, int max) { return _Float16(float(std::max(v, -max)) / float(max)); };
        auto small = [](unsigned v) { return int(v & 15) - int(v & 16); };
        for (Dword x = 0; x < width; ++x) {
            const auto* p = in + std::size_t(x) * f.bytes;
            const unsigned v = p[0] | unsigned(p[1]) << 8;
            const auto pixel = f.bytes == 4
                ? std::array{part(std::int8_t(p[0]), 127), part(std::int8_t(p[1]), 127), part(p[2], 255), _Float16(1)}
                : std::array{part(small(v), 15), part(small(v >> 5), 15), part(int(v >> 10), 63), _Float16(1)};
            std::memcpy(out + std::size_t(x) * 8, pixel.data(), 8);
        }
        return;
    }
    for (Dword x = 0; x < width; ++x) {
        std::uint8_t b{}, g{}, r{}, a{255};
        unsigned v{};
        if (f.bytes == 2) v = in[2 * x] | unsigned(in[2 * x + 1]) << 8;
        else if (f.bytes == 1) v = in[x];
        switch (f.convert) {
        case Convert::R5G6B5: r = expand_bits(v >> 11 & 31, 5); g = expand_bits(v >> 5 & 63, 6); b = expand_bits(v & 31, 5); break;
        case Convert::X1R5G5B5: case Convert::A1R5G5B5:
            r = expand_bits(v >> 10 & 31, 5); g = expand_bits(v >> 5 & 31, 5); b = expand_bits(v & 31, 5);
            if (f.convert == Convert::A1R5G5B5) a = (v & 0x8000) ? 255 : 0;
            break;
        case Convert::A4R4G4B4: case Convert::X4R4G4B4:
            r = expand_bits(v >> 8 & 15, 4); g = expand_bits(v >> 4 & 15, 4); b = expand_bits(v & 15, 4);
            if (f.convert == Convert::A4R4G4B4) a = expand_bits(v >> 12 & 15, 4);
            break;
        case Convert::R3G3B2: r = expand_bits(v >> 5 & 7, 3); g = expand_bits(v >> 2 & 7, 3); b = expand_bits(v & 3, 2); break;
        case Convert::R8G8B8: b = in[3 * x]; g = in[3 * x + 1]; r = in[3 * x + 2]; break;
        case Convert::A8: r = g = b = 0; a = std::uint8_t(v); break;
        case Convert::A4L4:
            out[2 * x] = expand_bits(v & 15, 4);
            out[2 * x + 1] = expand_bits(v >> 4 & 15, 4);
            continue;
        default: break;
        }
        out[4 * x] = b; out[4 * x + 1] = g; out[4 * x + 2] = r; out[4 * x + 3] = a;
    }
}

void from_storage(const FormatInfo& f, const std::byte* src, std::byte* dst, Dword width) {
    if (f.convert == Convert::None) {
        std::memcpy(dst, src, storage_pitch(f, width));
        return;
    }
    const auto* in = reinterpret_cast<const std::uint8_t*>(src);
    auto* out = reinterpret_cast<std::uint8_t*>(dst);
    if (f.convert == Convert::X8L8V8U8 || f.convert == Convert::L6V5U5) {
        for (Dword x = 0; x < width; ++x) {
            std::array<_Float16,4> pixel;
            std::memcpy(pixel.data(), in + std::size_t(x) * 8, 8);
            auto part = [&](unsigned i, int max) { return unsigned(std::lround(float(pixel[i]) * float(max))); };
            const unsigned v = f.bytes == 4 ? (part(0, 127) & 255) | (part(1, 127) & 255) << 8 | part(2, 255) << 16
                                            : (part(0, 15) & 31) | (part(1, 15) & 31) << 5 | part(2, 63) << 10;
            std::memcpy(out + std::size_t(x) * f.bytes, &v, f.bytes);
        }
        return;
    }
    for (Dword x = 0; x < width; ++x) {
        if (f.convert == Convert::A4L4) {
            out[x] = std::uint8_t(reduce_bits(in[2 * x], 4) | reduce_bits(in[2 * x + 1], 4) << 4);
            continue;
        }
        const auto b = in[4 * x], g = in[4 * x + 1], r = in[4 * x + 2], a = in[4 * x + 3];
        unsigned v{};
        switch (f.convert) {
        case Convert::R5G6B5: v = reduce_bits(r, 5) << 11 | reduce_bits(g, 6) << 5 | reduce_bits(b, 5); break;
        case Convert::X1R5G5B5: v = reduce_bits(r, 5) << 10 | reduce_bits(g, 5) << 5 | reduce_bits(b, 5) | 0x8000; break;
        case Convert::A1R5G5B5:
            v = reduce_bits(r, 5) << 10 | reduce_bits(g, 5) << 5 | reduce_bits(b, 5) | (a >= 128 ? 0x8000u : 0u);
            break;
        case Convert::A4R4G4B4: v = reduce_bits(a, 4) << 12 | reduce_bits(r, 4) << 8 | reduce_bits(g, 4) << 4 | reduce_bits(b, 4); break;
        case Convert::X4R4G4B4: v = 0xf000 | reduce_bits(r, 4) << 8 | reduce_bits(g, 4) << 4 | reduce_bits(b, 4); break;
        case Convert::R3G3B2: v = reduce_bits(r, 3) << 5 | reduce_bits(g, 3) << 2 | reduce_bits(b, 2); break;
        case Convert::R8G8B8: out[3 * x] = b; out[3 * x + 1] = g; out[3 * x + 2] = r; continue;
        case Convert::A8: v = a; break;
        default: break;
        }
        if (f.bytes == 2) { out[2 * x] = std::uint8_t(v); out[2 * x + 1] = std::uint8_t(v >> 8); }
        else out[x] = std::uint8_t(v);
    }
}

constexpr Guid unknown_id{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid d3d9_id{0x81bdcbca, 0x64d4, 0x426d, {0xae, 0x8d, 0xad, 0x01, 0x47, 0xf4, 0x27, 0x5c}};
constexpr Guid d3d9ex_id{0x02177241, 0x69fc, 0x400c, {0x8f, 0xf1, 0x93, 0xa4, 0x4d, 0xf6, 0x86, 0x1d}};
constexpr Guid device_id{0xd0223b96, 0xbf7a, 0x43fd, {0x92, 0xbd, 0xa4, 0x3b, 0x0d, 0x82, 0xb9, 0xeb}};
constexpr Guid device_ex_id{0xb18b10ce, 0x2649, 0x405a, {0x87, 0x0f, 0x95, 0xf7, 0x77, 0xd4, 0x31, 0x3a}};
constexpr Guid resource_id{0x05eec05d, 0x8f7d, 0x4362, {0xb9, 0x99, 0xd1, 0xba, 0xf3, 0x57, 0xc7, 0x04}};
constexpr Guid base_texture_id{0x580ca87e, 0x1d3c, 0x4d54, {0x99, 0x1d, 0xb7, 0xd3, 0xe3, 0xc2, 0x98, 0xce}};
constexpr Guid texture_id{0x85c31227, 0x3de5, 0x4f00, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}};
constexpr Guid cube_id{0xfff32f81, 0xd953, 0x473a, {0x92, 0x23, 0x93, 0xd6, 0x52, 0xab, 0xa9, 0x3f}};
constexpr Guid volume_texture_id{0x2518526c, 0xe789, 0x4111, {0xa7, 0xb9, 0x47, 0xef, 0x32, 0x8d, 0x13, 0xe6}};
constexpr Guid vertex_buffer_id{0xb64bb1b5, 0xfd70, 0x4df6, {0xbf, 0x91, 0x19, 0xd0, 0xa1, 0x24, 0x55, 0xe3}};
constexpr Guid index_buffer_id{0x7c9dd65e, 0xd3f7, 0x4529, {0xac, 0xee, 0x78, 0x58, 0x30, 0xac, 0xde, 0x35}};
constexpr Guid surface_id{0x0cfbaf3a, 0x9ff6, 0x429a, {0x99, 0xb3, 0xa2, 0x79, 0x6a, 0xf8, 0xb8, 0x9b}};
constexpr Guid volume_id{0x24f416e6, 0x1f67, 0x4aa7, {0xb8, 0x8e, 0xd3, 0x3f, 0x6f, 0x31, 0x28, 0xa1}};
constexpr Guid swap_chain_id{0x794950f2, 0xadfc, 0x458a, {0x90, 0x5e, 0x10, 0xa1, 0x0b, 0x0b, 0x50, 0x3b}};
constexpr Guid swap_chain_ex_id{0x91886caf, 0x1c3d, 0x4d2e, {0xa0, 0xab, 0x3e, 0x4c, 0x7d, 0x8d, 0x33, 0x03}};
constexpr Guid declaration_id{0xdd13c59c, 0x36fa, 0x4098, {0xa8, 0xfb, 0xc7, 0xed, 0x39, 0xdc, 0x85, 0x46}};
constexpr Guid vertex_shader_id{0xefc5557e, 0x6265, 0x4613, {0x8a, 0x94, 0x43, 0x85, 0x78, 0x89, 0xeb, 0x36}};
constexpr Guid pixel_shader_id{0x6d3bdbdc, 0x5b02, 0x4415, {0xb8, 0x52, 0xce, 0x5e, 0x8b, 0xcc, 0xb2, 0x89}};
constexpr Guid state_block_id{0xb07c4fe5, 0x310d, 0x4ba8, {0xa2, 0x3c, 0x4f, 0x0f, 0x20, 0x6f, 0x21, 0x8b}};
constexpr Guid query_id{0xd9771460, 0xa695, 0x4f26, {0xbb, 0xd3, 0x27, 0xb8, 0x40, 0xb5, 0x41, 0xcc}};

bool accepts(Kind kind, bool ex, const Guid& id) {
    if (id == unknown_id) return true;
    switch (kind) {
    case Direct3D: return id == d3d9_id || (ex && id == d3d9ex_id);
    case Device: return id == device_id || (ex && id == device_ex_id);
    case SwapChain: return id == swap_chain_id || (ex && id == swap_chain_ex_id);
    case Surface: return id == surface_id || id == resource_id;
    case Texture: return id == texture_id || id == base_texture_id || id == resource_id;
    case CubeTexture: return id == cube_id || id == base_texture_id || id == resource_id;
    case VolumeTexture: return id == volume_texture_id || id == base_texture_id || id == resource_id;
    case Volume: return id == volume_id;
    case VertexBuffer: return id == vertex_buffer_id || id == resource_id;
    case IndexBuffer: return id == index_buffer_id || id == resource_id;
    case DeclarationObject: return id == declaration_id;
    case VertexShader: return id == vertex_shader_id;
    case PixelShader: return id == pixel_shader_id;
    case StateBlock: return id == state_block_id;
    case Query: return id == query_id;
    default: return false;
    }
}

// Vtable layouts, as published for each interface. Every slot is named.
constexpr Name unknown_methods[] = {"QueryInterface", "AddRef", "Release"};
constexpr Name direct3d_methods[] = {
    "RegisterSoftwareDevice", "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount", "EnumAdapterModes",
    "GetAdapterDisplayMode", "CheckDeviceType", "CheckDeviceFormat", "CheckDeviceMultiSampleType",
    "CheckDepthStencilMatch", "CheckDeviceFormatConversion", "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice",
    "GetAdapterModeCountEx", "EnumAdapterModesEx", "GetAdapterDisplayModeEx", "CreateDeviceEx", "GetAdapterLUID"
};
constexpr Name device_methods[] = {
    "TestCooperativeLevel", "GetAvailableTextureMem", "EvictManagedResources", "GetDirect3D", "GetDeviceCaps",
    "GetDisplayMode", "GetCreationParameters", "SetCursorProperties", "SetCursorPosition", "ShowCursor",
    "CreateAdditionalSwapChain", "GetSwapChain", "GetNumberOfSwapChains", "Reset", "Present", "GetBackBuffer",
    "GetRasterStatus", "SetDialogBoxMode", "SetGammaRamp", "GetGammaRamp", "CreateTexture", "CreateVolumeTexture",
    "CreateCubeTexture", "CreateVertexBuffer", "CreateIndexBuffer", "CreateRenderTarget", "CreateDepthStencilSurface",
    "UpdateSurface", "UpdateTexture", "GetRenderTargetData", "GetFrontBufferData", "StretchRect", "ColorFill",
    "CreateOffscreenPlainSurface", "SetRenderTarget", "GetRenderTarget", "SetDepthStencilSurface",
    "GetDepthStencilSurface", "BeginScene", "EndScene", "Clear", "SetTransform", "GetTransform", "MultiplyTransform",
    "SetViewport", "GetViewport", "SetMaterial", "GetMaterial", "SetLight", "GetLight", "LightEnable",
    "GetLightEnable", "SetClipPlane", "GetClipPlane", "SetRenderState", "GetRenderState", "CreateStateBlock",
    "BeginStateBlock", "EndStateBlock", "SetClipStatus", "GetClipStatus", "GetTexture", "SetTexture",
    "GetTextureStageState", "SetTextureStageState", "GetSamplerState", "SetSamplerState", "ValidateDevice",
    "SetPaletteEntries", "GetPaletteEntries", "SetCurrentTexturePalette", "GetCurrentTexturePalette",
    "SetScissorRect", "GetScissorRect", "SetSoftwareVertexProcessing", "GetSoftwareVertexProcessing",
    "SetNPatchMode", "GetNPatchMode", "DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP",
    "DrawIndexedPrimitiveUP", "ProcessVertices", "CreateVertexDeclaration", "SetVertexDeclaration",
    "GetVertexDeclaration", "SetFVF", "GetFVF", "CreateVertexShader", "SetVertexShader", "GetVertexShader",
    "SetVertexShaderConstantF", "GetVertexShaderConstantF", "SetVertexShaderConstantI", "GetVertexShaderConstantI",
    "SetVertexShaderConstantB", "GetVertexShaderConstantB", "SetStreamSource", "GetStreamSource",
    "SetStreamSourceFreq", "GetStreamSourceFreq", "SetIndices", "GetIndices", "CreatePixelShader",
    "SetPixelShader", "GetPixelShader", "SetPixelShaderConstantF", "GetPixelShaderConstantF",
    "SetPixelShaderConstantI", "GetPixelShaderConstantI", "SetPixelShaderConstantB", "GetPixelShaderConstantB",
    "DrawRectPatch", "DrawTriPatch", "DeletePatch", "CreateQuery",
    "SetConvolutionMonoKernel", "ComposeRects", "PresentEx", "GetGPUThreadPriority", "SetGPUThreadPriority",
    "WaitForVBlank", "CheckResourceResidency", "SetMaximumFrameLatency", "GetMaximumFrameLatency",
    "CheckDeviceState", "CreateRenderTargetEx", "CreateOffscreenPlainSurfaceEx", "CreateDepthStencilSurfaceEx",
    "ResetEx", "GetDisplayModeEx"
};
constexpr Name swap_chain_methods[] = {
    "ChainPresent", "GetFrontBufferData", "GetBackBuffer", "GetRasterStatus", "GetDisplayMode", "GetDevice",
    "GetPresentParameters", "GetLastPresentCount", "GetPresentStats", "GetDisplayModeEx"
};
constexpr Name resource_methods[] = {
    "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType"
};
constexpr Name surface_methods[] = {"GetContainer", "SurfaceDesc", "LockRect", "UnlockRect", "GetDC", "ReleaseDC"};
constexpr Name base_texture_methods[] = {
    "SetLOD", "GetLOD", "GetLevelCount", "SetAutoGenFilterType", "GetAutoGenFilterType", "GenerateMipSubLevels"
};
constexpr Name texture_methods[] = {"GetLevelDesc", "GetSurfaceLevel", "LevelLockRect", "LevelUnlockRect", "AddDirtyRect"};
constexpr Name volume_texture_methods[] = {"VolumeLevelDesc", "GetVolumeLevel", "LevelLockBox", "LevelUnlockBox", "AddDirtyBox"};
constexpr Name volume_methods[] = {
    "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetContainer", "VolumeDesc", "LockBox", "UnlockBox"
};
constexpr Name buffer_methods[] = {"Lock", "Unlock", "BufferDesc"};
constexpr Name declaration_methods[] = {"GetDevice", "GetDeclaration"};
constexpr Name shader_methods[] = {"GetDevice", "GetFunction"};
constexpr Name state_block_methods[] = {"GetDevice", "Capture", "Apply"};
constexpr Name query_methods[] = {"GetDevice", "QueryType", "GetDataSize", "Issue", "GetData"};
// The shader validator returned by Direct3DShaderValidatorCreate9.
constexpr Name validator_methods[] = {"ValidatorBegin", "ValidatorInstruction", "ValidatorEnd"};

std::vector<Name> methods(Kind kind) {
    std::vector<Name> out(std::begin(unknown_methods), std::end(unknown_methods));
    auto add = [&](auto& list) { out.insert(out.end(), std::begin(list), std::end(list)); };
    switch (kind) {
    case Direct3D: add(direct3d_methods); break;
    case Device: add(device_methods); break;
    case SwapChain: add(swap_chain_methods); break;
    case Surface: add(resource_methods); add(surface_methods); break;
    case Texture: case CubeTexture: add(resource_methods); add(base_texture_methods); add(texture_methods); break;
    case VolumeTexture: add(resource_methods); add(base_texture_methods); add(volume_texture_methods); break;
    case Volume: add(volume_methods); break;
    case VertexBuffer: case IndexBuffer: add(resource_methods); add(buffer_methods); break;
    case DeclarationObject: add(declaration_methods); break;
    case VertexShader: case PixelShader: add(shader_methods); break;
    case StateBlock: add(state_block_methods); break;
    case Query: add(query_methods); break;
    case Validator: add(validator_methods); break;
    default: break;
    }
    return out;
}

// Wire structures (Win64).
struct PresentParameters {
    Dword width, height, format, count, multisample, quality, effect, pad;
    Va window;
    Dword windowed, auto_depth, depth_format, flags, refresh, interval;
};
static_assert(sizeof(PresentParameters) == 64 && offsetof(PresentParameters, window) == 32);
struct DisplayMode { Dword width, height, refresh, format; };
struct DisplayModeEx { Dword size, width, height, refresh, format, ordering; };
// InVBlank and ScanLine of a virtual beam that draws 60 pictures a second, with
// 45 lines of vertical blank. Programs wait for it to move.
std::array<Dword,2> raster_status() {
    using namespace std::chrono;
    constexpr nanoseconds refresh{1'000'000'000 / 60};
    const auto lines = Dword(desktop::screen.bottom);
    const auto now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()) % refresh;
    const auto line = Dword(now.count() * (lines + 45) / refresh.count());
    return {line >= lines, line < lines ? line : 0};
}
struct SurfaceDesc { Dword format, type, usage, pool, multisample, quality, width, height; };
struct VolumeDesc { Dword format, type, usage, pool, width, height, depth; };
struct BufferDesc { Dword format, type, usage, pool, size, fvf; };
struct LockedRect { std::int32_t pitch; Dword pad; Va bits; };
struct LockedBox { std::int32_t row, slice; Va bits; };
struct Rect { std::int32_t left, top, right, bottom; };
struct Box { Dword left, top, right, bottom, front, back; };
struct Viewport { Dword x, y, width, height; float min_z, max_z; };
struct ColorValue { float r, g, b, a; };
struct Material { ColorValue diffuse, ambient, specular, emissive; float power; };
struct Light {
    Dword type;
    ColorValue diffuse, specular, ambient;
    std::array<float,3> position, direction;
    float range, falloff, attenuation0, attenuation1, attenuation2, theta, phi;
};
struct Element { std::uint16_t stream, offset; std::uint8_t type, method, usage, index; };
struct CreationParameters { Dword adapter, type; Va focus; Dword flags, pad; };
static_assert(sizeof(Material) == 68 && sizeof(Light) == 104 && sizeof(Element) == 8 && sizeof(LockedRect) == 16);
static_assert(sizeof(CreationParameters) == 24 && sizeof(Viewport) == 24);

struct AdapterIdentifier {
    char driver[512], description[512], device_name[32];
    std::int64_t driver_version;
    Dword vendor, device, subsystem, revision;
    Guid identifier;
    Dword whql;
    Dword pad;
};
static_assert(sizeof(AdapterIdentifier) == 1104 && offsetof(AdapterIdentifier, identifier) == 1080);

std::array<float,4> unpack_color(Dword c) {
    return {float((c >> 16) & 255) / 255.f, float((c >> 8) & 255) / 255.f, float(c & 255) / 255.f, float(c >> 24) / 255.f};
}

float as_float(Dword v) { float f; std::memcpy(&f, &v, 4); return f; }
Dword as_dword(float f) { Dword v; std::memcpy(&v, &f, 4); return v; }

// Render states (D3DRENDERSTATETYPE).
enum : unsigned {
    RsZEnable = 7, RsFillMode = 8, RsShadeMode = 9, RsZWriteEnable = 14, RsAlphaTestEnable = 15, RsLastPixel = 16,
    RsSrcBlend = 19, RsDestBlend = 20, RsCullMode = 22, RsZFunc = 23, RsAlphaRef = 24, RsAlphaFunc = 25,
    RsDitherEnable = 26, RsAlphaBlendEnable = 27, RsFogEnable = 28, RsSpecularEnable = 29, RsFogColor = 34,
    RsFogTableMode = 35, RsFogStart = 36, RsFogEnd = 37, RsFogDensity = 38, RsRangeFogEnable = 48,
    RsStencilEnable = 52, RsStencilFail = 53, RsStencilZFail = 54, RsStencilPass = 55, RsStencilFunc = 56,
    RsStencilRef = 57, RsStencilMask = 58, RsStencilWriteMask = 59, RsTextureFactor = 60, RsWrap0 = 128,
    RsClipping = 136, RsLighting = 137, RsAmbient = 139, RsFogVertexMode = 140, RsColorVertex = 141,
    RsLocalViewer = 142, RsNormalizeNormals = 143, RsDiffuseMaterialSource = 145, RsSpecularMaterialSource = 146,
    RsAmbientMaterialSource = 147, RsEmissiveMaterialSource = 148, RsVertexBlend = 151, RsClipPlaneEnable = 152,
    RsPointSize = 154, RsPointSizeMin = 155, RsPointSpriteEnable = 156, RsPointScaleEnable = 157,
    RsPointScaleA = 158, RsPointScaleB = 159, RsPointScaleC = 160, RsMultisampleAntialias = 161,
    RsMultisampleMask = 162, RsPatchEdgeStyle = 163, RsDebugMonitorToken = 165, RsPointSizeMax = 166,
    RsIndexedVertexBlendEnable = 167, RsColorWriteEnable = 168, RsTweenFactor = 170, RsBlendOp = 171,
    RsPositionDegree = 172, RsNormalDegree = 173, RsScissorTestEnable = 174, RsSlopeScaleDepthBias = 175,
    RsAntialiasedLineEnable = 176, RsMinTessellationLevel = 178, RsMaxTessellationLevel = 179,
    RsAdaptiveTessX = 180, RsAdaptiveTessY = 181, RsAdaptiveTessZ = 182, RsAdaptiveTessW = 183,
    RsEnableAdaptiveTessellation = 184, RsTwoSidedStencilMode = 185, RsCcwStencilFail = 186,
    RsCcwStencilZFail = 187, RsCcwStencilPass = 188, RsCcwStencilFunc = 189, RsColorWriteEnable1 = 190,
    RsColorWriteEnable2 = 191, RsColorWriteEnable3 = 192, RsBlendFactor = 193, RsSrgbWriteEnable = 194,
    RsDepthBias = 195, RsWrap8 = 198, RsSeparateAlphaBlendEnable = 206, RsSrcBlendAlpha = 207,
    RsDestBlendAlpha = 208, RsBlendOpAlpha = 209
};

// Texture stage states.
enum : unsigned {
    TssColorOp = 1, TssColorArg1, TssColorArg2, TssAlphaOp, TssAlphaArg1, TssAlphaArg2, TssBumpEnvMat00,
    TssBumpEnvMat01, TssBumpEnvMat10, TssBumpEnvMat11, TssTexCoordIndex, TssBumpEnvLScale = 22,
    TssBumpEnvLOffset = 23, TssTextureTransformFlags = 24, TssColorArg0 = 26, TssAlphaArg0 = 27,
    TssResultArg = 28, TssConstant = 32
};
// Sampler states.
enum : unsigned {
    SampAddressU = 1, SampAddressV, SampAddressW, SampBorderColor, SampMagFilter, SampMinFilter, SampMipFilter,
    SampMipMapLodBias, SampMaxMipLevel, SampMaxAnisotropy, SampSrgbTexture, SampElementIndex, SampDmapOffset
};

// State partitions used by D3DSBT_PIXELSTATE and D3DSBT_VERTEXSTATE.
constexpr unsigned pixel_render_states[] = {
    RsZEnable, RsFillMode, RsShadeMode, RsZWriteEnable, RsAlphaTestEnable, RsLastPixel, RsSrcBlend, RsDestBlend,
    RsZFunc, RsAlphaRef, RsAlphaFunc, RsDitherEnable, RsFogStart, RsFogEnd, RsFogDensity, RsAlphaBlendEnable,
    RsDepthBias, RsStencilEnable, RsStencilFail, RsStencilZFail, RsStencilPass, RsStencilFunc, RsStencilRef,
    RsStencilMask, RsStencilWriteMask, RsTextureFactor, 128, 129, 130, 131, 132, 133, 134, 135,
    RsColorWriteEnable, RsBlendOp, RsScissorTestEnable, RsSlopeScaleDepthBias, RsAntialiasedLineEnable,
    RsTwoSidedStencilMode, RsCcwStencilFail, RsCcwStencilZFail, RsCcwStencilPass, RsCcwStencilFunc,
    RsColorWriteEnable1, RsColorWriteEnable2, RsColorWriteEnable3, RsBlendFactor, RsSrgbWriteEnable,
    198, 199, 200, 201, 202, 203, 204, 205, RsSeparateAlphaBlendEnable, RsSrcBlendAlpha, RsDestBlendAlpha,
    RsBlendOpAlpha
};
constexpr unsigned vertex_render_states[] = {
    RsCullMode, RsFogEnable, RsFogColor, RsFogTableMode, RsFogStart, RsFogEnd, RsFogDensity, RsRangeFogEnable,
    RsAmbient, RsColorVertex, RsFogVertexMode, RsClipping, RsLighting, RsLocalViewer, RsEmissiveMaterialSource,
    RsAmbientMaterialSource, RsDiffuseMaterialSource, RsSpecularMaterialSource, RsVertexBlend, RsClipPlaneEnable,
    RsPointSize, RsPointSizeMin, RsPointSpriteEnable, RsPointScaleEnable, RsPointScaleA, RsPointScaleB,
    RsPointScaleC, RsMultisampleAntialias, RsMultisampleMask, RsPatchEdgeStyle, RsPointSizeMax,
    RsIndexedVertexBlendEnable, RsTweenFactor, RsPositionDegree, RsNormalDegree, RsMinTessellationLevel,
    RsMaxTessellationLevel, RsAdaptiveTessX, RsAdaptiveTessY, RsAdaptiveTessZ, RsAdaptiveTessW,
    RsEnableAdaptiveTessellation, RsNormalizeNormals, RsSpecularEnable, RsShadeMode
};
constexpr unsigned pixel_stage_states[] = {
    TssColorOp, TssColorArg1, TssColorArg2, TssAlphaOp, TssAlphaArg1, TssAlphaArg2, TssBumpEnvMat00,
    TssBumpEnvMat01, TssBumpEnvMat10, TssBumpEnvMat11, TssBumpEnvLScale, TssBumpEnvLOffset, TssColorArg0,
    TssAlphaArg0, TssResultArg, TssConstant
};
constexpr unsigned vertex_stage_states[] = {TssTexCoordIndex, TssTextureTransformFlags};

constexpr unsigned sampler_slots = 21; // 0-15 pixel, 16 displacement map, 17-20 vertex
std::optional<unsigned> sampler_slot(Dword sampler) {
    if (sampler < 16) return sampler;
    if (sampler == 256) return 16;
    if (sampler >= 257 && sampler <= 260) return 17 + (sampler - 257);
    return std::nullopt;
}

struct Stream { Va buffer{}; Dword offset{}, stride{}, frequency{1}; };
struct LightSlot { Light light{}; bool enabled{}; };

struct State {
    std::array<Dword,256> render{};
    std::array<std::array<Dword,33>,8> stage{};
    std::array<std::array<Dword,14>,sampler_slots> sampler{};
    std::array<Va,sampler_slots> textures{};
    std::array<Matrix,512> transforms{};
    Material material{};
    std::map<Dword,LightSlot> lights;
    std::array<std::array<float,4>,6> clip_planes{};
    Viewport viewport{};
    Rect scissor{};
    Va declaration{};
    Dword fvf{};
    Va vertex_shader{}, pixel_shader{};
    std::array<Stream,16> streams{};
    Va indices{};
    std::array<std::array<float,4>,256> vs_f{};
    std::array<std::array<float,4>,224> ps_f{};
    std::array<std::array<std::int32_t,4>,16> vs_i{}, ps_i{};
    std::array<Dword,16> vs_b{}, ps_b{};
    Dword base_vertex{}; // D3D8 binds it with the index buffer
};

struct Mask {
    std::bitset<256> render;
    std::array<std::bitset<33>,8> stage;
    std::array<std::bitset<14>,sampler_slots> sampler;
    std::bitset<sampler_slots> textures;
    std::bitset<512> transforms;
    bool material{}, viewport{}, scissor{}, declaration{}, vertex_shader{}, pixel_shader{}, indices{};
    std::set<Dword> lights;
    std::bitset<6> clip_planes;
    std::bitset<16> streams, frequencies;
    std::bitset<256> vs_f;
    std::bitset<224> ps_f;
    std::bitset<16> vs_i, ps_i, vs_b, ps_b;
};

void default_state(State& s, bool depth) {
    s.render.fill(0);
    auto& r = s.render;
    r[RsZEnable] = depth;
    r[RsFillMode] = 3;
    r[RsShadeMode] = 2;
    r[RsZWriteEnable] = 1;
    r[RsLastPixel] = 1;
    r[RsSrcBlend] = 2;
    r[RsDestBlend] = 1;
    r[RsCullMode] = 3;
    r[RsZFunc] = 4;
    r[RsAlphaFunc] = 8;
    r[RsFogStart] = as_dword(0.f);
    r[RsFogEnd] = as_dword(1.f);
    r[RsFogDensity] = as_dword(1.f);
    r[RsStencilFail] = r[RsStencilZFail] = r[RsStencilPass] = 1;
    r[RsStencilFunc] = 8;
    r[RsStencilMask] = r[RsStencilWriteMask] = 0xffffffff;
    r[RsTextureFactor] = 0xffffffff;
    r[RsClipping] = 1;
    r[RsLighting] = 1;
    r[RsColorVertex] = 1;
    r[RsLocalViewer] = 1;
    r[RsDiffuseMaterialSource] = 1;
    r[RsSpecularMaterialSource] = 2;
    r[RsPointSize] = as_dword(1.f);
    r[RsPointSizeMin] = as_dword(1.f);
    r[RsPointScaleA] = as_dword(1.f);
    r[RsMultisampleAntialias] = 1;
    r[RsMultisampleMask] = 0xffffffff;
    r[RsPointSizeMax] = as_dword(256.f);
    r[RsColorWriteEnable] = r[RsColorWriteEnable1] = r[RsColorWriteEnable2] = r[RsColorWriteEnable3] = 15;
    r[RsBlendOp] = r[RsBlendOpAlpha] = 1;
    r[RsPositionDegree] = 3;
    r[RsNormalDegree] = 1;
    r[RsMinTessellationLevel] = r[RsMaxTessellationLevel] = as_dword(1.f);
    r[RsAdaptiveTessZ] = as_dword(1.f);
    r[RsCcwStencilFail] = r[RsCcwStencilZFail] = r[RsCcwStencilPass] = 1;
    r[RsCcwStencilFunc] = 8;
    r[RsBlendFactor] = 0xffffffff;
    r[RsSrcBlendAlpha] = 2;
    r[RsDestBlendAlpha] = 1;
    r[RsDebugMonitorToken] = 0;
    for (unsigned i = 0; i < 8; ++i) {
        auto& t = s.stage[i];
        t.fill(0);
        t[TssColorOp] = i ? 1 : 4;
        t[TssColorArg1] = 2;
        t[TssColorArg2] = 1;
        t[TssAlphaOp] = i ? 1 : 2;
        t[TssAlphaArg1] = 2;
        t[TssAlphaArg2] = 1;
        t[TssTexCoordIndex] = i;
        t[TssColorArg0] = t[TssAlphaArg0] = t[TssResultArg] = 1;
    }
    for (auto& sampler : s.sampler) {
        sampler.fill(0);
        sampler[SampAddressU] = sampler[SampAddressV] = sampler[SampAddressW] = 1;
        sampler[SampMagFilter] = sampler[SampMinFilter] = 1;
        sampler[SampMaxAnisotropy] = 1;
    }
    for (auto& m : s.transforms) m = identity;
    s.material = {};
    s.lights.clear();
    for (auto& p : s.clip_planes) p = {};
    s.fvf = 0;
    for (auto& f : s.vs_f) f = {};
    for (auto& f : s.ps_f) f = {};
    for (auto& f : s.vs_i) f = {};
    for (auto& f : s.ps_i) f = {};
    s.vs_b.fill(0);
    s.ps_b.fill(0);
    for (auto& stream : s.streams) stream.frequency = 1;
}

void mark_all(Mask& m) {
    m.render.set();
    for (auto& s : m.stage) s.set();
    for (auto& s : m.sampler) s.set();
    m.textures.set();
    m.transforms.set();
    m.material = m.viewport = m.scissor = m.declaration = m.vertex_shader = m.pixel_shader = m.indices = true;
    m.clip_planes.set();
    m.streams.set();
    m.frequencies.set();
    m.vs_f.set(); m.ps_f.set(); m.vs_i.set(); m.ps_i.set(); m.vs_b.set(); m.ps_b.set();
}

void mark_pixel(Mask& m) {
    for (auto s : pixel_render_states) m.render.set(s);
    for (auto& stage : m.stage) for (auto s : pixel_stage_states) stage.set(s);
    for (unsigned i = 0; i < sampler_slots; ++i) {
        m.sampler[i].set();
        m.sampler[i].reset(SampDmapOffset);
    }
    m.pixel_shader = true;
    m.ps_f.set(); m.ps_i.set(); m.ps_b.set();
}

void mark_vertex(Mask& m, const State& device) {
    for (auto s : vertex_render_states) m.render.set(s);
    for (auto& stage : m.stage) for (auto s : vertex_stage_states) stage.set(s);
    for (unsigned i = 0; i < sampler_slots; ++i) m.sampler[i].set(SampDmapOffset);
    for (const auto& [index, light] : device.lights) m.lights.insert(index);
    m.declaration = m.vertex_shader = true;
    m.frequencies.set();
    m.vs_f.set(); m.vs_i.set(); m.vs_b.set();
}

struct Chain {
    PresentParameters params{};
    std::vector<Va> back_buffers;
    Va window{};
    Dword presents{};
    std::vector<std::byte> front;        // last presented BGRA frame
    Dword front_width{}, front_height{};
};

struct PrivateData { std::vector<std::byte> bytes; bool unknown{}; Va object{}; };

// Scoped to one immutable bytecode object (or one fixed-function stage).
// Keep the most recent variant at the front. Contiguous entries avoid
// per-draw list nodes. The source cache is consulted only on misses.
template<class Link, class State = std::nullptr_t>
class ShaderVariants {
    struct Entry {
        Link link;
        State state;
        metal::Shader shader;
    };
    std::vector<Entry> entries;
    // Rotate byte indices, not the fixed-function states and link vectors.
    std::array<std::uint8_t,32> order{};
public:
    template<class Compile>
    metal::Shader get(const Link& link, const State& state, Compile compile) {
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto index = order[i];
            const auto& entry = entries[index];
            if (entry.link != link || entry.state != state) continue;
            if (i) {
                std::memmove(order.data() + 1, order.data(), i);
                order[0] = index;
            }
            return entry.shader;
        }
        auto shader = compile();
        const auto index = entries.size() == order.size() ? order.back() : std::uint8_t(entries.size());
        if (index == entries.size()) entries.push_back({link,state,shader});
        else entries[index] = {link,state,shader};
        std::memmove(order.data() + 1, order.data(), entries.size() - 1);
        order[0] = index;
        return shader;
    }
};

struct ShaderData {
    Program program;
    // SM3 extra varyings depend only on the program's output declarations.
    std::vector<Extra> extras;
    ShaderVariants<VertexLink> vertices;
    ShaderVariants<PixelLink> pixels;
};

struct DeviceData {
    Va direct3d{};
    CreationParameters creation{};
    bool ex{};
    State state;
    std::unique_ptr<struct BlockData> recording;
    std::array<Va,4> targets{};
    Va depth{};
    Va chain{};
    Va auto_depth{};
    std::map<Dword, Va> fvf_declarations;
    bool in_scene{}, lost{}, cursor{}, cursor_shown{};
    std::map<Dword, std::array<Dword,256>> palettes;
    std::array<Dword,3> clip_status{};
    std::vector<Va> active_queries;
    std::set<Va> owned; // D3D8 shaders, declarations and blocks: handles, not references
    bool software{};
    Dword frame_latency{3};
    std::array<std::uint16_t,768> gamma{};
    Dword texture_palette{};
};

struct BlockData {
    State state;
    Mask mask;
};

struct Object {
    Kind kind{};
    Api api{};
    Dword references{1}, internal{};
    Va device{};
    Va container{};    // sub-objects forward their reference count here
    // Resources.
    Dword format{}, usage{}, pool{}, width{}, height{}, depth{}, levels{1}, multisample{}, quality{};
    Dword priority{}, lod{}, filter{2}, fvf{}, size{};
    std::map<Guid, PrivateData> private_data;
    std::vector<Va> children;  // texture levels (by face, then level) or volumes
    Dword level{}, face{};
    metal::Image image;                // texture storage, shared by its levels
    metal::Image target_view;          // a level/face as a render target
    // Two encodings per mip plus the sRGB target view. Allocate this
    // table only for resources that actually need a view.
    using Views = std::map<Dword, metal::Image>;
    std::unique_ptr<Views> views;
    Va memory{};                       // system-memory pools and buffers: guest storage
    Va lock{};                         // lock staging buffer
    Dword lock_flags{}, lock_count{};
    Rect lock_rect{};
    Box lock_box{};
    Dword dirty_begin{}, dirty_end{};
    Rect dirty_rect{};                 // system-memory textures: changes UpdateTexture has not copied
    bool fresh{};                      // managed, and never drawn: every change counts
    bool ex{}, dc{}, lockable{true}, counted{};
    // Swap-chain back buffers, the implicit swap chain and the automatic
    // depth surface: their own count, holding a device reference while it
    // is nonzero; the device or swap chain frees them.
    bool implicit{};
    bool orphan{}; // a back buffer still referenced after its swap chain dropped it
    metal::Vertices buffer;
    // Other objects.
    std::vector<Element> elements;
    std::shared_ptr<ShaderData> shader;
    std::unique_ptr<BlockData> block;
    std::unique_ptr<DeviceData> data;
    std::unique_ptr<Chain> chain;
    Dword query_type{}, query_state{};
    std::uint64_t query_result{};
    std::chrono::steady_clock::time_point query_time{};
};

Dword vertex_count(Dword primitive, Dword count) {
    switch (primitive) {
    case 1: return count;
    case 2: return count * 2;
    case 3: return count + 1;
    case 4: return count * 3;
    case 5: case 6: return count + 2;
    default: return 0;
    }
}

std::optional<metal::VertexFormat> element_format(std::uint8_t type, Attribute& kind) {
    kind = Attribute::Float;
    switch (type) {
    case 0: return metal::VertexFormat::Float;
    case 1: return metal::VertexFormat::Float2;
    case 2: return metal::VertexFormat::Float3;
    case 3: return metal::VertexFormat::Float4;
    case 4: return metal::VertexFormat::Color;
    case 5: kind = Attribute::Uint; return metal::VertexFormat::UInt8x4;
    case 6: kind = Attribute::Int; return metal::VertexFormat::Int16x2;
    case 7: kind = Attribute::Int; return metal::VertexFormat::Int16x4;
    case 8: return metal::VertexFormat::UNorm8x4;
    case 9: return metal::VertexFormat::SNorm16x2;
    case 10: return metal::VertexFormat::SNorm16x4;
    case 11: return metal::VertexFormat::UNorm16x2;
    case 12: return metal::VertexFormat::UNorm16x4;
    case 14: return metal::VertexFormat::SNorm10x3;
    case 15: return metal::VertexFormat::Half2;
    case 16: return metal::VertexFormat::Half4;
    default: return std::nullopt;
    }
}

unsigned element_size(std::uint8_t type) {
    constexpr unsigned sizes[] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8, 0};
    return type < 18 ? sizes[type] : 0;
}

std::vector<Element> fvf_elements(Dword fvf) {
    std::vector<Element> e;
    std::uint16_t offset = 0;
    auto add = [&](std::uint8_t type, std::uint8_t usage, std::uint8_t index) {
        e.push_back({0, offset, type, 0, usage, index});
        offset = std::uint16_t(offset + element_size(type));
    };
    const auto position = fvf & 0x400e;
    if (position == 0x4) add(3, PositionT, 0);
    else if (position == 0x4002) add(3, Position, 0);
    else if (position) {
        add(2, Position, 0);
        if (position >= 6 && position <= 0xe) {
            unsigned betas = (position - 4) / 2;
            const bool indices = fvf & 0x1000 || fvf & 0x8000;
            if (indices) --betas;
            if (betas) add(std::uint8_t(betas - 1), BlendWeight, 0);
            if (fvf & 0x1000) add(5, BlendIndices, 0);
            else if (fvf & 0x8000) add(4, BlendIndices, 0);
        }
    }
    if (fvf & 0x10) add(2, Normal, 0);
    if (fvf & 0x20) add(0, PointSize, 0);
    if (fvf & 0x40) add(4, Color, 0);
    if (fvf & 0x80) add(4, Color, 1);
    const unsigned textures = (fvf >> 8) & 0xf;
    for (unsigned i = 0; i < textures && i < 8; ++i) {
        const auto format = (fvf >> (16 + 2 * i)) & 3;
        const std::uint8_t type = format == 0 ? 1 : format == 1 ? 2 : format == 2 ? 3 : 0;
        add(type, TexCoord, std::uint8_t(i));
    }
    return e;
}

// Recover an FVF code from a declaration when one exists.
Dword elements_fvf(const std::vector<Element>& elements) {
    Dword fvf = 0;
    unsigned textures = 0;
    for (const auto& e : elements) {
        if (e.stream != 0) return 0;
        if (e.usage == Position && e.index == 0 && e.type == 2) fvf |= 0x2;
        else if (e.usage == PositionT && e.type == 3) fvf |= 0x4;
        else if (e.usage == Normal && e.type == 2) fvf |= 0x10;
        else if (e.usage == PointSize && e.type == 0) fvf |= 0x20;
        else if (e.usage == Color && e.index == 0 && e.type == 4) fvf |= 0x40;
        else if (e.usage == Color && e.index == 1 && e.type == 4) fvf |= 0x80;
        else if (e.usage == TexCoord && e.index == textures && e.type <= 3) {
            const Dword format = e.type == 1 ? 0 : e.type == 2 ? 1 : e.type == 3 ? 2 : 3;
            fvf |= format << (16 + 2 * textures);
            ++textures;
        } else return 0;
    }
    return fvf | (textures << 8);
}

metal::Factor blend_factor(Dword value) {
    switch (value) {
    case 1: return metal::Factor::Zero;
    case 2: return metal::Factor::One;
    case 3: return metal::Factor::SourceColor;
    case 4: return metal::Factor::InverseSourceColor;
    case 5: return metal::Factor::SourceAlpha;
    case 6: return metal::Factor::InverseSourceAlpha;
    case 7: return metal::Factor::DestinationAlpha;
    case 8: return metal::Factor::InverseDestinationAlpha;
    case 9: return metal::Factor::DestinationColor;
    case 10: return metal::Factor::InverseDestinationColor;
    case 11: return metal::Factor::SaturatedSourceAlpha;
    case 14: return metal::Factor::Constant;
    case 15: return metal::Factor::InverseConstant;
    default: return metal::Factor::One;
    }
}

metal::Combine blend_operation(Dword value) {
    switch (value) {
    case 2: return metal::Combine::Subtract;
    case 3: return metal::Combine::ReverseSubtract;
    case 4: return metal::Combine::Minimum;
    case 5: return metal::Combine::Maximum;
    default: return metal::Combine::Add;
    }
}

metal::Compare comparison(Dword value) {
    if (value < 1 || value > 8) return metal::Compare::Always;
    return metal::Compare(value - 1);
}

metal::StencilOp stencil_op(Dword value) {
    if (value < 1 || value > 8) return metal::StencilOp::Keep;
    return metal::StencilOp(value - 1);
}

bool trace_enabled() {
    static const bool enabled = std::getenv("TRANSMUTE_D3D9_TRACE") != nullptr;
    return enabled;
}

} // namespace

struct Runtime::Impl {
    Host host;
    Memory& memory;
    std::unordered_map<Va, Object> objects;
    std::array<std::array<Va, KindCount>, std::size_t(Api::Count)> tables{};
    std::array<Front, std::size_t(Api::Count)> fronts;
    Va scratch{};
    struct Compiled { metal::Shader shader; std::uint64_t used; };
    std::unordered_map<std::string, Compiled> shaders;
    std::size_t source_bytes{};
    std::uint64_t shader_clock{};
    static constexpr std::size_t recent_slots = 16;
    std::unique_ptr<std::shared_ptr<ShaderData>[]> recent_shaders;
    ShaderVariants<VertexLink, FixedVertex> fixed_vertices;
    ShaderVariants<PixelLink, FixedPixel> fixed_pixels;
    struct SamplerHash {
        std::size_t operator()(const std::array<Dword,8>& key) const {
            return std::hash<std::string_view>{}({reinterpret_cast<const char*>(key.data()), sizeof key});
        }
    };
    struct SamplerEntry { metal::Sampling sampler; std::uint64_t used; };
    std::unordered_map<std::array<Dword,8>, SamplerEntry, SamplerHash> samplers;
    std::uint64_t sampler_clock{};
    std::map<int, metal::Image> null_textures;
    std::set<Va> dying;

    explicit Impl(Host h) : host(std::move(h)), memory(host.memory) {}

    metal::Queue& queue() { return host.queue(); }

    static void trace(const std::string& text) {
        if (trace_enabled()) std::fprintf(stderr, "d3d9: %s\n", text.c_str());
    }

    Va allocate(std::size_t n) {
        const auto p = host.vm.allocate(std::max<std::size_t>(n, 1), true);
        if (!p) throw Error{out_of_memory};
        return p;
    }

    Va vtable(Kind kind, Api api) {
        auto& table = tables[std::size_t(api)][kind];
        if (table) return table;
        const auto& front = fronts[std::size_t(api)];
        const auto names = front.methods ? front.methods(kind) : methods(kind);
        const std::string prefix(front.methods ? front.prefix : "D3D9.");
        std::vector<Va> entries;
        entries.reserve(names.size());
        for (auto name : names) entries.push_back(host.register_service(prefix + std::string(name)));
        const auto p = allocate(entries.size() * sizeof(Va));
        memory.write(p, entries.data(), entries.size() * sizeof(Va));
        return table = p;
    }

    Object& get(Va p, Kind kind = KindCount) {
        auto it = objects.find(p);
        if (it == objects.end() || (kind != KindCount && it->second.kind != kind)) throw Error{invalid_call};
        return it->second;
    }
    Object* find(Va p, Kind kind = KindCount) {
        auto it = objects.find(p);
        if (it == objects.end() || (kind != KindCount && it->second.kind != kind)) return nullptr;
        return &it->second;
    }

    Va create(Kind kind, Va device = 0, Va container = 0, Api api = Api::D3D9) {
        if (device) api = get(device).api;
        const auto table = vtable(kind, api);
        const auto p = allocate(sizeof(Va));
        memory.write(p, table);
        auto& o = objects[p];
        o.kind = kind;
        o.api = api;
        o.device = device;
        o.container = container;
        const bool handle = api == Api::D3D8 && (kind == DeclarationObject || kind == VertexShader ||
                                                 kind == PixelShader || kind == StateBlock);
        if (handle && device) {
            // D3D8 names these by tokens that hold no reference on the device.
            o.references = 0;
            o.internal = 1;
            get(device).data->owned.insert(p);
        } else if (device && !container) {
            add_ref(device);
            o.counted = true;
        }
        return p;
    }

    Dword add_ref(Va p) {
        auto& o = get(p);
        if (o.implicit) {
            if (o.references++ == 0) add_ref(o.device);
            return o.references;
        }
        if (o.container) return add_ref(o.container);
        if (o.references++ == 0 && o.device) {
            o.counted = true;
            add_ref(o.device);
        }
        return get(p).references;
    }

    Dword release(Va p) {
        auto& o = get(p);
        if (o.implicit) {
            if (!o.references) return 0;
            const auto left = --o.references;
            if (!left) {
                const auto device = o.device;
                if (o.orphan) destroy(p);
                release(device);
            }
            return left;
        }
        if (o.container) return release(o.container);
        if (!o.references) return 0;
        const auto left = --o.references;
        if (!left && (!o.internal || o.kind == Device)) destroy(p);
        else if (!left && o.counted) {
            // Still bound somewhere, but no longer holding the device.
            o.counted = false;
            release(o.device);
        }
        return left;
    }

    void retain(Va p) {
        if (!p) return;
        auto& o = get(p);
        if (o.container && !o.implicit) retain(o.container);
        else ++o.internal;
    }

    void drop(Va p) {
        if (!p || dying.count(p)) return;
        auto* o = find(p);
        if (!o) return;
        if (o->container && !o->implicit) { drop(o->container); return; }
        if (o->internal) --o->internal;
        if (!o->internal && !o->references && o->kind != Device && !o->implicit) destroy(p);
    }

    void assign(Va& slot, Va value) {
        if (slot == value) return;
        retain(value);
        const auto old = slot;
        slot = value;
        drop(old);
    }

    void free_object(Va p) {
        if (trace_enabled()) std::fprintf(stderr, "d3d9: free %llx kind %u\n", (unsigned long long)p, unsigned(get(p).kind));
        auto& o = get(p);
        if (o.image || o.buffer || o.target_view || o.kind == Device) host.flush();
        if (o.memory) host.vm.release(o.memory);
        if (o.lock) host.vm.release(o.lock);
        const auto data = std::move(o.private_data);
        objects.erase(p);
        host.vm.release(p);
        for (const auto& [id, entry] : data) if (entry.unknown) guest_release(entry.object);
    }

    void release_state(State& s, const Mask* mask) {
        for (unsigned i = 0; i < sampler_slots; ++i) if (!mask || mask->textures[i]) { drop(s.textures[i]); s.textures[i] = 0; }
        for (unsigned i = 0; i < 16; ++i) if (!mask || mask->streams[i]) { drop(s.streams[i].buffer); s.streams[i].buffer = 0; }
        if (!mask || mask->indices) { drop(s.indices); s.indices = 0; }
        if (!mask || mask->declaration) { drop(s.declaration); s.declaration = 0; }
        if (!mask || mask->vertex_shader) { drop(s.vertex_shader); s.vertex_shader = 0; }
        if (!mask || mask->pixel_shader) { drop(s.pixel_shader); s.pixel_shader = 0; }
    }

    void destroy(Va p) {
        if (dying.count(p)) return;
        dying.insert(p);
        auto& o = get(p);
        const auto kind = o.kind;
        const auto device = o.device;
        if (kind == Device) {
            auto& d = *o.data;
            release_state(d.state, nullptr);
            if (d.recording) release_state(d.recording->state, &d.recording->mask);
            for (auto& t : d.targets) { drop(t); t = 0; }
            drop(d.depth);
            d.depth = 0;
            for (auto& [fvf, decl] : d.fvf_declarations) drop(decl);
            d.fvf_declarations.clear();
            for (auto handle : std::set<Va>(d.owned)) disown(d, handle);
            if (d.chain) destroy_tree(d.chain);
            if (d.auto_depth) destroy_tree(d.auto_depth);
            const auto direct3d = d.direct3d;
            dying.erase(p);
            free_object(p);
            if (direct3d) release(direct3d);
            return;
        }
        if (kind == StateBlock && o.block) release_state(o.block->state, &o.block->mask);
        for (auto child : std::vector<Va>(o.children)) destroy_tree(child);
        if (kind == SwapChain && o.chain) for (auto b : o.chain->back_buffers) destroy_tree(b);
        const bool counted = o.counted;
        dying.erase(p);
        free_object(p);
        if (counted && device && objects.count(device)) release(device);
    }

    void disown(DeviceData& d, Va handle) {
        if (d.owned.erase(handle)) drop(handle);
    }

    // Destroys an object owned by a container, regardless of its count.
    void destroy_tree(Va p) {
        auto* o = find(p);
        if (!o) return;
        if (o->implicit && o->references && !dying.count(o->device))
            if (auto* device = find(o->device); device && device->references > 1) --device->references;
        for (auto child : std::vector<Va>(o->children)) destroy_tree(child);
        if (o->kind == SwapChain && o->chain) for (auto b : o->chain->back_buffers) destroy_tree(b);
        free_object(p);
    }

    Va query_interface(Va self, Va iid, Va out) {
        if (!out) return invalid_call;
        auto& o = get(self);
        const auto id = memory.read<Guid>(iid);
        const auto& front = fronts[std::size_t(o.api)];
        if (!(front.accepts ? id == unknown_id || front.accepts(o.kind, id) : accepts(o.kind, o.ex, id))) {
            memory.write(out, Va{});
            return no_interface;
        }
        add_ref(self);
        memory.write(out, self);
        return ok;
    }

    // ---- IDirect3D9 ----------------------------------------------------

    static std::vector<std::pair<Dword,Dword>> mode_sizes() {
        const Dword w = desktop::screen.right, h = desktop::screen.bottom;
        std::vector<std::pair<Dword,Dword>> sizes;
        for (const auto& mode : desktop::Display::modes) sizes.emplace_back(mode.right, mode.bottom);
        std::sort(sizes.begin(), sizes.end());
        sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
        std::erase_if(sizes, [&](auto s) { return s.first > w || s.second > h; });
        return sizes;
    }
    static bool display_format(Dword f) { return f == X8R8G8B8 || f == R5G6B5 || f == X1R5G5B5 || f == A2R10G10B10; }
    static Dword mode_count(Dword format) { return display_format(format) ? Dword(mode_sizes().size()) : 0; }

    Va create_direct3d(bool ex, Api api = Api::D3D9) {
        const auto p = create(Direct3D, 0, 0, api);
        get(p).ex = ex;
        return p;
    }

    Va direct3d_method(Name op, Va self, Object& o, Args& c) {
        const auto adapter = Dword(c.arg(1));
        if (op == "GetAdapterCount") return 1;
        if (op == "RegisterSoftwareDevice") return ok;
        if (op == "GetAdapterMonitor") return adapter ? 0 : desktop::monitor;
        if (adapter != 0) return invalid_call;
        if (op == "GetAdapterIdentifier") {
            const auto out = c.arg(3);
            if (!out || Dword(c.arg(2)) & ~2u) return invalid_call;
            AdapterIdentifier id{};
            std::snprintf(id.driver, sizeof id.driver, "transmute_d3d9.dll");
            std::snprintf(id.description, sizeof id.description, "Transmute Metal");
            std::snprintf(id.device_name, sizeof id.device_name, "\\\\.\\DISPLAY1");
            id.driver_version = (std::int64_t(9) << 48) | (std::int64_t(18) << 32) | 1;
            id.vendor = 0x106b;
            id.device = 0x1;
            id.identifier = Guid{0x544d4458, 0x3944, 0x4d54, {0x54, 0x52, 0x41, 0x4e, 0x53, 0x4d, 0x55, 0x54}};
            id.whql = 1;
            memory.write(out, id);
            return ok;
        }
        if (op == "GetAdapterModeCount") return mode_count(Dword(c.arg(2)));
        if (op == "EnumAdapterModes" || op == "EnumAdapterModesEx") {
            Dword format = Dword(c.arg(2));
            if (op == "EnumAdapterModesEx") {
                if (!c.arg(2)) return invalid_call;
                format = memory.read<Dword>(c.arg(2) + 8);
            }
            const auto index = Dword(c.arg(3));
            const auto out = c.arg(4);
            if (!out) return invalid_call;
            const auto sizes = mode_sizes();
            if (!display_format(format) || index >= sizes.size()) return invalid_call;
            if (op == "EnumAdapterModes") memory.write(out, DisplayMode{sizes[index].first, sizes[index].second, 60, format});
            else memory.write(out, DisplayModeEx{24, sizes[index].first, sizes[index].second, 60, format, 1});
            return ok;
        }
        if (op == "GetAdapterModeCountEx") {
            if (!c.arg(2)) return 0;
            return mode_count(memory.read<Dword>(c.arg(2) + 8));
        }
        if (op == "GetAdapterDisplayMode") {
            if (!c.arg(2)) return invalid_call;
            memory.write(c.arg(2), DisplayMode{Dword(desktop::screen.right), Dword(desktop::screen.bottom), 60, X8R8G8B8});
            return ok;
        }
        if (op == "GetAdapterDisplayModeEx") {
            if (c.arg(2)) memory.write(c.arg(2), DisplayModeEx{24, Dword(desktop::screen.right), Dword(desktop::screen.bottom), 60, X8R8G8B8, 1});
            if (c.arg(3)) memory.write<Dword>(c.arg(3), 1);
            return ok;
        }
        if (op == "GetAdapterLUID") {
            if (!c.arg(2)) return invalid_call;
            memory.write<std::uint64_t>(c.arg(2), 0x544d4439);
            return ok;
        }
        const auto type = Dword(c.arg(2));
        if (op == "GetDeviceCaps") {
            if (!c.arg(3)) return invalid_call;
            if (type != 1 && type != 2 && type != 3) return invalid_call;
            if (type != 1) return not_available;
            write_caps(c.arg(3));
            return ok;
        }
        if (type != 1 && type != 2 && type != 3) return invalid_call;
        if (op == "CheckDeviceType") {
            const auto display = Dword(c.arg(3)), back = Dword(c.arg(4));
            const bool windowed = Dword(c.arg(5));
            if (type != 1) return not_available;
            if (!display_format(display)) return windowed && display == Unknown ? invalid_call : not_available;
            if (back == Unknown) return windowed ? ok : invalid_call;
            if (display == X8R8G8B8 && (back == X8R8G8B8 || back == A8R8G8B8)) return ok;
            if (display == R5G6B5 && back == R5G6B5) return ok;
            if (display == X1R5G5B5 && (back == X1R5G5B5 || back == A1R5G5B5)) return ok;
            if (display == A2R10G10B10 && back == A2R10G10B10 && !windowed) return ok;
            return not_available;
        }
        if (op == "CheckDeviceFormat") {
            const auto display = Dword(c.arg(3)), usage = Dword(c.arg(4)), resource = Dword(c.arg(5));
            const auto format = Dword(c.arg(6));
            if (display == Unknown) return invalid_call;
            if (type != 1 || !display_format(display)) return not_available;
            return check_format(usage, resource, format);
        }
        if (op == "CheckDeviceMultiSampleType") {
            const auto format = Dword(c.arg(3)), samples = Dword(c.arg(5));
            const auto quality = c.arg(6);
            if (type != 1) return not_available;
            if (!format_info(format)) return not_available;
            if (samples > 16) return invalid_call;
            if (samples == 0 || samples == 1) {
                if (quality) memory.write<Dword>(quality, 1);
                return ok;
            }
            return not_available;
        }
        if (op == "CheckDepthStencilMatch") {
            if (type != 1) return not_available;
            const auto target = Dword(c.arg(4)), depth = Dword(c.arg(5));
            if (!display_format(Dword(c.arg(3)))) return invalid_call;
            const auto* t = format_info(target);
            if (!t || !(t->flags & RenderTarget)) return not_available;
            return is_depth(depth) ? ok : not_available;
        }
        if (op == "CheckDeviceFormatConversion") {
            if (type != 1) return not_available;
            const auto source = format_info(Dword(c.arg(3))), target = format_info(Dword(c.arg(4)));
            if (!source || !target || (source->flags & (DepthFormat | Block)) || !(target->flags & RenderTarget))
                return not_available;
            return ok;
        }
        if (op == "CreateDevice" || op == "CreateDeviceEx") return create_device(self, o, c, op == "CreateDeviceEx");
        trace("unimplemented IDirect3D9::" + std::string(op));
        return not_implemented;
    }

    Dword check_format(Dword usage, Dword resource, Dword format) {
        const auto* f = format_info(format);
        if (resource == 6 || resource == 7) {
            // Vertex and index buffers.
            return (format == VertexData || format == Index16 || format == Index32) ? ok : not_available;
        }
        if (!f) return not_available;
        const bool depth = f->flags & DepthFormat;
        if (usage & 2) { // D3DUSAGE_DEPTHSTENCIL
            if (!depth || (resource != 1 && resource != 3)) return not_available;
            return ok;
        }
        if (depth) {
            // Depth textures are not sampled here.
            if (resource == 3 || resource == 5 || resource == 4) return not_available;
            return ok;
        }
        if ((usage & 1) && !(f->flags & RenderTarget)) return not_available;
        if (resource == 4 && (f->flags & Block)) return not_available;
        if ((f->flags & (Packed | Planar)) && (resource != 1 || usage)) return not_available;
        if ((usage & 0x100000) && !(f->storage == metal::Format::R32F || f->storage == metal::Format::Rgba32F))
            return not_available; // vertex textures
        if (usage & 0x400) { // D3DUSAGE_AUTOGENMIPMAP
            if (!(f->flags & RenderTarget) || f->convert != Convert::None) return no_autogen;
        }
        if ((usage & 0x40000) && f->storage != metal::Format::Bgra8 && f->storage != metal::Format::Rgba8)
            return not_available; // sRGB write
        if ((usage & 0x10000) && f->storage != metal::Format::Bgra8 && f->storage != metal::Format::Rgba8)
            return not_available; // sRGB read
        return ok;
    }

    void write_caps(Va out) {
        std::array<Dword, 76> caps{};
        auto put = [&](unsigned offset, Dword value) { caps[offset / 4] = value; };
        auto putf = [&](unsigned offset, float value) { caps[offset / 4] = as_dword(value); };
        put(0, 1);                       // D3DDEVTYPE_HAL
        put(8, 0x20000);                 // D3DCAPS_READ_SCANLINE
        put(12, 0x40000000 | 0x20000000 | 0x20000 | 0x10000000);
        put(16, 0x20 | 0x80 | 0x100 | 0x200);
        put(20, 0x80000000u | 1 | 2 | 4 | 8);
        put(24, 1);
        put(28, 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x1000 | 0x2000 | 0x4000 | 0x8000 |
                0x10000 | 0x80000 | 0x100000);
        put(32, 2 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x4000 | 0x8000 | 0x10000 |
                0x20000 | 0x40000 | 0x80000);
        put(36, 1 | 0x10 | 0x80 | 0x100 | 0x2000 | 0x10000 | 0x20000 | 0x100000 | 0x200000 | 0x400000 |
                0x1000000 | 0x2000000 | 0x4000000);
        put(40, 0xff);
        put(44, 0x3fff);
        put(48, 0x3fff);
        put(52, 0xff);
        put(56, 8 | 0x200 | 0x4000 | 0x80000);
        put(60, 1 | 4 | 0x40 | 0x400 | 0x800 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x200000);
        const Dword filters = 0x100 | 0x200 | 0x400 | 0x10000 | 0x20000 | 0x1000000 | 0x2000000 | 0x4000000;
        put(64, filters); put(68, filters); put(72, filters);
        put(76, 0x3f); put(80, 0x3f);
        put(84, 0x1f);
        put(88, 8192); put(92, 8192); put(96, 2048); put(100, 8192); put(104, 8192); put(108, 16);
        putf(112, 1e10f);
        putf(116, -32768.f); putf(120, -32768.f); putf(124, 32768.f); putf(128, 32768.f);
        putf(132, 0.f);
        put(136, 0x1ff);
        put(140, 8 | 0x80000 | 0x100000);
        put(144, 0x3ffffff & ~0x10000u);
        put(148, 8); put(152, 8);
        put(156, 1 | 2 | 8 | 0x10 | 0x20 | 0x100);
        put(160, 8); put(164, 6); put(168, 4); put(172, 0);
        putf(176, 256.f);
        put(180, 0xfffff); put(184, 0xfffff); put(188, 16); put(192, 508);
        put(196, 0xfffe0300); put(200, 256); put(204, 0xffff0300);
        putf(208, 8.f);
        put(212, 1 | 0x10 | 0x40);
        putf(216, 0.f);
        put(224, 0); put(228, 0); put(232, 1);
        put(236, 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x80 | 0x100 | 0x200);
        put(240, 4);
        put(244, 0x100 | 0x200 | 0x1000000 | 0x2000000);
        put(248, 1); put(252, 24); put(256, 32); put(260, 4);
        put(264, 0x1f); put(268, 24); put(272, 32); put(276, 4); put(280, 512);
        put(284, 0x100 | 0x1000000);
        put(288, 65535); put(292, 65535); put(296, 32768); put(300, 32768);
        memory.write(out, caps.data(), 304);
    }

    // ---- Device creation ----------------------------------------------

    Va create_device(Va self, Object& d3d, Args& c, bool ex) {
        const auto out = ex ? c.arg(7) : c.arg(6);
        const auto type = Dword(c.arg(2));
        const auto focus = c.arg(3);
        const auto flags = Dword(c.arg(4));
        const auto params = c.arg(5);
        if (out) memory.write(out, Va{});
        if (!out || !params) return invalid_call;
        if (type != 1) return type == 2 || type == 3 ? not_available : invalid_call;
        if (!(flags & (0x20 | 0x40 | 0x80))) return invalid_call;
        if (ex && !d3d.ex) return invalid_call;
        auto pp = memory.read<PresentParameters>(params);
        if (trace_enabled())
            std::fprintf(stderr, "d3d9: params %ux%u format %u count %u ms %u effect %u window %llx windowed %u depth %u/%u "
                         "flags %x interval %x\n", pp.width, pp.height, pp.format, pp.count, pp.multisample, pp.effect,
                         (unsigned long long)pp.window, pp.windowed, pp.auto_depth, pp.depth_format, pp.flags, pp.interval);
        // Windowed devices may have neither a focus nor a device window.
        if (!pp.window && !focus && !pp.windowed) return invalid_call;
        const auto device = create(Device, 0, 0, d3d.api);
        try {
            auto& o = get(device);
            o.ex = d3d.ex;
            o.data = std::make_unique<DeviceData>();
            auto& d = *o.data;
            d.direct3d = self;
            add_ref(self); // released again when the device is destroyed
            d.ex = d3d.ex;
            d.creation = {0, type, focus, flags, 0};
            d.software = flags & 0x20;
            for (unsigned i = 0; i < 256; ++i) d.gamma[i] = d.gamma[256 + i] = d.gamma[512 + i] = std::uint16_t(i * 257);
            if (auto result = setup_chain(device, pp, focus); result != ok) {
                destroy(device);
                return result;
            }
        } catch (...) {
            if (objects.count(device)) destroy(device);
            throw;
        }
        memory.write(params, pp);
        memory.write(out, device);
        return ok;
    }

    Dword validate_params(PresentParameters& pp, Va focus) {
        if (pp.effect < 1 || pp.effect > 5) return invalid_call;
        if (pp.count > 3) return invalid_call;
        if (pp.effect == 3 && pp.count > 1) return invalid_call;
        if (pp.multisample > 1) return invalid_call;
        const auto window = pp.window ? pp.window : focus;
        unsigned width{}, height{};
        if (!host.present || !host.present(window, width, height, true, {})) {
            // Not a window the GUI presents (the desktop, for one): use the
            // screen size, and presentation to it shows nothing.
            width = Dword(desktop::screen.right);
            height = Dword(desktop::screen.bottom);
        }
        if (pp.interval != 0 && pp.interval != 0x80000000 && (pp.interval > 8 || !std::has_single_bit(pp.interval))) return invalid_call;
        if (pp.windowed) {
            if (!pp.width) pp.width = width ? width : 1;
            if (!pp.height) pp.height = height ? height : 1;
            if (pp.format == Unknown) pp.format = X8R8G8B8;
        } else {
            if (pp.format == Unknown || !desktop::Display::valid({0, 0, std::int32_t(pp.width), std::int32_t(pp.height)})) return invalid_call;
        }
        const auto* f = format_info(pp.format);
        if (!f || !(f->flags & RenderTarget) || (f->flags & DepthFormat)) return invalid_call;
        if (pp.width > 16384 || pp.height > 16384) return invalid_call;
        if (pp.auto_depth && !is_depth(pp.depth_format)) return invalid_call;
        if (!pp.count) pp.count = 1;
        return ok;
    }

    Dword setup_chain(Va device, PresentParameters& pp, Va focus) {
        if (auto result = validate_params(pp, focus); result != ok) return result;
        auto& d = *get(device).data;
        if (d.chain) {
            // Reset keeps the implicit swap chain and replaces its buffers.
            auto& ch = *get(d.chain).chain;
            for (auto b : ch.back_buffers) {
                auto& buffer = get(b);
                if (buffer.references) { // D3D9Ex: the application keeps the old buffer
                    buffer.orphan = true;
                    buffer.container = 0;
                } else destroy_tree(b);
            }
            ch.back_buffers.clear();
            ch.params = pp;
            ch.window = pp.window ? pp.window : focus;
            add_back_buffers(device, d.chain);
        } else d.chain = make_chain(device, device, pp, focus);
        const auto chain = d.chain;
        default_state(d.state, pp.auto_depth);
        if (get(device).api == Api::D3D8) d.state.render[RsPointSizeMin] = 0;
        if (pp.auto_depth) {
            d.auto_depth = create_surface(device, device, pp.width, pp.height, pp.depth_format, 2, 0);
            auto& depth = get(d.auto_depth);
            depth.implicit = true;
            depth.references = 0;
            depth.container = 0;
            assign(d.depth, d.auto_depth);
        }
        assign(d.targets[0], get(chain).chain->back_buffers[0]);
        d.state.viewport = {0, 0, pp.width, pp.height, 0.f, 1.f};
        d.state.scissor = {0, 0, std::int32_t(pp.width), std::int32_t(pp.height)};
        return ok;
    }

    Va make_chain(Va device, Va container, const PresentParameters& pp, Va focus) {
        const auto chain = create(SwapChain, device, container == device ? device : 0);
        auto& o = get(chain);
        if (container == device) {
            o.implicit = true;
            o.references = 0;
        }
        o.ex = get(device).ex;
        o.chain = std::make_unique<Chain>();
        o.chain->params = pp;
        o.chain->window = pp.window ? pp.window : focus;
        add_back_buffers(device, chain);
        return chain;
    }

    void add_back_buffers(Va device, Va chain) {
        auto& ch = *get(chain).chain;
        const auto& pp = ch.params;
        for (Dword i = 0; i < std::max<Dword>(1, pp.count); ++i) {
            const auto b = create_surface(device, chain, pp.width, pp.height, pp.format, 1, 0);
            auto& o = get(b);
            o.lockable = pp.flags & 1; // D3DPRESENTFLAG_LOCKABLE_BACKBUFFER
            o.implicit = true;
            o.references = 0;
            ch.back_buffers.push_back(b);
        }
    }

    // A standalone or container-owned 2D surface with its own storage.
    Va create_surface(Va device, Va container, Dword width, Dword height, Dword format, Dword usage, Dword pool) {
        const auto* f = format_info(format);
        if (!f || !width || !height || width > 16384 || height > 16384) throw Error{invalid_call};
        if ((f->flags & Block) && ((width | height) & 3)) throw Error{invalid_call};
        const auto p = create(Surface, device, container);
        auto& o = get(p);
        o.format = format;
        o.usage = usage;
        o.pool = pool;
        o.width = width;
        o.height = height;
        allocate_storage(o, 1, 1);
        return p;
    }

    void allocate_storage(Object& o, Dword levels, Dword layers) {
        const auto* f = format_info(o.format);
        const bool system = o.pool == 2 || o.pool == 3 || (o.kind == VolumeTexture && (f->flags & Block)) || (f->flags & (Packed | Planar));
        o.dirty_rect = {0, 0, std::int32_t(o.width), std::int32_t(o.height)};
        if (system || o.pool == 1) {
            // System memory: contiguous D3D-layout levels in guest memory.
            // Compressed volumes stay here too; they sample as black.
            // Managed resources add an image that unlocking updates.
            Dword total = 0;
            for (Dword l = 0; l < levels; ++l) {
                const auto w = std::max<Dword>(1, o.width >> l), h = std::max<Dword>(1, o.height >> l);
                const auto dd = std::max<Dword>(1, o.depth >> l);
                total += row_pitch(*f, w) * row_count(*f, h) * std::max<Dword>(1, dd);
            }
            if (layers > 1) total = (total + 15) & ~15u;
            o.memory = allocate(std::size_t(total) * layers);
            if (system) return;
            o.fresh = true;
        }
        if (f->flags & Block) {
            // Metal needs whole 4x4 blocks at the top level.
            const auto w = (o.width + 3) & ~3u, h = (o.height + 3) & ~3u;
            o.image = queue().texture(w, h, f->storage, false, std::min<Dword>(levels, std::bit_width(std::max(w, h))), layers);
            return;
        }
        const bool target = (o.usage & 1) || (o.usage & 2) || (f->flags & RenderTarget);
        if (o.kind == VolumeTexture) {
            o.image = queue().volume(o.width, o.height, o.depth, f->storage, levels);
            return;
        }
        o.image = queue().texture(o.width, o.height, f->storage, target, levels, layers);
    }

    // Depth values of one subresource. Stencil stays as it is.
    std::vector<float> read_depth(Object& s) {
        const auto loc = locate(s);
        const auto plain = queue().texture(s.width, s.height, metal::Format::R32F, false);
        std::vector<float> values(std::size_t(s.width) * s.height);
        queue().copy_region(plain, {}, loc.owner->image, {loc.level, loc.layer, 0, 0}, s.width, s.height);
        host.stats.readback_bytes += queue().read(plain, std::as_writable_bytes(std::span(values)), std::size_t(s.width) * 4);
        return values;
    }

    void write_depth(Object& s, std::span<const float> values) {
        const auto loc = locate(s);
        const auto plain = queue().texture(s.width, s.height, metal::Format::R32F, false);
        queue().upload(plain, std::as_bytes(values), std::size_t(s.width) * 4);
        queue().copy_region(loc.owner->image, {loc.level, loc.layer, 0, 0}, plain, {}, s.width, s.height);
    }

    // Writes or reads one 2D subresource between guest D3D layout and storage.
    void upload_level(Object& o, const metal::Image& image, Dword level, Dword layer, Va source, Dword pitch) {
        const auto* f = format_info(o.format);
        const auto w = std::max<Dword>(1, o.width >> level), h = std::max<Dword>(1, o.height >> level);
        if (f->flags & DepthFormat) return;
        const auto rows = row_count(*f, h);
        const auto out_pitch = storage_pitch(*f, w);
        std::vector<std::byte> scratch_bytes;
        const auto in = graphics::upload_bytes(memory, source, std::size_t(pitch) * rows, scratch_bytes);
        if (f->convert == Convert::None && pitch == out_pitch) {
            queue().upload(image, in, out_pitch, level, layer);
            return;
        }
        std::vector<std::byte> out(std::size_t(out_pitch) * rows);
        for (Dword y = 0; y < rows; ++y) to_storage(*f, in.data() + std::size_t(y) * pitch, out.data() + std::size_t(y) * out_pitch, w);
        queue().upload(image, out, out_pitch, level, layer);
    }

    void read_level(Object& o, const metal::Image& image, Dword level, Dword layer, Va target, Dword pitch) {
        const auto* f = format_info(o.format);
        const auto w = std::max<Dword>(1, o.width >> level), h = std::max<Dword>(1, o.height >> level);
        if (f->flags & DepthFormat) return;
        const auto rows = row_count(*f, h);
        const auto in_pitch = storage_pitch(*f, w);
        std::vector<std::byte> in(std::size_t(in_pitch) * rows);
        host.stats.readback_bytes += queue().read(image, in, in_pitch, level, layer);
        if (f->convert == Convert::None && pitch == in_pitch) return memory.write(target, in.data(), in.size());
        std::vector<std::byte> out(std::size_t(pitch) * rows);
        for (Dword y = 0; y < rows; ++y) from_storage(*f, in.data() + std::size_t(y) * in_pitch, out.data() + std::size_t(y) * pitch, w);
        memory.write(target, out.data(), out.size());
    }

    // The object that owns a surface's storage, and its subresource.
    struct Location { Object* owner; Dword level, layer; };
    Location locate(Object& s) {
        if (s.container) {
            auto& c = get(s.container);
            if (c.kind == Texture || c.kind == CubeTexture || c.kind == VolumeTexture) return {&c, s.level, s.face};
        }
        return {&s, 0, 0};
    }

    Dword level_bytes(const Object& owner, Dword level) {
        const auto* f = format_info(owner.format);
        const auto w = std::max<Dword>(1, owner.width >> level), h = std::max<Dword>(1, owner.height >> level);
        const auto d = std::max<Dword>(1, owner.depth >> level);
        return row_pitch(*f, w) * row_count(*f, h) * d;
    }

    Va system_address(Object& owner, Dword level, Dword layer) {
        Dword offset = 0, layer_size = 0;
        for (Dword l = 0; l < owner.levels; ++l) layer_size += level_bytes(owner, l);
        layer_size = (layer_size + 15) & ~15u; // cube faces are aligned
        offset = layer * layer_size;
        for (Dword l = 0; l < level; ++l) offset += level_bytes(owner, l);
        return owner.memory + offset;
    }

    // Surface contents as a tightly described D3D-layout copy in host memory.
    std::vector<std::byte> surface_bytes(Object& s, Dword& pitch) {
        const auto* f = format_info(s.format);
        pitch = row_pitch(*f, s.width);
        const auto rows = row_count(*f, s.height);
        std::vector<std::byte> bytes(std::size_t(pitch) * rows);
        auto loc = locate(s);
        if (loc.owner->memory) memory.read(system_address(*loc.owner, loc.level, loc.layer), bytes.data(), bytes.size());
        else if (f->flags & LockableDepth) {
            const auto values = read_depth(s);
            if (f->bytes == 4) std::memcpy(bytes.data(), values.data(), bytes.size());
            else for (std::size_t i = 0; i < values.size(); ++i) {
                const auto v = std::uint16_t(std::lround(std::clamp(values[i], 0.f, 1.f) * 65535));
                std::memcpy(bytes.data() + i * 2, &v, 2);
            }
        } else if (!(f->flags & DepthFormat)) {
            const auto in_pitch = storage_pitch(*f, s.width);
            if (f->convert == Convert::None && in_pitch == pitch) {
                host.stats.readback_bytes += queue().read(loc.owner->image, bytes, pitch, loc.level, loc.layer);
                return bytes;
            }
            std::vector<std::byte> in(std::size_t(in_pitch) * rows);
            host.stats.readback_bytes += queue().read(loc.owner->image, in, in_pitch, loc.level, loc.layer);
            for (Dword y = 0; y < rows; ++y)
                from_storage(*f, in.data() + std::size_t(y) * in_pitch, bytes.data() + std::size_t(y) * pitch, s.width);
        }
        return bytes;
    }

    // LockRect and GetRenderTargetData can copy native-layout pixels
    // straight into each guest destination, including on the first read.
    std::span<const std::byte> read_surface(Object& s, std::vector<std::byte>& scratch_bytes) {
        const auto loc = locate(s);
        const auto& f = *format_info(s.format);
        if (!loc.owner->memory && f.convert == Convert::None && !(f.flags & DepthFormat) &&
            row_pitch(f,s.width) == storage_pitch(f,s.width)) {
            const auto saved = queue().snapshot(loc.owner->image,loc.level,loc.layer);
            if (!saved.bytes.empty()) {
                host.stats.readback_bytes += saved.transferred;
                return saved.bytes;
            }
        }
        Dword pitch{};
        scratch_bytes = surface_bytes(s,pitch);
        return scratch_bytes;
    }

    void store_surface(Object& s, std::span<const std::byte> bytes) {
        const auto* f = format_info(s.format);
        const auto pitch = row_pitch(*f, s.width);
        const auto rows = row_count(*f, s.height);
        auto loc = locate(s);
        if (loc.owner->memory) {
            memory.write(system_address(*loc.owner, loc.level, loc.layer), bytes.data(), std::size_t(pitch) * rows);
            mark_dirty(*loc.owner, loc.level, {0, 0, std::int32_t(s.width), std::int32_t(s.height)});
        }
        if (!loc.owner->image) return;
        if (f->flags & LockableDepth) {
            std::vector<float> values(std::size_t(s.width) * s.height);
            if (f->bytes == 4) std::memcpy(values.data(), bytes.data(), values.size() * 4);
            else for (std::size_t i = 0; i < values.size(); ++i) {
                std::uint16_t v;
                std::memcpy(&v, bytes.data() + i * 2, 2);
                values[i] = float(v) / 65535;
            }
            return write_depth(s, values);
        }
        if (f->flags & DepthFormat) return;
        const auto out_pitch = storage_pitch(*f, s.width);
        if (f->convert == Convert::None && pitch == out_pitch) {
            queue().upload(loc.owner->image, bytes.first(std::size_t(pitch) * rows), out_pitch, loc.level, loc.layer);
            return;
        }
        std::vector<std::byte> out(std::size_t(out_pitch) * rows);
        for (Dword y = 0; y < rows; ++y)
            to_storage(*f, bytes.data() + std::size_t(y) * pitch, out.data() + std::size_t(y) * out_pitch, s.width);
        queue().upload(loc.owner->image, out, out_pitch, loc.level, loc.layer);
    }

    // Extends the region UpdateTexture copies, in top-level coordinates.
    static void mark_dirty(Object& o, Dword level, Rect r) {
        auto& d = o.dirty_rect;
        r = {r.left << level, r.top << level, std::min<std::int32_t>(r.right << level, std::int32_t(o.width)),
             std::min<std::int32_t>(r.bottom << level, std::int32_t(o.height))};
        if (d.left >= d.right || d.top >= d.bottom) d = r;
        else d = {std::min(d.left, r.left), std::min(d.top, r.top), std::max(d.right, r.right), std::max(d.bottom, r.bottom)};
    }

    // Copies managed system memory to the image: one level, or after a lock
    // of the top one every level, which programs may write through it.
    void upload_managed(Object& o, Dword level, Dword layer) {
        const auto* f = format_info(o.format);
        const Dword last = level || (o.usage & 0x400) ? level + 1 : o.levels;
        for (; level < last; ++level) {
            const auto w = std::max<Dword>(1, o.width >> level);
            if (o.kind == VolumeTexture) {
                upload_volume(o, level, system_address(o, level, 0));
            } else upload_level(o, o.image, level, layer, system_address(o, level, layer), row_pitch(*f, w));
        }
    }

    // D3D8 neither checks rectangles nor clears the result for lockable
    // two-dimensional textures.
    bool lenient(Object& s) {
        return s.api == Api::D3D8 && s.pool != 0 && s.container && get(s.container).kind == Texture;
    }

    Va lock_rect(Object& s, Va out, Va area, Dword flags) {
        if (!out) return invalid_call;
        const bool lax = lenient(s);
        if (!lax) memory.write(out, LockedRect{});
        const auto* f = format_info(s.format);
        if (s.lock_count) return invalid_call;
        if ((f->flags & DepthFormat) && !(f->flags & LockableDepth) && s.pool != 2) return invalid_call;
        if (!s.lockable) return invalid_call;
        host.flush();
        Rect r{0, 0, std::int32_t(s.width), std::int32_t(s.height)};
        if (area) {
            r = memory.read<Rect>(area);
            // Compressed and packed YUV locks outside the default pool are not validated.
            const bool loose = lax || ((f->flags & (Block | Packed | Planar)) && s.pool != 0);
            if (!loose && (r.left < 0 || r.top < 0 || r.left >= r.right || r.top >= r.bottom ||
                r.right > std::int32_t(s.width) || r.bottom > std::int32_t(s.height))) return invalid_call;
            if ((f->flags & (Packed | Planar)) && !loose && ((r.left & 1) || ((r.right & 1) && r.right != std::int32_t(s.width))))
                return invalid_call;
            if ((f->flags & Block) && !loose && ((r.left | r.top) & 3 ||
                ((r.right & 3) && r.right != std::int32_t(s.width)) || ((r.bottom & 3) && r.bottom != std::int32_t(s.height))))
                return invalid_call;
        }
        const auto pitch = row_pitch(*f, s.width);
        auto loc = locate(s);
        Va base;
        if (loc.owner->memory) base = system_address(*loc.owner, loc.level, loc.layer);
        else {
            const auto size = std::size_t(pitch) * row_count(*f, s.height);
            if (!s.lock) s.lock = allocate(size);
            base = s.lock;
            if (!(flags & 0x2000)) {
                std::vector<std::byte> scratch_bytes;
                const auto bytes = read_surface(s, scratch_bytes);
                memory.write(base, bytes.data(), bytes.size());
            }
        }
        const std::int64_t x = (f->flags & Block) ? std::int64_t(r.left / 4) * f->bytes
                             : (f->flags & Packed) ? std::int64_t(r.left / 2) * 4 : std::int64_t(r.left) * f->bytes;
        const std::int64_t y = (f->flags & Block) ? r.top / 4 : r.top;
        s.lock_count = 1;
        s.lock_flags = flags;
        s.lock_rect = r;
        memory.write(out, LockedRect{std::int32_t(pitch), 0, Va(std::int64_t(base) + y * pitch + x)});
        return ok;
    }

    Va unlock_rect(Object& s) {
        if (!s.lock_count) return lenient(s) ? ok : invalid_call;
        s.lock_count = 0;
        auto loc = locate(s);
        if (loc.owner->memory) {
            // D3DLOCK_NO_DIRTY_UPDATE, D3DLOCK_READONLY
            if ((s.lock_flags & 0x8010) && !loc.owner->fresh) return ok;
            mark_dirty(*loc.owner, loc.level, s.lock_rect);
            if (loc.owner->image) upload_managed(*loc.owner, loc.level, loc.layer);
        } else if (!(s.lock_flags & 0x10)) {
            const auto* f = format_info(s.format);
            const auto size = std::size_t(row_pitch(*f, s.width)) * row_count(*f, s.height);
            std::vector<std::byte> scratch;
            store_surface(s, graphics::upload_bytes(memory, s.lock, size, scratch));
        }
        return ok;
    }

    SurfaceDesc describe(const Object& s) {
        Dword type = s.kind == Surface ? 1 : s.kind == Texture ? 3 : s.kind == CubeTexture ? 5 : 1;
        return {s.format, type, s.usage, s.pool, s.multisample, s.quality, s.width, s.height};
    }

    // ---- Resource creation --------------------------------------------

    Dword validate_texture(Dword width, Dword height, Dword& levels, Dword usage, Dword format, Dword pool,
                           Dword depth = 1) {
        const auto* f = format_info(format);
        if (!f || !width || !height) return invalid_call;
        if (pool > 3 || (pool == 1 && (usage & 0x203))) return invalid_call;
        if ((usage & 0x202) == 0x202 || ((usage & 3) && pool != 0) || ((usage & 0x200) && pool != 0 && pool != 2) || (usage & 8)) return invalid_call;
        if ((usage & 1) && !(f->flags & RenderTarget)) return invalid_call;
        if ((usage & 2) && !(f->flags & DepthFormat)) return invalid_call;
        if ((f->flags & DepthFormat) && !(usage & 2) && pool != 3) return invalid_call;
        if (width > 8192 || height > 8192) return invalid_call;
        if ((f->flags & Block) && ((width | height) & 3)) return invalid_call;
        if ((f->flags & Packed) && pool != 3) return invalid_call;
        if (f->flags & Planar) return invalid_call;
        const auto max_levels = Dword(std::bit_width(std::max({width, height, depth})));
        if (usage & 0x400) {
            if (pool == 2) return invalid_call;
            if (levels > 1) return invalid_call;
            levels = max_levels;
        } else if (!levels || levels > max_levels) levels = levels > max_levels ? 0 : max_levels;
        if (!levels) return invalid_call;
        return ok;
    }

    Va create_texture(Va device, Args& c, Kind kind) {
        const bool cube = kind == CubeTexture, volume = kind == VolumeTexture;
        Dword width = Dword(c.arg(1)), height = cube ? width : Dword(c.arg(2));
        Dword depth = volume ? Dword(c.arg(3)) : 1;
        const unsigned base = cube ? 2 : volume ? 4 : 3;
        Dword levels = Dword(c.arg(base)), usage = Dword(c.arg(base + 1)), format = Dword(c.arg(base + 2));
        const Dword pool = Dword(c.arg(base + 3));
        const auto out = c.arg(base + 4);
        if (!out) return invalid_call;
        memory.write(out, Va{});
        if (volume && (!depth || depth > 2048)) return invalid_call;
        if (auto r = validate_texture(width, height, levels, usage, format, pool, depth); r != ok) return r;
        const auto* f = format_info(format);
        if (volume) {
            if ((f->flags & DepthFormat) || (usage & 3)) return invalid_call;
            // Compressed volumes exist only as scratch resources here.
            if ((f->flags & (Block | Packed)) && pool != 3) return invalid_call;
            levels = std::min<Dword>(levels, std::bit_width(std::max({width, height, depth})));
        }
        if ((f->flags & DepthFormat) && kind != Texture) return invalid_call;
        const auto p = create(kind, device);
        try {
            auto& o = get(p);
            o.format = format; o.usage = usage; o.pool = pool;
            o.width = width; o.height = height; o.depth = depth; o.levels = levels;
            allocate_storage(o, levels, cube ? 6 : 1);
            const Dword faces = cube ? 6 : 1;
            for (Dword face = 0; face < faces; ++face) {
                for (Dword l = 0; l < levels; ++l) {
                    const auto child = create(volume ? Volume : Surface, device, p);
                    auto& s = get(child);
                    s.format = format; s.usage = usage; s.pool = pool;
                    s.width = std::max<Dword>(1, width >> l);
                    s.height = std::max<Dword>(1, height >> l);
                    s.depth = std::max<Dword>(1, depth >> l);
                    s.level = l;
                    s.face = face;
                    s.lockable = pool != 0 || (usage & 0x200);
                    get(p).children.push_back(child);
                }
            }
        } catch (...) {
            destroy(p);
            throw;
        }
        memory.write(out, p);
        return ok;
    }

    Va create_buffer(Va device, Args& c, Kind kind) {
        const auto size = Dword(c.arg(1)), usage = Dword(c.arg(2)), format = Dword(c.arg(3)), pool = Dword(c.arg(4));
        const auto out = c.arg(5);
        if (!out) return invalid_call;
        memory.write(out, Va{});
        if (!size || pool > 3 || (usage & 3) || (usage & ~0x10000ffu & ~0x200u)) return invalid_call;
        if (kind == IndexBuffer && format != Index16 && format != Index32) return invalid_call;
        if (pool == 3) return invalid_call;
        const auto p = create(kind, device);
        try {
            auto& o = get(p);
            o.size = size; o.usage = usage; o.pool = pool;
            o.format = kind == IndexBuffer ? format : VertexData;
            o.fvf = kind == VertexBuffer ? format : 0;
            o.memory = allocate(size);
            o.buffer = queue().zero_vertices(size);
        } catch (...) {
            destroy(p);
            throw;
        }
        memory.write(out, p);
        return ok;
    }

    Va buffer_method(Name op, Object& o, Args& c) {
        if (op == "Lock") {
            const auto offset = Dword(c.arg(1)), size = Dword(c.arg(2));
            const auto out = c.arg(3);
            if (!out) return invalid_call;
            if (offset > o.size || (size && size > o.size - offset)) {
                memory.write(out, Va{});
                return invalid_call;
            }
            host.flush();
            ++o.lock_count;
            memory.write(out, o.memory + offset);
            if (!(c.arg(4) & 0x10)) { // D3DLOCK_READONLY
                const auto end = size ? offset + size : o.size;
                o.dirty_begin = o.dirty_end ? std::min(o.dirty_begin, offset) : offset;
                o.dirty_end = std::max(o.dirty_end, end);
            }
            return ok;
        }
        if (op == "Unlock") {
            if (!o.lock_count) return invalid_call;
            if (--o.lock_count == 0) sync_buffer(o);
            return ok;
        }
        if (op == "BufferDesc") {
            if (!c.arg(1)) return invalid_call;
            if (o.kind == VertexBuffer) memory.write(c.arg(1), BufferDesc{VertexData, 6, o.usage, o.pool, o.size, o.fvf});
            else memory.write(c.arg(1), std::array<Dword,5>{o.format, 7, o.usage, o.pool, o.size});
            return ok;
        }
        return resource_method(op, o, c);
    }

    void sync_buffer(Object& o) {
        if (o.dirty_begin < o.dirty_end) {
            std::vector<std::byte> scratch_bytes;
            const auto bytes = graphics::upload_bytes(memory, o.memory + o.dirty_begin, o.dirty_end - o.dirty_begin, scratch_bytes);
            queue().update_buffer(o.buffer, o.dirty_begin, bytes);
        }
        // A draw between Lock and Unlock must not hide subsequent writes.
        if (!o.lock_count) o.dirty_begin = o.dirty_end = 0;
    }

    Va resource_method(Name op, Object& o, Args& c) {
        if (op == "GetDevice") {
            if (!c.arg(1)) return invalid_call;
            add_ref(o.device);
            memory.write(c.arg(1), o.device);
            return ok;
        }
        if (op == "SetPrivateData") {
            const auto id = memory.read<Guid>(c.arg(1));
            const auto data = c.arg(2);
            const auto size = Dword(c.arg(3)), flags = Dword(c.arg(4));
            if ((flags & 1) && size != sizeof(Va)) return invalid_call;
            free_private(o, id);
            PrivateData entry;
            if (flags & 1) { // D3DSPD_IUNKNOWN
                entry.unknown = true;
                entry.object = data; // pData is the interface pointer itself
                if (entry.object) guest_add_ref(entry.object);
            } else {
                entry.bytes.resize(size);
                if (size) memory.read(data, entry.bytes.data(), size);
            }
            o.private_data[id] = std::move(entry);
            return ok;
        }
        if (op == "GetPrivateData") {
            const auto id = memory.read<Guid>(c.arg(1));
            const auto data = c.arg(2), size_ptr = c.arg(3);
            auto it = o.private_data.find(id);
            if (it == o.private_data.end()) return not_found;
            if (!size_ptr) return invalid_call;
            const auto have = memory.read<Dword>(size_ptr);
            const Dword need = it->second.unknown ? sizeof(Va) : Dword(it->second.bytes.size());
            if (!data) { memory.write<Dword>(size_ptr, need); return ok; }
            if (have < need) { memory.write<Dword>(size_ptr, need); return more_data; }
            if (it->second.unknown) {
                memory.write(data, it->second.object);
                if (it->second.object) guest_add_ref(it->second.object);
            } else if (need) memory.write(data, it->second.bytes.data(), need);
            memory.write<Dword>(size_ptr, need);
            return ok;
        }
        if (op == "FreePrivateData") {
            const auto id = memory.read<Guid>(c.arg(1));
            if (!o.private_data.count(id)) return not_found;
            free_private(o, id);
            return ok;
        }
        if (op == "SetPriority") {
            const auto old = o.priority;
            if (o.pool == 1) o.priority = Dword(c.arg(1));
            return old;
        }
        if (op == "GetPriority") return o.priority;
        if (op == "PreLoad") return 0;
        if (op == "GetType") {
            switch (o.kind) {
            case Surface: return 1;
            case Volume: return 2;
            case Texture: return 3;
            case VolumeTexture: return 4;
            case CubeTexture: return 5;
            case VertexBuffer: return 6;
            case IndexBuffer: return 7;
            default: return 0;
            }
        }
        trace("unimplemented resource method " + std::string(op));
        return invalid_call;
    }

    // Private IUnknown data on our own objects only; foreign interfaces are kept but not counted.
    void guest_add_ref(Va object) { if (find(object)) add_ref(object); }
    void guest_release(Va object) { if (find(object)) release(object); }

    void free_private(Object& o, const Guid& id) {
        auto it = o.private_data.find(id);
        if (it == o.private_data.end()) return;
        const auto object = it->second.unknown ? it->second.object : 0;
        o.private_data.erase(it);
        if (object) guest_release(object);
    }

    // ---- Surfaces, textures, volumes -----------------------------------

    Va container_of(Object& o, Va iid, Va out) {
        if (!out) return invalid_call;
        Va target = o.container ? o.container : o.device;
        // A D3D8 back buffer names the device rather than its swap chain.
        if (o.container && (get(o.container).kind == Device ||
                            (o.api == Api::D3D8 && get(o.container).kind == SwapChain))) target = o.device;
        return query_interface(target, iid, out);
    }

    Va surface_method(Name op, Va self, Object& o, Args& c) {
        if (op == "GetContainer") return container_of(o, c.arg(1), c.arg(2));
        if (op == "SurfaceDesc") {
            if (!c.arg(1)) return invalid_call;
            auto desc = describe(o);
            desc.type = 1;
            memory.write(c.arg(1), desc);
            return ok;
        }
        if (op == "LockRect") return lock_rect(o, c.arg(1), c.arg(2), Dword(c.arg(3)));
        if (op == "UnlockRect") {
            const auto r = unlock_rect(o);
            if (r == ok) after_level_write(o);
            return r;
        }
        if (op == "GetDC" || op == "ReleaseDC") {
            trace("surface " + std::string(op) + " unsupported");
            return invalid_call;
        }
        (void)self;
        return resource_method(op, o, c);
    }

    void after_level_write(Object& s) {
        if (!s.container) return;
        auto* t = find(s.container);
        if (!t || (t->kind != Texture && t->kind != CubeTexture)) return;
        if ((t->usage & 0x400) && s.level == 0 && t->image && t->levels > 1) generate(*t);
    }

    void generate(Object& t) {
        if (!t.image || t.levels < 2) return;
        try {
            queue().generate_mips(t.image);
        } catch (const std::exception& e) { trace(std::string("mip generation failed: ") + e.what()); }
    }

    Object& child(Object& t, Dword face, Dword level) {
        const auto faces = t.kind == CubeTexture ? 6u : 1u;
        if (face >= faces || level >= t.levels || ((t.usage & 0x400) && level)) throw Error{invalid_call};
        return get(t.children[face * t.levels + level]);
    }

    Va texture_method(Name op, Va self, Object& o, Args& c) {
        const bool cube = o.kind == CubeTexture, volume = o.kind == VolumeTexture;
        const Dword visible_levels = (o.usage & 0x400) ? 1 : o.levels;
        if (op == "SetLOD") {
            const auto old = o.lod;
            if (o.pool == 1) o.lod = std::min<Dword>(Dword(c.arg(1)), o.levels - 1);
            return old;
        }
        if (op == "GetLOD") return o.lod;
        if (op == "GetLevelCount") return visible_levels;
        if (op == "SetAutoGenFilterType") {
            const auto filter = Dword(c.arg(1));
            if (filter == 0 || filter > 3) return invalid_call;
            if (!(o.usage & 0x400)) return invalid_call;
            o.filter = filter;
            return ok;
        }
        if (op == "GetAutoGenFilterType") return (o.usage & 0x400) ? o.filter : 0;
        if (op == "GenerateMipSubLevels") {
            if (o.usage & 0x400) generate(o);
            return 0;
        }
        if (op == "AddDirtyRect" || op == "AddDirtyBox") {
            Rect r{0, 0, std::int32_t(o.width), std::int32_t(o.height)};
            if (const auto area = c.arg(cube ? 2 : 1); area && !volume) {
                r = memory.read<Rect>(area);
                if (!fits(r, o)) return invalid_call;
            }
            mark_dirty(o, 0, r);
            if (o.memory && o.image) upload_managed(o, 0, cube ? std::min<Dword>(Dword(c.arg(1)), 5) : 0);
            return ok;
        }
        if (op == "GetLevelDesc" || op == "VolumeLevelDesc") {
            const auto level = Dword(c.arg(1));
            if (level >= visible_levels || !c.arg(2)) return invalid_call;
            auto& s = child(o, 0, level);
            if (volume) memory.write(c.arg(2), VolumeDesc{s.format, 2, s.usage, s.pool, s.width, s.height, s.depth});
            else {
                auto desc = describe(s);
                desc.type = 1;
                memory.write(c.arg(2), desc);
            }
            return ok;
        }
        if (op == "GetSurfaceLevel" || op == "GetVolumeLevel") {
            const auto face = cube ? Dword(c.arg(1)) : 0;
            const auto level = Dword(c.arg(cube ? 2 : 1));
            const auto out = c.arg(cube ? 3 : 2);
            if (!out) return invalid_call;
            memory.write(out, Va{});
            if (level >= visible_levels || face >= (cube ? 6u : 1u)) return invalid_call;
            const auto id = o.children[face * o.levels + level];
            add_ref(id);
            memory.write(out, id);
            return ok;
        }
        if (op == "LevelLockRect") {
            const unsigned k = cube ? 1 : 0;
            const auto face = cube ? Dword(c.arg(1)) : 0;
            const auto level = Dword(c.arg(1 + k));
            if (level >= visible_levels || face >= (cube ? 6u : 1u)) return invalid_call;
            return lock_rect(child(o, face, level), c.arg(2 + k), c.arg(3 + k), Dword(c.arg(4 + k)));
        }
        if (op == "LevelUnlockRect") {
            const unsigned k = cube ? 1 : 0;
            const auto face = cube ? Dword(c.arg(1)) : 0;
            const auto level = Dword(c.arg(1 + k));
            if (level >= visible_levels || face >= (cube ? 6u : 1u)) return invalid_call;
            auto& s = child(o, face, level);
            const auto r = unlock_rect(s);
            if (r == ok) after_level_write(s);
            return r;
        }
        if (op == "LevelLockBox") {
            const auto level = Dword(c.arg(1));
            if (level >= o.levels) return invalid_call;
            return lock_box(child(o, 0, level), c.arg(2), c.arg(3), Dword(c.arg(4)));
        }
        if (op == "LevelUnlockBox") {
            const auto level = Dword(c.arg(1));
            if (level >= o.levels) return invalid_call;
            return unlock_box(child(o, 0, level));
        }
        (void)self;
        return resource_method(op, o, c);
    }

    Va lock_box(Object& v, Va out, Va area, Dword flags) {
        if (!out) return invalid_call;
        memory.write(out, LockedBox{});
        if (v.lock_count || !v.lockable) return invalid_call;
        host.flush();
        auto& owner = get(v.container);
        const auto* f = format_info(v.format);
        const auto row = row_pitch(*f, v.width), slice = row * row_count(*f, v.height);
        Box b{0, 0, v.width, v.height, 0, v.depth};
        if (area) {
            b = memory.read<Box>(area);
            if (b.left >= b.right || b.top >= b.bottom || b.front >= b.back || b.right > v.width ||
                b.bottom > v.height || b.back > v.depth) return invalid_call;
            if ((f->flags & Block) && (((b.left | b.top) & 3) || ((b.right & 3) && b.right != v.width) ||
                                       ((b.bottom & 3) && b.bottom != v.height))) return invalid_call;
        }
        Va base;
        if (owner.memory) base = system_address(owner, v.level, 0);
        else {
            if (!v.lock) v.lock = allocate(std::size_t(slice) * v.depth);
            base = v.lock;
            if (!(flags & 0x2000)) {
                const auto in_row = storage_pitch(*f, v.width);
                std::vector<std::byte> in(std::size_t(in_row) * v.height * v.depth);
                queue().read_volume(owner.image, v.level, in, in_row, std::size_t(in_row) * v.height);
                if (f->convert == Convert::None && row == in_row) memory.write(base, in.data(), in.size());
                else {
                    std::vector<std::byte> bytes(std::size_t(slice) * v.depth);
                    for (Dword z = 0; z < v.depth; ++z)
                        for (Dword y = 0; y < v.height; ++y)
                            from_storage(*f, in.data() + (std::size_t(z) * v.height + y) * in_row,
                                         bytes.data() + std::size_t(z) * slice + std::size_t(y) * row, v.width);
                    memory.write(base, bytes.data(), bytes.size());
                }
            }
        }
        v.lock_count = 1;
        v.lock_flags = flags;
        memory.write(out, LockedBox{std::int32_t(row), std::int32_t(slice),
                                    base + std::size_t(b.front) * slice +
                                        ((f->flags & Block) ? std::size_t(b.top / 4) * row + (b.left / 4) * f->bytes
                                                            : std::size_t(b.top) * row + b.left * f->bytes)});
        return ok;
    }

    Va unlock_box(Object& v) {
        if (!v.lock_count) return invalid_call;
        v.lock_count = 0;
        auto& owner = get(v.container);
        if (v.lock_flags & 0x10) return ok;
        if (owner.memory) {
            mark_dirty(owner, 0, {0, 0, std::int32_t(owner.width), std::int32_t(owner.height)});
            if (owner.image) upload_managed(owner, v.level, 0);
        } else upload_volume(owner, v.level, v.lock);
        return ok;
    }

    void upload_volume(Object& o, Dword level, Va source) {
        const auto* f = format_info(o.format);
        const auto w = std::max<Dword>(1, o.width >> level), h = std::max<Dword>(1, o.height >> level);
        const auto d = std::max<Dword>(1, o.depth >> level);
        const auto row = row_pitch(*f, w), out_row = storage_pitch(*f, w);
        std::vector<std::byte> scratch;
        const auto bytes = graphics::upload_bytes(memory, source, std::size_t(row) * h * d, scratch);
        if (f->convert == Convert::None && row == out_row)
            return queue().upload_volume(o.image, level, bytes, row, std::size_t(row) * h);
        std::vector<std::byte> out(std::size_t(out_row) * h * d);
        for (Dword y = 0; y < h * d; ++y)
            to_storage(*f, bytes.data() + std::size_t(y) * row, out.data() + std::size_t(y) * out_row, w);
        queue().upload_volume(o.image, level, out, out_row, std::size_t(out_row) * h);
    }

    Va volume_method(Name op, Object& o, Args& c) {
        if (op == "GetContainer") return container_of(o, c.arg(1), c.arg(2));
        if (op == "VolumeDesc") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), VolumeDesc{o.format, 2, o.usage, o.pool, o.width, o.height, o.depth});
            return ok;
        }
        if (op == "LockBox") return lock_box(o, c.arg(1), c.arg(2), Dword(c.arg(3)));
        if (op == "UnlockBox") return unlock_box(o);
        return resource_method(op, o, c);
    }

    // ---- Swap chains -----------------------------------------------------

    std::vector<std::byte> frame(Object& surface) {
        // A tightly packed top-down BGRA copy of a color surface.
        const auto* f = format_info(surface.format);
        auto loc = locate(surface);
        const auto w = surface.width, h = surface.height;
        std::vector<std::byte> out(std::size_t(w) * h * 4);
        if (loc.owner->memory || f->storage != metal::Format::Bgra8) {
            Dword pitch{};
            auto bytes = surface_bytes(surface, pitch);
            // Convert through the D3D layout for anything not stored as BGRA8.
            for (Dword y = 0; y < h; ++y) {
                for (Dword x = 0; x < w; ++x) {
                    std::array<std::uint8_t,4> px{0, 0, 0, 255};
                    const auto* src = bytes.data() + std::size_t(y) * pitch;
                    if (f->storage == metal::Format::Bgra8) {
                        std::array<std::byte,4> tmp;
                        to_storage(*f, src + std::size_t(x) * f->bytes, tmp.data(), 1);
                        std::memcpy(px.data(), tmp.data(), 4);
                    } else if (f->storage == metal::Format::Rgba8) {
                        std::memcpy(px.data(), src + x * 4, 4);
                        std::swap(px[0], px[2]);
                    }
                    std::memcpy(out.data() + (std::size_t(y) * w + x) * 4, px.data(), 4);
                }
            }
            return out;
        }
        // Swap-chain buffers are single-level, single-layer images.
        queue().read_region(loc.owner->image, 0, 0, w, h, out, std::size_t(w) * 4);
        host.stats.readback_bytes += out.size();
        return out;
    }

    Va present_chain(Object& chain_object, Va window_override) {
        auto& ch = *chain_object.chain;
        auto& back = get(ch.back_buffers[0]);
        host.flush();
        auto bytes = frame(back);
        unsigned w = back.width, h = back.height;
        const auto window = window_override ? window_override : ch.window;
        if (host.present) host.present(window, w, h, true, bytes);
        ch.front = std::move(bytes);
        // The contents move forward; the surfaces themselves stay in place.
        if (ch.back_buffers.size() > 1)
            for (auto id : ch.back_buffers) queue().invalidate(get(id).image);
        for (std::size_t i = 1; i < ch.back_buffers.size(); ++i) {
            auto &a = get(ch.back_buffers[i - 1]), &b = get(ch.back_buffers[i]);
            std::swap(a.image, b.image);
            std::swap(a.views, b.views);
        }
        ch.front_width = back.width;
        ch.front_height = back.height;
        ++ch.presents;
        ++host.stats.presents;
        return ok;
    }

    Va chain_method(Name op, Va self, Object& o, Args& c) {
        auto& ch = *o.chain;
        if (op == "ChainPresent") return present_chain(o, c.arg(3));
        if (op == "GetBackBuffer") {
            const auto index = Dword(c.arg(1));
            const auto out = c.arg(3);
            if (!out) return invalid_call;
            if (o.api != Api::D3D8) memory.write(out, Va{});
            if (index >= ch.back_buffers.size()) return invalid_call;
            add_ref(ch.back_buffers[index]);
            memory.write(out, ch.back_buffers[index]);
            return ok;
        }
        if (op == "GetFrontBufferData") return front_buffer_data(o, c.arg(1));
        if (op == "GetRasterStatus") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), raster_status());
            return ok;
        }
        if (op == "GetDisplayMode") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), DisplayMode{Dword(desktop::screen.right), Dword(desktop::screen.bottom), 60, X8R8G8B8});
            return ok;
        }
        if (op == "GetDisplayModeEx") {
            if (c.arg(1)) memory.write(c.arg(1), DisplayModeEx{24, Dword(desktop::screen.right), Dword(desktop::screen.bottom), 60, X8R8G8B8, 1});
            if (c.arg(2)) memory.write<Dword>(c.arg(2), 1);
            return ok;
        }
        if (op == "GetDevice") {
            if (!c.arg(1)) return invalid_call;
            add_ref(o.device);
            memory.write(c.arg(1), o.device);
            return ok;
        }
        if (op == "GetPresentParameters") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), ch.params);
            return ok;
        }
        if (op == "GetLastPresentCount") {
            if (!c.arg(1)) return invalid_call;
            memory.write<Dword>(c.arg(1), ch.presents);
            return ok;
        }
        if (op == "GetPresentStats") return invalid_call;
        (void)self;
        return invalid_call;
    }

    Va front_buffer_data(Object& chain, Va target) {
        auto* dst = find(target, Surface);
        if (!dst) return invalid_call;
        auto& ch = *chain.chain;
        if (dst->format != A8R8G8B8) return invalid_call;
        const auto* f = format_info(dst->format);
        const auto pitch = row_pitch(*f, dst->width);
        if (dst->width == ch.front_width && dst->height == ch.front_height && pitch == ch.front_width * 4) {
            store_surface(*dst, ch.front);
            return ok;
        }
        std::vector<std::byte> bytes(std::size_t(pitch) * dst->height);
        for (Dword y = 0; y < std::min(dst->height, ch.front_height); ++y)
            std::memcpy(bytes.data() + std::size_t(y) * pitch, ch.front.data() + std::size_t(y) * ch.front_width * 4,
                        std::size_t(std::min(dst->width, ch.front_width)) * 4);
        store_surface(*dst, bytes);
        return ok;
    }

    // ---- Device state ---------------------------------------------------

    struct Writable { State& state; Mask* mask; };
    Writable writable(DeviceData& d) {
        if (d.recording) return {d.recording->state, &d.recording->mask};
        return {d.state, nullptr};
    }

    Object& target_surface(DeviceData& d, unsigned index) { return get(d.targets[index]); }

    Va out_object(Va out, Va object) {
        if (!out) return invalid_call;
        if (object) add_ref(object);
        memory.write(out, object);
        return ok;
    }

    template<std::size_t N, class T>
    Va set_constants(std::array<std::array<T,4>,N>& values, std::bitset<N>* mask, Dword start, Va data, Dword count) {
        if (!data && count) return invalid_call;
        if (start > N || count > N - start) return invalid_call;
        if (count) memory.read(data, values.data() + start, count * sizeof(values[0]));
        if (mask) for (Dword i = 0; i < count; ++i) mask->set(start + i);
        return ok;
    }

    template<std::size_t N, class T>
    Va get_constants(const std::array<std::array<T,4>,N>& values, Dword start, Va data, Dword count) {
        if (!data || start > N || count > N - start) return invalid_call;
        if (count) memory.write(data, values.data() + start, count * sizeof(values[0]));
        return ok;
    }

    Va set_bools(std::array<Dword,16>& values, std::bitset<16>* mask, Dword start, Va data, Dword count) {
        if (!data || start > 16 || count > 16 - start) return invalid_call;
        if (count) memory.read(data, values.data() + start, count * sizeof(Dword));
        for (Dword i = 0; i < count; ++i) {
            values[start + i] = values[start + i] ? 1 : 0;
            if (mask) mask->set(start + i);
        }
        return ok;
    }

    Va fvf_declaration(Va device, DeviceData& d, Dword fvf) {
        auto it = d.fvf_declarations.find(fvf);
        if (it != d.fvf_declarations.end()) return it->second;
        // The cache holds only an internal reference and none on the device.
        const auto p = create(DeclarationObject, 0, 0, get(device).api);
        auto& o = get(p);
        o.device = device;
        o.references = 0;
        o.elements = fvf_elements(fvf);
        o.fvf = fvf;
        retain(p);
        d.fvf_declarations[fvf] = p;
        return p;
    }

    void apply_block(Va device, DeviceData& d, BlockData& b) {
        auto& s = d.state;
        const auto& m = b.mask;
        const auto& v = b.state;
        for (unsigned i = 0; i < 256; ++i) if (m.render[i]) s.render[i] = v.render[i];
        for (unsigned t = 0; t < 8; ++t) for (unsigned i = 0; i < 33; ++i) if (m.stage[t][i]) s.stage[t][i] = v.stage[t][i];
        for (unsigned t = 0; t < sampler_slots; ++t)
            for (unsigned i = 0; i < 14; ++i) if (m.sampler[t][i]) s.sampler[t][i] = v.sampler[t][i];
        for (unsigned i = 0; i < sampler_slots; ++i) if (m.textures[i]) assign(s.textures[i], v.textures[i]);
        for (unsigned i = 0; i < 512; ++i) if (m.transforms[i]) s.transforms[i] = v.transforms[i];
        if (m.material) s.material = v.material;
        for (auto index : m.lights) {
            auto it = v.lights.find(index);
            if (it != v.lights.end()) s.lights[index] = it->second;
        }
        for (unsigned i = 0; i < 6; ++i) if (m.clip_planes[i]) s.clip_planes[i] = v.clip_planes[i];
        if (m.viewport) s.viewport = v.viewport;
        if (m.scissor) s.scissor = v.scissor;
        if (m.declaration && (v.declaration || get(device).api == Api::D3D8)) { assign(s.declaration, v.declaration); s.fvf = v.fvf; }
        if (m.vertex_shader) assign(s.vertex_shader, v.vertex_shader);
        if (m.pixel_shader) assign(s.pixel_shader, v.pixel_shader);
        if (m.indices) { assign(s.indices, v.indices); s.base_vertex = v.base_vertex; }
        for (unsigned i = 0; i < 16; ++i) {
            if (m.streams[i]) {
                assign(s.streams[i].buffer, v.streams[i].buffer);
                s.streams[i].offset = v.streams[i].offset;
                s.streams[i].stride = v.streams[i].stride;
            }
            if (m.frequencies[i]) s.streams[i].frequency = v.streams[i].frequency;
        }
        for (unsigned i = 0; i < 256; ++i) if (m.vs_f[i]) s.vs_f[i] = v.vs_f[i];
        for (unsigned i = 0; i < 224; ++i) if (m.ps_f[i]) s.ps_f[i] = v.ps_f[i];
        for (unsigned i = 0; i < 16; ++i) {
            if (m.vs_i[i]) s.vs_i[i] = v.vs_i[i];
            if (m.ps_i[i]) s.ps_i[i] = v.ps_i[i];
            if (m.vs_b[i]) s.vs_b[i] = v.vs_b[i];
            if (m.ps_b[i]) s.ps_b[i] = v.ps_b[i];
        }
        (void)device;
    }

    void capture_block(DeviceData& d, BlockData& b) {
        auto& v = b.state;
        const auto& m = b.mask;
        const auto& s = d.state;
        for (unsigned i = 0; i < 256; ++i) if (m.render[i]) v.render[i] = s.render[i];
        for (unsigned t = 0; t < 8; ++t) for (unsigned i = 0; i < 33; ++i) if (m.stage[t][i]) v.stage[t][i] = s.stage[t][i];
        for (unsigned t = 0; t < sampler_slots; ++t)
            for (unsigned i = 0; i < 14; ++i) if (m.sampler[t][i]) v.sampler[t][i] = s.sampler[t][i];
        for (unsigned i = 0; i < sampler_slots; ++i) if (m.textures[i]) assign(v.textures[i], s.textures[i]);
        for (unsigned i = 0; i < 512; ++i) if (m.transforms[i]) v.transforms[i] = s.transforms[i];
        if (m.material) v.material = s.material;
        for (auto index : m.lights) {
            auto it = s.lights.find(index);
            if (it != s.lights.end()) v.lights[index] = it->second;
        }
        for (unsigned i = 0; i < 6; ++i) if (m.clip_planes[i]) v.clip_planes[i] = s.clip_planes[i];
        if (m.viewport) v.viewport = s.viewport;
        if (m.scissor) v.scissor = s.scissor;
        if (m.declaration) { assign(v.declaration, s.declaration); v.fvf = s.fvf; }
        if (m.vertex_shader) assign(v.vertex_shader, s.vertex_shader);
        if (m.pixel_shader) assign(v.pixel_shader, s.pixel_shader);
        if (m.indices) { assign(v.indices, s.indices); v.base_vertex = s.base_vertex; }
        for (unsigned i = 0; i < 16; ++i) {
            if (m.streams[i]) {
                assign(v.streams[i].buffer, s.streams[i].buffer);
                v.streams[i].offset = s.streams[i].offset;
                v.streams[i].stride = s.streams[i].stride;
            }
            if (m.frequencies[i]) v.streams[i].frequency = s.streams[i].frequency;
        }
        for (unsigned i = 0; i < 256; ++i) if (m.vs_f[i]) v.vs_f[i] = s.vs_f[i];
        for (unsigned i = 0; i < 224; ++i) if (m.ps_f[i]) v.ps_f[i] = s.ps_f[i];
        for (unsigned i = 0; i < 16; ++i) {
            if (m.vs_i[i]) v.vs_i[i] = s.vs_i[i];
            if (m.ps_i[i]) v.ps_i[i] = s.ps_i[i];
            if (m.vs_b[i]) v.vs_b[i] = s.vs_b[i];
            if (m.ps_b[i]) v.ps_b[i] = s.ps_b[i];
        }
    }

    Va create_block(Va device, DeviceData& d, Dword type, Va out) {
        if (!out) return invalid_call;
        memory.write(out, Va{});
        if (type < 1 || type > 3) return invalid_call;
        if (d.recording) return invalid_call;
        const auto p = create(StateBlock, device);
        auto& b = *(get(p).block = std::make_unique<BlockData>());
        if (type == 1) {
            mark_all(b.mask);
            for (const auto& [index, light] : d.state.lights) b.mask.lights.insert(index);
        } else if (type == 2) mark_pixel(b.mask);
        else mark_vertex(b.mask, d.state);
        capture_block(d, b);
        memory.write(out, p);
        return ok;
    }

    Dword surface_width(Va p) { return get(p).width; }

    Va set_render_target(Va device, DeviceData& d, Dword index, Va surface) {
        if (index >= 4) return invalid_call;
        if (!surface) {
            if (!index) return invalid_call;
            assign(d.targets[index], 0);
            return ok;
        }
        auto* s = find(surface, Surface);
        if (!s || !(s->usage & 1) || s->device != device) return invalid_call;
        assign(d.targets[index], surface);
        if (!index) {
            d.state.viewport = {0, 0, s->width, s->height, 0.f, 1.f};
            d.state.scissor = {0, 0, std::int32_t(s->width), std::int32_t(s->height)};
        }
        return ok;
    }

    Va device_method(Name op, Va self, Object& o, Args& c) {
        auto& d = *o.data;
        // Hot paths first.
        if (op == "SetRenderState") {
            const auto state = Dword(c.arg(1)), value = Dword(c.arg(2));
            if (state >= 256) return ok;
            auto w = writable(d);
            w.state.render[state] = value;
            if (w.mask) w.mask->render.set(state);
            return ok;
        }
        if (op == "GetRenderState") {
            const auto state = Dword(c.arg(1));
            if (!c.arg(2)) return invalid_call;
            if (state >= 256) return invalid_call;
            memory.write<Dword>(c.arg(2), d.state.render[state]);
            return ok;
        }
        if (op == "SetTextureStageState") {
            const auto stage = Dword(c.arg(1)), type = Dword(c.arg(2)), value = Dword(c.arg(3));
            if (stage >= 8 || type >= 33) return ok;
            auto w = writable(d);
            w.state.stage[stage][type] = value;
            if (w.mask) w.mask->stage[stage].set(type);
            return ok;
        }
        if (op == "GetTextureStageState") {
            const auto stage = Dword(c.arg(1)), type = Dword(c.arg(2));
            if (!c.arg(3) || stage >= 8 || type >= 33) return invalid_call;
            memory.write<Dword>(c.arg(3), d.state.stage[stage][type]);
            return ok;
        }
        if (op == "SetSamplerState") {
            const auto slot = sampler_slot(Dword(c.arg(1)));
            const auto type = Dword(c.arg(2));
            if (!slot || type >= 14) return ok;
            auto w = writable(d);
            w.state.sampler[*slot][type] = Dword(c.arg(3));
            if (w.mask) w.mask->sampler[*slot].set(type);
            return ok;
        }
        if (op == "GetSamplerState") {
            const auto slot = sampler_slot(Dword(c.arg(1)));
            const auto type = Dword(c.arg(2));
            if (!c.arg(3)) return invalid_call;
            if (!slot || type >= 14) return invalid_call;
            memory.write<Dword>(c.arg(3), d.state.sampler[*slot][type]);
            return ok;
        }
        if (op == "SetTexture") {
            const auto slot = sampler_slot(Dword(c.arg(1)));
            const auto texture = c.arg(2);
            if (!slot) return invalid_call;
            if (texture) {
                auto* t = find(texture);
                if (!t || (t->kind != Texture && t->kind != CubeTexture && t->kind != VolumeTexture)) return invalid_call;
            }
            auto w = writable(d);
            assign(w.state.textures[*slot], texture);
            if (w.mask) w.mask->textures.set(*slot);
            return ok;
        }
        if (op == "GetTexture") {
            const auto slot = sampler_slot(Dword(c.arg(1)));
            if (!c.arg(2)) return invalid_call;
            if (!slot) { memory.write(c.arg(2), Va{}); return invalid_call; }
            return out_object(c.arg(2), d.state.textures[*slot]);
        }
        if (op == "SetStreamSource") {
            const auto stream = Dword(c.arg(1));
            const auto buffer = c.arg(2);
            const auto offset = Dword(c.arg(3)), stride = Dword(c.arg(4));
            if (stream >= 16) return invalid_call;
            if (buffer && !find(buffer, VertexBuffer)) return invalid_call;
            if (offset & 3) return invalid_call;
            auto w = writable(d);
            assign(w.state.streams[stream].buffer, buffer);
            w.state.streams[stream].offset = offset;
            // Direct3D 8 keeps the stride of a stream it unbinds.
            if (buffer || o.api != Api::D3D8) w.state.streams[stream].stride = stride;
            if (w.mask) w.mask->streams.set(stream);
            return ok;
        }
        if (op == "GetStreamSource") {
            const auto stream = Dword(c.arg(1));
            if (stream >= 16 || !c.arg(2) || !c.arg(3) || !c.arg(4)) return invalid_call;
            const auto& s = d.state.streams[stream];
            memory.write<Dword>(c.arg(3), s.offset);
            memory.write<Dword>(c.arg(4), s.stride);
            return out_object(c.arg(2), s.buffer);
        }
        if (op == "SetStreamSourceFreq") {
            const auto stream = Dword(c.arg(1)), value = Dword(c.arg(2));
            if (stream >= 16) return invalid_call;
            if ((value & 0x40000000) && (value & 0x80000000)) return invalid_call;
            if (stream == 0 && (value & 0x80000000)) return invalid_call;
            if (!value) return invalid_call;
            auto w = writable(d);
            w.state.streams[stream].frequency = value;
            if (w.mask) w.mask->frequencies.set(stream);
            return ok;
        }
        if (op == "GetStreamSourceFreq") {
            const auto stream = Dword(c.arg(1));
            if (stream >= 16 || !c.arg(2)) return invalid_call;
            memory.write<Dword>(c.arg(2), d.state.streams[stream].frequency);
            return ok;
        }
        if (op == "SetIndices") {
            const auto buffer = c.arg(1);
            if (buffer && !find(buffer, IndexBuffer)) return invalid_call;
            auto w = writable(d);
            assign(w.state.indices, buffer);
            if (w.mask) w.mask->indices = true;
            return ok;
        }
        if (op == "SetBaseVertex") {
            writable(d).state.base_vertex = Dword(c.arg(1));
            return ok;
        }
        if (op == "GetBaseVertex") return d.state.base_vertex;
        if (op == "DeleteHandle") { disown(d, c.arg(1)); return ok; }
        if (op == "GetIndices") return out_object(c.arg(1), d.state.indices);
        if (op == "SetFVF") {
            const auto fvf = Dword(c.arg(1));
            auto w = writable(d);
            if (fvf) assign(w.state.declaration, fvf_declaration(self, d, fvf));
            w.state.fvf = fvf;
            if (w.mask) w.mask->declaration = true;
            return ok;
        }
        if (op == "GetFVF") {
            if (!c.arg(1)) return invalid_call;
            memory.write<Dword>(c.arg(1), d.state.fvf);
            return ok;
        }
        if (op == "SetVertexDeclaration") {
            const auto decl = c.arg(1);
            if (decl && !find(decl, DeclarationObject)) return invalid_call;
            auto w = writable(d);
            assign(w.state.declaration, decl);
            w.state.fvf = decl ? get(decl).fvf : 0;
            if (w.mask) w.mask->declaration = true;
            return ok;
        }
        if (op == "GetVertexDeclaration") return out_object(c.arg(1), d.state.declaration);
        if (op == "CreateVertexDeclaration") return create_declaration(self, c.arg(1), c.arg(2));
        if (op == "SetVertexShader" || op == "SetPixelShader") {
            const bool vertex = op == "SetVertexShader";
            const auto shader = c.arg(1);
            if (shader && !find(shader, vertex ? VertexShader : PixelShader)) return invalid_call;
            auto w = writable(d);
            assign(vertex ? w.state.vertex_shader : w.state.pixel_shader, shader);
            if (w.mask) (vertex ? w.mask->vertex_shader : w.mask->pixel_shader) = true;
            return ok;
        }
        if (op == "GetVertexShader") return out_object(c.arg(1), d.state.vertex_shader);
        if (op == "GetPixelShader") return out_object(c.arg(1), d.state.pixel_shader);
        if (op == "CreateVertexShader" || op == "CreatePixelShader")
            return create_shader(self, c.arg(1), c.arg(2), op == "CreateVertexShader");
        if (op.starts_with("Set") && op.find("ShaderConstant") != Name::npos) {
            const bool vertex = op.starts_with("SetVertex");
            const auto type = op.back();
            const auto start = Dword(c.arg(1)), count = Dword(c.arg(3));
            const auto data = c.arg(2);
            auto w = writable(d);
            if (type == 'F') {
                if (vertex) return set_constants(w.state.vs_f, w.mask ? &w.mask->vs_f : nullptr, start, data, count);
                return set_constants(w.state.ps_f, w.mask ? &w.mask->ps_f : nullptr, start, data, count);
            }
            if (type == 'I') {
                if (vertex) return set_constants(w.state.vs_i, w.mask ? &w.mask->vs_i : nullptr, start, data, count);
                return set_constants(w.state.ps_i, w.mask ? &w.mask->ps_i : nullptr, start, data, count);
            }
            if (vertex) return set_bools(w.state.vs_b, w.mask ? &w.mask->vs_b : nullptr, start, data, count);
            return set_bools(w.state.ps_b, w.mask ? &w.mask->ps_b : nullptr, start, data, count);
        }
        if (op.starts_with("Get") && op.find("ShaderConstant") != Name::npos) {
            const bool vertex = op.starts_with("GetVertex");
            const auto type = op.back();
            const auto start = Dword(c.arg(1)), count = Dword(c.arg(3));
            const auto data = c.arg(2);
            if (type == 'F') return vertex ? get_constants(d.state.vs_f, start, data, count) : get_constants(d.state.ps_f, start, data, count);
            if (type == 'I') return vertex ? get_constants(d.state.vs_i, start, data, count) : get_constants(d.state.ps_i, start, data, count);
            const auto& b = vertex ? d.state.vs_b : d.state.ps_b;
            if (!data || start > 16 || count > 16 - start) return invalid_call;
            if (count) memory.write(data, b.data() + start, count * sizeof(Dword));
            return ok;
        }
        if (op == "SetTransform" || op == "MultiplyTransform") {
            const auto state = Dword(c.arg(1));
            if (!c.arg(2)) return invalid_call;
            if (state >= 512) return ok;
            auto m = memory.read<Matrix>(c.arg(2));
            auto w = writable(d);
            if (op == "MultiplyTransform") {
                // Applied at once, even while a state block is being recorded.
                d.state.transforms[state] = multiply(m, d.state.transforms[state]);
                return ok;
            }
            w.state.transforms[state] = m;
            if (w.mask) w.mask->transforms.set(state);
            return ok;
        }
        if (op == "GetTransform") {
            const auto state = Dword(c.arg(1));
            if (!c.arg(2)) return invalid_call;
            memory.write(c.arg(2), state < 512 ? d.state.transforms[state] : identity);
            return ok;
        }
        if (op == "SetViewport") {
            if (!c.arg(1)) return invalid_call;
            const auto vp = memory.read<Viewport>(c.arg(1));
            auto& rt = target_surface(d, 0);
            if (!vp.width || !vp.height || std::uint64_t(vp.x) + vp.width > rt.width ||
                std::uint64_t(vp.y) + vp.height > rt.height) return invalid_call;
            auto w = writable(d);
            w.state.viewport = vp;
            if (w.mask) w.mask->viewport = true;
            return ok;
        }
        if (op == "GetViewport") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), d.state.viewport);
            return ok;
        }
        if (op == "SetScissorRect") {
            if (!c.arg(1)) return invalid_call;
            auto w = writable(d);
            w.state.scissor = memory.read<Rect>(c.arg(1));
            if (w.mask) w.mask->scissor = true;
            return ok;
        }
        if (op == "GetScissorRect") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), d.state.scissor);
            return ok;
        }
        if (op == "SetMaterial") {
            if (!c.arg(1)) return invalid_call;
            auto w = writable(d);
            w.state.material = memory.read<Material>(c.arg(1));
            if (w.mask) w.mask->material = true;
            return ok;
        }
        if (op == "GetMaterial") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), d.state.material);
            return ok;
        }
        if (op == "SetLight") {
            const auto index = Dword(c.arg(1));
            if (!c.arg(2)) return invalid_call;
            const auto light = memory.read<Light>(c.arg(2));
            if (light.type < 1 || light.type > 3) return invalid_call;
            if (light.type != 3 && light.range < 0) return invalid_call;
            auto w = writable(d);
            w.state.lights[index].light = light;
            if (w.mask) w.mask->lights.insert(index);
            return ok;
        }
        if (op == "GetLight") {
            const auto index = Dword(c.arg(1));
            auto it = d.state.lights.find(index);
            if (!c.arg(2) || it == d.state.lights.end()) return invalid_call;
            memory.write(c.arg(2), it->second.light);
            return ok;
        }
        if (op == "LightEnable") {
            const auto index = Dword(c.arg(1));
            auto w = writable(d);
            auto it = w.state.lights.find(index);
            if (it == w.state.lights.end()) {
                LightSlot slot;
                slot.light.type = 3;
                slot.light.diffuse = {1, 1, 1, 0};
                slot.light.direction = {0, 0, 1};
                it = w.state.lights.emplace(index, slot).first;
            }
            it->second.enabled = Dword(c.arg(2)) != 0;
            if (w.mask) w.mask->lights.insert(index);
            return ok;
        }
        if (op == "GetLightEnable") {
            const auto index = Dword(c.arg(1));
            auto it = d.state.lights.find(index);
            if (!c.arg(2) || it == d.state.lights.end()) return invalid_call;
            memory.write<Dword>(c.arg(2), it->second.enabled ? 128 : 0);
            return ok;
        }
        if (op == "SetClipPlane") {
            // Indices past the reported MaxUserClipPlanes (6) clamp to the last plane.
            const auto index = std::min<Dword>(Dword(c.arg(1)), 5);
            if (!c.arg(2)) return invalid_call;
            auto w = writable(d);
            w.state.clip_planes[index] = memory.read<std::array<float,4>>(c.arg(2));
            if (w.mask) w.mask->clip_planes.set(index);
            return ok;
        }
        if (op == "GetClipPlane") {
            // Indices past the reported MaxUserClipPlanes (6) clamp to the last plane.
            const auto index = std::min<Dword>(Dword(c.arg(1)), 5);
            if (!c.arg(2)) return invalid_call;
            memory.write(c.arg(2), d.state.clip_planes[index]);
            return ok;
        }
        if (op == "DrawPrimitive" || op == "DrawIndexedPrimitive" || op == "DrawPrimitiveUP" || op == "DrawIndexedPrimitiveUP")
            return draw(self, d, op, c);
        if (op == "Clear") return clear(self, d, c);
        if (op == "BeginScene") {
            if (d.in_scene) return invalid_call;
            d.in_scene = true;
            return ok;
        }
        if (op == "EndScene") {
            if (!d.in_scene) return invalid_call;
            d.in_scene = false;
            return ok;
        }
        if (op == "Present" || op == "PresentEx") return present_chain(get(d.chain), c.arg(3));
        if (op == "SetRenderTarget") return set_render_target(self, d, Dword(c.arg(1)), c.arg(2));
        if (op == "GetRenderTarget") {
            const auto index = Dword(c.arg(1));
            if (!c.arg(2)) return invalid_call;
            if (index >= 4) { memory.write(c.arg(2), Va{}); return invalid_call; }
            if (!d.targets[index]) { memory.write(c.arg(2), Va{}); return not_found; }
            return out_object(c.arg(2), d.targets[index]);
        }
        if (op == "SetDepthStencilSurface") {
            const auto surface = c.arg(1);
            if (surface) {
                auto* s = find(surface, Surface);
                if (!s || !is_depth(s->format)) return invalid_call;
            }
            assign(d.depth, surface);
            return ok;
        }
        if (op == "GetDepthStencilSurface") {
            if (!c.arg(1)) return invalid_call;
            if (!d.depth) { memory.write(c.arg(1), Va{}); return not_found; }
            return out_object(c.arg(1), d.depth);
        }
        if (op == "CreateStateBlock") return create_block(self, d, Dword(c.arg(1)), c.arg(2));
        if (op == "BeginStateBlock") {
            if (d.recording) return invalid_call;
            d.recording = std::make_unique<BlockData>();
            d.recording->state = d.state;
            // The copy holds no references until recorded setters assign them.
            auto& s = d.recording->state;
            s.textures.fill(0);
            for (auto& stream : s.streams) stream.buffer = 0;
            s.indices = s.declaration = s.vertex_shader = s.pixel_shader = 0;
            return ok;
        }
        if (op == "EndStateBlock") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), Va{});
            if (!d.recording) return invalid_call;
            const auto p = create(StateBlock, self);
            get(p).block = std::move(d.recording);
            memory.write(c.arg(1), p);
            return ok;
        }
        if (op == "CreateTexture") return create_texture(self, c, Texture);
        if (op == "CreateCubeTexture") return create_texture(self, c, CubeTexture);
        if (op == "CreateVolumeTexture") return create_texture(self, c, VolumeTexture);
        if (op == "CreateVertexBuffer") return create_buffer(self, c, VertexBuffer);
        if (op == "CreateIndexBuffer") return create_buffer(self, c, IndexBuffer);
        if (op == "CreateRenderTarget" || op == "CreateRenderTargetEx" || op == "CreateDepthStencilSurface" ||
            op == "CreateDepthStencilSurfaceEx" || op == "CreateOffscreenPlainSurface" || op == "CreateOffscreenPlainSurfaceEx")
            return create_standalone(self, op, c);
        if (op == "UpdateSurface") return update_surface(c.arg(1), c.arg(2), c.arg(3), c.arg(4));
        if (op == "CopyRects") return copy_rects(c.arg(1), c.arg(2), Dword(c.arg(3)), c.arg(4), c.arg(5));
        if (op == "UpdateTexture") return update_texture(c.arg(1), c.arg(2));
        if (op == "GetRenderTargetData") return render_target_data(c.arg(1), c.arg(2));
        if (op == "GetFrontBufferData") {
            if (Dword(c.arg(1)) != 0) return invalid_call;
            return front_buffer_data(get(d.chain), c.arg(2));
        }
        if (op == "StretchRect") return stretch_rect(c.arg(1), c.arg(2), c.arg(3), c.arg(4), Dword(c.arg(5)));
        if (op == "ColorFill") return color_fill(c.arg(1), c.arg(2), Dword(c.arg(3)));
        if (op == "GetBackBuffer") {
            if (!c.arg(4)) return invalid_call;
            memory.write(c.arg(4), Va{});
            if (Dword(c.arg(1)) != 0) return invalid_call;
            auto& ch = *get(d.chain).chain;
            const auto index = Dword(c.arg(2));
            if (index >= ch.back_buffers.size()) return invalid_call;
            return out_object(c.arg(4), ch.back_buffers[index]);
        }
        if (op == "GetSwapChain") {
            if (!c.arg(2)) return invalid_call;
            memory.write(c.arg(2), Va{});
            if (Dword(c.arg(1)) != 0) return invalid_call;
            return out_object(c.arg(2), d.chain);
        }
        if (op == "GetNumberOfSwapChains") return 1;
        if (op == "CreateAdditionalSwapChain") {
            const auto params = c.arg(1), out = c.arg(2);
            if (!params || !out) return invalid_call;
            memory.write(out, Va{});
            auto pp = memory.read<PresentParameters>(params);
            if (!pp.windowed || !get(d.chain).chain->params.windowed) return invalid_call;
            if (auto r = validate_params(pp, d.creation.focus); r != ok) return r;
            const auto chain = make_chain(self, 0, pp, d.creation.focus);
            memory.write(params, pp);
            memory.write(out, chain);
            return ok;
        }
        if (op == "Reset" || op == "ResetEx") return reset(self, d, c.arg(1));
        if (op == "TestCooperativeLevel" || op == "CheckDeviceState" || op == "WaitForVBlank") {
            host.flush();
            return op == "TestCooperativeLevel" && d.lost ? device_not_reset : ok;
        }
        if (op == "SetCursorProperties") {
            const auto it = objects.find(c.arg(3));
            if (it == objects.end() || it->second.kind != Surface || it->second.format != A8R8G8B8) return invalid_call;
            const auto& image = it->second;
            if (!std::has_single_bit(image.width) || !std::has_single_bit(image.height) ||
                image.width > Dword(desktop::screen.right) || image.height > Dword(desktop::screen.bottom)) return invalid_call;
            d.cursor = true;
            return ok;
        }
        if (op == "ShowCursor") {
            const bool shown = d.cursor_shown;
            if (d.cursor) d.cursor_shown = Dword(c.arg(1));
            return shown;
        }
        if (op == "EvictManagedResources") {
            // The next use uploads the system copy, whatever is marked dirty.
            for (auto& [address, o] : objects)
                if (o.device == self && o.memory && o.image)
                    for (Dword layer = 0; layer < (o.kind == CubeTexture ? 6u : 1u); ++layer) upload_managed(o, 0, layer);
            return ok;
        }
        if (op == "SetDialogBoxMode" ||
            op == "SetConvolutionMonoKernel" || op == "SetGPUThreadPriority" || op == "CheckResourceResidency")
            return ok;
        if (op == "SetCursorPosition") return 0;
        if (op == "GetAvailableTextureMem") return 512u << 20;
        if (op == "GetDirect3D") return out_object(c.arg(1), d.direct3d);
        if (op == "GetDeviceCaps") {
            if (!c.arg(1)) return invalid_call;
            write_caps(c.arg(1));
            return ok;
        }
        if (op == "GetDisplayMode" || op == "GetDisplayModeEx") {
            if (Dword(c.arg(1)) != 0) return invalid_call;
            if (op == "GetDisplayMode") {
                if (!c.arg(2)) return invalid_call;
                memory.write(c.arg(2), DisplayMode{Dword(desktop::screen.right), Dword(desktop::screen.bottom), 60, X8R8G8B8});
            } else {
                if (c.arg(2)) memory.write(c.arg(2), DisplayModeEx{24, Dword(desktop::screen.right), Dword(desktop::screen.bottom), 60, X8R8G8B8, 1});
                if (c.arg(3)) memory.write<Dword>(c.arg(3), 1);
            }
            return ok;
        }
        if (op == "GetCreationParameters") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), d.creation);
            return ok;
        }
        if (op == "GetRasterStatus") {
            if (!c.arg(2) || Dword(c.arg(1))) return invalid_call;
            memory.write(c.arg(2), raster_status());
            return ok;
        }
        if (op == "SetGammaRamp") {
            if (c.arg(3)) memory.read(c.arg(3), d.gamma.data(), sizeof d.gamma);
            return 0;
        }
        if (op == "GetGammaRamp") {
            if (c.arg(2)) memory.write(c.arg(2), d.gamma.data(), sizeof d.gamma);
            return 0;
        }
        if (op == "ValidateDevice") {
            if (c.arg(1)) memory.write<Dword>(c.arg(1), 1);
            return ok;
        }
        if (op == "SetSoftwareVertexProcessing") {
            d.software = Dword(c.arg(1)) != 0;
            return ok;
        }
        if (op == "GetSoftwareVertexProcessing") return d.software;
        if (op == "SetNPatchMode") return ok;
        if (op == "GetNPatchMode") { c.return_float(0.f); return 0; }
        if (op == "SetClipStatus") {
            if (!c.arg(1)) return invalid_call;
            return ok;
        }
        if (op == "GetClipStatus") {
            if (!c.arg(1)) return invalid_call;
            memory.write(c.arg(1), std::array<Dword,2>{0, 0xffffffff});
            return ok;
        }
        if (op == "SetPaletteEntries" || op == "GetPaletteEntries") {
            const auto entries = c.arg(2);
            if (!entries) return invalid_call;
            if (op.front() == 'S') {
                const auto palette = memory.read<std::array<Dword,256>>(entries);
                // Without D3DPTEXTURECAPS_ALPHAPALETTE every entry must be opaque.
                if (std::any_of(palette.begin(), palette.end(), [](Dword e) { return e >> 24 != 255; })) return invalid_call;
                d.palettes[Dword(c.arg(1))] = palette;
                return ok;
            }
            const auto it = d.palettes.find(Dword(c.arg(1)));
            if (it == d.palettes.end()) return invalid_call;
            memory.write(entries, it->second);
            return ok;
        }
        if (op == "SetCurrentTexturePalette") { d.texture_palette = Dword(c.arg(1)); return ok; }
        if (op == "GetCurrentTexturePalette") {
            if (!c.arg(1)) return invalid_call;
            memory.write<Dword>(c.arg(1), d.texture_palette);
            return ok;
        }
        if (op == "CreateQuery") return create_query(self, Dword(c.arg(1)), c.arg(2));
        if (op == "SetMaximumFrameLatency") { d.frame_latency = Dword(c.arg(1)) ? Dword(c.arg(1)) : 3; return ok; }
        if (op == "GetMaximumFrameLatency") {
            if (!c.arg(1)) return invalid_call;
            memory.write<Dword>(c.arg(1), d.frame_latency);
            return ok;
        }
        if (op == "GetGPUThreadPriority") {
            if (!c.arg(1)) return invalid_call;
            memory.write<std::int32_t>(c.arg(1), 0);
            return ok;
        }
        if (op == "ProcessVertices" || op == "DrawRectPatch" || op == "DrawTriPatch" || op == "DeletePatch" ||
            op == "ComposeRects") {
            trace("unsupported device method " + std::string(op));
            return invalid_call;
        }
        trace("unimplemented device method " + std::string(op));
        return invalid_call;
    }

    // ---- Creation of declarations, shaders, surfaces, queries ----------

    Va create_declaration(Va device, Va elements, Va out) {
        if (!out) return invalid_call;
        memory.write(out, Va{});
        if (!elements) return invalid_call;
        std::vector<Element> list;
        for (unsigned i = 0; i < 65; ++i) {
            const auto e = memory.read<Element>(elements + i * sizeof(Element));
            if (e.stream == 0xff && e.type == 17) break;
            if (i == 64) return invalid_call;
            if (e.stream >= 16 || e.type >= 17 || e.usage > 13 || e.method > 6 || (e.offset & 3)) return invalid_call;
            list.push_back(e);
        }
        const auto p = create(DeclarationObject, device);
        auto& o = get(p);
        o.elements = std::move(list);
        o.fvf = elements_fvf(o.elements);
        memory.write(out, p);
        return ok;
    }

    std::vector<Dword> read_tokens(Va function) {
        std::vector<Dword> tokens;
        auto at = [&](std::size_t i) {
            if (i >= 1u << 20) throw Error{invalid_call};
            if (tokens.size() <= i) {
                const auto start = tokens.size();
                tokens.resize(i + 1);
                memory.read(function + start * 4, tokens.data() + start, (i + 1 - start) * 4);
            }
            return tokens[i];
        };
        const auto version = at(0);
        const unsigned major = (version >> 8) & 0xff;
        std::size_t i = 1;
        for (;;) {
            const auto token = at(i);
            const unsigned op = token & 0xffff;
            if (op == 0xffff) { tokens.resize(i + 1); return tokens; }
            if (op == 0xfffe) { i += 1 + ((token >> 16) & 0x7fff); continue; }
            if (major >= 2) { i += 1 + ((token >> 24) & 0xf); continue; }
            if (op == 81) { i += 6; continue; }
            ++i;
            while (at(i) & 0x80000000) ++i;
        }
    }

    Va create_shader(Va device, Va function, Va out, bool vertex) {
        if (!out) return invalid_call;
        memory.write(out, Va{});
        if (!function) return invalid_call;
        auto tokens = read_tokens(function);
        // Bytecode addresses are mutable. Hash only selects a slot; compare
        // the complete stream before sharing parsed code and Metal variants.
        const auto key = std::string_view(reinterpret_cast<const char*>(tokens.data()), tokens.size() * sizeof(Dword));
        const auto index = std::hash<std::string_view>{}(key) % recent_slots;
        auto shader = recent_shaders ? recent_shaders[index] : nullptr;
        if (!shader || shader->program.tokens != tokens) {
            auto program = parse(tokens);
            if (program) {
                shader = std::make_shared<ShaderData>();
                shader->program = std::move(*program);
                if (tokens.size() <= 4096) {
                    if (!recent_shaders) recent_shaders = std::make_unique<std::shared_ptr<ShaderData>[]>(recent_slots);
                    recent_shaders[index] = shader;
                }
            } else shader.reset();
        }
        if (!shader || shader->program.pixel == vertex) {
            trace(std::string("rejected ") + (vertex ? "vertex" : "pixel") + " shader");
            return invalid_call;
        }
        const auto p = create(vertex ? VertexShader : PixelShader, device);
        auto& o = get(p);
        o.shader = std::move(shader);
        memory.write(out, p);
        return ok;
    }

    Va create_standalone(Va device, Name op, Args& c) {
        const auto width = Dword(c.arg(1)), height = Dword(c.arg(2)), format = Dword(c.arg(3));
        const bool plain = op.starts_with("CreateOffscreen");
        const bool depth = op.starts_with("CreateDepth");
        const auto out = c.arg(plain ? 5 : 7);
        const auto shared = c.arg(plain ? 6 : 8);
        if (!out) return invalid_call;
        memory.write(out, Va{});
        const auto* f = format_info(format);
        if (!f || !width || !height) return invalid_call;
        if (shared && !get(device).ex) return invalid_call;
        Dword pool = 0, usage = 0;
        bool lockable = true;
        if (plain) {
            pool = Dword(c.arg(4));
            if (pool > 3 || pool == 1) return invalid_call;
            if ((f->flags & DepthFormat) && pool != 3 && get(device).api != Api::D3D8) return invalid_call;
        } else if (depth) {
            if (!(f->flags & DepthFormat)) return invalid_call;
            usage = 2;
            lockable = f->flags & LockableDepth;
        } else {
            if (!(f->flags & RenderTarget) || (f->flags & DepthFormat)) return invalid_call;
            usage = 1;
            lockable = Dword(c.arg(6)) != 0;
        }
        if (Dword(c.arg(plain ? 0 : 4)) > 1 && !plain) return not_available;
        if (op.ends_with("Ex")) usage |= Dword(c.arg(plain ? 7 : 9)) & ~3u;
        const auto p = create_surface(device, 0, width, height, format, usage, pool);
        get(p).lockable = lockable || plain;
        memory.write(out, p);
        return ok;
    }

    Va create_query(Va device, Dword type, Va out) {
        const bool supported = type == 8 || type == 9 || type == 10 || type == 11 || type == 12;
        if (!out) return supported ? ok : not_available;
        memory.write(out, Va{});
        if (!supported) return not_available;
        const auto p = create(Query, device);
        get(p).query_type = type;
        memory.write(out, p);
        return ok;
    }

    Va query_method(Name op, Va self, Object& o, Args& c) {
        auto& d = *get(o.device).data;
        auto size = [&]() -> Dword { return o.query_type == 10 || o.query_type == 12 ? 8 : 4; };
        if (op == "GetDevice") return resource_method(op, o, c);
        if (op == "QueryType") return o.query_type;
        if (op == "GetDataSize") return size();
        if (op == "Issue") {
            const auto flags = Dword(c.arg(1));
            if (flags & 2) {
                if (o.query_type != 9 && o.query_type != 11) return invalid_call;
                if (std::find(d.active_queries.begin(), d.active_queries.end(), self) == d.active_queries.end())
                    d.active_queries.push_back(self);
                o.query_result = 0;
                o.query_state = 1;
            }
            if (flags & 1) {
                std::erase(d.active_queries, self);
                o.query_state = 2;
                if (o.query_type == 10) {
                    host.flush();
                    o.query_result = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
                }
            }
            return ok;
        }
        if (op == "GetData") {
            host.flush();
            const auto data = c.arg(1);
            const auto bytes = Dword(c.arg(2));
            if (o.query_state == 1) return invalid_call;
            if (!data || !bytes) return ok;
            std::array<std::byte,8> value{};
            switch (o.query_type) {
            case 8: { const Dword t = 1; std::memcpy(value.data(), &t, 4); break; }
            case 9: { const auto n = Dword(o.query_result); std::memcpy(value.data(), &n, 4); break; }
            case 10: std::memcpy(value.data(), &o.query_result, 8); break;
            case 11: break;
            case 12: { const std::uint64_t f = 1000000000ull; std::memcpy(value.data(), &f, 8); break; }
            }
            memory.write(data, value.data(), std::min<Dword>(bytes, size()));
            return ok;
        }
        return invalid_call;
    }

    // ---- Copies -----------------------------------------------------------

    static bool fits(const Rect& r, const Object& s) {
        return r.left >= 0 && r.top >= 0 && r.left < r.right && r.top < r.bottom &&
               r.right <= std::int32_t(s.width) && r.bottom <= std::int32_t(s.height);
    }

    // Copies a pixel rectangle between D3D-layout images of one format.
    void copy_pixels(const FormatInfo& f, std::span<const std::byte> src, Dword src_pitch, Rect from,
                     std::vector<std::byte>& dst, Dword dst_pitch, std::int32_t x, std::int32_t y) {
        if (f.flags & Block) {
            const auto bw = (from.right - from.left + 3) / 4, bh = (from.bottom - from.top + 3) / 4;
            for (std::int32_t row = 0; row < bh; ++row)
                std::memcpy(dst.data() + std::size_t(y / 4 + row) * dst_pitch + std::size_t(x / 4) * f.bytes,
                            src.data() + std::size_t(from.top / 4 + row) * src_pitch + std::size_t(from.left / 4) * f.bytes,
                            std::size_t(bw) * f.bytes);
            return;
        }
        const auto w = from.right - from.left;
        if (f.flags & Planar) {
            const auto from_height = src.size() / src_pitch * 2 / 3, to_height = dst.size() / dst_pitch * 2 / 3;
            const auto rows = (from.bottom - from.top + 1) / 2, columns = (w + 1) / 2;
            const auto from_at = from_height * src_pitch, to_at = to_height * dst_pitch;
            for (std::int32_t row = 0; row < rows; ++row) {
                const auto a = std::size_t(from.top / 2 + row), b = std::size_t(y / 2 + row);
                if (f.code == NV12) {
                    std::memcpy(dst.data() + to_at + b * dst_pitch + std::size_t(x / 2) * 2, src.data() + from_at + a * src_pitch + std::size_t(from.left / 2) * 2, std::size_t(columns) * 2);
                    continue;
                }
                for (std::size_t plane = 0; plane < 2; ++plane)
                    std::memcpy(dst.data() + to_at + (plane * ((to_height + 1) / 2) + b) * (dst_pitch / 2) + x / 2,
                                src.data() + from_at + (plane * ((from_height + 1) / 2) + a) * (src_pitch / 2) + from.left / 2, std::size_t(columns));
            }
        }
        for (std::int32_t row = 0; row < from.bottom - from.top; ++row)
            std::memcpy(dst.data() + std::size_t(y + row) * dst_pitch + std::size_t(x) * f.bytes,
                        src.data() + std::size_t(from.top + row) * src_pitch + std::size_t(from.left) * f.bytes,
                        std::size_t(w) * f.bytes);
    }

    Va update_surface(Va source, Va source_rect, Va target, Va point) {
        auto* src = find(source, Surface);
        auto* dst = find(target, Surface);
        if (!src || !dst || src == dst) return invalid_call;
        if (src->pool != 2 || dst->pool != 0 || src->format != dst->format || src->lock_count || dst->lock_count)
            return invalid_call;
        if (is_depth(src->format)) return invalid_call;
        Rect r{0, 0, std::int32_t(src->width), std::int32_t(src->height)};
        if (source_rect) {
            r = memory.read<Rect>(source_rect);
            if (!fits(r, *src)) return invalid_call;
        }
        std::array<std::int32_t,2> at{0, 0};
        if (point) at = memory.read<std::array<std::int32_t,2>>(point);
        if (at[0] < 0 || at[1] < 0 || at[0] + (r.right - r.left) > std::int32_t(dst->width) ||
            at[1] + (r.bottom - r.top) > std::int32_t(dst->height)) return invalid_call;
        const auto* f = format_info(src->format);
        if ((f->flags & Block) && ((r.left | r.top | at[0] | at[1]) & 3)) return invalid_call;
        const auto loc = locate(*src);
        const auto sp = row_pitch(*f, src->width);
        std::vector<std::byte> scratch;
        const auto a = graphics::upload_bytes(memory, system_address(*loc.owner, loc.level, loc.layer),
                                               std::size_t(sp) * row_count(*f, src->height), scratch);
        // No destination readback when the transfer replaces every byte.
        if (src->width == dst->width && src->height == dst->height && !r.left && !r.top &&
            r.right == int(src->width) && r.bottom == int(src->height) &&
            !(f->flags & (Packed | Planar | Block)) && sp == src->width * f->bytes) {
            store_surface(*dst, a);
            return ok;
        }
        Dword dp{};
        auto b = surface_bytes(*dst, dp);
        copy_pixels(*f, a, sp, r, b, dp, at[0], at[1]);
        store_surface(*dst, b);
        return ok;
    }

    // IDirect3DDevice8::CopyRects: no pool limits, conversion or stretching.
    Va copy_rects(Va source, Va rects, Dword count, Va target, Va points) {
        auto* src = find(source, Surface);
        auto* dst = find(target, Surface);
        if (!src || !dst || src == dst || src->format != dst->format || is_depth(src->format)) return invalid_call;
        if (src->lock_count || dst->lock_count) return invalid_call;
        const auto* f = format_info(src->format);
        std::vector<Rect> from;
        for (Dword i = 0; rects && i < count; ++i) from.push_back(memory.read<Rect>(rects + i * sizeof(Rect)));
        if (!rects) from.push_back({0, 0, std::int32_t(src->width), std::int32_t(src->height)});
        Dword sp{}, dp{};
        auto a = surface_bytes(*src, sp);
        auto b = surface_bytes(*dst, dp);
        for (std::size_t i = 0; i < from.size(); ++i) {
            const auto& r = from[i];
            std::array<std::int32_t,2> at = rects ? std::array<std::int32_t,2>{r.left, r.top} : std::array<std::int32_t,2>{0, 0};
            if (points) at = memory.read<std::array<std::int32_t,2>>(points + i * 8);
            if (!fits(r, *src) || !fits({at[0], at[1], at[0] + r.right - r.left, at[1] + r.bottom - r.top}, *dst))
                return invalid_call;
            copy_pixels(*f, a, sp, r, b, dp, at[0], at[1]);
        }
        store_surface(*dst, b);
        return ok;
    }

    // A top-level rectangle at a smaller level, in whole compressed blocks.
    static Rect scale(Rect r, Dword level, const Rect& bounds) {
        const std::int32_t round = (1 << level) - 1;
        return {(r.left >> level) & ~3, (r.top >> level) & ~3, std::min((((r.right + round) >> level) + 3) & ~3, bounds.right),
                std::min((((r.bottom + round) >> level) + 3) & ~3, bounds.bottom)};
    }

    Va update_texture(Va source, Va target) {
        auto* src = find(source);
        auto* dst = find(target);
        if (!src || !dst || src->kind != dst->kind || src == dst) return invalid_call;
        if (src->kind != Texture && src->kind != CubeTexture && src->kind != VolumeTexture) return invalid_call;
        if (src->pool != 2 || dst->pool != 0 || src->format != dst->format) return invalid_call;
        // Match the destination's top level to a source level of equal size.
        Dword skip = 0;
        while (skip < src->levels && std::max<Dword>(1, src->width >> skip) != dst->width) ++skip;
        if (skip == src->levels || std::max<Dword>(1, src->height >> skip) != dst->height) return invalid_call;
        const Dword levels = (dst->usage & 0x400) ? 1 : std::min(dst->levels, src->levels - skip);
        if (src->levels - skip < ((dst->usage & 0x400) ? 1 : dst->levels)) return invalid_call;
        const auto dirty = src->dirty_rect;
        if (dirty.left >= dirty.right || dirty.top >= dirty.bottom) return ok;
        const Dword faces = src->kind == CubeTexture ? 6 : 1;
        for (Dword face = 0; face < faces; ++face) {
            for (Dword l = 0; l < levels; ++l) {
                auto& from = get(src->children[face * src->levels + l + skip]);
                auto& to = get(dst->children[face * dst->levels + l]);
                if (src->kind == VolumeTexture) {
                    if (dst->image) upload_volume(*dst, l, system_address(*src, l + skip, 0));
                    continue;
                }
                const auto& f = *format_info(src->format);
                const auto pitch = row_pitch(f, from.width);
                std::vector<std::byte> scratch;
                const auto bytes = graphics::upload_bytes(memory, system_address(*src, l + skip, face),
                                                          std::size_t(pitch) * row_count(f, from.height), scratch);
                const Rect whole{0, 0, std::int32_t(from.width), std::int32_t(from.height)};
                const auto part = scale(dirty, l + skip, whole);
                if (part.left || part.top || part.right != whole.right || part.bottom != whole.bottom) {
                    Dword dst_pitch{};
                    auto merged = surface_bytes(to, dst_pitch);
                    copy_pixels(f, bytes, pitch, part, merged, dst_pitch, part.left, part.top);
                    store_surface(to, merged);
                } else store_surface(to, bytes);
            }
        }
        src->dirty_rect = {};
        if (dst->usage & 0x400) generate(*dst);
        return ok;
    }

    Va render_target_data(Va source, Va target) {
        auto* src = find(source, Surface);
        auto* dst = find(target, Surface);
        if (!src || !dst || src == dst) return invalid_call;
        if (dst->pool != 2 || src->pool != 0 || src->format != dst->format || src->width != dst->width ||
            src->height != dst->height || is_depth(src->format)) return invalid_call;
        std::vector<std::byte> scratch_bytes;
        store_surface(*dst, read_surface(*src, scratch_bytes));
        return ok;
    }

    // A video surface as pixels of four bytes. BT.601 with a reduced range, as drivers read them.
    static std::vector<std::byte> decode_video(const FormatInfo& f, const std::vector<std::byte>& in, Dword pitch, Dword width, Dword height) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(in.data());
        const auto chroma = std::size_t(pitch) * height, second = chroma + std::size_t(pitch / 2) * ((height + 1) / 2);
        std::vector<std::byte> out(std::size_t(width) * height * 4);
        const auto part = [](int v) { return std::byte(std::clamp((v + 128) >> 8, 0, 255)); };
        for (Dword y = 0; y < height; ++y) {
            for (Dword x = 0; x < width; ++x) {
                int l, u, v;
                if (f.flags & Packed) {
                    const auto* p = bytes + std::size_t(y) * pitch + std::size_t(x / 2) * 4;
                    const int at = f.code == YUY2 ? 0 : 1;
                    l = p[at + (x & 1) * 2], u = p[1 - at], v = p[3 - at];
                } else {
                    l = bytes[std::size_t(y) * pitch + x];
                    const auto row = std::size_t(y / 2);
                    if (f.code == NV12) u = bytes[chroma + row * pitch + (x & ~1u)], v = bytes[chroma + row * pitch + (x | 1)];
                    else v = bytes[chroma + row * (pitch / 2) + x / 2], u = bytes[second + row * (pitch / 2) + x / 2];
                }
                const int c = 298 * (l - 16), d = u - 128, e = v - 128;
                auto* q = out.data() + (std::size_t(y) * width + x) * 4;
                q[0] = part(c + 516 * d), q[1] = part(c - 100 * d - 208 * e), q[2] = part(c + 409 * e), q[3] = std::byte{255};
            }
        }
        return out;
    }

    Va stretch_rect(Va source, Va source_rect, Va target, Va target_rect, Dword filter) {
        auto* src = find(source, Surface);
        auto* dst = find(target, Surface);
        if (!src || !dst) return invalid_call;
        if (src->pool != 0 || dst->pool != 0 || filter > 3) return invalid_call;
        const auto* sf = format_info(src->format);
        const auto* df = format_info(dst->format);
        if ((sf->flags & DepthFormat) || (df->flags & DepthFormat)) {
            if (src->format != dst->format || source_rect || target_rect) return invalid_call;
            if (src == dst) return ok;
            const auto from = locate(*src), to = locate(*dst);
            if (src->width == dst->width && src->height == dst->height) {
                queue().copy_region(to.owner->image, {to.level, to.layer, 0, 0}, from.owner->image,
                                    {from.level, from.layer, 0, 0}, src->width, src->height);
                return ok;
            }
            const auto values = read_depth(*src);
            std::vector<float> scaled;
            scaled.reserve(std::size_t(dst->width) * dst->height);
            for (std::size_t y = 0; y < dst->height; ++y)
                for (std::size_t x = 0; x < dst->width; ++x)
                    scaled.push_back(values[y * src->height / dst->height * src->width + x * src->width / dst->width]);
            write_depth(*dst, scaled);
            return ok;
        }
        if ((sf->flags & Block) || (df->flags & Block)) return invalid_call;
        Rect from{0, 0, std::int32_t(src->width), std::int32_t(src->height)};
        Rect to{0, 0, std::int32_t(dst->width), std::int32_t(dst->height)};
        if (source_rect) from = memory.read<Rect>(source_rect);
        if (target_rect) to = memory.read<Rect>(target_rect);
        if (!fits(from, *src) || !fits(to, *dst)) return invalid_call;
        if (src == dst) {
            const bool overlap = from.left < to.right && to.left < from.right && from.top < to.bottom && to.top < from.bottom;
            if (overlap) return invalid_call;
        }
        Dword sp{}, dp{};
        auto a = surface_bytes(*src, sp);
        auto b = surface_bytes(*dst, dp);
        const auto fw = from.right - from.left, fh = from.bottom - from.top;
        const auto tw = to.right - to.left, th = to.bottom - to.top;
        const bool linear = filter == 2 && (fw != tw || fh != th);
        if ((sf->flags | df->flags) & (Packed | Planar)) {
            if (sf->code == df->code) {
                if (fw != tw || fh != th) return invalid_call;
                copy_pixels(*sf, a, sp, from, b, dp, to.left, to.top);
                store_surface(*dst, b);
                return ok;
            }
            if (df->flags & (Packed | Planar)) return invalid_call;
            a = decode_video(*sf, a, sp, src->width, src->height);
            sp = src->width * 4;
            sf = format_info(A8R8G8B8);
        }
        auto texel = [&](std::int32_t x, std::int32_t y) {
            std::array<std::byte,16> px{};
            const auto* p = a.data() + std::size_t(y) * sp + std::size_t(x) * sf->bytes;
            if (sf->storage == metal::Format::Bgra8) to_storage(*sf, p, px.data(), 1);
            else std::memcpy(px.data(), p, sf->bytes);
            return px;
        };
        for (std::int32_t y = 0; y < th; ++y) {
            for (std::int32_t x = 0; x < tw; ++x) {
                std::array<std::byte,16> px{};
                if (linear && sf->storage == metal::Format::Bgra8) {
                    const float u = (x + 0.5f) * fw / tw - 0.5f + from.left, v = (y + 0.5f) * fh / th - 0.5f + from.top;
                    const auto x0 = std::clamp<std::int32_t>(std::int32_t(std::floor(u)), from.left, from.right - 1);
                    const auto y0 = std::clamp<std::int32_t>(std::int32_t(std::floor(v)), from.top, from.bottom - 1);
                    const auto x1 = std::min(x0 + 1, from.right - 1), y1 = std::min(y0 + 1, from.bottom - 1);
                    const float fx = std::clamp(u - x0, 0.f, 1.f), fy = std::clamp(v - y0, 0.f, 1.f);
                    const auto p00 = texel(x0, y0), p10 = texel(x1, y0), p01 = texel(x0, y1), p11 = texel(x1, y1);
                    for (int k = 0; k < 4; ++k) {
                        const float top = float(p00[k]) * (1 - fx) + float(p10[k]) * fx;
                        const float bottom = float(p01[k]) * (1 - fx) + float(p11[k]) * fx;
                        px[k] = std::byte(std::uint8_t(std::lround(top * (1 - fy) + bottom * fy)));
                    }
                } else {
                    const auto sx = from.left + std::int32_t((std::int64_t(x) * fw) / tw);
                    const auto sy = from.top + std::int32_t((std::int64_t(y) * fh) / th);
                    px = texel(sx, sy);
                }
                auto* q = b.data() + std::size_t(to.top + y) * dp + std::size_t(to.left + x) * df->bytes;
                if (sf->code == df->code) {
                    if (sf->storage == metal::Format::Bgra8) from_storage(*df, px.data(), q, 1);
                    else std::memcpy(q, px.data(), df->bytes);
                } else if (sf->storage == metal::Format::Bgra8 && df->storage == metal::Format::Bgra8) {
                    from_storage(*df, px.data(), q, 1);
                } else return invalid_call;
            }
        }
        store_surface(*dst, b);
        return ok;
    }

    Va color_fill(Va target, Va area, Dword color) {
        auto* s = find(target, Surface);
        if (!s || s->pool != 0) return invalid_call;
        const auto* f = format_info(s->format);
        if ((f->flags & (DepthFormat | Block)) || (s->usage & 2)) return invalid_call;
        if (s->container) {
            auto& c = get(s->container);
            if ((c.kind == Texture || c.kind == CubeTexture) && !(s->usage & 1)) return invalid_call;
        }
        Rect r{0, 0, std::int32_t(s->width), std::int32_t(s->height)};
        if (area) {
            r = memory.read<Rect>(area);
            if (!fits(r, *s)) return invalid_call;
        }
        if (f->flags & (Packed | Planar)) { // the color has the parts of a pixel: 0xAAYYUUVV
            const auto l = std::byte(color >> 16), u = std::byte(color >> 8), v = std::byte(color);
            Dword pitch{};
            auto bytes = surface_bytes(*s, pitch);
            const auto chroma = std::size_t(pitch) * s->height, second = chroma + std::size_t(pitch / 2) * ((s->height + 1) / 2);
            for (std::size_t y = r.top; y < std::size_t(r.bottom); ++y) {
                for (std::size_t x = r.left; x < std::size_t(r.right); ++x) {
                    if (f->flags & Packed) {
                        auto* p = bytes.data() + y * pitch + x / 2 * 4;
                        const auto at = f->code == YUY2 ? 0 : 1;
                        p[at + (x & 1) * 2] = l, p[1 - at] = u, p[3 - at] = v;
                        continue;
                    }
                    bytes[y * pitch + x] = l;
                    if (f->code == NV12) bytes[chroma + y / 2 * pitch + (x & ~std::size_t{1})] = u, bytes[chroma + y / 2 * pitch + (x | 1)] = v;
                    else bytes[chroma + y / 2 * (pitch / 2) + x / 2] = v, bytes[second + y / 2 * (pitch / 2) + x / 2] = u;
                }
            }
            store_surface(*s, bytes);
            return ok;
        }
        std::array<std::uint8_t,4> bgra{std::uint8_t(color), std::uint8_t(color >> 8), std::uint8_t(color >> 16), std::uint8_t(color >> 24)};
        std::array<std::byte,16> pixel{};
        if (f->storage == metal::Format::Bgra8) from_storage(*f, reinterpret_cast<const std::byte*>(bgra.data()), pixel.data(), 1);
        else if (f->storage == metal::Format::Rgba8) {
            const std::array<std::uint8_t,4> v{bgra[2], bgra[1], bgra[0], bgra[3]};
            std::memcpy(pixel.data(), v.data(), 4);
        } else {
            // Float and wide formats: fill with the normalized color.
            const auto c = unpack_color(color);
            if (f->storage == metal::Format::Rgba32F) std::memcpy(pixel.data(), c.data(), 16);
            else if (f->storage == metal::Format::R32F) std::memcpy(pixel.data(), c.data(), 4);
            else return invalid_call;
        }
        Dword pitch{};
        auto bytes = surface_bytes(*s, pitch);
        for (std::int32_t y = r.top; y < r.bottom; ++y)
            for (std::int32_t x = r.left; x < r.right; ++x)
                std::memcpy(bytes.data() + std::size_t(y) * pitch + std::size_t(x) * f->bytes, pixel.data(), f->bytes);
        store_surface(*s, bytes);
        return ok;
    }

    Va reset(Va self, DeviceData& d, Va params) {
        if (!params) return invalid_call;
        host.flush();
        d.lost = !d.ex; // until a reset succeeds
        const auto busy = get(self).api == Api::D3D8 ? device_lost : invalid_call;
        for (const auto& [p, o] : objects) {
            if (o.device == self && o.implicit && o.kind == Surface && o.references && !d.ex) {
                trace("Reset with a referenced implicit surface");
                return busy;
            }
            if (o.device != self || !o.counted || o.pool != 0) continue;
            if (o.kind == Texture || o.kind == CubeTexture || o.kind == VolumeTexture || o.kind == Surface ||
                o.kind == VertexBuffer || o.kind == IndexBuffer || o.kind == SwapChain) {
                if (d.ex) continue;
                trace("Reset with a live D3DPOOL_DEFAULT resource");
                return busy;
            }
        }
        auto pp = memory.read<PresentParameters>(params);
        if (auto r = validate_params(pp, d.creation.focus); r != ok) return r;
        // Ex devices can keep both default-pool resources and old buffers.
        for (const auto& [id, resource] : objects)
            if (resource.device == self && resource.image) queue().invalidate(resource.image);
        if (d.recording) {
            release_state(d.recording->state, &d.recording->mask);
            d.recording.reset();
        }
        release_state(d.state, nullptr);
        for (auto& t : d.targets) assign(t, 0);
        assign(d.depth, 0);
        if (d.auto_depth) destroy_tree(d.auto_depth);
        d.auto_depth = 0;
        d.in_scene = false;
        d.active_queries.clear();
        if (auto r = setup_chain(self, pp, d.creation.focus); r != ok) return r;
        d.lost = false;
        memory.write(params, pp);
        return ok;
    }

    // ---- Rendering -------------------------------------------------------

    metal::Image surface_image(Object& s, bool srgb = false) {
        auto loc = locate(s);
        metal::Image base;
        if (loc.owner == &s) base = s.image;
        else {
            if (!s.target_view) s.target_view = queue().view(loc.owner->image, loc.level, 1, loc.layer, 1, false);
            base = s.target_view;
        }
        if (!srgb) return base;
        const auto storage = format_info(s.format)->storage;
        if (storage != metal::Format::Bgra8 && storage != metal::Format::Rgba8) return base;
        if (!s.views) s.views = std::make_unique<Object::Views>();
        auto it = s.views->find(0x80000000u);
        if (it != s.views->end()) return it->second;
        auto view = queue().view(loc.owner->image, loc.level, 1, loc.layer, 1, false, false,
                                 storage == metal::Format::Bgra8 ? metal::Format::Bgra8Srgb : metal::Format::Rgba8Srgb);
        return (*s.views)[0x80000000u] = view;
    }

    metal::Image null_texture(int type) {
        auto& slot = null_textures[type];
        if (slot) return slot;
        const std::array<std::uint8_t,4> black{0, 0, 0, 255};
        const auto bytes = std::as_bytes(std::span(black));
        if (type == 4) {
            slot = queue().volume(1, 1, 1, metal::Format::Bgra8);
            queue().upload_volume(slot, 0, bytes, 4, 4);
        } else if (type == 3) {
            auto image = queue().texture(1, 1, metal::Format::Bgra8, false, 1, 6);
            for (unsigned f = 0; f < 6; ++f) queue().upload(image, bytes, 4, 0, f);
            slot = queue().view(image, 0, 1, 0, 6, false, true);
        } else if (type == ShadowMap) {
            slot = queue().texture(1, 1, metal::Format::Depth32, false);
            queue().clear_depth(slot, 1);
        } else {
            slot = queue().texture(1, 1, metal::Format::Bgra8, false);
            queue().upload(slot, bytes, 4);
        }
        return slot;
    }

    static int texture_type(const Object& t) {
        return t.kind == CubeTexture ? 3 : t.kind == VolumeTexture ? 4 : is_depth(t.format) ? ShadowMap : 2;
    }

    metal::Image texture_view(Object& t, bool srgb) {
        const auto* f = format_info(t.format);
        const Dword lod = std::min(t.lod, t.levels - 1);
        const bool can_srgb = srgb && (f->storage == metal::Format::Bgra8 || f->storage == metal::Format::Rgba8);
        const Dword key = lod | (can_srgb ? 0x100u : 0u);
        if (t.kind == Texture && !lod && !can_srgb && f->swizzle == rgba) return t.image;
        if (!t.views) t.views = std::make_unique<Object::Views>();
        auto it = t.views->find(key);
        if (it != t.views->end()) return it->second;
        metal::Image view = t.image;
        if (t.kind == CubeTexture)
            view = queue().view(t.image, lod, t.levels - lod, 0, 6, false, true,
                                can_srgb ? std::optional(f->storage == metal::Format::Bgra8 ? metal::Format::Bgra8Srgb : metal::Format::Rgba8Srgb)
                                         : std::nullopt);
        else if (t.kind == Texture && (lod || can_srgb))
            view = queue().view(t.image, lod, t.levels - lod, 0, 1, false, false,
                                can_srgb ? std::optional(f->storage == metal::Format::Bgra8 ? metal::Format::Bgra8Srgb : metal::Format::Rgba8Srgb)
                                         : std::nullopt);
        if (f->swizzle != rgba) view = queue().swizzle(view, f->swizzle);
        return (*t.views)[key] = view;
    }

    metal::Sampling sampler_for(const std::array<Dword,14>& st, bool shadow = false) {
        const std::array<Dword,8> key{st[SampAddressU], st[SampAddressV], st[SampAddressW], st[SampMagFilter],
                                      st[SampMinFilter], st[SampMipFilter], st[SampMaxMipLevel], shadow};
        auto it = samplers.find(key);
        if (it != samplers.end()) {
            it->second.used = ++sampler_clock;
            return it->second.sampler;
        }
        auto address = [](Dword a) {
            switch (a) {
            case 2: case 5: return metal::Address::Mirror;
            case 3: case 4: return metal::Address::Clamp;
            default: return metal::Address::Repeat;
            }
        };
        const float base = float(st[SampMaxMipLevel]);
        const bool none = st[SampMipFilter] == 0;
        auto sampler = queue().sampler(st[SampMinFilter] >= 2, st[SampMagFilter] >= 2, address(st[SampAddressU]),
                                       address(st[SampAddressV]), address(st[SampAddressW]), st[SampMipFilter] == 2,
                                       base, none ? base : 16.f, shadow ? metal::Compare::LessEqual : metal::Compare::Never);
        if (samplers.size() == 256)
            samplers.erase(std::ranges::min_element(samplers, {}, [](const auto& pair) { return pair.second.used; }));
        samplers.emplace(key, SamplerEntry{sampler, ++sampler_clock});
        return sampler;
    }

    metal::Shader compile(std::string msl, metal::Stage stage) {
        if (auto it = shaders.find(msl); it != shaders.end()) {
            it->second.used = ++shader_clock;
            return it->second.shader;
        }
        if (trace_enabled() && std::getenv("TRANSMUTE_D3D9_MSL")) std::fprintf(stderr, "%s\n", msl.c_str());
        auto shader = queue().compile(msl, stage);
        ++host.stats.translated_shaders;
        // The driver owns the binary. Limit both the number of retained
        // handles and actual string capacity. Only cold compilation evicts.
        constexpr std::size_t budget = 8u << 20;
        const auto bytes = msl.capacity() + 1;
        if (bytes <= budget) {
            while (shaders.size() >= 512 || source_bytes + bytes > budget) {
                auto oldest = std::ranges::min_element(shaders, {}, [](const auto& pair) { return pair.second.used; });
                source_bytes -= oldest->first.capacity() + 1;
                shaders.erase(oldest);
            }
            auto entry = shaders.emplace(std::move(msl), Compiled{shader, ++shader_clock});
            source_bytes += entry.first->first.capacity() + 1;
        }
        return shader;
    }

    Va clear(Va device, DeviceData& d, Args& c) {
        const auto count = Dword(c.arg(1));
        const auto rects = c.arg(2);
        const auto flags = Dword(c.arg(3));
        const auto color = Dword(c.arg(4));
        const auto z = c.fp<float>(5);
        const auto stencil = Dword(c.arg(6));
        if ((flags & ~7u) || !flags) return invalid_call;
        const bool d3d8 = get(device).api == Api::D3D8;
        if (count && !rects && !d3d8) return invalid_call;
        if (!count && rects) return ok;
        Object* depth = d.depth ? find(d.depth) : nullptr;
        if ((flags & 6) && !depth) return invalid_call;
        if ((flags & 4) && !(format_info(depth->format)->flags & StencilFormat)) return invalid_call;
        if ((flags & 2) && !(z >= 0 && z <= 1)) return invalid_call;
        auto& rt = target_surface(d, 0);
        const auto& vp = d.state.viewport;
        Rect area{std::int32_t(vp.x), std::int32_t(vp.y), std::int32_t(vp.x + vp.width), std::int32_t(vp.y + vp.height)};
        if (d.state.render[RsScissorTestEnable]) {
            const auto& s = d.state.scissor;
            area = {std::max(area.left, s.left), std::max(area.top, s.top), std::min(area.right, s.right), std::min(area.bottom, s.bottom)};
        }
        std::vector<Rect> list;
        if (count && rects) {
            for (Dword i = 0; i < count; ++i) {
                const auto r = memory.read<Rect>(rects + i * sizeof(Rect));
                list.push_back({std::max(area.left, r.left), std::max(area.top, r.top), std::min(area.right, r.right),
                                std::min(area.bottom, r.bottom)});
            }
        } else list.push_back(area);
        const auto rgba = unpack_color(color);
        const std::array<float,4> value{rgba[0], rgba[1], rgba[2], rgba[3]};
        const bool srgb = d.state.render[RsSrgbWriteEnable];
        try {
            for (const auto& r : list) {
                if (r.left >= r.right || r.top >= r.bottom) continue;
                const bool whole_color = r.left == 0 && r.top == 0 && Dword(r.right) >= rt.width && Dword(r.bottom) >= rt.height;
                if (flags & 1) {
                    for (unsigned i = 0; i < 4; ++i) {
                        if (!d.targets[i]) continue;
                        auto& t = get(d.targets[i]);
                        auto image = surface_image(t, srgb);
                        if (whole_color && t.width == rt.width && t.height == rt.height) queue().clear(image, value);
                        else queue().clear_rect(image, {}, Dword(r.left), Dword(r.top), Dword(r.right - r.left),
                                                Dword(r.bottom - r.top), value, true, std::nullopt, std::nullopt);
                    }
                }
                if (flags & 6) {
                    auto image = surface_image(*depth);
                    const bool whole = r.left == 0 && r.top == 0 && Dword(r.right) >= depth->width && Dword(r.bottom) >= depth->height;
                    const bool has_stencil = format_info(depth->format)->flags & StencilFormat;
                    if (whole && (flags & 2) && (!has_stencil || !(flags & 4)) && !has_stencil)
                        queue().clear_depth(image, z);
                    else queue().clear_rect({}, image, Dword(r.left), Dword(r.top), Dword(r.right - r.left),
                                            Dword(r.bottom - r.top), value, false,
                                            (flags & 2) ? std::optional(z) : std::nullopt,
                                            (flags & 4) ? std::optional(std::uint8_t(stencil)) : std::nullopt);
                }
            }
        } catch (const std::exception& e) {
            trace(std::string("clear failed: ") + e.what());
        }
        return ok;
    }

    static unsigned fixed_register(const Element& e) {
        if ((e.usage == Position || e.usage == PositionT) && e.index == 0) return 0;
        if (e.usage == BlendWeight && e.index == 0) return 1;
        if (e.usage == BlendIndices && e.index == 0) return 2;
        if (e.usage == Normal && e.index == 0) return 3;
        if (e.usage == PointSize && e.index == 0) return 4;
        if (e.usage == Color && e.index < 2) return 5 + e.index;
        if (e.usage == TexCoord && e.index < 8) return 7 + e.index;
        return 99;
    }

    Va draw(Va device, DeviceData& d, Name op, Args& c) {
        auto& s = d.state;
        const bool indexed = op == "DrawIndexedPrimitive" || op == "DrawIndexedPrimitiveUP";
        const bool up = op.ends_with("UP");
        const auto type = Dword(c.arg(1));
        Dword primitives = 0, first_vertex = 0, start_index = 0, up_stride = 0, index_format = Index16;
        std::int32_t base_vertex = 0;
        Va up_vertices = 0, up_indices = 0;
        if (op == "DrawPrimitive") { first_vertex = Dword(c.arg(2)); primitives = Dword(c.arg(3)); }
        else if (op == "DrawIndexedPrimitive") {
            base_vertex = std::int32_t(c.arg(2)); start_index = Dword(c.arg(5)); primitives = Dword(c.arg(6));
        } else if (op == "DrawPrimitiveUP") {
            primitives = Dword(c.arg(2)); up_vertices = c.arg(3); up_stride = Dword(c.arg(4));
        } else {
            primitives = Dword(c.arg(4)); up_indices = c.arg(5); index_format = Dword(c.arg(6));
            up_vertices = c.arg(7); up_stride = Dword(c.arg(8));
        }
        if (type < 1 || type > 6) return invalid_call;
        // Direct3D 8 accepts empty draws and draws without an index buffer.
        if (get(device).api == Api::D3D8 && (!primitives || (indexed && !up && !s.indices))) return ok;
        if (up && (!up_vertices || !up_stride)) return invalid_call;
        if (op == "DrawIndexedPrimitiveUP" && (!up_indices || (index_format != Index16 && index_format != Index32))) return invalid_call;
        if (indexed && !up && !s.indices) return invalid_call;
        if (!s.declaration) return invalid_call;
        if (!primitives) return ok;
        const auto count = vertex_count(type, primitives);
        auto finish = [&] {
            if (up) {
                assign(s.streams[0].buffer, 0);
                s.streams[0].offset = s.streams[0].stride = 0;
                if (indexed) { assign(s.indices, 0); s.base_vertex = 0; }
            }
        };
        try {
            submit(device, d, type, count, indexed, up, first_vertex, start_index, base_vertex, up_vertices, up_indices,
                   index_format, up_stride);
        } catch (const Error&) {
            finish();
            throw;
        } catch (const std::exception& e) {
            trace(std::string("draw failed: ") + e.what());
        }
        finish();
        return ok;
    }

    void submit(Va device, DeviceData& d, Dword type, Dword count, bool indexed, bool up, Dword first_vertex,
                Dword start_index, std::int32_t base_vertex, Va up_vertices, Va up_indices, Dword index_format,
                Dword up_stride) {
        auto& s = d.state;
        auto& rs = s.render;
        const auto& elements = get(s.declaration, DeclarationObject).elements;
        Object* vs = s.vertex_shader ? &get(s.vertex_shader) : nullptr;
        Object* ps = s.pixel_shader ? &get(s.pixel_shader) : nullptr;
        auto& rt = target_surface(d, 0);
        metal::DrawResources res;

        // Index data, including UP arrays and triangle fans.
        Dword index_size = 0;
        std::vector<std::byte> index_scratch;
        std::span<const std::byte> index_bytes;
        Dword max_index = 0;
        if (indexed) {
            Va address = up_indices;
            if (up) {
                index_size = index_format == Index32 ? 4 : 2;
            } else {
                auto& ib = get(s.indices, IndexBuffer);
                sync_buffer(ib);
                index_size = ib.format == Index32 ? 4 : 2;
                if ((std::uint64_t(start_index) + count) * index_size > ib.size) throw std::invalid_argument("index range");
                const auto offset = start_index * index_size;
                // Metal validates the vertex range at draw time. Only fans and
                // strips with a possible 16-bit restart need CPU inspection.
                if (type != 6) {
                    res.indices = ib.buffer;
                    res.index_offset = offset;
                }
                address = ib.memory + offset;
            }
            const bool strip16 = index_size == 2 && (type == 3 || type == 5);
            if (up || type == 6 || strip16)
                index_bytes = graphics::upload_bytes(memory, address, std::size_t(count) * index_size, index_scratch);
            if (up || strip16) {
                for (Dword i = 0; i < count; ++i) {
                    std::uint32_t v = 0;
                    std::memcpy(&v, index_bytes.data() + std::size_t(i) * index_size, index_size);
                    max_index = std::max(max_index, v);
                }
            }
        }
        metal::Primitive primitive = metal::Primitive::Triangles;
        switch (type) {
        case 1: primitive = metal::Primitive::Points; break;
        case 2: primitive = metal::Primitive::Lines; break;
        case 3: primitive = metal::Primitive::LineStrip; break;
        case 5: primitive = metal::Primitive::TriangleStrip; break;
        default: break;
        }
        Dword draw_count = count;
        if (type == 6) {
            if (count < 3) return;
            auto at = [&](Dword i) -> std::uint32_t {
                if (!indexed) return i;
                std::uint32_t v = 0;
                std::memcpy(&v, index_bytes.data() + std::size_t(i) * index_size, index_size);
                return v;
            };
            std::vector<Dword> fan;
            fan.reserve(std::size_t(count - 2) * 3);
            const auto center = at(0);
            for (Dword i = 1; i + 1 < count; ++i) { fan.push_back(center); fan.push_back(at(i)); fan.push_back(at(i + 1)); }
            draw_count = Dword(fan.size());
            res.indices = queue().vertices(std::as_bytes(std::span(fan)));
            index_size = 4;
        } else if (index_size == 2 && max_index == 0xffff && (type == 3 || type == 5)) {
            // Metal restarts strips at this index; Direct3D has no restart.
            std::vector<Dword> wide(count);
            for (std::size_t i = 0; i < count; ++i) std::memcpy(&wide[i], index_bytes.data() + i * 2, 2);
            res.indices = queue().vertices(std::as_bytes(std::span(wide)));
            res.index_offset = 0;
            index_size = 4;
        }
        const bool use_indices = indexed || type == 6;
        if (!draw_count) return;
        if (use_indices) {
            if (!res.indices) res.indices = queue().vertices(index_bytes);
            res.index_size = index_size;
            res.base_vertex = indexed && !up ? base_vertex : (!indexed ? std::int32_t(first_vertex) : 0);
        }

        // Streams and attributes.
        VertexLink vlink;
        vlink.points = type == 1;
        std::array<metal::Attribute,16> local_attributes;
        std::vector<metal::Attribute> extra_attributes;
        std::span<metal::Attribute> attributes = local_attributes;
        const auto limit = vs ? vs->shader->program.inputs.size() : elements.size();
        if (limit > attributes.size()) {
            extra_attributes.resize(limit);
            attributes = extra_attributes;
        }
        std::size_t attribute_count = 0;
        std::bitset<16> used;
        std::array<bool,16> instanced{};
        std::array<Dword,16> step{};
        Dword instances = 1;
        if (indexed && !up && (s.streams[0].frequency & 0x40000000)) instances = std::max<Dword>(1, s.streams[0].frequency & 0x3fffffff);
        for (unsigned i = 0; i < 16; ++i) {
            const auto f = s.streams[i].frequency;
            if (instances > 1 && (f & 0x80000000)) { instanced[i] = true; step[i] = f & 0x3fffffff; }
        }
        auto bind = [&](const Element& e, unsigned reg) {
            Attribute kind;
            const auto format = element_format(e.type, kind);
            if (!format || reg >= 16) return;
            if (up && e.stream != 0) return;
            if (!up && !s.streams[e.stream].buffer) return;
            attributes[attribute_count++] = {reg, e.offset, e.stream, *format, instanced[e.stream], instanced[e.stream] ? step[e.stream] : 1};
            vlink.inputs[reg] = kind;
            used.set(e.stream);
        };
        FixedVertex fixed{};
        if (vs) {
            for (const auto& in : vs->shader->program.inputs) {
                for (const auto& e : elements)
                    if (e.usage == in.usage && e.index == in.index) { bind(e, in.reg); break; }
            }
        } else {
            for (const auto& e : elements) {
                const auto reg = fixed_register(e);
                if (reg >= 16) continue;
                bind(e, reg);
                if (e.usage == PositionT) fixed.rhw = true;
                if (e.usage == Normal) fixed.normal = true;
                if (e.usage == Color && e.index == 0) fixed.diffuse = true;
                if (e.usage == Color && e.index == 1) fixed.specular = true;
                if (e.usage == PointSize) fixed.point_size = true;
                if (e.usage == TexCoord && e.index < 8) {
                    fixed.texcoords |= 1u << e.index;
                    fixed.texcoord_size[e.index] = std::uint8_t(e.type <= 3 ? e.type + 1 : 4);
                }
            }
        }
        for (unsigned i = 0; i < 16; ++i) {
            if (!used[i]) continue;
            if (up) {
                const Dword vertices = indexed ? max_index + 1 : first_vertex + count;
                std::vector<std::byte> scratch_bytes;
                const auto up_data = graphics::upload_bytes(memory, up_vertices, std::size_t(vertices) * up_stride, scratch_bytes);
                res.streams[0] = {queue().vertices(up_data), up_stride, 0};
                continue;
            }
            auto& vb = get(s.streams[i].buffer, VertexBuffer);
            sync_buffer(vb);
            res.streams[i] = {vb.buffer, s.streams[i].stride, s.streams[i].offset};
        }
        res.instance_count = instances;
        res.primitive = primitive;

        // Clip planes.
        std::array<unsigned,6> planes;
        for (unsigned i = 0; i < planes.size(); ++i)
            if (rs[RsClipPlaneEnable] & (1u << i)) planes[vlink.clip_planes++] = i;

        // Vertex stage.
        VertexMisc vmisc{};
        const auto& vp = s.viewport;
        vmisc.fixup = {1.f / float(vp.width), -1.f / float(vp.height), 0, 0};
        vmisc.rt = {float(vp.x), float(vp.y), float(vp.width), float(vp.height)};
        vmisc.fog = {as_float(rs[RsFogStart]), as_float(rs[RsFogEnd]), as_float(rs[RsFogDensity]), 0};
        vmisc.point = {as_float(rs[RsPointSize]), as_float(rs[RsPointSizeMin]), as_float(rs[RsPointSizeMax]),
                       rs[RsPointScaleEnable] ? 1.f : 0.f};
        vmisc.point_scale = {as_float(rs[RsPointScaleA]), as_float(rs[RsPointScaleB]), as_float(rs[RsPointScaleC]), float(vp.height)};
        // Keep the register files alive until Metal copies them at encode.
        decltype(s.vs_f) vertex_constants;
        FixedUniforms fixed_constants;
        const auto& world = s.transforms[256];
        const auto& view = s.transforms[2];
        const auto& projection = s.transforms[3];
        if (vs) {
            const auto& overrides = vs->shader->program.float_constants;
            if (overrides.empty()) res.vertex_constants[0].bytes = std::as_bytes(std::span(s.vs_f));
            else {
                vertex_constants = s.vs_f;
                for (const auto& [reg, value] : overrides) if (reg < 256) vertex_constants[reg] = value;
                res.vertex_constants[0].bytes = std::as_bytes(std::span(vertex_constants));
            }
            vmisc.i = s.vs_i;
            vmisc.b = s.vs_b;
            for (unsigned k = 0; k < vlink.clip_planes; ++k) vmisc.clip[k] = s.clip_planes[planes[k]];
        } else {
            fixed.lighting = rs[RsLighting] && !fixed.rhw;
            fixed.normalize = rs[RsNormalizeNormals];
            fixed.local_viewer = rs[RsLocalViewer];
            fixed.color_vertex = rs[RsColorVertex];
            fixed.highlights = rs[RsSpecularEnable];
            fixed.points = vlink.points;
            fixed.range_fog = rs[RsRangeFogEnable];
            if (rs[RsVertexBlend] >= 1 && rs[RsVertexBlend] <= 3 && !fixed.rhw) fixed.blend_weights = rs[RsVertexBlend];
            for (unsigned t = 0; t < 8; ++t) {
                fixed.texcoord_index[t] = s.stage[t][TssTexCoordIndex];
                fixed.texture_flags[t] = s.stage[t][TssTextureTransformFlags];
            }
            if (fixed.lighting) {
                fixed.diffuse_source = rs[RsDiffuseMaterialSource];
                fixed.specular_source = rs[RsSpecularMaterialSource];
                fixed.ambient_source = rs[RsAmbientMaterialSource];
                fixed.emissive_source = rs[RsEmissiveMaterialSource];
            }
            if (rs[RsFogEnable] && !rs[RsFogTableMode]) fixed.vertex_fog = rs[RsFogVertexMode];
            fixed.clip_planes = vlink.clip_planes;
            auto& u = fixed_constants;
            u = {};
            if (fixed.blend_weights) {
                u.projection = projection;
                for (unsigned k = 0; k <= fixed.blend_weights; ++k) u.blend_world_view[k] = multiply(s.transforms[256 + k], view);
            } else if (!fixed.rhw) {
                u.world_view = multiply(world, view);
                u.world_view_projection = multiply(u.world_view, projection);
                if (fixed.normal) u.normal = transpose(inverse(u.world_view));
            }
            for (unsigned t = 0; t < 8; ++t) u.texture[t] = s.transforms[16 + t];
            auto color = [](const ColorValue& c) { return std::array<float,4>{c.r, c.g, c.b, c.a}; };
            u.material_diffuse = color(s.material.diffuse);
            u.material_ambient = color(s.material.ambient);
            u.material_specular = color(s.material.specular);
            u.material_emissive = color(s.material.emissive);
            u.ambient = unpack_color(rs[RsAmbient]);
            u.power = {s.material.power, 0, 0, 0};
            unsigned active = 0;
            if (fixed.lighting) {
                for (const auto& [index, slot] : s.lights) {
                    if (!slot.enabled || active >= 8) continue;
                    const auto& l = slot.light;
                    auto& out = u.lights[active];
                    out.diffuse = color(l.diffuse);
                    out.specular = color(l.specular);
                    out.ambient = color(l.ambient);
                    out.position = transform_row({l.position[0], l.position[1], l.position[2], 1}, view);
                    out.direction = transform_row({l.direction[0], l.direction[1], l.direction[2], 0}, view);
                    out.range = {l.range, l.falloff, std::cos(l.theta / 2), std::cos(l.phi / 2)};
                    out.attenuation = {l.attenuation0, l.attenuation1, l.attenuation2, 0};
                    fixed.lights[active++] = std::uint8_t(l.type);
                }
            }
            res.vertex_constants[0].bytes = std::as_bytes(std::span(&u, 1));
            if (rs[RsFogEnable] && rs[RsFogTableMode] && !fixed.rhw && projection[11] != 0) vmisc.fog[3] = 1;
            // Fixed-function clip planes are in world space; move them to clip space.
            if (vlink.clip_planes) {
                const auto inv = inverse(multiply(view, projection));
                for (unsigned k = 0; k < vlink.clip_planes; ++k) {
                    const auto& p = s.clip_planes[planes[k]];
                    for (int i = 0; i < 4; ++i)
                        vmisc.clip[k][i] = inv[i * 4] * p[0] + inv[i * 4 + 1] * p[1] + inv[i * 4 + 2] * p[2] + inv[i * 4 + 3] * p[3];
                }
            }
        }

        // Pixel stage.
        PixelLink plink;
        plink.alpha_func = rs[RsAlphaTestEnable] ? rs[RsAlphaFunc] : 8;
        plink.fog_enabled = rs[RsFogEnable];
        if (rs[RsFogEnable]) plink.fog = rs[RsFogTableMode] ? rs[RsFogTableMode] + 1 : 1;
        if (vs && vs->shader->program.major >= 3 && !rs[RsFogTableMode]) plink.fog = 1;
        plink.flat = rs[RsShadeMode] == 1;
        unsigned targets = 1;
        for (unsigned i = 1; i < 4; ++i) if (d.targets[i]) targets = i + 1;
        plink.targets = targets;
        std::array<Object*,16> textures{};
        for (unsigned i = 0; i < textures.size(); ++i) if (s.textures[i]) {
            textures[i] = &get(s.textures[i]);
            plink.textures[i] = std::uint8_t(texture_type(*textures[i]));
        }
        plink.point_sprite = vlink.points && rs[RsPointSpriteEnable];
        for (unsigned t = 0; t < 8; ++t) plink.projected[t] = s.stage[t][TssTextureTransformFlags] & 256;
        PixelMisc pmisc{};
        pmisc.tfactor = unpack_color(rs[RsTextureFactor]);
        pmisc.fog_color = unpack_color(rs[RsFogColor]);
        pmisc.fog = {as_float(rs[RsFogStart]), as_float(rs[RsFogEnd]), as_float(rs[RsFogDensity]), float(rs[RsAlphaRef] & 0xff)};
        for (unsigned t = 0; t < 8; ++t) {
            pmisc.stage[t] = unpack_color(s.stage[t][TssConstant]);
            pmisc.bump[t] = {as_float(s.stage[t][TssBumpEnvMat00]), as_float(s.stage[t][TssBumpEnvMat01]),
                             as_float(s.stage[t][TssBumpEnvMat10]), as_float(s.stage[t][TssBumpEnvMat11])};
            pmisc.luminance[t] = {as_float(s.stage[t][TssBumpEnvLScale]), as_float(s.stage[t][TssBumpEnvLOffset]), 0, 0};
        }
        FixedPixel fp{};
        std::array<std::array<float,4>,256> pixel_constants;
        std::array<std::uint8_t,16> sampled{};
        if (ps) {
            const auto end = std::copy(s.ps_f.begin(), s.ps_f.end(), pixel_constants.begin());
            std::fill(end, pixel_constants.end(), std::array<float,4>{});
            for (const auto& [reg, value] : ps->shader->program.float_constants) if (reg < 256) pixel_constants[reg] = value;
            res.pixel_constants[0].bytes = std::as_bytes(std::span(pixel_constants));
            pmisc.i = s.ps_i;
            pmisc.b = s.ps_b;
            const auto& program = ps->shader->program;
            for (unsigned i = 0; i < 16; ++i) {
                if (program.major >= 2)
                    sampled[i] = program.samplers[i] == 2 && plink.textures[i] == ShadowMap ? ShadowMap : program.samplers[i];
                else if (i < 8) sampled[i] = plink.textures[i] ? plink.textures[i] : 0;
            }
            if (program.major < 2) {
                // ps_1_x samples every stage its texture instructions name.
                for (unsigned i = 0; i < 8; ++i) if (!sampled[i]) sampled[i] = 2;
            }
        } else {
            for (unsigned t = 0; t < 8; ++t) {
                auto& st = fp.stages[t];
                const auto& ss = s.stage[t];
                st.color_op = std::uint8_t(ss[TssColorOp]);
                st.color_args[0] = std::uint8_t(ss[TssColorArg0]);
                st.color_args[1] = std::uint8_t(ss[TssColorArg1]);
                st.color_args[2] = std::uint8_t(ss[TssColorArg2]);
                st.alpha_op = std::uint8_t(ss[TssAlphaOp]);
                st.alpha_args[0] = std::uint8_t(ss[TssAlphaArg0]);
                st.alpha_args[1] = std::uint8_t(ss[TssAlphaArg1]);
                st.alpha_args[2] = std::uint8_t(ss[TssAlphaArg2]);
                st.result = std::uint8_t(ss[TssResultArg]);
                st.texture = plink.textures[t];
                st.projected = plink.projected[t];
                if (st.color_op <= 1) break;
                sampled[t] = st.texture;
            }
            fp.specular = rs[RsSpecularEnable];
        }

        // Textures and samplers.
        for (unsigned i = 0; i < 16; ++i) {
            if (!sampled[i]) continue;
            metal::Image image;
            Object* t = textures[i];
            if (t) t->fresh = false;
            if (t && t->image && plink.textures[i] == sampled[i]) image = texture_view(*t, s.sampler[i][SampSrgbTexture]);
            else image = null_texture(sampled[i]);
            auto sampler = sampler_for(s.sampler[i], sampled[i] == ShadowMap);
            if (i < 8) { res.pixel.textures[i] = image; res.pixel.samplers[i] = sampler; }
            else { res.high_textures[i - 8] = image; res.high_samplers[i - 8] = sampler; }
        }
        if (vs) {
            for (unsigned i = 0; i < 4; ++i) {
                const auto type = vs->shader->program.samplers[i];
                if (!type) continue;
                Object* t = s.textures[17 + i] ? &get(s.textures[17 + i]) : nullptr;
                res.vertex.textures[i] = t && t->image && texture_type(*t) == type ? texture_view(*t, false) : null_texture(type);
                res.vertex.samplers[i] = sampler_for(s.sampler[17 + i]);
            }
        }

        // Output merger.
        const bool srgb = rs[RsSrgbWriteEnable];
        for (unsigned i = 0; i < 4; ++i) if (d.targets[i]) res.colors[i] = surface_image(get(d.targets[i]), srgb);
        Object* depth = d.depth ? &get(d.depth) : nullptr;
        if (depth) res.depth = surface_image(*depth);
        res.depth_test = depth && rs[RsZEnable];
        res.comparison = comparison(rs[RsZFunc]);
        res.depth_write = rs[RsZWriteEnable];
        if (depth && (format_info(depth->format)->flags & StencilFormat) && rs[RsStencilEnable]) {
            auto& st = res.stencil;
            st.enabled = true;
            st.front = {comparison(rs[RsStencilFunc]), stencil_op(rs[RsStencilFail]), stencil_op(rs[RsStencilZFail]),
                        stencil_op(rs[RsStencilPass])};
            st.back = rs[RsTwoSidedStencilMode]
                ? metal::StencilFace{comparison(rs[RsCcwStencilFunc]), stencil_op(rs[RsCcwStencilFail]),
                                     stencil_op(rs[RsCcwStencilZFail]), stencil_op(rs[RsCcwStencilPass])}
                : st.front;
            st.read_mask = std::uint8_t(rs[RsStencilMask]);
            st.write_mask = std::uint8_t(rs[RsStencilWriteMask]);
            st.reference = std::uint8_t(rs[RsStencilRef]);
        }
        metal::Blend blend;
        blend.enabled = rs[RsAlphaBlendEnable];
        Dword source = rs[RsSrcBlend], target = rs[RsDestBlend];
        if (source == 12) { source = 5; target = 6; }
        else if (source == 13) { source = 6; target = 5; }
        // A target without alpha reads as opaque.
        const auto opaque = [&](Dword factor) {
            if (format_info(rt.format)->swizzle[3] == 3) return factor;
            return factor == 7 ? 2u : factor == 8 ? 1u : factor;
        };
        source = opaque(source);
        target = opaque(target);
        blend.source = blend_factor(source);
        blend.destination = blend_factor(target);
        blend.color_op = blend_operation(rs[RsBlendOp]);
        if (rs[RsSeparateAlphaBlendEnable]) {
            Dword sa = rs[RsSrcBlendAlpha], da = rs[RsDestBlendAlpha];
            if (sa == 12) { sa = 5; da = 6; }
            else if (sa == 13) { sa = 6; da = 5; }
            blend.source_alpha = blend_factor(opaque(sa));
            blend.destination_alpha = blend_factor(opaque(da));
            blend.alpha_op = blend_operation(rs[RsBlendOpAlpha]);
        } else {
            blend.source_alpha = blend.source;
            blend.destination_alpha = blend.destination;
            blend.alpha_op = blend.color_op;
        }
        const Dword masks[4] = {rs[RsColorWriteEnable], rs[RsColorWriteEnable1], rs[RsColorWriteEnable2], rs[RsColorWriteEnable3]};
        for (unsigned i = 0; i < 4; ++i) {
            res.blends[i] = blend;
            res.blends[i].write_mask = masks[i] & 15;
        }
        const auto factor = unpack_color(rs[RsBlendFactor]);
        res.blend_color = {factor[0], factor[1], factor[2], factor[3]};
        auto& raster = res.raster;
        raster.cull = rs[RsCullMode] == 1 ? metal::Cull::None : rs[RsCullMode] == 2 ? metal::Cull::Front : metal::Cull::Back;
        raster.counter_clockwise = false;
        // Without a depth test, screen-space vertices are never clipped by depth.
        raster.depth_clip = !(fixed.rhw && !res.depth_test);
        raster.wireframe = rs[RsFillMode] == 2;
        raster.depth_bias = as_float(rs[RsDepthBias]) * 16777215.f;
        raster.slope_bias = as_float(rs[RsSlopeScaleDepthBias]);
        if (rs[RsScissorTestEnable]) {
            const auto& r = s.scissor;
            const auto x = std::clamp<std::int32_t>(r.left, 0, std::int32_t(rt.width));
            const auto y = std::clamp<std::int32_t>(r.top, 0, std::int32_t(rt.height));
            raster.scissor = true;
            raster.x = Dword(x);
            raster.y = Dword(y);
            raster.width = Dword(std::clamp<std::int32_t>(r.right, x, std::int32_t(rt.width)) - x);
            raster.height = Dword(std::clamp<std::int32_t>(r.bottom, y, std::int32_t(rt.height)) - y);
        }
        // An empty or reversed depth range still separates depths a little.
        const metal::Viewport viewport{float(vp.x), float(vp.y), float(vp.width), float(vp.height), vp.min_z,
                                       vp.max_z > vp.min_z ? vp.max_z : vp.min_z + 0.001f};

        res.vertex_constants[1].bytes = std::as_bytes(std::span(&vmisc, 1));
        res.pixel_constants[1].bytes = std::as_bytes(std::span(&pmisc, 1));

        const auto vertex_shader = vs
            ? vs->shader->vertices.get(vlink, nullptr, [&] {
                return compile(vertex_msl(vs->shader->program, vlink, &vs->shader->extras), metal::Stage::Vertex);
            })
            : fixed_vertices.get(vlink, fixed, [&] {
                return compile(fixed_vertex_msl(fixed, vlink), metal::Stage::Vertex);
            });
        if (vs) plink.extras = vs->shader->extras;
        const auto pixel_shader = ps
            ? ps->shader->pixels.get(plink, nullptr, [&] {
                return compile(pixel_msl(ps->shader->program, plink), metal::Stage::Fragment);
            })
            : fixed_pixels.get(plink, fp, [&] {
                return compile(fixed_pixel_msl(fp, plink), metal::Stage::Fragment);
            });
        std::uint64_t passed = 0;
        const bool counting = !d.active_queries.empty();
        const auto first = use_indices ? 0u : first_vertex;
        queue().draw(res.colors[0], vertex_shader, pixel_shader, attributes.first(attribute_count), viewport, first, draw_count, res,
                     counting ? &passed : nullptr);
        for (auto q : d.active_queries) if (auto* o = find(q)) o->query_result += passed;
        (void)device;
    }

    // ---- Small interfaces ----------------------------------------------

    Va declaration_method(Name op, Object& o, Args& c) {
        if (op == "GetDevice") return resource_method(op, o, c);
        if (op == "GetDeclaration") {
            const auto out = c.arg(1), count = c.arg(2);
            if (!count) return invalid_call;
            const Dword n = Dword(o.elements.size()) + 1;
            if (out) {
                if (!o.elements.empty()) memory.write(out, o.elements.data(), o.elements.size() * sizeof(Element));
                memory.write(out + o.elements.size() * sizeof(Element), Element{0xff, 0, 17, 0, 0, 0});
            }
            memory.write(count, n);
            return ok;
        }
        return invalid_call;
    }

    Va shader_method(Name op, Object& o, Args& c) {
        if (op == "GetDevice") return resource_method(op, o, c);
        if (op == "GetFunction") {
            const auto out = c.arg(1), size = c.arg(2);
            if (!size) return invalid_call;
            const auto& tokens = o.shader->program.tokens;
            const Dword bytes = Dword(tokens.size() * 4);
            if (!out) { memory.write(size, bytes); return ok; }
            if (memory.read<Dword>(size) < bytes) return invalid_call;
            memory.write(out, tokens.data(), bytes);
            memory.write(size, bytes);
            return ok;
        }
        return invalid_call;
    }

    Va block_method(Name op, Object& o, Args& c) {
        if (op == "GetDevice") return resource_method(op, o, c);
        auto& d = *get(o.device).data;
        if (d.recording) return invalid_call;
        if (op == "Capture") { capture_block(d, *o.block); return ok; }
        if (op == "Apply") { apply_block(o.device, d, *o.block); return ok; }
        return invalid_call;
    }

    static bool resource_name(Name op) {
        return std::find(std::begin(resource_methods), std::end(resource_methods), op) != std::end(resource_methods);
    }

    Va method(Name op, Args& c) {
        const auto self = c.arg(0);
        auto* found = find(self);
        if (!found) {
            trace("call " + std::string(op) + " on unknown object " + std::to_string(self));
            return invalid_call;
        }
        auto& o = *found;
        if (trace_enabled())
            std::fprintf(stderr, "d3d9: %s kind %u %llx %llx %llx %llx %llx %llx\n", std::string(op).c_str(),
                         unsigned(o.kind), (unsigned long long)c.arg(1), (unsigned long long)c.arg(2),
                         (unsigned long long)c.arg(3), (unsigned long long)c.arg(4), (unsigned long long)c.arg(5),
                         (unsigned long long)c.arg(6));
        if (op == "QueryInterface") return query_interface(self, c.arg(1), c.arg(2));
        if (op == "AddRef") return add_ref(self);
        if (op == "Release") {
            const auto left = release(self);
            if (trace_enabled()) std::fprintf(stderr, "d3d9: %llx -> %u\n", (unsigned long long)self, unsigned(left));
            return left;
        }
        switch (o.kind) {
        case Direct3D: return direct3d_method(op, self, o, c);
        case Device: return device_method(op, self, o, c);
        case SwapChain: return chain_method(op, self, o, c);
        case Surface: return resource_name(op) ? resource_method(op, o, c) : surface_method(op, self, o, c);
        case Texture: case CubeTexture: case VolumeTexture:
            return resource_name(op) ? resource_method(op, o, c) : texture_method(op, self, o, c);
        case Volume: return resource_name(op) ? resource_method(op, o, c) : volume_method(op, o, c);
        case VertexBuffer: case IndexBuffer:
            return resource_name(op) ? resource_method(op, o, c) : buffer_method(op, o, c);
        case DeclarationObject: return declaration_method(op, o, c);
        case VertexShader: case PixelShader: return shader_method(op, o, c);
        case StateBlock: return block_method(op, o, c);
        case Query: return query_method(op, self, o, c);
        case Validator: return ok; // accepts every program
        default: return invalid_call;
        }
    }

    Va export_call(Name name, Args& c) {
        if (trace_enabled()) std::fprintf(stderr, "d3d9: export %s\n", std::string(name).c_str());
        if (name == "Direct3DCreate9") {
            const auto version = Dword(c.arg(0)) & 0x7fffffff;
            if (version != 31 && version != 32) trace("Direct3DCreate9 version " + std::to_string(version));
            return create_direct3d(false);
        }
        if (name == "Direct3DCreate9Ex") {
            const auto out = c.arg(1);
            if (!out) return invalid_call;
            memory.write(out, create_direct3d(true));
            return ok;
        }
        if (name == "Direct3DShaderValidatorCreate9") return create(Validator);
        if (name == "D3DPERF_BeginEvent") return Dword(-1);
        if (name == "D3DPERF_EndEvent") return Dword(-1);
        if (name == "D3DPERF_GetStatus" || name == "D3DPERF_QueryRepeatFrame") return 0;
        return 0; // SetMarker, SetRegion, SetOptions
    }

    std::size_t live() const { return objects.size(); }
};

namespace {
constexpr std::string_view export_names[] = {
    "Direct3DCreate9", "Direct3DCreate9Ex", "Direct3DShaderValidatorCreate9", "D3DPERF_BeginEvent", "D3DPERF_EndEvent", "D3DPERF_GetStatus",
    "D3DPERF_QueryRepeatFrame", "D3DPERF_SetMarker", "D3DPERF_SetOptions", "D3DPERF_SetRegion"
};

} // namespace

Runtime::Runtime(Host host) : impl_(std::make_unique<Impl>(std::move(host))) {}
Runtime::~Runtime() = default;

bool Runtime::exports(std::string_view name) {
    return std::find(std::begin(export_names), std::end(export_names), name) != std::end(export_names);
}

Va Runtime::dispatch(std::string_view name, Call& call) {
    Args args(call);
    return name.starts_with("D3D9.") ? invoke(name.substr(5), args) : invoke(name, args);
}

Va Runtime::invoke(std::string_view method, Args args) {
    try {
        return exports(method) ? impl_->export_call(method, args) : impl_->method(method, args);
    } catch (const Error& e) {
        return e.code;
    } catch (const MemoryFault&) {
        return invalid_call;
    } catch (const std::bad_alloc&) {
        return out_of_memory;
    }
}

std::size_t Runtime::live() const { return impl_->live(); }

void Runtime::front(Api api, Front front) { impl_->fronts[std::size_t(api)] = std::move(front); }

Va Runtime::create_direct3d(Api api) { return impl_->create_direct3d(false, api); }

std::optional<ObjectInfo> Runtime::describe(Va object) const {
    const auto* o = impl_->find(object);
    if (!o) return std::nullopt;
    return ObjectInfo{o->kind, o->device, o->container, o->format, o->usage, o->pool, o->width, o->height,
                      o->depth, o->levels, o->size, o->fvf, o->multisample};
}

std::vector<float> Runtime::read_depth(Va surface) {
    auto* s = impl_->find(surface, Surface);
    return s && is_depth(s->format) ? impl_->read_depth(*s) : std::vector<float>{};
}

void Runtime::write_depth(Va surface, std::span<const float> values) {
    auto* s = impl_->find(surface, Surface);
    if (s && is_depth(s->format) && values.size() == std::size_t(s->width) * s->height) impl_->write_depth(*s, values);
}

Va Runtime::scratch() {
    if (!impl_->scratch) impl_->scratch = impl_->allocate(scratch_size);
    return impl_->scratch;
}

} // namespace transmute::win64::d3d9
