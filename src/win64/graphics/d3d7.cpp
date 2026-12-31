#include "win64/graphics/ddraw_impl.hpp"
#include "win64/graphics/vertex_processing.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

// Direct3D 7 immediate mode. The devices keep their state here and send it
// to one Direct3D 9 core device, together with copies of the surfaces they
// draw to and from. Surfaces stay in guest memory, where DirectDraw blits
// them, and are copied back when somebody looks at them after a draw.
namespace transmute::win64::ddraw {
namespace {

constexpr Guid unknown_id{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid device7_id{0xf5049e79, 0x4861, 0x11d2, {0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8}};
constexpr Guid buffer7_id{0xf5049e7d, 0x4861, 0x11d2, {0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8}};
constexpr Guid rgb_device{0xa4665c60, 0x2673, 0x11cf, {0xa3, 0x1a, 0x00, 0xaa, 0x00, 0xb9, 0x33, 0x56}};
constexpr Guid hal_device{0x84e63de0, 0x46aa, 0x11cf, {0x81, 0x6f, 0x00, 0x00, 0xc0, 0x20, 0x15, 0x6e}};
constexpr Guid tnl_device{0xf5049e78, 0x4861, 0x11d2, {0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8}};

constexpr Dword invalid_device = error(705), not_in_video_memory = error(747), in_scene = error(760),
                not_in_scene = error(761), buffer_optimized = error(2060), no_depth_buffer = error(2070),
                no_stencil_buffer = error(2071), invalid_block = error(2100), in_block = error(2101),
                not_in_block = error(2102);

constexpr Name direct3d_names[] = {
    "QueryInterface", "AddRef", "Release", "EnumDevices", "CreateDevice", "CreateVertexBuffer", "EnumZBufferFormats",
    "EvictManagedTextures"
};
constexpr Name device_names[] = {
    "QueryInterface", "AddRef", "Release", "GetCaps", "EnumTextureFormats", "BeginScene", "EndScene", "GetDirect3D",
    "SetRenderTarget", "GetRenderTarget", "Clear", "SetTransform", "GetTransform", "SetViewport", "MultiplyTransform",
    "GetViewport", "SetMaterial", "GetMaterial", "SetLight", "GetLight", "SetRenderState", "GetRenderState",
    "BeginStateBlock", "EndStateBlock", "PreLoad", "DrawPrimitive", "DrawIndexedPrimitive", "SetClipStatus",
    "GetClipStatus", "DrawPrimitiveStrided", "DrawIndexedPrimitiveStrided", "DrawPrimitiveVB", "DrawIndexedPrimitiveVB",
    "ComputeSphereVisibility", "GetTexture", "SetTexture", "GetTextureStageState", "SetTextureStageState",
    "ValidateDevice", "ApplyStateBlock", "CaptureStateBlock", "DeleteStateBlock", "CreateStateBlock", "Load",
    "LightEnable", "GetLightEnable", "SetClipPlane", "GetClipPlane", "GetInfo"
};
constexpr Name buffer_names[] = {
    "QueryInterface", "AddRef", "Release", "Lock", "Unlock", "ProcessVertices", "GetVertexBufferDesc", "Optimize",
    "ProcessVerticesStrided"
};

enum RenderState : Dword {
    ZEnable = 7, AlphaTestEnable = 15, AlphaRef = 24, AlphaFunc = 25, AlphaBlendEnable = 27, FogEnable = 28, SpecularEnable = 29, FogTableMode = 35,
    FogStart = 36, FogEnd = 37, FogDensity = 38, ColorKeyEnable = 41, ZBias = 47, RangeFogEnable = 48, Lighting = 137,
    Ambient = 139, FogVertexMode = 140, ColorVertex = 141, LocalViewer = 142, NormalizeNormals = 143,
    DiffuseSource = 145, SpecularSource = 146, AmbientSource = 147, EmissiveSource = 148, ClipPlaneEnable = 152
};

constexpr Dword one = std::bit_cast<Dword>(1.0f);

// What the states start as. The rest of the known ones start at zero.
struct Default { Dword state, value; };
constexpr Default render_defaults[] = {
    {2, 0}, {4, 1}, {7, 0}, {8, 3}, {9, 2}, {10, 0}, {14, 1}, {15, 0}, {16, 1}, {19, 2}, {20, 1}, {22, 3}, {23, 4}, {24, 0},
    {25, 8}, {26, 0}, {27, 0}, {28, 0}, {29, 0}, {30, 0}, {33, 0}, {34, 0}, {35, 0}, {36, 0}, {37, one}, {38, one}, {40, 0},
    {41, 0}, {47, 0}, {48, 0}, {52, 0}, {53, 1}, {54, 1}, {55, 1}, {56, 8}, {57, 0}, {58, ~0u}, {59, ~0u}, {60, ~0u},
    {128, 0}, {129, 0}, {130, 0}, {131, 0}, {132, 0}, {133, 0}, {134, 0}, {135, 0}, {136, 1}, {137, 1}, {138, 0}, {139, 0},
    {140, 0}, {141, 1}, {142, 1}, {143, 0}, {144, 0}, {145, 1}, {146, 2}, {147, 0}, {148, 0}, {151, 0}, {152, 0}
};
constexpr Default stage_defaults[] = {
    {1, 1}, {2, 2}, {3, 1}, {4, 1}, {5, 2}, {6, 1}, {7, 0}, {8, 0}, {9, 0}, {10, 0}, {11, 0}, {12, 1}, {13, 1}, {14, 1},
    {15, 0}, {16, 1}, {17, 1}, {18, 1}, {19, 0}, {20, 0}, {21, 1}, {22, 0}, {23, 0}, {24, 0}
};
// D3DTRANSFORMSTATE_*: world, view, projection, the blended worlds and the
// texture coordinate transforms.
constexpr Dword transforms[] = {1, 2, 3, 4, 5, 6, 16, 17, 18, 19, 20, 21, 22, 23};

// States of version 3 and earlier that version 7 rejects.
bool obsolete(Dword state) {
    constexpr Dword gone[] = {1, 3, 5, 6, 12, 13, 17, 18, 21, 43, 44, 45, 46, 49, 50};
    return !state || std::find(std::begin(gone), std::end(gone), state) != std::end(gone);
}
// States with the same number and meaning in Direct3D 9.
bool shared(Dword state) {
    return (state >= 7 && state <= 29 && state != 10) || (state >= 34 && state <= 38) || state == 48 ||
           (state >= 52 && state <= 60) || (state >= 128 && state <= 143 && state != 138) || (state >= 145 && state <= 148) ||
           state == 151 || state == 152;
}

// The published D3DSBT_PIXELSTATE and D3DSBT_VERTEXSTATE groups.
bool in_group(const StateKey& key, Dword type) {
    if (type == 1) return true;                    // D3DSBT_ALL
    constexpr Dword both[] = {9, 28, 34, 35, 36, 37, 38};
    constexpr Dword vertex[] = {22, 29, 48, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 151, 152};
    auto has = [&](auto& list) { return std::find(std::begin(list), std::end(list), key.a) != std::end(list); };
    switch (key.kind) {
    case StateKind::Render: return has(both) || has(vertex) == (type == 3);
    case StateKind::Stage: return key.b == 11 || key.b == 24 || type == 2;
    case StateKind::Texture: return false;
    case StateKind::Light: case StateKind::LightOn: return type == 3;
    default: return false;
    }
}

StateValue word(Dword value) { return {value}; }

struct VertexLayout {
    Dword stride{};
    // Byte offsets, or -1.
    int normal{-1}, diffuse{-1}, specular{-1};
    std::array<int,8> coordinates;
    std::array<Dword,8> coordinate_bytes{};
    Dword sets{};
    bool transformed{};
    explicit VertexLayout(Dword fvf) {
        constexpr Dword positions[] = {0, 12, 16, 16, 20, 24, 28, 32}, sizes[] = {8, 12, 16, 4};
        coordinates.fill(-1);
        transformed = (fvf & 0xe) == 4;
        stride = positions[(fvf & 0xe) >> 1];
        auto field = [&](Dword flag, Dword bytes) {
            if (!(fvf & flag)) return -1;
            stride += bytes;
            return int(stride - bytes);
        };
        normal = field(0x10, 12);
        field(0x20, 4);                            // D3DFVF_RESERVED1
        diffuse = field(0x40, 4);
        specular = field(0x80, 4);
        sets = std::min<Dword>(fvf >> 8 & 15, 8);
        for (Dword i = 0; i < sets; ++i) {
            coordinates[i] = int(stride);
            coordinate_bytes[i] = sizes[fvf >> (16 + i * 2) & 3];
            stride += coordinate_bytes[i];
        }
    }
};

struct PrimitiveCaps {                             // D3DPRIMCAPS
    Dword size{56}, misc{0x72}, raster{0x3361b1}, z_compare{0xff}, source_blend{0x1fff}, target_blend{0x1fff},
          alpha_compare{0xff}, shade{0xc528a}, texture{0xc9d}, filter{0x703073f}, blend{0xcf}, address{0x1f},
          stipple_width{}, stipple_height{};
};
struct DeviceDesc {                                // D3DDEVICEDESC7
    Dword caps{0x1bff1};
    PrimitiveCaps lines, triangles;
    Dword render_depths{0x500}, depth_depths{0x700}, min_width{1}, min_height{1}, max_width{8192}, max_height{8192},
          max_repeat{8192}, max_aspect{8192}, max_anisotropy{16};
    std::array<float,4> guard_band{-32768, -32768, 32768, 32768};
    float extents_adjust{};
    Dword stencil{0xff}, fvf{8}, texture_operations{0xffffff};
    std::uint16_t blend_stages{8}, textures{8};
    Dword lights{8};
    float max_w{1e10f};
    Guid id{};
    std::uint16_t clip_planes{6}, blend_matrices{4};
    Dword vertex_processing{0x3f};
    std::array<Dword,4> reserved{};
};
static_assert(sizeof(DeviceDesc) == 236);

DeviceDesc describe(const Guid& id) {
    constexpr Dword draw_primitives2_ex = 0x8000, hardware_transform = 0x10000, hardware_raster = 0x80000;
    DeviceDesc d;
    d.id = id;
    d.caps |= hardware_raster;
    if (id != tnl_device) d.caps &= ~hardware_transform;
    if (id == rgb_device) d.caps &= ~(hardware_raster | draw_primitives2_ex);
    return d;
}

constexpr Dword depth_mask24 = 0xffffff;
constexpr PixelFormat depth_formats[] = {
    {32, ZBuffer, 0, 16, 0, 0xffff, 0, 0},
    {32, ZBuffer, 0, 32, 0, depth_mask24, 0, 0},
    {32, ZBuffer | StencilBuffer, 0, 32, 8, depth_mask24, 0xff000000, 0},
};
constexpr PixelFormat texture_formats[] = {
    {32, Rgb, 0, 32, 0xff0000, 0xff00, 0xff, 0},
    {32, Rgb | AlphaPixels, 0, 32, 0xff0000, 0xff00, 0xff, 0xff000000},
    {32, Rgb, 0, 16, 0xf800, 0x7e0, 0x1f, 0},
    {32, Rgb, 0, 16, 0x7c00, 0x3e0, 0x1f, 0},
    {32, Rgb | AlphaPixels, 0, 16, 0x7c00, 0x3e0, 0x1f, 0x8000},
    {32, Rgb | AlphaPixels, 0, 16, 0xf00, 0xf0, 0xf, 0xf000},
    {32, Rgb | Indexed8, 0, 8, 0, 0, 0, 0},
    {32, Luminance, 0, 8, 0xff, 0, 0, 0},
    {32, Luminance | AlphaPixels, 0, 16, 0xff, 0, 0, 0xff00},
    {32, AlphaOnly, 0, 8, 0, 0, 0, 0},
    {32, BumpDuDv, 0, 16, 0xff, 0xff00, 0, 0},
    {32, BumpDuDv | BumpLuminance, 0, 16, 0x1f, 0x3e0, 0xfc00, 0},
    {32, BumpDuDv | BumpLuminance, 0, 32, 0xff, 0xff00, 0xff0000, 0},
    {32, FourCC, fourcc("DXT1"), 0, 0, 0, 0, 0},
    {32, FourCC, fourcc("DXT2"), 0, 0, 0, 0, 0},
    {32, FourCC, fourcc("DXT3"), 0, 0, 0, 0, 0},
    {32, FourCC, fourcc("DXT4"), 0, 0, 0, 0, 0},
    {32, FourCC, fourcc("DXT5"), 0, 0, 0, 0, 0},
};

constexpr Dword argb8 = 21;

// The core format a surface is drawn to in, or 0.
Dword target_format(const PixelFormat& f) {
    if (f.flags & ZBuffer) return f.flags & StencilBuffer ? 75 : f.bits == 16 ? 80 : f.green == ~0u ? 71 : 77;
    if (!(f.flags & Rgb) || (f.flags & indexed)) return 0;
    if (f.bits == 32 && f.red == 0xff0000 && f.green == 0xff00) return f.alpha ? argb8 : 22;
    if (f.bits != 16) return 0;
    if (f.red == 0xf800) return 23;
    if (f.red == 0x7c00) return f.alpha ? 25 : 24;
    return f.red == 0xf00 ? 26 : 0;
}

// The largest depth value of a format, whose other bits are stencil.
Dword depth_mask(const PixelFormat& f) { return f.green ? f.green : f.bits == 16 ? 0xffff : f.bits == 32 ? ~0u : depth_mask24; }

// The core format of a texture that needs no conversion, or 0.
Dword native_format(const PixelFormat& f) {
    if (block_format(f)) return f.fourcc;
    if (f.flags & BumpDuDv) return !(f.flags & BumpLuminance) ? f.bits == 16 ? 60 : 0 : f.bits == 32 ? 62 : 61;
    if (f.flags & AlphaOnly) return f.bits == 8 ? 28 : 0;
    return 0;
}

constexpr Dword discard = 0x2000, read_only = 0x10;

Dword primitive_count(Dword type, Dword vertices) {
    switch (type) {
    case 1: return vertices;
    case 2: return vertices / 2;
    case 3: return vertices > 1 ? vertices - 1 : 0;
    case 4: return vertices / 3;
    case 5: case 6: return vertices > 2 ? vertices - 2 : 0;
    default: return 0;
    }
}

template<class T> T as(const StateValue& value) {
    static_assert(sizeof(T) <= sizeof(StateValue));
    T out;
    std::memcpy(&out, value.data(), sizeof out);
    return out;
}

template<class T> StateValue state(const T& value) {
    static_assert(sizeof(T) <= sizeof(StateValue));
    StateValue out{};
    std::memcpy(out.data(), &value, sizeof value);
    return out;
}

using d3d9::Matrix;

} // namespace

// ---- Copies of surfaces in the core --------------------------------------

void Runtime::Impl::release_mirrors(Storage& s) {
    if (const auto p = std::exchange(s.target, 0)) core("Release", p);
    if (const auto p = std::exchange(s.texture, 0)) core("Release", p);
    s.target_newer = false;
}

void Runtime::Impl::sync_cpu(Surface& s) {
    auto& m = s.storage;
    if (!m.target_newer) return;
    m.target_newer = false;
    if (s.caps[0] & DepthBuffer) {
        const auto values = host.core().read_depth(m.target);
        const auto mask = depth_mask(s.format);
        std::vector<std::byte> bytes(surface_bytes(s));
        memory.read(m.memory, bytes.data(), bytes.size());
        const auto size = s.format.bits / 8;
        for (std::size_t i = 0; i < values.size(); ++i) {
            auto* at = bytes.data() + i / s.width * s.pitch + i % s.width * size;
            Dword v{};
            std::memcpy(&v, at, size);
            v = (v & ~mask) | Dword(std::llround(double(values[i]) * mask));
            std::memcpy(at, &v, size);
        }
        memory.write(m.memory, bytes.data(), bytes.size());
        return;
    }
    const auto out = host.core().scratch();
    if (core("LockRect", m.target, out, 0, read_only) != ok) return;
    const auto pitch = memory.read<Dword>(out);
    const auto bits = memory.read<Va>(out + 8);
    std::vector<std::byte> row(row_bytes(s.format, s.width));
    for (Dword y = 0; y < s.height; ++y) {
        memory.read(bits + std::size_t(y) * pitch, row.data(), row.size());
        memory.write(m.memory + std::size_t(y) * s.pitch, row.data(), row.size());
    }
    core("UnlockRect", m.target);
}

// The render target or depth buffer that stands for a surface.
Va Runtime::Impl::target_mirror(Surface& s) {
    auto& m = s.storage;
    const auto out = host.core().scratch();
    const bool depth = s.caps[0] & DepthBuffer;
    if (!m.target) {
        const auto format = target_format(s.format);
        if (!format) return 0;
        memory.write(out, Va{});
        core(depth ? "CreateDepthStencilSurface" : "CreateRenderTarget", pipeline.device, s.width, s.height, format, 0, 0, !depth, out, 0);
        m.target = memory.read<Va>(out);
        if (!m.target) return 0;
        const Rect whole{0, 0, int(s.width), int(s.height)};
        m.target_old = !depth || m.depth_fills.empty() || m.depth_fills[0].first != whole;
    }
    if (depth && m.target_old) {
        const auto mask = depth_mask(s.format);
        std::vector<std::byte> bytes(surface_bytes(s));
        memory.read(m.memory, bytes.data(), bytes.size());
        std::vector<float> values(std::size_t(s.width) * s.height);
        for (std::size_t i = 0; i < values.size(); ++i) {
            Dword v{};
            std::memcpy(&v, bytes.data() + i / s.width * s.pitch + i % s.width * (s.format.bits / 8), s.format.bits / 8);
            values[i] = float(double(v & mask) / mask);
        }
        host.core().write_depth(m.target, values);
    }
    if (!depth && m.target_old && core("LockRect", m.target, out, 0, discard) == ok) {
        const auto pitch = memory.read<Dword>(out);
        const auto bits = memory.read<Va>(out + 8);
        std::vector<std::byte> row(row_bytes(s.format, s.width));
        for (Dword y = 0; y < s.height; ++y) {
            memory.read(m.memory + std::size_t(y) * s.pitch, row.data(), row.size());
            memory.write(bits + std::size_t(y) * pitch, row.data(), row.size());
        }
        core("UnlockRect", m.target);
    }
    m.target_old = false;
    return m.target;
}

// The core texture with all levels and faces of a surface. Formats other
// than the native ones become ARGB, with color keyed texels transparent and,
// for `solid`, all others opaque.
Va Runtime::Impl::texture_mirror(Surface& s, const std::optional<KeyRange>& key, bool solid) {
    auto& m = s.storage;
    const auto same = [](const auto& a, const auto& b) {
        return a.has_value() == b.has_value() && (!a || (a->low == b->low && a->high == b->high));
    };
    const auto native = native_format(s.format);
    solid = solid && (s.format.flags & AlphaPixels);
    if (!native && m.texture && (!same(m.texture_key, key) || m.texture_solid != solid)) recolored(s);
    const bool cube = s.caps[1] & CubeMap;
    const auto out = host.core().scratch();
    const bool fresh = !m.texture;
    if (fresh) {
        Dword levels = 1;
        for (auto at = s.next_level; at; at = surface(at).next_level) ++levels;
        const auto format = native ? native : argb8;
        memory.write(out, Va{});
        if (cube) core("CreateCubeTexture", pipeline.device, s.width, levels, 0, format, 1, out, 0);
        else core("CreateTexture", pipeline.device, s.width, s.height, levels, 0, format, 1, out, 0);
        m.texture = memory.read<Va>(out);
        if (!m.texture) return 0;
        m.texture_key = key;
        m.texture_solid = solid;
        if (s.lod) core("SetLOD", m.texture, s.lod);
    }
    const auto texture = m.texture;
    Colors table;
    const Colors* palette = nullptr;
    auto upload = [&](Surface& part, Dword face, Dword level) {
        sync_cpu(part);
        if (!fresh && !part.storage.texture_old) return;
        part.storage.texture_old = false;
        const auto locked = cube ? core("LevelLockRect", texture, face, level, out, 0, discard)
                                 : core("LevelLockRect", texture, level, out, 0, discard);
        if (locked != ok) return;
        const auto pitch = memory.read<Dword>(out);
        const auto bits = memory.read<Va>(out + 8);
        std::vector<std::byte> bytes(surface_bytes(part));
        memory.read(part.storage.memory, bytes.data(), bytes.size());
        if (native) {
            const auto row = row_bytes(part.format, part.width);
            const auto height = rows(part.format, part.height);
            if (row == pitch && row == part.pitch) memory.write(bits, bytes.data(), row * height);
            else for (std::size_t y = 0; y < height; ++y) memory.write(bits + y * pitch, bytes.data() + y * part.pitch, row);
        } else {
            if (!palette && (s.format.flags & indexed)) {
                if (!colors(s, table)) table.fill(0);
                palette = &table;
            }
            std::vector<std::byte> converted(std::size_t(pitch) * part.height);
            const Rect whole{0, 0, int(part.width), int(part.height)};
            auto format = part.format;
            if (solid) format.flags &= ~AlphaPixels;
            transfer({converted, pitch, texture_formats[1], part.width, part.height}, whole,
                     {bytes, part.pitch, format, part.width, part.height, palette}, whole, whole, {key, {}, false, false});
            memory.write(bits, converted.data(), converted.size());
        }
        if (cube) core("LevelUnlockRect", texture, face, level);
        else core("LevelUnlockRect", texture, level);
    };
    const auto faces = cube ? std::span<const Va>(s.faces) : std::span<const Va>(&s.block, 1);
    for (const auto first : faces) {
        const auto side = cube ? Dword(std::countr_zero(surface(first).caps[1] & CubeFaces)) - 10 : 0;
        Dword level = 0;
        for (auto at = first; at; at = surface(at).next_level) upload(surface(at), side, level++);
    }
    return texture;
}

// ---- Device state ------------------------------------------------------

// Sends one state to the core. Viewports and textures go with each draw.
void Runtime::Impl::forward(const StateKey& key, const StateValue& value) {
    const auto device = pipeline.device, scratch = host.core().scratch();
    const auto pointer = [&] { memory.write(scratch, value); return scratch; };
    switch (key.kind) {
    case StateKind::Render:
        if (shared(key.a)) core("SetRenderState", device, key.a, value[0]);
        else if (key.a == ZBias) core("SetRenderState", device, 195, std::bit_cast<Dword>(-float(value[0]) / 65536));
        break;
    case StateKind::Stage:
        switch (key.b) {
        case 12: break;                            // D3DTSS_ADDRESS sets both of the next two
        case 13: case 14: core("SetSamplerState", device, key.a, key.b - 12, value[0]); break;
        case 16: core("SetSamplerState", device, key.a, 5, value[0] == 5 ? 3 : std::min<Dword>(value[0], 2)); break;
        case 18: core("SetSamplerState", device, key.a, 7, value[0] ? value[0] - 1 : 0); break;
        case 15: case 17: case 19: case 20: case 21: core("SetSamplerState", device, key.a, key.b - 11, value[0]); break;
        default: core("SetTextureStageState", device, key.a, key.b, value[0]); break;
        }
        break;
    case StateKind::Transform:
        core("SetTransform", device, key.a == 1 ? 256 : key.a >= 4 && key.a <= 6 ? 253 + key.a : key.a, pointer());
        break;
    case StateKind::Material: core("SetMaterial", device, pointer()); break;
    case StateKind::Clip: core("SetClipPlane", device, key.a, pointer()); break;
    case StateKind::Light: core("SetLight", device, key.a, pointer()); break;
    case StateKind::LightOn: core("LightEnable", device, key.a, value[0]); break;
    case StateKind::Viewport: case StateKind::Texture: break;
    }
}

void Runtime::Impl::set_state(Call& c, Device& d, const StateKey& key, const StateValue& value) {
    if (d.record) {
        (*d.record)[key] = value;
        return;
    }
    auto [it, inserted] = d.state.try_emplace(key);
    auto& now = it->second;
    if (!inserted && now == value) return;
    const auto old = now;
    now = value;
    if (key.kind == StateKind::Texture) {
        if (auto* s = find(surfaces, as<Va>(value))) ++s->references[Surface7];
        else now = {};
        if (auto* s = find(surfaces, as<Va>(old))) release_surface(c, *s, Surface7);
    } else if (pipeline.current == d.block) forward(key, value);
}

void Runtime::Impl::activate(Device& d) {
    if (pipeline.current == d.block) return;
    if (const auto* last = find(devices, pipeline.current))
        for (const auto& [key, value] : last->state)
            if (key.kind == StateKind::LightOn) core("LightEnable", pipeline.device, key.a, 0);
    pipeline.current = d.block;
    pipeline.keyed = false;
    for (const auto& [key, value] : d.state) forward(key, value);
}

// Gets the core ready to draw to a device's target. False if it cannot.
bool Runtime::Impl::prepare(Device& d) {
    auto* s = find(surfaces, d.target);
    if (!s || (s->caps[0] & DepthBuffer)) return false;
    activate(d);
    const auto target = target_mirror(*s);
    if (!target) return false;
    Surface* depth{};
    for (const auto& a : s->attached)
        if (auto* other = find(surfaces, a.surface); other && (other->caps[0] & DepthBuffer)) depth = other;
    const auto depth_target = depth ? target_mirror(*depth) : 0;
    const auto device = pipeline.device, scratch = host.core().scratch();
    if (target != pipeline.target) {
        if (core("SetRenderTarget", device, 0, target) != ok) return false;
        pipeline.target = target;
        pipeline.viewport = {};
    }
    if (depth_target != pipeline.depth) {
        core("SetDepthStencilSurface", device, depth_target);
        pipeline.depth = depth_target;
    }
    const auto viewport = [&](const StateValue& value) {
        if (value == pipeline.viewport) return;
        memory.write(scratch, value);
        core("SetViewport", device, scratch);
        pipeline.viewport = value;
    };
    if (depth_target && !depth->storage.depth_fills.empty()) {
        viewport(state(std::array<Dword,6>{0, 0, s->width, s->height, 0, one}));
        for (const auto& [area, value] : std::exchange(depth->storage.depth_fills, {})) {
            const auto& f = depth->format;
            const auto mask = depth_mask(f);
            const auto z = float(double(value & mask) / mask);
            memory.write(scratch, area);
            core("Clear", device, 1, scratch, f.flags & StencilBuffer ? 6 : 2, 0, std::bit_cast<Dword>(z), value >> 24);
        }
    }
    // The program may keep a viewport larger than a new target.
    auto vp = as<std::array<Dword,6>>(d.state[{StateKind::Viewport}]);
    vp[0] = std::min(vp[0], s->width - 1);
    vp[1] = std::min(vp[1], s->height - 1);
    vp[2] = std::min(vp[2], s->width - vp[0]);
    vp[3] = std::min(vp[3], s->height - vp[1]);
    viewport(state(vp));

    // Textures, and an alpha test for those with a color key. Without
    // blending the alpha of other texels must not hide them.
    const bool keying = d.state[{StateKind::Render, ColorKeyEnable}][0];
    const bool solid = !d.state[{StateKind::Render, AlphaBlendEnable}][0];
    bool keyed = false;
    for (Dword stage = 0; stage < 8; ++stage) {
        Va texture = 0;
        if (const auto bound = d.state.find({StateKind::Texture, stage}); bound != d.state.end())
            if (auto* t = find(surfaces, as<Va>(bound->second))) {
                const auto key = keying ? t->keys[3] : std::nullopt;
                texture = texture_mirror(*t, key, key && solid);
                keyed |= key.has_value();
            }
        if (texture == pipeline.textures[stage]) continue;
        core("SetTexture", device, stage, texture);
        pipeline.textures[stage] = texture;
    }
    keyed = keyed && !d.state[{StateKind::Render, AlphaTestEnable}][0];
    if (keyed) {
        core("SetRenderState", device, AlphaTestEnable, 1);
        core("SetRenderState", device, AlphaRef, 0);
        core("SetRenderState", device, AlphaFunc, 5); // D3DCMP_GREATER
    } else if (pipeline.keyed)
        for (const auto each : {AlphaTestEnable, AlphaRef, AlphaFunc}) forward({StateKind::Render, each}, d.state[{StateKind::Render, each}]);
    pipeline.keyed = keyed;
    return true;
}

// ---- Drawing -----------------------------------------------------------

// The depth buffer a device used has changed.
void Runtime::Impl::drew_depth(Device& d) {
    if (!pipeline.depth) return;
    for (const auto& a : surface(d.target).attached) {
        auto& m = surface(a.surface).storage;
        if (m.target == pipeline.depth) m.target_newer = m.texture_old = true;
    }
}

Va Runtime::Impl::draw(Device& d, Dword type, Dword fvf, Va vertices, Dword count, Va indices, Dword index_count, bool indexed) {
    const VertexLayout layout(fvf);
    if (type < 1 || type > 6 || !(fvf & 0xe)) return invalid_params;
    const auto primitives = primitive_count(type, indexed ? index_count : count);
    if (!primitives || !count) return ok;
    if (!vertices || (indexed && !indices)) return invalid_params;
    if (!prepare(d)) return fail;
    const auto device = pipeline.device;
    if (fvf != pipeline.fvf) {
        core("SetFVF", device, fvf);
        pipeline.fvf = fvf;
    }
    const auto r = indexed ? core("DrawIndexedPrimitiveUP", device, type, 0, count, primitives, indices, 101, vertices, layout.stride)
                           : core("DrawPrimitiveUP", device, type, primitives, vertices, layout.stride);
    auto& m = surface(d.target).storage;
    m.target_newer = m.texture_old = true;
    drew_depth(d);
    return r == ok ? ok : fail;
}

// Gathers separate arrays of vertex components into vertices.
Va Runtime::Impl::draw_strided(Device& d, Call& c, bool indexed) {
    const auto type = Dword(c.arg(1)), fvf = Dword(c.arg(2)), count = Dword(c.arg(4));
    const auto data = c.arg(3), indices = indexed ? c.arg(5) : 0;
    const auto index_count = indexed ? Dword(c.arg(6)) : 0;
    if (!data) return invalid_params;
    const VertexLayout layout(fvf);
    if (!count || !primitive_count(type, indexed ? index_count : count)) return ok;
    struct Source { Va data; Dword stride, pad; };
    const auto sources = memory.read<std::array<Source,12>>(data); // position, normal, diffuse, specular, coordinates
    std::vector<std::byte> bytes(std::size_t(layout.stride) * count);
    auto gather = [&](const Source& from, int offset, Dword size) {
        if (offset < 0 || !from.data || !size) return;
        if (from.stride == size) {
            if (size == layout.stride) {
                memory.read(from.data, bytes.data(), bytes.size());
                return;
            }
            // Separate packed attribute arrays need one checked read per
            // batch. For strided inputs never touch gaps between elements.
            std::array<std::byte,2048> batch;
            for (std::size_t first = 0; first < count;) {
                const auto n = std::min(count - first, batch.size() / size);
                memory.read(from.data + first * size, batch.data(), n * size);
                for (std::size_t i = 0; i < n; ++i)
                    std::memcpy(bytes.data() + (first + i) * layout.stride + std::size_t(offset), batch.data() + i * size, size);
                first += n;
            }
            return;
        }
        for (std::size_t i = 0; i < count; ++i)
            memory.read(from.data + i * from.stride, bytes.data() + i * layout.stride + std::size_t(offset), size);
    };
    const auto position = layout.normal >= 0 ? Dword(layout.normal) : VertexLayout(fvf & 0xe).stride;
    gather(sources[0], 0, position);
    gather(sources[1], layout.normal, 12);
    gather(sources[2], layout.diffuse, 4);
    gather(sources[3], layout.specular, 4);
    for (Dword i = 0; i < layout.sets; ++i) gather(sources[4 + i], layout.coordinates[i], layout.coordinate_bytes[i]);
    Scratch vertices(host.vm, bytes.size());
    memory.write(vertices, bytes.data(), bytes.size());
    return draw(d, type, fvf, vertices, count, indices, index_count, indexed);
}

Va Runtime::Impl::clear(Device& d, Call& c) {
    const auto rects = c.arg(2);
    const auto count = rects ? Dword(c.arg(1)) : 0, flags = Dword(c.arg(3)), color = Dword(c.arg(4)), stencil = Dword(c.arg(6));
    if (!prepare(d)) return fail;
    if ((flags & 2) && !pipeline.depth) return no_depth_buffer;
    if ((flags & 4) && !pipeline.depth) return no_stencil_buffer;
    const auto z = std::clamp(c.fp<float>(5), 0.f, 1.f);
    const auto r = core("Clear", pipeline.device, count, count ? rects : 0, flags & 7, color, std::bit_cast<Dword>(z), stencil);
    auto& m = surface(d.target).storage;
    if (flags & 1) m.target_newer = m.texture_old = true;
    if (flags & 2) drew_depth(d);
    return r == ok ? ok : flags & 4 ? no_stencil_buffer : invalid_params;
}

// IDirect3DDevice7::Load copies levels of equal size between two textures.
Va Runtime::Impl::load(Call& c) {
    auto* target = find(surfaces, c.arg(1));
    auto* source = find(surfaces, c.arg(3));
    if (!target || !source || !(target->caps[0] & source->caps[0] & TextureCaps)) return invalid_params;
    const bool cube = target->caps[1] & CubeMap;
    if (cube != bool(source->caps[1] & CubeMap)) return invalid_params;
    Rect from{0, 0, int(source->width), int(source->height)};
    std::array<int,2> to{};
    if (c.arg(4)) from = memory.read<Rect>(c.arg(4));
    if (c.arg(2)) to = memory.read<std::array<int,2>>(c.arg(2));
    if (from.empty() || from.left < 0 || from.top < 0 || from.right > int(source->width) || from.bottom > int(source->height) ||
        to[0] < 0 || to[1] < 0 || to[0] + from.width() > int(source->width) || to[1] + from.height() > int(source->height))
        return invalid_params;
    auto step = [&] {
        from = {from.left / 2, from.top / 2, (from.right + 1) / 2, (from.bottom + 1) / 2};
        to = {to[0] / 2, to[1] / 2};
    };
    const auto depth = [&](const Surface& s) {
        Dword n = 1;
        for (auto at = s.next_level; at; at = surface(at).next_level) ++n;
        return n;
    };
    Dword skip = 0;
    while (std::max<Dword>(1, source->width >> skip) > target->width) {
        ++skip;
        step();
    }
    if (std::max<Dword>(1, source->width >> skip) != target->width || std::max<Dword>(1, source->height >> skip) != target->height ||
        depth(*source) < skip + depth(*target)) return invalid_params;

    if (source->palette && target->palette) {
        auto& p = need(palettes, target->palette);
        p.entries = need(palettes, source->palette).entries;
        for (auto& [address, s] : surfaces) if (s.palette == p.block && !s.dead) recolored(s);
    }
    target->keys[3] = source->keys[3];
    const auto wanted = Dword(c.arg(5)) & CubeFaces;
    const auto target_faces = cube ? target->faces : std::vector<Va>{target->block};
    const auto source_faces = cube ? source->faces : std::vector<Va>{source->block};
    for (const auto face : target_faces) {
        const auto side = surface(face).caps[1] & CubeFaces;
        if (cube && wanted && !(side & wanted)) continue;
        const auto match = std::find_if(source_faces.begin(), source_faces.end(),
                                        [&](Va other) { return (surface(other).caps[1] & CubeFaces) == side; });
        if (match == source_faces.end()) continue;
        auto in = *match;
        for (Dword i = 0; i < skip; ++i) in = surface(in).next_level;
        const auto first_from = from;
        const auto first_to = to;
        for (auto out = face; out; out = surface(out).next_level, in = surface(in).next_level, step()) {
            auto& t = surface(out);
            const Rect area{to[0], to[1], to[0] + from.width(), to[1] + from.height()};
            if (const auto r = copy(c, t, area, &surface(in), from, {{0, 0, int(t.width), int(t.height)}}, {}, {}); r != ok) return r;
        }
        from = first_from;
        to = first_to;
    }
    return ok;
}

// ---- IDirect3D7 --------------------------------------------------------

Va Runtime::Impl::direct3d_vtable() { return vtable("Direct3D0", direct3d_names); }

Va Runtime::Impl::create_device(DirectDraw& d, Va id_at, Va target, Va out) {
    if (!out) return invalid_params;
    memory.write(out, Va{});
    auto* s = find(surfaces, target);
    if (!id_at || !s) return invalid_params;
    const auto id = memory.read<Guid>(id_at);
    if (id != rgb_device && id != hal_device && id != tnl_device) return invalid_device;
    if (!(s->caps[0] & Device3D) || (s->caps[0] & DepthBuffer)) return invalid_caps;
    if ((s->format.flags & indexed) && !s->palette) return no_palette;
    if (s->caps[0] & SystemMemory) {
        if (id != rgb_device) return not_in_video_memory;
        if (s->format.flags & indexed) return fail;
    }
    if (!target_format(s->format)) return invalid_pixel_format;

    if (!pipeline.device) {
        pipeline.direct3d = host.core().create_direct3d(d3d9::Api::D3D9);
        const auto scratch = host.core().scratch();
        // D3DPRESENT_PARAMETERS: a windowed swap chain nobody presents.
        memory.write(scratch, std::array<Dword,16>{16, 16, 22, 1, 0, 0, 1, 0, 0, 0, 1});
        const auto r = core("CreateDevice", pipeline.direct3d, 0, 1, 0, 0x40, scratch, scratch + 64);
        if (r != ok) {
            core("Release", std::exchange(pipeline.direct3d, 0));
            return fail;
        }
        pipeline.device = memory.read<Va>(scratch + 64);
    }
    auto& device = create(devices, std::array<Va,1>{vtable("Device0", device_names)});
    device.references[0] = 1;
    device.draw = d.block;
    d.add_ref(D3D7);
    device.id = id;
    device.target = s->block;
    ++s->references[Surface7];
    bool depth = false;
    for (const auto& a : s->attached) depth |= bool(surface(a.surface).caps[0] & DepthBuffer);
    for (const auto& [state, value] : render_defaults) device.state[{StateKind::Render, state}] = word(value);
    device.state[{StateKind::Render, ZEnable}] = word(depth);
    for (Dword stage = 0; stage < 8; ++stage) {
        for (const auto& [state, value] : stage_defaults) device.state[{StateKind::Stage, stage, state}] = word(value);
        device.state[{StateKind::Stage, stage, 11}] = word(stage);
        device.state[{StateKind::Texture, stage}] = {};
    }
    device.state[{StateKind::Stage, 0, 1}] = word(4);  // D3DTOP_MODULATE
    device.state[{StateKind::Stage, 0, 4}] = word(2);  // D3DTOP_SELECTARG1
    for (const auto each : transforms) device.state[{StateKind::Transform, each}] = state(d3d9::identity);
    for (Dword i = 0; i < 6; ++i) device.state[{StateKind::Clip, i}] = {};
    device.state[{StateKind::Material}] = {};
    device.state[{StateKind::Viewport}] = state(std::array<Dword,6>{0, 0, s->width, s->height, 0, one});
    memory.write(out, device.block);
    return ok;
}

void Runtime::Impl::release_device(Call& c, Device& d) {
    d.dead = true;
    if (pipeline.current == d.block) {
        for (const auto& [key, value] : d.state)
            if (key.kind == StateKind::LightOn) core("LightEnable", pipeline.device, key.a, 0);
        pipeline.current = 0;
    }
    const auto block = d.block, draw = d.draw, target = d.target;
    std::vector<Va> held{target};
    for (const auto& [key, value] : d.state) if (key.kind == StateKind::Texture) held.push_back(as<Va>(value));
    if (std::none_of(devices.begin(), devices.end(), [](const auto& each) { return !each.second.dead; })) {
        for (auto& [address, s] : surfaces) {
            if (s.dead) continue;
            sync_cpu(s);
            release_mirrors(s.storage);
        }
        core("Release", pipeline.device);
        core("Release", pipeline.direct3d);
        pipeline = {};
    }
    for (const auto each : held) if (auto* s = find(surfaces, each)) release_surface(c, *s, Surface7);
    if (auto* owner = find(draws, draw)) release_draw(c, *owner, D3D7);
    bury(block);
}

Va Runtime::Impl::direct3d_method(Name op, Call& c) {
    if (op == "QueryInterface" || op == "AddRef" || op == "Release") return draw_method(op, c);
    auto& d = need(draws, c.arg(0));
    const auto a = c.arg(1), b = c.arg(2);
    if (op == "EnumDevices") {
        if (!a) return invalid_params;
        constexpr struct { const Guid& id; const char *name, *text; } all[] = {
            {rgb_device, "RGB Emulation", "Microsoft Direct3D RGB Software Emulation"},
            {hal_device, "Direct3D HAL", "Microsoft Direct3D Hardware acceleration through Direct3D HAL"},
            {tnl_device, "Direct3D T&L HAL", "Microsoft Direct3D Hardware Transform and Lighting acceleration capable device"},
        };
        // Programs keep the addresses of these strings, and change them.
        constexpr unsigned size = 128;
        if (!device_texts) {
            device_texts = host.vm.allocate(std::size(all) * 2 * size, true);
            if (!device_texts) return no_memory;
            for (unsigned i = 0; i < std::size(all); ++i) {
                memory.write(device_texts + i * 2 * size, all[i].text, std::strlen(all[i].text) + 1);
                memory.write(device_texts + (i * 2 + 1) * size, all[i].name, std::strlen(all[i].name) + 1);
            }
        }
        Scratch caps(host.vm, sizeof(DeviceDesc));
        for (unsigned i = 0; i < std::size(all); ++i) {
            memory.write(caps, describe(all[i].id));
            const auto text = device_texts + i * 2 * size;
            if (Dword(guest(c, a, {text, text + size, caps, b})) != enumerate_more) break;
        }
        return ok;
    }
    if (op == "CreateDevice") return create_device(d, a, b, c.arg(3));
    if (op == "EnumZBufferFormats") {
        if (!a || !b) return invalid_params;
        Scratch format(host.vm, sizeof(PixelFormat));
        for (const auto& each : depth_formats) {
            memory.write(format, each);
            if (Dword(guest(c, b, {format, c.arg(3)})) != enumerate_more) break;
        }
        return ok;
    }
    if (op == "CreateVertexBuffer") {
        if (!a || !b) return invalid_params;
        const auto desc = memory.read<std::array<Dword,4>>(a); // size, caps, FVF, vertices
        if (!(desc[2] & 0xe) || !desc[3]) return invalid_params;
        auto& v = create(buffers, std::array<Va,1>{vtable("VertexBuffer0", buffer_names)});
        v.stride = VertexLayout(desc[2]).stride;
        v.memory = host.vm.allocate(std::size_t(v.stride) * desc[3], true);
        if (!v.memory) {
            buffers.erase(v.block);
            return no_memory;
        }
        v.references[0] = 1;
        v.draw = d.block;
        d.add_ref(D3D7);
        v.caps = desc[1];
        v.fvf = desc[2];
        v.count = desc[3];
        memory.write(b, v.block);
        return ok;
    }
    return ok;                                     // EvictManagedTextures
}

// ---- IDirect3DVertexBuffer7 ----------------------------------------------

Va Runtime::Impl::buffer_method(Name op, Call& c) {
    auto& v = need(buffers, c.arg(0));
    const auto a = c.arg(1), b = c.arg(2);
    if (op == "AddRef") return ++v.references[0];
    if (op == "Release") {
        const auto left = --v.references[0];
        if (!left) {
            v.dead = true;
            host.vm.release(v.memory);
            const auto block = v.block;
            if (auto* d = find(draws, v.draw)) release_draw(c, *d, D3D7);
            bury(block);
        }
        return left;
    }
    if (op == "QueryInterface") {
        if (!a || !b) return invalid_params;
        const auto id = memory.read<Guid>(a);
        const bool known = id == unknown_id || id == buffer7_id;
        memory.write(b, known ? v.block : 0);
        v.references[0] += known;
        return known ? ok : no_interface;
    }
    if (op == "Lock") {
        if (!b) return invalid_params;
        if (v.optimized) return buffer_optimized;
        memory.write(b, v.memory);
        if (c.arg(3)) memory.write<Dword>(c.arg(3), v.stride * v.count);
        return ok;
    }
    if (op == "GetVertexBufferDesc") {
        if (!a) return invalid_params;
        memory.write(a + 4, std::array<Dword,3>{v.caps, v.fvf, v.count});
        return ok;
    }
    if (op == "Optimize") {
        if (!find(devices, a)) return invalid_params;
        v.optimized = true;
        return ok;
    }
    if (op == "ProcessVertices") return process_vertices(c, false);
    if (op == "ProcessVerticesStrided") return process_vertices(c, true);
    return ok;                                     // Unlock
}

// ProcessVertices(op, to, count, source buffer, from, device, flags), or with
// strided arrays and their FVF in place of the source buffer and index.
Va Runtime::Impl::process_vertices(Call& c, bool strided) {
    auto& target = need(buffers, c.arg(0));
    const auto operation = Dword(c.arg(1)), to = Dword(c.arg(2)), count = Dword(c.arg(3));
    const auto* source = strided ? nullptr : find(buffers, c.arg(4));
    const auto from = Dword(c.arg(5));             // the FVF of strided data
    auto* device = find(devices, c.arg(6));
    if (!device || (!strided && !source) || (strided && !c.arg(4))) return invalid_params;
    if (!(operation & 1)) return invalid_params;   // D3DVOP_TRANSFORM is required
    if (target.optimized || (source && source->optimized)) return buffer_optimized;
    if (std::uint64_t(to) + count > target.count || (source && std::uint64_t(from) + count > source->count)) return invalid_params;
    if (!count) return ok;
    const VertexLayout in(strided ? from : source->fvf), out(target.fvf);
    if (in.transformed) return invalid_params;

    const auto& all = device->state;
    auto render = [&](Dword which) { return all.at({StateKind::Render, which})[0]; };
    auto matrix = [&](Dword which) { return as<Matrix>(all.at({StateKind::Transform, which})); };
    d3d9::VertexState s{};
    s.world = matrix(1);
    s.view = matrix(2);
    s.projection = matrix(3);
    s.viewport = as<d3d9::VertexState::Viewport>(all.at({StateKind::Viewport}));
    s.material = as<d3d9::VertexState::Material>(all.at({StateKind::Material}));
    s.lighting = (operation & 1024) && render(Lighting); // D3DVOP_LIGHT
    if (s.lighting) {
        for (const auto& [key, value] : all)
            if (key.kind == StateKind::LightOn && value[0]) s.lights.push_back(as<d3d9::VertexState::Light>(all.at({StateKind::Light, key.a})));
    }
    const auto ambient = render(Ambient);
    s.ambient = {float(ambient >> 16 & 255) / 255, float(ambient >> 8 & 255) / 255, float(ambient & 255) / 255, float(ambient >> 24) / 255};
    s.specular = render(SpecularEnable);
    s.color_vertex = render(ColorVertex);
    s.local_viewer = render(LocalViewer);
    s.normalize = render(NormalizeNormals);
    s.diffuse_source = render(DiffuseSource);
    s.specular_source = render(SpecularSource);
    s.ambient_source = render(AmbientSource);
    s.emissive_source = render(EmissiveSource);
    if (render(FogEnable)) s.fog = render(FogVertexMode);
    s.range_fog = render(RangeFogEnable);
    s.fog_start = std::bit_cast<float>(render(FogStart));
    s.fog_end = std::bit_cast<float>(render(FogEnd));
    s.fog_density = std::bit_cast<float>(render(FogDensity));
    if (s.lighting && in.normal >= 0) s.prepare();
    else s.world_view = d3d9::multiply(s.world, s.view);

    struct Source { Va data; Dword stride, pad; };
    std::array<Source,12> parts{};                 // position, normal, diffuse, specular, coordinates
    if (strided) parts = memory.read<std::array<Source,12>>(c.arg(4));
    else {
        const auto base = source->memory + std::size_t(from) * in.stride;
        auto part = [&](int offset) { return offset < 0 ? Source{} : Source{base + unsigned(offset), in.stride, 0}; };
        parts = {part(0), part(in.normal), part(in.diffuse), part(in.specular)};
        for (unsigned i = 0; i < 8; ++i) parts[4 + i] = part(in.coordinates[i]);
    }
    const auto end = target.memory + std::size_t(target.count) * out.stride;
    for (std::size_t i = 0; i < count; ++i) {
        auto at = [&](const Source& p) { return p.data + i * p.stride; };
        d3d9::Vertex v;
        memory.read(at(parts[0]), v.position.data(), 12);
        v.has_normal = in.normal >= 0 && parts[1].data;
        v.has_diffuse = in.diffuse >= 0 && parts[2].data;
        v.has_specular = in.specular >= 0 && parts[3].data;
        if (v.has_normal) v.normal = memory.read<std::array<float,3>>(at(parts[1]));
        if (v.has_diffuse) v.diffuse = memory.read<Dword>(at(parts[2]));
        if (v.has_specular) v.specular = memory.read<Dword>(at(parts[3]));
        const auto done = d3d9::process_vertex(s, v);
        const auto put = target.memory + (to + i) * out.stride;
        // 1/w is written even without room for it, over what follows.
        memory.write(put, done.position.data(), std::min<std::size_t>(16, end - put));
        if (out.normal >= 0) memory.write(put + unsigned(out.normal), v.normal);
        if (out.diffuse >= 0) memory.write(put + unsigned(out.diffuse), done.diffuse);
        if (out.specular >= 0) memory.write(put + unsigned(out.specular), done.specular);
        for (unsigned set = 0; set < std::min(in.sets, out.sets); ++set) {
            std::array<std::byte,16> bytes{};
            if (parts[4 + set].data) memory.read(at(parts[4 + set]), bytes.data(), in.coordinate_bytes[set]);
            memory.write(put + unsigned(out.coordinates[set]), bytes.data(), out.coordinate_bytes[set]);
        }
    }
    return ok;
}

// ---- IDirect3DDevice7 ----------------------------------------------------

namespace {

// D3DSTATUS_CLIPUNION* bits of the planes a sphere reaches across, and
// CLIPINTERSECTION* bits of those it lies wholly behind.
struct VisibilityPlane {
    std::array<float,4> equation;
    float scale;
};

std::array<VisibilityPlane,6> frustum_planes(const Matrix& m) {
    auto column = [&](unsigned c) { return std::array<float,4>{m[c], m[4 + c], m[8 + c], m[12 + c]}; };
    const auto x = column(0), y = column(1), z = column(2), w = column(3);
    auto sum = [](const auto& a, const auto& b, float sign) {
        return std::array<float,4>{a[0] + sign * b[0], a[1] + sign * b[1], a[2] + sign * b[2], a[3] + sign * b[3]};
    };
    const std::array<float,4> planes[] = {sum(w, x, 1), sum(w, x, -1), sum(w, y, -1), sum(w, y, 1), z, sum(w, z, -1)};
    std::array<VisibilityPlane,6> result;
    for (unsigned i = 0; i < 6; ++i) {
        const auto& p = planes[i];
        const float length = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        result[i] = {p, length > 0 ? length : 1};
    }
    return result;
}

Dword sphere_visibility(const std::array<VisibilityPlane,6>& frustum, std::array<float,3> center, float radius,
                        Dword enabled, std::span<const std::array<float,4>> user) {
    Dword result = 0;
    auto test = [&](const std::array<float,4>& p, unsigned bit, float scale) {
        const float distance = (center[0] * p[0] + center[1] * p[1] + center[2] * p[2] + p[3]) / scale;
        if (distance < radius) result |= 1u << bit;
        if (distance < -radius) result |= 0x1000u << bit;
    };
    for (unsigned i = 0; i < frustum.size(); ++i) test(frustum[i].equation, i, frustum[i].scale);
    for (unsigned i = 0; i < user.size(); ++i) if (enabled >> i & 1) test(user[i], 6 + i, 1);
    return result;
}

} // namespace

Va Runtime::Impl::device_method(Name op, Call& c) {
    auto& d = need(devices, c.arg(0));
    const auto a = c.arg(1), b = c.arg(2), e = c.arg(3);
    // Frequent calls first.
    if (op == "SetRenderState") {
        if (obsolete(Dword(a))) return invalid_params;
        set_state(c, d, {StateKind::Render, Dword(a)}, word(Dword(b)));
        return ok;
    }
    if (op == "SetTextureStageState") {
        const auto stage = Dword(a), type = Dword(b);
        if (stage >= 8 || !type || type > 24) return invalid_params;
        set_state(c, d, {StateKind::Stage, stage, type}, word(Dword(e)));
        if (type == 12) for (const Dword axis : {13u, 14u}) set_state(c, d, {StateKind::Stage, stage, axis}, word(Dword(e)));
        return ok;
    }
    if (op == "SetTexture") {
        const auto stage = Dword(a);
        auto* s = b ? find(surfaces, b) : nullptr;
        if (stage >= 8 || (b && !s)) return invalid_params;
        if (s && !(s->caps[0] & TextureCaps)) s = nullptr; // accepted, and draws as if there were none
        set_state(c, d, {StateKind::Texture, stage}, state(s ? s->block : Va{}));
        return ok;
    }
    if (op == "DrawPrimitive") return draw(d, Dword(a), Dword(b), e, Dword(c.arg(4)), 0, 0, false);
    if (op == "DrawIndexedPrimitive")
        return draw(d, Dword(a), Dword(b), e, Dword(c.arg(4)), c.arg(5), Dword(c.arg(6)), true);
    if (op == "DrawPrimitiveStrided") return draw_strided(d, c, false);
    if (op == "DrawIndexedPrimitiveStrided") return draw_strided(d, c, true);
    if (op == "DrawPrimitiveVB" || op == "DrawIndexedPrimitiveVB") {
        const auto* v = find(buffers, b);
        if (!v) return invalid_params;
        const bool indexed = op == "DrawIndexedPrimitiveVB";
        const auto start = Dword(e), count = Dword(c.arg(4));
        if (std::uint64_t(start) + count > v->count) return invalid_params;
        return draw(d, Dword(a), v->fvf, v->memory + std::size_t(start) * v->stride, count, indexed ? c.arg(5) : 0,
                    indexed ? Dword(c.arg(6)) : 0, indexed);
    }
    if (op == "SetTransform" || op == "GetTransform" || op == "MultiplyTransform") {
        const StateKey key{StateKind::Transform, Dword(a)};
        const auto it = d.state.find(key);
        if (!b || it == d.state.end()) return invalid_params;
        if (op.front() == 'G') memory.write(b, as<Matrix>(it->second));
        else if (op.front() == 'S') set_state(c, d, key, state(memory.read<Matrix>(b)));
        else {
            // Applied at once, even while a state block is being recorded.
            it->second = state(d3d9::multiply(memory.read<Matrix>(b), as<Matrix>(it->second)));
            if (pipeline.current == d.block) forward(key, it->second);
        }
        return ok;
    }
    if (op == "AddRef") return ++d.references[0];
    if (op == "Release") {
        const auto left = --d.references[0];
        if (!left) release_device(c, d);
        return left;
    }
    if (op == "QueryInterface") {
        if (!a || !b) return invalid_params;
        const auto id = memory.read<Guid>(a);
        const bool known = id == unknown_id || id == device7_id;
        memory.write(b, known ? d.block : 0);
        d.references[0] += known;
        return known ? ok : no_interface;
    }
    if (op == "GetCaps") {
        if (!a) return invalid_params;
        memory.write(a, describe(d.id));
        return ok;
    }
    if (op == "EnumTextureFormats") {
        if (!a) return invalid_params;
        Scratch format(host.vm, sizeof(PixelFormat));
        for (const auto& each : texture_formats) {
            memory.write(format, each);
            if (Dword(guest(c, a, {format, b})) != enumerate_more) break;
        }
        return ok;
    }
    if (op == "BeginScene") {
        if (d.in_scene) return in_scene;
        d.in_scene = true;
        return ok;
    }
    if (op == "EndScene") {
        if (!d.in_scene) return not_in_scene;
        d.in_scene = false;
        if (const auto* s = find(surfaces, d.target); s && (s->caps[0] & Primary)) show(c, d.target, {0, 0, int(s->width), int(s->height)});
        return ok;
    }
    if (op == "GetDirect3D") {
        if (!a) return invalid_params;
        need(draws, d.draw).add_ref(D3D7);
        memory.write(a, d.draw + D3D7 * 8);
        return ok;
    }
    if (op == "GetRenderTarget") {
        if (!a) return invalid_params;
        ++surface(d.target).references[Surface7];
        memory.write(a, d.target + Surface7 * 8);
        return ok;
    }
    if (op == "SetRenderTarget") {
        auto* s = find(surfaces, a);
        if (!s) return invalid_params;
        if (!(s->caps[0] & Device3D) || (s->format.flags & indexed)) return invalid_caps;
        const auto old = d.target;
        ++s->references[Surface7];
        d.target = s->block;
        const bool usable = target_format(s->format) && !(s->caps[0] & DepthBuffer);
        if (auto* before = find(surfaces, old)) release_surface(c, *before, Surface7);
        return usable ? ok : invalid_pixel_format;
    }
    if (op == "Clear") return clear(d, c);
    if (op == "SetViewport") {
        if (!a) return invalid_params;
        const auto vp = memory.read<std::array<Dword,6>>(a);
        const auto& s = surface(d.target);
        if (!vp[2] || !vp[3] || std::uint64_t(vp[0]) + vp[2] > s.width || std::uint64_t(vp[1]) + vp[3] > s.height) return invalid_params;
        set_state(c, d, {StateKind::Viewport}, state(vp));
        return ok;
    }
    if (op == "GetViewport") {
        if (!a) return invalid_params;
        memory.write(a, as<std::array<Dword,6>>(d.state[{StateKind::Viewport}]));
        return ok;
    }
    if (op == "SetMaterial" || op == "GetMaterial") {
        using Material = std::array<Dword,17>;
        if (!a) return invalid_params;
        if (op.front() == 'S') set_state(c, d, {StateKind::Material}, state(memory.read<Material>(a)));
        else memory.write(a, as<Material>(d.state[{StateKind::Material}]));
        return ok;
    }
    if (op == "SetLight" || op == "GetLight") {
        const StateKey key{StateKind::Light, Dword(a)};
        if (!b) return invalid_params;
        if (op.front() == 'S') {
            const auto light = memory.read<StateValue>(b);
            if (light[0] < 1 || light[0] > 3) return invalid_params;
            for (const auto k : {21, 22, 23}) if (light[0] != 3 && std::bit_cast<float>(light[k]) < 0) return invalid_params;
            set_state(c, d, key, light);
            return ok;
        }
        const auto it = d.state.find(key);
        if (it == d.state.end()) return invalid_params;
        memory.write(b, it->second);
        return ok;
    }
    if (op == "LightEnable") {
        const StateKey key{StateKind::Light, Dword(a)};
        if (!d.state.contains(key)) {
            // A white light along z, as if set by the program.
            StateValue light{};
            light[0] = 3;
            light[1] = light[2] = light[3] = light[18] = one;
            set_state(c, d, key, light);
        }
        set_state(c, d, {StateKind::LightOn, Dword(a)}, word(Dword(b) != 0));
        return ok;
    }
    if (op == "GetLightEnable") {
        if (!b || !d.state.contains({StateKind::Light, Dword(a)})) return invalid_params;
        const auto it = d.state.find({StateKind::LightOn, Dword(a)});
        memory.write<Dword>(b, it != d.state.end() && it->second[0]);
        return ok;
    }
    if (op == "SetClipPlane" || op == "GetClipPlane") {
        using Plane = std::array<float,4>;
        const StateKey key{StateKind::Clip, Dword(a)};
        const auto it = d.state.find(key);
        if (!b || it == d.state.end()) return invalid_params;
        if (op.front() == 'S') set_state(c, d, key, state(memory.read<Plane>(b)));
        else memory.write(b, as<Plane>(it->second));
        return ok;
    }
    if (op == "GetRenderState") {
        if (!b || obsolete(Dword(a))) return invalid_params;
        const auto it = d.state.find({StateKind::Render, Dword(a)});
        memory.write<Dword>(b, it != d.state.end() ? it->second[0] : 0);
        return ok;
    }
    if (op == "GetTextureStageState") {
        const auto it = d.state.find({StateKind::Stage, Dword(a), Dword(b)});
        if (!e || it == d.state.end()) return invalid_params;
        memory.write<Dword>(e, it->second[0]);
        return ok;
    }
    if (op == "GetTexture") {
        if (!b || Dword(a) >= 8) return invalid_params;
        auto* s = find(surfaces, as<Va>(d.state[{StateKind::Texture, Dword(a)}]));
        if (s) ++s->references[Surface7];
        memory.write(b, s ? s->block + Surface7 * 8 : 0);
        return ok;
    }
    if (op == "BeginStateBlock") {
        if (d.record) return in_block;
        d.record.emplace();
        return ok;
    }
    if (op == "EndStateBlock") {
        if (!d.record) return not_in_block;
        if (!a) return invalid_params;
        d.blocks[next_block] = std::move(*d.record);
        d.record.reset();
        memory.write(a, next_block++);
        return ok;
    }
    if (op == "CreateStateBlock") {
        if (d.record) return in_block;
        if (!b || Dword(a) < 1 || Dword(a) > 3) return invalid_params;
        auto& block = d.blocks[next_block];
        for (const auto& [key, value] : d.state) if (in_group(key, Dword(a))) block.emplace(key, value);
        memory.write(b, next_block++);
        return ok;
    }
    if (op == "ApplyStateBlock" || op == "CaptureStateBlock" || op == "DeleteStateBlock") {
        if (d.record) return in_block;
        const auto it = d.blocks.find(Dword(a));
        if (it == d.blocks.end()) return invalid_block;
        if (op.front() == 'D') d.blocks.erase(it);
        else if (op.front() == 'A') for (const auto& [key, value] : StateMap(it->second)) set_state(c, d, key, value);
        else for (auto& [key, value] : it->second) if (const auto now = d.state.find(key); now != d.state.end()) value = now->second;
        return ok;
    }
    if (op == "PreLoad") {
        const auto* s = find(surfaces, a);
        return s && (s->caps[0] & TextureCaps) ? ok : invalid_params;
    }
    if (op == "Load") return load(c);
    if (op == "SetClipStatus" || op == "GetClipStatus") {
        if (!a) return invalid_params;
        if (op.front() == 'S') d.clip_status = memory.read<std::array<Dword,8>>(a);
        else memory.write(a, d.clip_status);
        return ok;
    }
    if (op == "ComputeSphereVisibility") {
        const auto count = Dword(e);
        const auto out = c.arg(5);
        if (!a || !b || !out) return invalid_params;
        auto matrix = [&](Dword which) { return as<Matrix>(d.state[{StateKind::Transform, which}]); };
        const auto m = d3d9::multiply(d3d9::multiply(matrix(1), matrix(2)), matrix(3));
        const auto frustum = frustum_planes(m);
        std::array<std::array<float,4>,6> planes{};
        const auto enabled = d.state[{StateKind::Render, ClipPlaneEnable}][0];
        for (Dword i = 0; i < 6; ++i) if (enabled >> i & 1) planes[i] = as<std::array<float,4>>(d.state[{StateKind::Clip, i}]);
        for (Dword i = 0; i < count; ++i)
            memory.write(out + i * 4, sphere_visibility(frustum, memory.read<std::array<float,3>>(a + i * 12), memory.read<float>(b + i * 4), enabled, planes));
        return ok;
    }
    if (op == "ValidateDevice") {
        if (!a) return invalid_params;
        memory.write<Dword>(a, 1);
        return ok;
    }
    return 1;                                      // GetInfo: S_FALSE, no statistics
}

} // namespace transmute::win64::ddraw
