#include "win64/graphics/d3d8.hpp"

#include "win64/runtime/vm.hpp"

#include <map>
#include <string>

namespace transmute::win64::d3d8 {
namespace {

using d3d9::Args;
using d3d9::Guid;
using d3d9::Kind;
using Dword = std::uint32_t;
using Name = std::string_view;

constexpr Dword ok = 0, false_result = 1, fail = 0x80004005, invalid_call = 0x8876086c,
                not_available = 0x8876086a;
constexpr Dword X8R8G8B8 = 22, R5G6B5 = 23;

bool accepts(Kind kind, const Guid& id) {
    constexpr Guid resource{0x1b36bb7b, 0x09b7, 0x410a, {0xb4, 0x45, 0x7d, 0x14, 0x30, 0xd7, 0xb3, 0x3f}};
    constexpr Guid base_texture{0xb4211cfa, 0x51b9, 0x4a9f, {0xab, 0x78, 0xdb, 0x99, 0xb2, 0xbb, 0x67, 0x8e}};
    switch (kind) {
    case Kind::Direct3D: return id == Guid{0x1dd9e8da, 0x1c77, 0x4d40, {0xb0, 0xcf, 0x98, 0xfe, 0xfd, 0xff, 0x95, 0x12}};
    case Kind::Device: return id == Guid{0x7385e5df, 0x8fe8, 0x41d5, {0x86, 0xb6, 0xd7, 0xb4, 0x85, 0x47, 0xb6, 0xcf}};
    case Kind::SwapChain: return id == Guid{0x928c088b, 0x76b9, 0x4c6b, {0xa5, 0x36, 0xa5, 0x90, 0x85, 0x38, 0x76, 0xcd}};
    case Kind::Surface: return id == Guid{0xb96eebca, 0xb326, 0x4ea5, {0x88, 0x2f, 0x2f, 0xf5, 0xba, 0xe0, 0x21, 0xdd}};
    case Kind::Volume: return id == Guid{0xbd7349f5, 0x14f1, 0x42e4, {0x9c, 0x79, 0x97, 0x23, 0x80, 0xdb, 0x40, 0xc0}};
    case Kind::Texture:
        return id == resource || id == base_texture ||
               id == Guid{0xe4cdd575, 0x2866, 0x4f01, {0xb1, 0x2e, 0x7e, 0xec, 0xe1, 0xec, 0x93, 0x58}};
    case Kind::CubeTexture:
        return id == resource || id == base_texture ||
               id == Guid{0x3ee5b968, 0x2aca, 0x4c34, {0x8b, 0xb5, 0x7e, 0x0c, 0x3d, 0x19, 0xb7, 0x50}};
    case Kind::VolumeTexture:
        return id == resource || id == base_texture ||
               id == Guid{0x4b8aaafa, 0x140f, 0x42ba, {0x91, 0x31, 0x59, 0x7e, 0xaf, 0xaa, 0x2e, 0xad}};
    case Kind::VertexBuffer:
        return id == resource || id == Guid{0x8aeeeac7, 0x05f9, 0x44d4, {0xb5, 0x91, 0x00, 0x0b, 0x0d, 0xf1, 0xcb, 0x95}};
    case Kind::IndexBuffer:
        return id == resource || id == Guid{0x0e689c9a, 0x053d, 0x44a0, {0x9d, 0x92, 0xdb, 0x0e, 0x3d, 0x75, 0x0f, 0x86}};
    default: return false;
    }
}

// Vtable layouts, as published for each interface.
constexpr Name unknown_methods[] = {"QueryInterface", "AddRef", "Release"};
constexpr Name direct3d_methods[] = {
    "RegisterSoftwareDevice", "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount", "EnumAdapterModes",
    "GetAdapterDisplayMode", "CheckDeviceType", "CheckDeviceFormat", "CheckDeviceMultiSampleType",
    "CheckDepthStencilMatch", "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice"
};
constexpr Name device_methods[] = {
    "TestCooperativeLevel", "GetAvailableTextureMem", "ResourceManagerDiscardBytes", "GetDirect3D", "GetDeviceCaps",
    "GetDisplayMode", "GetCreationParameters", "SetCursorProperties", "SetCursorPosition", "ShowCursor",
    "CreateAdditionalSwapChain", "Reset", "Present", "GetBackBuffer", "GetRasterStatus", "SetGammaRamp",
    "GetGammaRamp", "CreateTexture", "CreateVolumeTexture", "CreateCubeTexture", "CreateVertexBuffer",
    "CreateIndexBuffer", "CreateRenderTarget", "CreateDepthStencilSurface", "CreateImageSurface", "CopyRects",
    "UpdateTexture", "GetFrontBuffer", "SetRenderTarget", "GetRenderTarget", "GetDepthStencilSurface", "BeginScene",
    "EndScene", "Clear", "SetTransform", "GetTransform", "MultiplyTransform", "SetViewport", "GetViewport",
    "SetMaterial", "GetMaterial", "SetLight", "GetLight", "LightEnable", "GetLightEnable", "SetClipPlane",
    "GetClipPlane", "SetRenderState", "GetRenderState", "BeginStateBlock", "EndStateBlock", "ApplyStateBlock",
    "CaptureStateBlock", "DeleteStateBlock", "CreateStateBlock", "SetClipStatus", "GetClipStatus", "GetTexture",
    "SetTexture", "GetTextureStageState", "SetTextureStageState", "ValidateDevice", "GetInfo", "SetPaletteEntries",
    "GetPaletteEntries", "SetCurrentTexturePalette", "GetCurrentTexturePalette", "DrawPrimitive",
    "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP", "ProcessVertices", "CreateVertexShader",
    "SetVertexShader", "GetVertexShader", "DeleteVertexShader", "SetVertexShaderConstant", "GetVertexShaderConstant",
    "GetVertexShaderDeclaration", "GetVertexShaderFunction", "SetStreamSource", "GetStreamSource", "SetIndices",
    "GetIndices", "CreatePixelShader", "SetPixelShader", "GetPixelShader", "DeletePixelShader",
    "SetPixelShaderConstant", "GetPixelShaderConstant", "GetPixelShaderFunction", "DrawRectPatch", "DrawTriPatch",
    "DeletePatch"
};
constexpr Name swap_chain_methods[] = {"ChainPresent", "GetBackBuffer"};
constexpr Name resource_methods[] = {
    "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType"
};
// Surfaces and volumes are not resources in Direct3D 8.
constexpr Name surface_methods[] = {
    "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetContainer", "SurfaceDesc", "LockRect", "UnlockRect"
};
constexpr Name volume_methods[] = {
    "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetContainer", "VolumeDesc", "LockBox", "UnlockBox"
};
constexpr Name base_texture_methods[] = {"SetLOD", "GetLOD", "GetLevelCount"};
constexpr Name texture_methods[] = {"GetLevelDesc", "GetSurfaceLevel", "LevelLockRect", "LevelUnlockRect", "AddDirtyRect"};
constexpr Name volume_texture_methods[] = {"VolumeLevelDesc", "GetVolumeLevel", "LevelLockBox", "LevelUnlockBox", "AddDirtyBox"};
constexpr Name buffer_methods[] = {"Lock", "Unlock", "BufferDesc"};

std::vector<Name> methods(Kind kind) {
    std::vector<Name> out(std::begin(unknown_methods), std::end(unknown_methods));
    auto add = [&](auto& list) { out.insert(out.end(), std::begin(list), std::end(list)); };
    switch (kind) {
    case Kind::Direct3D: add(direct3d_methods); break;
    case Kind::Device: add(device_methods); break;
    case Kind::SwapChain: add(swap_chain_methods); break;
    case Kind::Surface: add(surface_methods); break;
    case Kind::Volume: add(volume_methods); break;
    case Kind::Texture: case Kind::CubeTexture: add(resource_methods); add(base_texture_methods); add(texture_methods); break;
    case Kind::VolumeTexture: add(resource_methods); add(base_texture_methods); add(volume_texture_methods); break;
    case Kind::VertexBuffer: case Kind::IndexBuffer: add(resource_methods); add(buffer_methods); break;
    default: break; // handles, never visible as interfaces
    }
    return out;
}

// Wire structures (Win64).
struct PresentParameters {
    Dword width, height, format, count, multisample, effect;
    Va window;
    Dword windowed, auto_depth, depth_format, flags, refresh, interval;
};
struct PresentParameters9 {
    Dword width, height, format, count, multisample, quality, effect, pad;
    Va window;
    Dword windowed, auto_depth, depth_format, flags, refresh, interval;
};
static_assert(sizeof(PresentParameters) == 56 && sizeof(PresentParameters9) == 64);
struct Element { std::uint16_t stream, offset; std::uint8_t type, method, usage, index; };

// Texture stage states that Direct3D 9 moved to samplers.
Dword sampler_state(Dword type) {
    switch (type) {
    case 13: case 14: return type - 12;            // ADDRESSU, ADDRESSV
    case 25: return 3;                             // ADDRESSW
    case 15: case 16: case 17: case 18: case 19: case 20: case 21: return type - 11;
    default: return 0;
    }
}

constexpr Dword version_mask = 0xffff0000, vertex_version = 0xfffe0000, pixel_version = 0xffff0000;

// The length in tokens of the shader 1.x instruction at `at`, or 0 at the end.
template<class Read>
std::size_t instruction_length(Read&& read, std::size_t at) {
    const Dword token = read(at), op = token & 0xffff;
    if (op == 0xffff) return 0;
    if (op == 0xfffe) return 1 + ((token >> 16) & 0x7fff);
    if (op == 81) return 6;                        // def
    std::size_t length = 1;
    while (read(at + length) & 0x80000000) ++length;
    return length;
}

struct VertexInput { unsigned reg; Element element; };
struct VertexDeclaration {
    std::vector<Dword> tokens;
    std::vector<VertexInput> inputs;
    std::vector<std::pair<Dword, std::vector<std::array<Dword,4>>>> constants;
};

struct Shader {
    std::vector<Dword> function, declaration;
    std::vector<std::pair<Dword, std::vector<std::array<Dword,4>>>> constants;
    Va elements{}, program{}; // core objects
};

struct DeviceData {
    std::map<Dword, Shader> vertex, pixel;
    std::map<Dword, Va> blocks;
    Dword next{0x41};          // odd, so a handle never looks like an FVF code
    Dword handle() { return next += 2; }
};

} // namespace

struct Runtime::Impl {
    Memory& memory;
    VirtualMemory& vm;
    d3d9::Runtime& core;
    std::map<Va, DeviceData> devices;

    Impl(Memory& m, VirtualMemory& v, d3d9::Runtime& c) : memory(m), vm(v), core(c) {
        core.front(d3d9::Api::D3D8, {"D3D8.", methods, accepts});
    }

    template<class... T> Va call(Name method, T... values) { return core.invoke(method, Args{Va(values)...}); }

    // The object a core getter returns, without keeping its reference.
    template<class... T> Va peek(Name method, T... values) {
        const auto out = core.scratch();
        memory.write(out, Va{});
        call(method, values..., out);
        const auto object = memory.read<Va>(out);
        if (object) call("Release", object);
        return object;
    }

    std::vector<Dword> read_function(Va function) {
        std::vector<Dword> tokens;
        auto read = [&](std::size_t i) {
            if (i >= 1u << 16) throw MemoryFault(function, 4, Read);
            if (tokens.size() <= i) {
                const auto start = tokens.size();
                tokens.resize(i + 1);
                memory.read(function + start * 4, tokens.data() + start, (i + 1 - start) * 4);
            }
            return tokens[i];
        };
        read(0);
        std::size_t at = 1;
        while (const auto length = instruction_length(read, at)) at += length;
        tokens.resize(at + 1);
        return tokens;
    }

    // ---- Vertex declarations -------------------------------------------

    std::optional<VertexDeclaration> read_declaration(Va address) {
        VertexDeclaration d;
        std::uint16_t stream = 0, offset = 0;
        auto next = [&] {
            d.tokens.push_back(memory.read<Dword>(address + d.tokens.size() * 4));
            return d.tokens.back();
        };
        while (d.tokens.size() < 4096) {
            const auto token = next();
            if (token == 0xffffffff) return d;
            switch (token >> 29) {
            case 0: break;                         // D3DVSD_NOP
            case 1:                                // D3DVSD_STREAM
                stream = token & 0xf;
                offset = 0;
                break;
            case 2: {                              // D3DVSD_REG or D3DVSD_SKIP
                const auto field = (token >> 16) & 0xf;
                if (token & 0x10000000) { offset = std::uint16_t(offset + field * 4); break; }
                constexpr std::uint8_t sizes[] = {4, 8, 12, 16, 4, 4, 4, 8};
                if (field > 7) return std::nullopt;
                d.inputs.push_back({token & 0x1f, {stream, offset, std::uint8_t(field), 0, 0, 0}});
                offset = std::uint16_t(offset + sizes[field]);
                break;
            }
            case 4: {                              // D3DVSD_CONST
                std::vector<std::array<Dword,4>> values((token >> 25) & 0xf);
                if (!values.empty()) {
                    memory.read(address + d.tokens.size() * 4, values.data(), values.size() * 16);
                    for (const auto& row : values) d.tokens.insert(d.tokens.end(), row.begin(), row.end());
                }
                d.constants.emplace_back(token & 0x7f, std::move(values));
                break;
            }
            default: break;                        // tessellator and extension tokens
            }
        }
        return std::nullopt;
    }

    // The fixed-function meaning of a register (D3DVSDE_*), or false.
    static bool fixed_function(unsigned reg, Element& e) {
        constexpr std::uint8_t position = 0, weight = 1, indices = 2, normal = 3, psize = 4, texcoord = 5, color = 10;
        const bool floats = e.type <= 3;
        e.index = 0;
        switch (reg) {
        case 0: e.usage = position; return e.type == 2;
        case 1: e.usage = weight; return floats;
        case 2: e.usage = indices; return e.type == 5;
        case 3: e.usage = normal; return e.type == 2;
        case 4: e.usage = psize; return e.type == 0;
        case 5: case 6: e.usage = color; e.index = std::uint8_t(reg - 5); return e.type == 4;
        default:
            if (reg > 14) return false;
            e.usage = texcoord;
            e.index = std::uint8_t(reg - 7);
            return floats;
        }
    }

    Va create_vertex_shader(Va device, DeviceData& d, Args& c) {
        const auto declaration = c.arg(1), function = c.arg(2), out = c.arg(3);
        if (!declaration || !out) return invalid_call;
        auto parsed = read_declaration(declaration);
        if (!parsed) return invalid_call;
        Shader shader;
        if (function) {
            shader.function = read_function(function);
            const auto version = shader.function[0];
            if (version != (vertex_version | 0x100) && version != (vertex_version | 0x101)) return invalid_call;
            if (check_registers(function, declaration, 256)) return invalid_call;
        }
        const auto scratch = core.scratch();
        auto put = [&](std::size_t i, auto value) { memory.write(scratch + 16 + i, value); };
        std::size_t used = 0;
        for (auto& [reg, e] : parsed->inputs) {
            if (function) {
                e.usage = 5;                       // matched to the shader by register number
                e.index = std::uint8_t(reg);
                if (reg > 15) return invalid_call;
            } else if (!fixed_function(reg, e)) return invalid_call;
            if (used + 2 * sizeof(Element) > 1024) return invalid_call;
            put(used, e);
            used += sizeof(Element);
        }
        put(used, Element{0xff, 0, 17, 0, 0, 0});
        if (auto r = call("CreateVertexDeclaration", device, scratch + 16, scratch); r != ok) return r;
        shader.elements = memory.read<Va>(scratch);
        if (function) {
            if (auto r = compile(device, shader, true, &*parsed); r != ok) {
                call("DeleteHandle", device, shader.elements);
                return r;
            }
        }
        shader.declaration = std::move(parsed->tokens);
        shader.constants = std::move(parsed->constants);
        const auto handle = d.handle();
        d.vertex.emplace(handle, std::move(shader));
        memory.write<Dword>(out, handle);
        return ok;
    }

    // Builds the core shader. A D3D8 vertex shader names its inputs only by
    // register, so declarations matching create_vertex_shader's are added.
    Va compile(Va device, Shader& shader, bool vertex, const VertexDeclaration* declaration) {
        std::vector<Dword> tokens;
        tokens.reserve(shader.function.size() + (declaration ? declaration->inputs.size() * 3 : 0));
        tokens.push_back(vertex ? vertex_version | 0x101 : shader.function[0]);
        if (declaration)
            for (const auto& input : declaration->inputs) {
                tokens.push_back(31);              // dcl_texcoord<reg> v<reg>
                tokens.push_back(0x80000005u | input.reg << 16);
                tokens.push_back(0x900f0000u | input.reg);
            }
        auto read = [&](std::size_t i) { return shader.function[i]; };
        for (std::size_t at = 1;;) {
            const auto length = instruction_length(read, at);
            const auto op = read(at) & 0xffff;
            if (vertex && op == 81 && (read(at + 1) & 0x7ff) > 255) return invalid_call;
            if (op != 31 && op != 0xfffe)
                tokens.insert(tokens.end(), shader.function.begin() + at, shader.function.begin() + at + std::max<std::size_t>(length, 1));
            if (!length) break;
            at += length;
        }
        const auto block = vm.allocate(tokens.size() * 4, false);
        if (!block) return 0x8007000e;
        memory.write(block, tokens.data(), tokens.size() * 4);
        const auto scratch = core.scratch();
        const auto r = call(vertex ? "CreateVertexShader" : "CreatePixelShader", device, block, scratch);
        vm.release(block);
        if (r == ok) shader.program = memory.read<Va>(scratch);
        return r;
    }

    Dword vertex_handle(Va device, DeviceData& d) {
        const auto elements = peek("GetVertexDeclaration", device);
        if (!elements) return 0;
        for (const auto& [handle, shader] : d.vertex) if (shader.elements == elements) return handle;
        const auto scratch = core.scratch();
        call("GetFVF", device, scratch);
        return memory.read<Dword>(scratch);
    }

    Dword pixel_handle(Va device, DeviceData& d) {
        const auto program = peek("GetPixelShader", device);
        if (program) for (const auto& [handle, shader] : d.pixel) if (shader.program == program) return handle;
        return 0;
    }

    Va set_vertex_shader(Va device, DeviceData& d, Dword handle) {
        if (!(handle & 1)) {
            call("SetVertexShader", device, 0);
            return handle ? call("SetFVF", device, handle) : call("SetVertexDeclaration", device, 0);
        }
        auto it = d.vertex.find(handle);
        if (it == d.vertex.end()) return invalid_call;
        auto& shader = it->second;
        call("SetVertexDeclaration", device, shader.elements);
        call("SetVertexShader", device, shader.program);
        const auto scratch = core.scratch();
        for (const auto& [first, rows] : shader.constants) {
            memory.write(scratch, rows.data(), rows.size() * 16);
            call("SetVertexShaderConstantF", device, first, scratch, rows.size());
        }
        return ok;
    }

    // ---- Structures ----------------------------------------------------

    // Runs `method` with a Direct3D 9 copy of the parameters at `params`.
    template<class Method> Va with_parameters(Va params, Method&& method) {
        if (!params) return invalid_call;
        auto p = memory.read<PresentParameters>(params);
        if (p.effect < 1 || p.effect > 4) return invalid_call;
        PresentParameters9 q{p.width, p.height, p.format, p.count, p.multisample, 0, std::min<Dword>(p.effect, 3), 0,
                             p.window, p.windowed, p.auto_depth, p.depth_format, p.flags, p.refresh, p.interval};
        const auto scratch = core.scratch();
        memory.write(scratch, q);
        const Va r = method(scratch);
        if (r != ok) return r;
        memory.write(params + 12, memory.read<PresentParameters9>(scratch).count);
        return r;
    }

    Va write_caps(Va out, Va result) {
        if (result != ok) return result;
        std::array<Dword,53> caps;                 // the shared prefix of D3DCAPS9
        memory.read(core.scratch(), caps.data(), sizeof caps);
        // Drop what only Direct3D 9 defines: automatic mipmaps, the blend
        // factor modes, sampling from shadow maps and two-sided stencils.
        caps[3] = (caps[3] | 0x80000) & ~0x40000000u; // D3DCAPS2_CANRENDERWINDOWED
        caps[4] = 0;
        caps[9] = (caps[9] | 0x4000) & 0x1fffff;   // D3DPRASTERCAPS_ZBIAS
        caps[11] &= 0x1fff;                        // SrcBlendCaps
        caps[12] &= 0x1fff;                        // DestBlendCaps
        caps[15] &= ~0x200000u;                    // TextureCaps
        caps[34] &= 0xff;                          // StencilCaps
        caps[39] &= ~0x100u;                       // VertexProcessingCaps
        caps[49] = vertex_version | 0x101;
        caps[51] = pixel_version | 0x104;
        memory.write(out, caps.data(), sizeof caps);
        return ok;
    }

    Va describe(Va object, Va out) {
        const auto o = core.describe(object);
        if (!o || !out) return invalid_call;
        if (o->kind == Kind::Volume)
            memory.write(out, std::array<Dword,8>{o->format, 2, o->usage, o->pool, o->size, o->width, o->height, o->depth});
        else memory.write(out, std::array<Dword,8>{o->format, 1, o->usage, o->pool, o->size, o->multisample, o->width, o->height});
        return ok;
    }

    Va read_back(const std::vector<Dword>& tokens, Va out, Va size) {
        if (!size) return invalid_call;
        const auto bytes = Dword(tokens.size() * 4);
        if (!out) { memory.write(size, bytes); return ok; }
        if (memory.read<Dword>(size) < bytes) return invalid_call;
        memory.write(out, tokens.data(), bytes);
        memory.write(size, bytes);
        return ok;
    }

    // ---- Methods -------------------------------------------------------

    Va direct3d_method(Name op, Va self, Args& c) {
        const auto adapter = Dword(c.arg(1));
        const auto scratch = core.scratch();
        if (op == "GetAdapterIdentifier") {
            // The Direct3D 9 structure adds a 32-byte device name in the middle.
            if (!c.arg(3)) return invalid_call;
            if (const auto r = call(op, self, adapter, Dword(c.arg(2)) & 2, scratch); r != ok) return r;
            std::array<std::byte,1104> id;
            memory.read(scratch, id.data(), id.size());
            memory.write(c.arg(3), id.data(), 1024);
            memory.write(c.arg(3) + 1024, id.data() + 1056, 48);
            return ok;
        }
        if (op == "GetAdapterModeCount")
            return call(op, self, adapter, X8R8G8B8) + call(op, self, adapter, R5G6B5);
        if (op == "EnumAdapterModes") {
            const auto index = Dword(c.arg(2)), first = Dword(call("GetAdapterModeCount", self, adapter, X8R8G8B8));
            return index < first ? call(op, self, adapter, X8R8G8B8, index, c.arg(3))
                                 : call(op, self, adapter, R5G6B5, index - first, c.arg(3));
        }
        if (op == "CheckDeviceType" && !Dword(c.arg(4))) return not_available;
        if (op == "CheckDeviceFormat" && (Dword(c.arg(5)) == 6 || Dword(c.arg(5)) == 7)) return invalid_call;
        if (op == "CheckDeviceMultiSampleType")
            return Dword(c.arg(3)) ? call(op, self, adapter, c.arg(2), c.arg(3), c.arg(4), c.arg(5), 0) : invalid_call;
        if (op == "GetDeviceCaps") {
            if (!c.arg(3)) return invalid_call;
            return write_caps(c.arg(3), call(op, self, adapter, c.arg(2), scratch));
        }
        if (op == "CreateDevice") {
            const auto out = c.arg(6);
            if (!out) return invalid_call;
            const auto r = with_parameters(c.arg(5), [&](Va params) {
                return call(op, self, adapter, c.arg(2), c.arg(3), c.arg(4), params, out);
            });
            if (r == ok) devices[memory.read<Va>(out)] = {};
            return r;
        }
        return core.invoke(op, c);
    }

    Va set_render_target(Va device, Va target, Va depth) {
        const auto t = core.describe(target ? target : peek("GetRenderTarget", device, 0));
        if (!t || t->kind != Kind::Surface) return invalid_call;
        if (depth) {
            const auto z = core.describe(depth);
            if (!z || !(z->usage & 2) || z->width < t->width || z->height < t->height) return invalid_call;
        }
        if (target) if (const auto r = call("SetRenderTarget", device, 0, target); r != ok) return r;
        return call("SetDepthStencilSurface", device, depth);
    }

    Va device_method(Name op, Va self, Args& c) {
        auto& d = devices[self];
        const auto scratch = core.scratch();
        const auto first = Dword(c.arg(1));
        if (op == "SetRenderState") {
            // D3DRS_ZBIAS pulls geometry closer in steps; D3D9 takes a depth offset.
            if (first == 47) call(op, self, 195, std::bit_cast<Dword>(-float(Dword(c.arg(2))) / 65536.f));
            return core.invoke(op, c);
        }
        if (op == "SetTextureStageState" || op == "GetTextureStageState") {
            const bool set = op.front() == 'S';
            if (const auto state = sampler_state(Dword(c.arg(2))))
                return call(set ? "SetSamplerState" : "GetSamplerState", self, first, state, c.arg(3));
            return core.invoke(op, c);
        }
        if (op == "SetStreamSource") return call(op, self, first, c.arg(2), 0, c.arg(3));
        if (op == "GetStreamSource") {
            if (!c.arg(3)) return invalid_call;
            return call(op, self, first, c.arg(2), scratch, c.arg(3));
        }
        if (op == "SetIndices") {
            const auto r = core.invoke(op, c);
            if (r == ok) call("SetBaseVertex", self, c.arg(2));
            return r;
        }
        if (op == "GetIndices") {
            if (!c.arg(2)) return invalid_call;
            memory.write<Dword>(c.arg(2), Dword(call("GetBaseVertex", self)));
            return core.invoke(op, c);
        }
        if (op == "DrawIndexedPrimitive")
            return call(op, self, first, call("GetBaseVertex", self), c.arg(2), c.arg(3), c.arg(4), c.arg(5));
        if (op == "SetVertexShader") return set_vertex_shader(self, d, first);
        if (op == "GetVertexShader" || op == "GetPixelShader") {
            if (!c.arg(1)) return invalid_call;
            memory.write<Dword>(c.arg(1), op == "GetVertexShader" ? vertex_handle(self, d) : pixel_handle(self, d));
            return ok;
        }
        if (op == "SetPixelShader") {
            if (!first) return call(op, self, 0);
            const auto it = d.pixel.find(first);
            return it == d.pixel.end() ? Va(invalid_call) : call(op, self, it->second.program);
        }
        if (op == "CreateVertexShader") return create_vertex_shader(self, d, c);
        if (op == "CreatePixelShader") {
            if (!c.arg(1) || !c.arg(2)) return invalid_call;
            Shader shader;
            shader.function = read_function(c.arg(1));
            const auto version = shader.function[0];
            if ((version & version_mask) != pixel_version || version < (pixel_version | 0x100) ||
                version > (pixel_version | 0x104)) return invalid_call;
            if (const auto r = compile(self, shader, false, nullptr); r != ok) return r;
            const auto handle = d.handle();
            d.pixel.emplace(handle, std::move(shader));
            memory.write<Dword>(c.arg(2), handle);
            return ok;
        }
        if (op == "DeleteVertexShader") {
            const auto it = d.vertex.find(first);
            if (it == d.vertex.end()) return invalid_call;
            if (vertex_handle(self, d) == first) set_vertex_shader(self, d, 0);
            call("DeleteHandle", self, it->second.elements);
            call("DeleteHandle", self, it->second.program);
            d.vertex.erase(it);
            return ok;
        }
        if (op == "DeletePixelShader") {
            const auto it = d.pixel.find(first);
            if (it == d.pixel.end()) return invalid_call;
            if (pixel_handle(self, d) == first) call("SetPixelShader", self, 0);
            call("DeleteHandle", self, it->second.program);
            d.pixel.erase(it);
            return ok;
        }
        if (op == "GetVertexShaderDeclaration" || op == "GetVertexShaderFunction") {
            const auto it = d.vertex.find(first);
            if (it == d.vertex.end()) return invalid_call;
            return read_back(op.ends_with("Function") ? it->second.function : it->second.declaration, c.arg(2), c.arg(3));
        }
        if (op == "GetPixelShaderFunction") {
            const auto it = d.pixel.find(first);
            return it == d.pixel.end() ? Va(invalid_call) : read_back(it->second.function, c.arg(2), c.arg(3));
        }
        if (op == "SetVertexShaderConstant") return core.invoke("SetVertexShaderConstantF", c);
        if (op == "GetVertexShaderConstant") return core.invoke("GetVertexShaderConstantF", c);
        if (op == "SetPixelShaderConstant") return core.invoke("SetPixelShaderConstantF", c);
        if (op == "GetPixelShaderConstant") return core.invoke("GetPixelShaderConstantF", c);
        if (op == "CreateStateBlock" || op == "EndStateBlock") {
            const bool create = op.front() == 'C';
            const auto out = c.arg(create ? 2 : 1);
            if (!out) return invalid_call;
            const auto r = create ? call(op, self, first, scratch) : call(op, self, scratch);
            if (r != ok) return r;
            const auto handle = d.handle();
            d.blocks[handle] = memory.read<Va>(scratch);
            memory.write<Dword>(out, handle);
            return ok;
        }
        if (op == "ApplyStateBlock" || op == "CaptureStateBlock" || op == "DeleteStateBlock") {
            if (!first && op == "ApplyStateBlock") return ok;
            const auto it = d.blocks.find(first);
            if (it == d.blocks.end()) return invalid_call;
            if (op == "ApplyStateBlock") return call("Apply", it->second);
            if (op == "CaptureStateBlock") return call("Capture", it->second);
            call("DeleteHandle", self, it->second);
            d.blocks.erase(it);
            return ok;
        }
        // Direct3D 8 refuses an unknown format before it clears the result.
        if (const auto format = op == "CreateTexture" ? 5 : op == "CreateVolumeTexture" ? 6 : op == "CreateCubeTexture" ? 4
                              : op == "CreateRenderTarget" || op == "CreateDepthStencilSurface" || op == "CreateImageSurface" ? 3 : 0;
            format && !Dword(c.arg(format))) return invalid_call;
        if (op == "SetRenderTarget") return set_render_target(self, c.arg(1), c.arg(2));
        if (op == "GetRenderTarget") return call(op, self, 0, c.arg(1));
        if (op == "CreateRenderTarget") return call(op, self, first, c.arg(2), c.arg(3), c.arg(4), 0, c.arg(5), c.arg(6), 0);
        if (op == "CreateDepthStencilSurface")
            return call(op, self, first, c.arg(2), c.arg(3), c.arg(4), 0, 0, c.arg(5), 0);
        if (op == "CreateImageSurface") return call("CreateOffscreenPlainSurface", self, first, c.arg(2), c.arg(3), 2, c.arg(4), 0);
        if (op == "GetFrontBuffer") return call("GetFrontBufferData", self, 0, c.arg(1));
        if (op == "GetBackBuffer") return call(op, self, 0, first, c.arg(2), c.arg(3));
        if (op == "GetDisplayMode" || op == "GetRasterStatus" || op == "GetGammaRamp") return call(op, self, 0, c.arg(1));
        if (op == "SetGammaRamp") return call(op, self, 0, first, c.arg(2));
        if (op == "GetDeviceCaps") {
            if (!c.arg(1)) return invalid_call;
            return write_caps(c.arg(1), call(op, self, scratch));
        }
        if (op == "Reset") return with_parameters(c.arg(1), [&](Va params) { return call(op, self, params); });
        if (op == "CreateAdditionalSwapChain")
            return with_parameters(c.arg(1), [&](Va params) { return call(op, self, params, c.arg(2)); });
        if (op == "ResourceManagerDiscardBytes") return call("EvictManagedResources", self);
        // Only the resource manager's statistics query exists on retail devices.
        if (op == "GetInfo") return first == 4 ? false_result : fail;
        return core.invoke(op, c);
    }

    Va method(Name op, Args& c) {
        const auto self = c.arg(0);
        const auto o = core.describe(self);
        if (!o) return invalid_call;
        if (op == "SurfaceDesc" || op == "VolumeDesc") return describe(self, c.arg(1));
        if (op == "GetLevelDesc" || op == "VolumeLevelDesc") {
            const bool volume = op.front() == 'V', cube = o->kind == Kind::CubeTexture;
            const auto level = cube ? peek("GetSurfaceLevel", self, 0, c.arg(1))
                                    : peek(volume ? "GetVolumeLevel" : "GetSurfaceLevel", self, c.arg(1));
            return level ? describe(level, c.arg(2)) : invalid_call;
        }
        if (op != "QueryInterface" && op != "AddRef" && op != "Release") {
            if (o->kind == Kind::Direct3D) return direct3d_method(op, self, c);
            if (o->kind == Kind::Device) return device_method(op, self, c);
        }
        const auto result = core.invoke(op, c);
        // The last reference may have been any object's: forget dead devices.
        if (op == "Release" && !result) std::erase_if(devices, [&](const auto& d) { return !core.describe(d.first); });
        return result;
    }

    // ---- Exports -------------------------------------------------------

    // ValidateVertexShader and ValidatePixelShader check version, declared
    // inputs and constant range against optional caps.
    Va validate(bool vertex, Args& c) {
        const auto function = c.arg(0), declaration = vertex ? c.arg(1) : 0, caps = c.arg(vertex ? 2 : 1);
        const bool verbose = Dword(c.arg(vertex ? 3 : 2));
        const auto errors = c.arg(vertex ? 4 : 3);
        if (!vertex && !function) return fail;
        const char* problem = nullptr;
        if (!function) problem = "Invalid shader pointer.\n";
        else {
            const auto version = memory.read<Dword>(function);
            const auto limit = caps ? memory.read<Dword>(caps + (vertex ? 196 : 204)) : 0;
            const auto constants = caps && vertex ? memory.read<Dword>(caps + 200) : 256;
            const Dword kind = vertex ? vertex_version : pixel_version;
            if ((version & version_mask) != kind || (version & 0xffff) < 0x100 || (version & 0xffff) > (vertex ? 0x101u : 0x104u))
                problem = "Unsupported shader version.\n";
            else if (caps && (version & 0xffff) > (limit & 0xffff)) problem = "Shader version exceeds the device caps.\n";
            else if (vertex) problem = check_registers(function, declaration, constants);
        }
        if (errors) {
            const std::string text = verbose && problem ? problem : "";
            const auto block = vm.allocate(text.size() + 1, true);
            memory.write(block, text.c_str(), text.size() + 1);
            memory.write(errors, block);
        }
        return problem ? fail : ok;
    }

    const char* check_registers(Va function, Va declaration, Dword constants) {
        const auto tokens = read_function(function);
        std::array<bool,32> declared{};
        if (declaration) {
            const auto d = read_declaration(declaration);
            if (!d) return "Invalid vertex declaration.\n";
            for (const auto& input : d->inputs) declared[input.reg] = true;
        }
        auto read = [&](std::size_t i) { return tokens[i]; };
        for (std::size_t at = 1; const auto length = instruction_length(read, at); at += length) {
            const auto op = read(at) & 0xffff;
            if (op == 0xfffe || op == 31 || op == 81) continue;
            for (std::size_t i = 1; i < length; ++i) {
                const auto token = read(at + i), type = (token >> 28) & 7, reg = token & 0x7ff;
                if (type == 1 && declaration && reg < 32 && !declared[reg]) return "Shader input is not declared.\n";
                if (type == 2 && reg >= constants) return "Constant register out of range.\n";
            }
        }
        return nullptr;
    }

    Va export_call(Name name, Args& c) {
        if (name == "Direct3DCreate8") return core.create_direct3d(d3d9::Api::D3D8);
        if (name == "ValidateVertexShader") return validate(true, c);
        if (name == "ValidatePixelShader") return validate(false, c);
        return 0; // DebugSetMute
    }
};

namespace {
constexpr Name export_names[] = {"DebugSetMute", "Direct3DCreate8", "ValidatePixelShader", "ValidateVertexShader"};
} // namespace

Runtime::Runtime(Memory& memory, VirtualMemory& vm, d3d9::Runtime& core) : impl_(std::make_unique<Impl>(memory, vm, core)) {}
Runtime::~Runtime() = default;

bool Runtime::exports(Name name) {
    return std::find(std::begin(export_names), std::end(export_names), name) != std::end(export_names);
}

Va Runtime::dispatch(Name name, Call& call) {
    Args args(call);
    try {
        return name.starts_with("D3D8.") ? impl_->method(name.substr(5), args) : impl_->export_call(name, args);
    } catch (const MemoryFault&) {
        return invalid_call;
    } catch (const std::bad_alloc&) {
        return 0x8007000e;
    }
}

} // namespace transmute::win64::d3d8
