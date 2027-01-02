#include "win64/graphics/d3d10.hpp"

#include "win64/runtime/vm.hpp"

#include <bit>
#include <span>
#include <stdexcept>
#include <string>

namespace transmute::win64::d3d10 {
namespace {

using d3d9::Guid;
using Dword = std::uint32_t;
using Name = std::string_view;

constexpr Dword unsupported = 0x887a0004;
constexpr Dword level_10_0 = 0xa000, level_10_1 = 0xa100;
constexpr Name prefix = "D3D10.";

// Wire structures (Win64) that differ from Direct3D 11.
struct BufferDesc { Dword size, usage, bind, cpu, misc; };
struct Viewport { std::int32_t left, top; Dword width, height; float near_z, far_z; };

// Source, destination and operation, first for color and then for alpha.
using BlendFactors = std::array<Dword,6>;
struct BlendDesc {
    Dword coverage;
    std::array<Dword,8> enabled;
    BlendFactors factors;
    std::array<std::uint8_t,8> mask;
};
// D3D10_BLEND_DESC1 and D3D11_BLEND_DESC.
struct BlendTarget {
    Dword enabled;
    BlendFactors factors;
    std::uint8_t mask;
    std::array<std::uint8_t,3> pad;
    bool operator==(const BlendTarget&) const = default;
};
struct BlendDesc1 {
    Dword coverage, independent;
    std::array<BlendTarget,8> targets;
};
static_assert(sizeof(BufferDesc) == 20 && sizeof(Viewport) == 24 && sizeof(BlendDesc) == 68 && sizeof(BlendDesc1) == 264);

} // namespace

struct Runtime::Impl {
    struct Method {
        unsigned slot;
        Name name;
        Va (Impl::*run)(const Method&, Call&);
        unsigned arguments{}; // of a command, without `this`
        Name core{};          // the core's name, where it differs
    };

    Host host;
    Memory& memory;
    std::vector<Va> tables;
    Va scratch{};

    explicit Impl(Host h) : host(std::move(h)), memory(host.memory) {}

    // Guest memory for a structure that the core reads or writes. Every
    // method uses it for one at a time.
    Va block() {
        constexpr std::size_t size = 512;
        if (!scratch) scratch = host.vm.allocate(size, true);
        if (!scratch) throw std::bad_alloc();
        return scratch;
    }

    template<class T>
    Va place(const T& value) {
        static_assert(sizeof(T) <= 512);
        memory.write(block(), value);
        return scratch;
    }

    Va core(Name op, Call& c, std::initializer_list<Va> args) {
        Call nested(c, {args.begin(), args.size()});
        return host.core(op, nested);
    }

    Va context(Call& c) { return host.context(c.arg(0)); }

    void clear(Va out) { if (out) memory.write(out, Va{}); }

    // ---- Methods with the arguments of Direct3D 11 ----------------------

    Va object(const Method& m, Call& c) { return host.core(m.core.empty() ? m.name : m.core, c); }

    Va command(const Method& m, Call& c) {
        std::array<Va,9> args{context(c)};
        for (unsigned i = 1; i <= m.arguments; ++i) args[i] = c.arg(i);
        Call nested(c, std::span(args).first(m.arguments + 1));
        return host.core(m.name, nested);
    }

    // ---- Device ---------------------------------------------------------

    // Set or Get, without the class instances of Direct3D 11.
    Va shader(const Method& m, Call& c) { return core(m.name, c, {context(c), c.arg(1), 0, 0}); }

    Va clear_depth(const Method& m, Call& c) {
        const auto depth = std::bit_cast<Dword>(c.fp<float>(3));
        return core(m.name, c, {context(c), c.arg(1), c.arg(2), depth, c.arg(4)});
    }

    Va set_viewports(const Method& m, Call& c) {
        const auto count = Dword(c.arg(1));
        if (count == 1) {
            const auto in = memory.read<Viewport>(c.arg(2));
            // The range of Direct3D 11, where every integer is exact as a float.
            constexpr std::int32_t limit = 32768;
            if (in.left < -limit || in.left >= limit || in.top < -limit || in.top >= limit ||
                in.width > Dword(limit) || in.height > Dword(limit))
                throw std::runtime_error("D3D10 viewport out of range");
            place(metal::Viewport{float(in.left), float(in.top), float(in.width), float(in.height), in.near_z, in.far_z});
        }
        return core(m.name, c, {context(c), count, block()});
    }

    Va get_viewports(const Method& m, Call& c) {
        const auto out = c.arg(2);
        if (!out) return core(m.name, c, {context(c), c.arg(1), 0});
        std::array<metal::Viewport,16> bound{};
        std::array<Viewport,16> result{};
        const auto requested = std::min(memory.read<Dword>(c.arg(1)), Dword(bound.size()));
        const auto count = place(requested), items = count + 8;
        core(m.name, c, {context(c), count, items});
        memory.read(items, bound.data(), requested * sizeof(metal::Viewport));
        for (Dword i = 0; i < requested; ++i) {
            const auto& v = bound[i];
            result[i] = {std::int32_t(v.left), std::int32_t(v.top), Dword(v.width), Dword(v.height), v.near_z, v.far_z};
        }
        if (requested) memory.write(out, result.data(), requested * sizeof(Viewport));
        memory.write(c.arg(1), memory.read<Dword>(count));
        return 0;
    }

    Va create_buffer(const Method& m, Call& c) {
        clear(c.arg(3));
        Va desc{};
        if (c.arg(1)) {
            // Direct3D 11 reuses the flags for shared and GDI resources.
            const auto in = memory.read<BufferDesc>(c.arg(1));
            if (in.misc) return unsupported;
            desc = place(std::array<Dword,6>{in.size, in.usage, in.bind, in.cpu});
        }
        return core(m.name, c, {c.arg(0), desc, c.arg(2), c.arg(3)});
    }

    // Direct3D 11 inserted flags after the dimension.
    Va create_depth_view(const Method& m, Call& c) {
        clear(c.arg(3));
        Va desc{};
        if (c.arg(2)) {
            const auto in = memory.read<std::array<Dword,5>>(c.arg(2));
            desc = place(std::array<Dword,6>{in[0], in[1], 0, in[2], in[3], in[4]});
        }
        return core(m.name, c, {c.arg(0), c.arg(1), desc, c.arg(3)});
    }

    Va create_shader(const Method& m, Call& c) {
        return core(m.name, c, {c.arg(0), c.arg(1), c.arg(2), 0, c.arg(3)});
    }

    // One set of factors, but an enable and a write mask for each target.
    Va create_blend(const Method& m, Call& c) {
        clear(c.arg(2));
        Va desc{};
        if (c.arg(1)) {
            const auto in = memory.read<BlendDesc>(c.arg(1));
            BlendDesc1 expanded{in.coverage, 0, {}};
            for (unsigned i = 0; i < expanded.targets.size(); ++i) {
                auto& target = expanded.targets[i];
                target = {Dword(in.enabled[i] != 0), in.factors, in.mask[i], {}};
                if (target != expanded.targets[0]) expanded.independent = 1;
            }
            desc = place(expanded);
        }
        return core(m.name, c, {c.arg(0), desc, c.arg(2)});
    }

    Va create_blend1(const Method& m, Call& c) {
        clear(c.arg(2));
        if (c.arg(1) && memory.read<BlendDesc1>(c.arg(1)).independent &&
            core("GetFeatureLevel", c, {c.arg(0)}) < level_10_1) return unsupported;
        return object(m, c);
    }

    // ---- Children -------------------------------------------------------

    // The address, and for a texture also the row pitch.
    template<std::size_t Words>
    Va map(Call& c, Va index, Va mode, Va flags, Va out) {
        using Result = std::array<Dword,Words>;
        if (out) memory.write(out, Result{}); // a bad pointer leaves nothing mapped
        const auto status = core("Map", c, {context(c), c.arg(0), index, mode, flags, out ? block() : 0});
        if (!status) memory.write(out, memory.read<Result>(scratch));
        return status;
    }
    Va map_buffer(const Method&, Call& c) { return map<2>(c, 0, c.arg(1), c.arg(2), c.arg(3)); }
    Va map_texture(const Method&, Call& c) { return map<3>(c, c.arg(1), c.arg(2), c.arg(3), c.arg(4)); }
    Va unmap_buffer(const Method& m, Call& c) { return core(m.name, c, {context(c), c.arg(0), 0}); }
    Va unmap_texture(const Method& m, Call& c) { return core(m.name, c, {context(c), c.arg(0), c.arg(1)}); }

    Va query(const Method& m, Call& c) { return core(m.name, c, {context(c), c.arg(0)}); }
    Va query_data(const Method& m, Call& c) {
        return core(m.name, c, {context(c), c.arg(0), c.arg(1), c.arg(2), c.arg(3)});
    }

    Va buffer_desc(const Method& m, Call& c) {
        core(m.core, c, {c.arg(0), block()});
        memory.write(c.arg(1), memory.read<BufferDesc>(scratch));
        return 0;
    }

    Va depth_view_desc(const Method& m, Call& c) {
        core(m.core, c, {c.arg(0), block()});
        const auto desc = memory.read<std::array<Dword,6>>(scratch);
        memory.write(c.arg(1), std::array<Dword,5>{desc[0], desc[1], desc[3], desc[4], desc[5]});
        return 0;
    }

    Va blend_desc(const Method& m, Call& c) {
        core(m.core, c, {c.arg(0), block()});
        const auto desc = memory.read<BlendDesc1>(scratch);
        BlendDesc out{desc.coverage, {}, desc.targets[0].factors, {}};
        for (unsigned i = 0; i < desc.targets.size(); ++i) {
            const auto& target = desc.targets[desc.independent ? i : 0];
            out.enabled[i] = target.enabled;
            out.mask[i] = target.mask;
        }
        memory.write(c.arg(1), out);
        return 0;
    }

    // ---- Exports --------------------------------------------------------

    Va create_device(Name name, Call& c) {
        const bool newer = name.ends_with('1'), with_chain = name.find("SwapChain") != Name::npos;
        // D3D10CreateDevice1 takes a feature level before the SDK version.
        const unsigned next = newer ? 6 : 5;
        const auto adapter = c.arg(0);
        // Direct3D 11 counts from UNKNOWN, the type to use with an adapter.
        auto driver = Dword(c.arg(1));
        if (driver < 5 && (driver || !adapter)) ++driver;
        const bool sdk = Dword(c.arg(next - 1)) == (newer ? 0x20u : 29u);
        const auto level = place(newer ? Dword(c.arg(4)) : level_10_0);
        const std::array<Va,12> args{
            adapter, driver, c.arg(2), c.arg(3), level, 1, sdk ? 7u : 0u,
            with_chain ? c.arg(next) : 0, with_chain ? c.arg(next + 1) : 0, c.arg(with_chain ? next + 2 : next), 0, 0};
        Call nested(c, args);
        return host.create_device(nested);
    }
};

namespace {

using Impl = Runtime::Impl;
using Method = Impl::Method;

// Vtable layouts, as published for each interface.
constexpr Method unknown[] = {{0,"QueryInterface",&Impl::object}, {1,"AddRef",&Impl::object}, {2,"Release",&Impl::object}};
// ID3D10Device1 continues after slot 97.
constexpr Method device[] = {
    {3,"VSSetConstantBuffers",&Impl::command,3}, {4,"PSSetShaderResources",&Impl::command,3},
    {5,"PSSetShader",&Impl::shader}, {6,"PSSetSamplers",&Impl::command,3},
    {7,"VSSetShader",&Impl::shader}, {8,"DrawIndexed",&Impl::command,3},
    {9,"Draw",&Impl::command,2}, {10,"PSSetConstantBuffers",&Impl::command,3}, {11,"IASetInputLayout",&Impl::command,1},
    {12,"IASetVertexBuffers",&Impl::command,5}, {13,"IASetIndexBuffer",&Impl::command,3},
    {14,"DrawIndexedInstanced",&Impl::command,5}, {15,"DrawInstanced",&Impl::command,4},
    {16,"GSSetConstantBuffers",&Impl::command,3}, {17,"GSSetShader",&Impl::shader},
    {18,"IASetPrimitiveTopology",&Impl::command,1}, {19,"VSSetShaderResources",&Impl::command,3},
    {20,"VSSetSamplers",&Impl::command,3}, {21,"SetPredication",&Impl::command,2},
    {22,"GSSetShaderResources",&Impl::command,3}, {23,"GSSetSamplers",&Impl::command,3},
    {24,"OMSetRenderTargets",&Impl::command,3}, {25,"OMSetBlendState",&Impl::command,3},
    {26,"OMSetDepthStencilState",&Impl::command,2}, {29,"RSSetState",&Impl::command,1},
    {30,"RSSetViewports",&Impl::set_viewports}, {31,"RSSetScissorRects",&Impl::command,2},
    {32,"CopySubresourceRegion",&Impl::command,8}, {33,"CopyResource",&Impl::command,2},
    {34,"UpdateSubresource",&Impl::command,6}, {35,"ClearRenderTargetView",&Impl::command,2},
    {36,"ClearDepthStencilView",&Impl::clear_depth}, {37,"GenerateMips",&Impl::command,1},
    {39,"VSGetConstantBuffers",&Impl::command,3}, {40,"PSGetShaderResources",&Impl::command,3},
    {41,"PSGetShader",&Impl::shader}, {42,"PSGetSamplers",&Impl::command,3}, {43,"VSGetShader",&Impl::shader},
    {44,"PSGetConstantBuffers",&Impl::command,3}, {45,"IAGetInputLayout",&Impl::command,1},
    {46,"IAGetVertexBuffers",&Impl::command,5}, {47,"IAGetIndexBuffer",&Impl::command,3},
    {48,"GSGetConstantBuffers",&Impl::command,3}, {49,"GSGetShader",&Impl::shader},
    {50,"IAGetPrimitiveTopology",&Impl::command,1}, {51,"VSGetShaderResources",&Impl::command,3},
    {52,"VSGetSamplers",&Impl::command,3}, {53,"GetPredication",&Impl::command,2},
    {54,"GSGetShaderResources",&Impl::command,3}, {55,"GSGetSamplers",&Impl::command,3},
    {56,"OMGetRenderTargets",&Impl::command,3}, {57,"OMGetBlendState",&Impl::command,3},
    {58,"OMGetDepthStencilState",&Impl::command,2}, {60,"RSGetState",&Impl::command,1},
    {61,"RSGetViewports",&Impl::get_viewports}, {62,"RSGetScissorRects",&Impl::command,2},
    {63,"GetDeviceRemovedReason",&Impl::object}, {69,"ClearState",&Impl::command}, {70,"Flush",&Impl::command},
    {71,"CreateBuffer",&Impl::create_buffer}, {73,"CreateTexture2D",&Impl::object},
    {75,"CreateShaderResourceView",&Impl::object}, {76,"CreateRenderTargetView",&Impl::object},
    {77,"CreateDepthStencilView",&Impl::create_depth_view}, {78,"CreateInputLayout",&Impl::object},
    {79,"CreateVertexShader",&Impl::create_shader}, {82,"CreatePixelShader",&Impl::create_shader},
    {83,"CreateBlendState",&Impl::create_blend}, {84,"CreateDepthStencilState",&Impl::object},
    {85,"CreateRasterizerState",&Impl::object}, {86,"CreateSamplerState",&Impl::object},
    {87,"CreateQuery",&Impl::object}, {88,"CreatePredicate",&Impl::object}, {90,"CheckFormatSupport",&Impl::object},
    {91,"CheckMultisampleQualityLevels",&Impl::object}, {94,"GetCreationFlags",&Impl::object},
    {98,"CreateShaderResourceView1",&Impl::object,0,"CreateShaderResourceView"},
    {99,"CreateBlendState1",&Impl::create_blend1,0,"CreateBlendState"}, {100,"GetFeatureLevel",&Impl::object}
};
constexpr Method child[] = {{3,"GetDevice",&Impl::object}};
constexpr Method buffer[] = {
    {3,"GetDevice",&Impl::object}, {7,"GetType",&Impl::object,0,"ResourceType"}, {10,"Map",&Impl::map_buffer},
    {11,"Unmap",&Impl::unmap_buffer}, {12,"GetDesc",&Impl::buffer_desc,0,"BufferDescription"}
};
constexpr Method texture[] = {
    {3,"GetDevice",&Impl::object}, {7,"GetType",&Impl::object,0,"ResourceType"}, {10,"Map",&Impl::map_texture},
    {11,"Unmap",&Impl::unmap_texture}, {12,"GetDesc",&Impl::object,0,"TextureDescription"}
};
constexpr Method target_view[] = {
    {3,"GetDevice",&Impl::object}, {7,"GetResource",&Impl::object}, {8,"GetDesc",&Impl::object,0,"ViewDescription"}
};
constexpr Method depth_view[] = {
    {3,"GetDevice",&Impl::object}, {7,"GetResource",&Impl::object},
    {8,"GetDesc",&Impl::depth_view_desc,0,"DepthViewDescription"}
};
constexpr Method shader_view[] = {
    {3,"GetDevice",&Impl::object}, {7,"GetResource",&Impl::object},
    {8,"GetDesc",&Impl::object,0,"ShaderViewDescription"}, {9,"GetDesc1",&Impl::object,0,"ShaderViewDescription"}
};
constexpr Method blend_state[] = {
    {3,"GetDevice",&Impl::object}, {7,"GetDesc",&Impl::blend_desc,0,"BlendDescription"},
    {8,"GetDesc1",&Impl::object,0,"BlendDescription"}
};
constexpr Method depth_state[] = {{3,"GetDevice",&Impl::object}, {7,"GetDesc",&Impl::object,0,"DepthDescription"}};
constexpr Method raster_state[] = {{3,"GetDevice",&Impl::object}, {7,"GetDesc",&Impl::object,0,"RasterDescription"}};
constexpr Method sampler_state[] = {{3,"GetDevice",&Impl::object}, {7,"GetDesc",&Impl::object,0,"SamplerDescription"}};
constexpr Method query[] = {
    {3,"GetDevice",&Impl::object}, {7,"Begin",&Impl::query}, {8,"End",&Impl::query}, {9,"GetData",&Impl::query_data},
    {10,"GetDataSize",&Impl::object}, {11,"GetDesc",&Impl::object,0,"QueryDescription"}
};

constexpr Guid numbered(Dword first) { return {first, 0x342c, 0x4106, {0xa1,0x9f,0x4f,0x27,0x04,0xf6,0x89,0xf0}}; }
constexpr Guid iunknown{0, 0, 0, {0xc0,0,0,0,0,0,0,0x46}};
constexpr Guid device_child = numbered(0x9b7e4c00), resource = numbered(0x9b7e4c01);
constexpr Guid asynchronous = numbered(0x9b7e4c0d), query_id = numbered(0x9b7e4c0e);
constexpr Guid view_id{0xc902b03f, 0x60a7, 0x49ba, {0x99,0x36,0x2a,0x3a,0xb3,0x7a,0x7e,0x33}};
constexpr Guid pixel_shader{0x4968b601, 0x9d00, 0x4cde, {0x83,0x46,0x8e,0x7f,0x67,0x58,0x19,0xb6}};
constexpr Guid blend_id{0xedad8d19, 0x8a35, 0x4d6d, {0x85,0x66,0x2e,0xa2,0x76,0xcd,0xe1,0x61}};
constexpr Guid blend1_id{0xedad8d99, 0x8a35, 0x4d6d, {0x85,0x66,0x2e,0xa2,0x76,0xcd,0xe1,0x61}};
constexpr Guid depth_id{0x2b4b1cc8, 0xa4ad, 0x41f8, {0x83,0x22,0xca,0x86,0xfc,0x3e,0xc6,0x75}};
constexpr Guid raster_id{0xa2a07292, 0x89af, 0x4345, {0xbe,0x2e,0xc5,0x3d,0x9f,0xbb,0x6e,0x9f}};

// Methods without an entry in the lists are registered by interface and slot
// number, so that the dispatcher can identify a missing API.
struct Interface {
    Name name;
    unsigned slots;
    std::span<const Method> methods;
    std::array<Guid,4> ids; // besides IUnknown, null where unused
};
constexpr Interface interfaces[] = {
    {"Device", 101, device, {numbered(0x9b7e4c0f), numbered(0x9b7e4c8f)}},
    {"Buffer", 13, buffer, {numbered(0x9b7e4c02), resource, device_child}},
    {"Texture2D", 13, texture, {numbered(0x9b7e4c04), resource, device_child}},
    {"ShaderResourceView", 10, shader_view, {numbered(0x9b7e4c07), numbered(0x9b7e4c87), view_id, device_child}},
    {"RenderTargetView", 9, target_view, {numbered(0x9b7e4c08), view_id, device_child}},
    {"DepthStencilView", 9, depth_view, {numbered(0x9b7e4c09), view_id, device_child}},
    {"VertexShader", 7, child, {numbered(0x9b7e4c0a), device_child}},
    {"PixelShader", 7, child, {pixel_shader, device_child}},
    {"InputLayout", 7, child, {numbered(0x9b7e4c0b), device_child}},
    {"SamplerState", 8, sampler_state, {numbered(0x9b7e4c0c), device_child}},
    {"BlendState", 9, blend_state, {blend_id, blend1_id, device_child}},
    {"DepthStencilState", 8, depth_state, {depth_id, device_child}},
    {"RasterizerState", 8, raster_state, {raster_id, device_child}},
    {"Query", 12, query, {query_id, asynchronous, device_child}},
    {"Predicate", 12, query, {numbered(0x9b7e4c10), query_id, asynchronous, device_child}}
};

const Interface& interface_named(Name name) {
    const auto it = std::ranges::find(interfaces, name, &Interface::name);
    if (it == std::end(interfaces)) throw std::logic_error("no Direct3D 10 interface " + std::string(name));
    return *it;
}

constexpr Name export_names[] = {
    "D3D10CreateDevice", "D3D10CreateDevice1", "D3D10CreateDeviceAndSwapChain", "D3D10CreateDeviceAndSwapChain1"
};

} // namespace

Runtime::Runtime(Host host) : impl_(std::make_unique<Impl>(std::move(host))) {}
Runtime::~Runtime() = default;

bool Runtime::exports(Name name) { return std::ranges::find(export_names, name) != std::end(export_names); }

Name Runtime::owner(Name name) { return name.ends_with('1') ? "d3d10_1.dll" : "d3d10.dll"; }

bool Runtime::accepts(Name type, const Guid& id) {
    const auto& ids = interface_named(type).ids;
    return id == iunknown || (id != Guid{} && std::ranges::find(ids, id) != ids.end());
}

Va Runtime::vtable(Name type) {
    const auto& spec = interface_named(type);
    auto& impl = *impl_;
    impl.tables.resize(std::size(interfaces));
    auto& table = impl.tables[&spec - interfaces];
    if (table) return table;
    std::vector<Va> entries(spec.slots);
    const std::string named = std::string(prefix) + std::string(type) + ".";
    const std::string missing = "ID3D10" + std::string(type) + ".slot";
    for (const auto methods : {std::span<const Method>(unknown), spec.methods})
        for (const auto& m : methods)
            entries[m.slot] = impl.host.service("d3d10.dll", named + std::string(m.name));
    for (unsigned i = 0; i < entries.size(); ++i)
        if (!entries[i]) entries[i] = impl.host.service("d3d10.dll", missing + std::to_string(i));
    const auto address = impl.host.vm.allocate(entries.size() * sizeof(Va), true);
    if (!address) throw std::bad_alloc();
    impl.memory.write(address, entries.data(), entries.size() * sizeof(Va));
    return table = address;
}

Va Runtime::dispatch(Name name, Call& call) {
    if (!name.starts_with(prefix)) return impl_->create_device(name, call);
    name.remove_prefix(prefix.size());
    const auto dot = name.find('.');
    const auto op = name.substr(dot + 1);
    for (const auto methods : {std::span<const Method>(unknown), interface_named(name.substr(0, dot)).methods})
        if (const auto m = std::ranges::find(methods, op, &Method::name); m != methods.end())
            return ((*impl_).*(m->run))(*m, call);
    throw std::logic_error("no Direct3D 10 method " + std::string(name));
}

} // namespace transmute::win64::d3d10
