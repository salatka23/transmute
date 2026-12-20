#include "win64/graphics/graphics.hpp"

#include "win64/abi/call.hpp"
#include "win64/graphics/metal.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Name = std::string_view;
constexpr Dword invalid = 0x80070057, no_interface = 0x80004002, bad_pointer = 0x80004003;
constexpr Dword no_memory = 0x8007000e, unsupported = 0x887a0004, invalid_call = 0x887a0001;
constexpr Dword render_target = 0x20, shader_resource = 8, staging = 3;
constexpr Dword cpu_read = 0x20000, cpu_write = 0x10000;
constexpr Dword rgba8 = 28, bgra8 = 87, view_texture2d = 4;
constexpr Va texture_budget = 512ull << 20;

enum Kind : unsigned { Device, Context, Texture, View, KindCount };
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
constexpr Guid interfaces[KindCount] = {
    {0xdb6f6ddb,0xac77,0x4e88,{0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}},
    {0xc0bfa96c,0xe089,0x44fb,{0x8e,0xaf,0x26,0xf8,0x79,0x61,0x90,0xda}},
    {0x6f15aaf2,0xd208,0x4e89,{0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}},
    {0xdfdba067,0x0b8d,0x4865,{0x87,0x5b,0xd7,0xb4,0x51,0x6c,0xc1,0x64}}
};

struct Description {
    Dword width, height, mips, layers, format, samples, quality, usage, bind, cpu, misc;
    Va size() const { return Va{width} * height * 4; }
};
struct Mapping { Va address{}; Dword pitch{}, size{}; };
static_assert(sizeof(Guid) == 16 && sizeof(Description) == 44 && sizeof(Mapping) == 16);

struct Object {
    Kind kind{};
    Dword references{1};
    Va device{}, context{}, resource{};
    Dword level{}, flags{};
    Description desc{};
    metal::Image texture;
    Mapping mapping;
    Dword map_mode{};
};

// Vtables contain only guest service tokens. Unsupported entries keep their
// interface name and slot number so the dispatcher can identify a missing API.
struct Slot { unsigned index; Name name; };
constexpr Slot common[] = {{0,"QueryInterface"},{1,"AddRef"},{2,"Release"}};
constexpr Slot device[] = {
    {5,"CreateTexture2D"}, {9,"CreateRenderTargetView"}, {37,"GetFeatureLevel"},
    {38,"GetCreationFlags"}, {39,"GetDeviceRemovedReason"}, {40,"GetImmediateContext"}
};
constexpr Slot context[] = {
    {3,"GetDevice"}, {14,"Map"}, {15,"Unmap"}, {47,"CopyResource"}, {50,"ClearRenderTargetView"},
    {111,"Flush"}, {112,"GetType"}, {113,"GetContextFlags"}
};
constexpr Slot texture[] = {{3,"GetDevice"}, {7,"ResourceType"}, {10,"TextureDescription"}};
constexpr Slot view[] = {{3,"GetDevice"}, {7,"GetResource"}, {8,"ViewDescription"}};
struct Interface { Name name; unsigned count; std::span<const Slot> slots; };
constexpr Interface layout[KindCount] = {
    {"ID3D11Device",43,device}, {"ID3D11DeviceContext",115,context},
    {"ID3D11Texture2D",11,texture}, {"ID3D11RenderTargetView",9,view}
};

bool accepts(Kind kind, const Guid& id) {
    return id == unknown || id == interfaces[kind] || (kind != Device && id == child) ||
           (kind == Texture && id == resource) || (kind == View && id == base_view);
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
    mutable std::mutex mutex;
    RegisterService register_service;
    std::unique_ptr<metal::Queue> queue;
    std::array<Va, KindCount> tables{};
    std::map<Va, Object> objects;
    GraphicsStats stats;
    Va texture_bytes{};

    Impl(Memory& memory, VirtualMemory& vm) : memory(memory), vm(vm) {}

    Va allocate(std::size_t n) {
        const auto p = vm.allocate(n, true);
        if (!p) throw Failure{no_memory};
        return p;
    }

    Va vtable(Kind kind) {
        if (tables[kind]) return tables[kind];
        if (!register_service) throw std::runtime_error("D3D11 service registry unavailable");
        const auto& spec = layout[kind];
        std::vector<Va> entries(spec.count);
        auto add = [&](Slot slot) { entries[slot.index] = register_service("D3D11." + std::string(slot.name)); };
        for (auto slot : common) add(slot);
        for (auto slot : spec.slots) add(slot);
        for (unsigned i = 0; i < entries.size(); ++i) {
            if (!entries[i]) entries[i] = register_service(std::string(spec.name) + ".slot" + std::to_string(i));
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

    Va create(Kind kind, Va owner = 0, Va target = 0) {
        auto table = vtable(kind);
        auto p = allocate(sizeof(Va));
        try {
            memory.write(p, table);
            auto [it, inserted] = objects.try_emplace(p);
            if (!inserted) throw Failure{invalid};
            auto& o = it->second;
            o.kind = kind;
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

    Dword release(Va p) {
        auto& o = get(p);
        if (--o.references) return o.references;
        const auto owner = o.resource ? o.resource : o.device;
        if (o.kind == Context) get(o.device).context = 0;
        if (o.kind == Texture) texture_bytes -= o.desc.size();
        if (o.mapping.address) vm.release(o.mapping.address);
        objects.erase(p);
        vm.release(p);
        if (owner) release(owner);
        return 0;
    }

    Va immediate(Va d) {
        auto& object = get(d, Device);
        if (!object.context) object.context = create(Context, d);
        else ++get(object.context).references;
        return object.context;
    }

    Va factory(Call& c) {
        const auto out_device = c.arg(7), out_level = c.arg(8), out_context = c.arg(9);
        if (out_device) memory.write(out_device, Va{});
        if (out_context) memory.write(out_context, Va{});
        if (out_level) memory.write(out_level, 0u);
        if (Dword(c.arg(6)) != 7 || !Dword(c.arg(1)) || c.arg(0) || c.arg(2)) return invalid;
        const auto flags = Dword(c.arg(3));
        if (flags & 2) return 0x887a002d; // no native D3D debug layer
        if (Dword(c.arg(1)) != 1 || (flags & ~0x21u)) return unsupported;
        const auto level = feature_level(c);
        if (!queue) queue = std::make_unique<metal::Queue>();
        if (out_level) memory.write(out_level, level);
        if (!out_device && !out_context) return 0;
        const auto d = create(Device);
        auto& o = get(d);
        o.level = level;
        o.flags = flags;
        Va ctx{};
        try {
            if (out_context) {
                ctx = immediate(d);
                memory.write(out_context, ctx);
            }
            if (out_device) memory.write(out_device, d);
            else release(d);
        } catch (...) {
            if (ctx) release(ctx);
            release(d);
            throw;
        }
        return 0;
    }

    Va create_texture(Va d, Call& c) {
        const auto out = c.arg(3);
        if (out) memory.write(out, Va{});
        if (!c.arg(1)) return invalid;
        auto desc = memory.read<Description>(c.arg(1));
        if (!desc.width || !desc.height || desc.width > 16384 || desc.height > 16384 ||
            !desc.mips || !desc.layers || !desc.samples) return invalid;
        if (desc.mips != 1 || desc.layers != 1 || desc.samples != 1 || desc.quality || desc.misc ||
            (desc.format != rgba8 && desc.format != bgra8)) return unsupported;
        if (desc.usage == staging) {
            if (desc.bind || !desc.cpu || desc.cpu & ~(cpu_read | cpu_write)) return invalid;
        } else if (desc.usage != 0 || desc.cpu || (desc.bind & ~(render_target | shader_resource))) return unsupported;
        if (!out) return 1; // S_FALSE, descriptor validation without creation
        if (texture_bytes + desc.size() > texture_budget) return no_memory;
        auto format = desc.format == rgba8 ? metal::Format::Rgba8 : metal::Format::Bgra8;
        auto image = queue->texture(desc.width, desc.height, format, desc.bind & render_target);
        if (auto initial = c.arg(2)) {
            const auto source = memory.read<Va>(initial);
            const auto pitch = memory.read<Dword>(initial + 8);
            const auto row = desc.width * 4;
            if (!source || pitch < row) return invalid;
            std::vector<std::byte> data(desc.size());
            for (Va y = 0; y < desc.height; ++y)
                memory.read(source + y * pitch, data.data() + y * row, row);
            queue->upload(image, data, row);
        }
        const auto p = create(Texture, d);
        auto& o = get(p);
        o.desc = desc;
        o.texture = std::move(image);
        texture_bytes += desc.size();
        memory.write(out, p);
        return 0;
    }

    Va create_view(Va d, Call& c) {
        const auto out = c.arg(3);
        if (out) memory.write(out, Va{});
        const auto& target = get(c.arg(1), Texture, d);
        if (!(target.desc.bind & render_target)) return invalid;
        if (auto desc = c.arg(2)) {
            auto format = memory.read<Dword>(desc);
            if ((format && format != target.desc.format) || memory.read<Dword>(desc + 4) != view_texture2d ||
                memory.read<Dword>(desc + 8)) return invalid;
        }
        if (!out) return 1;
        memory.write(out, create(View, d, c.arg(1)));
        return 0;
    }

    Va map(Object& texture, Call& c) {
        const auto mode = Dword(c.arg(3)), flags = Dword(c.arg(4));
        const auto out = c.arg(5);
        const auto& desc = texture.desc;
        if (!out || desc.usage != staging || Dword(c.arg(2)) || mode < 1 || mode > 3 ||
            (flags & ~0x100000u) || (mode != 2 && !(desc.cpu & cpu_read)) ||
            (mode != 1 && !(desc.cpu & cpu_write))) return invalid;
        if (texture.mapping.address) return invalid_call;
        // Guest memory is isolated. Its pitch need not match physical Metal
        // storage and no returned pointer can alias Darwin memory.
        const auto pitch = (desc.width * 4 + 255) & ~255u;
        const auto size = pitch * desc.height;
        const auto ptr = allocate(size);
        try {
            if (mode != 2) {
                std::vector<std::byte> data(size);
                queue->read(texture.texture, data, pitch);
                memory.write(ptr, data.data(), size);
                stats.readback_bytes += desc.size();
            }
            Mapping mapped{ptr, pitch, size};
            memory.write(out, mapped);
            texture.mapping = mapped;
            texture.map_mode = mode;
        } catch (...) {
            vm.release(ptr);
            throw;
        }
        return 0;
    }

    void unmap(Object& texture) {
        auto& mapping = texture.mapping;
        if (!mapping.address) throw Failure{invalid_call};
        if (texture.map_mode != 1) {
            std::vector<std::byte> data(mapping.size);
            memory.read(mapping.address, data.data(), data.size());
            queue->upload(texture.texture, data, mapping.pitch);
        }
        vm.release(mapping.address);
        mapping = {};
    }

    Va commands(Name op, Object& ctx, Call& c) {
        if (op == "Flush" || op == "GetType" || op == "GetContextFlags") return 0;
        if (op == "ClearRenderTargetView") {
            auto& view = get(c.arg(1), View, ctx.device);
            auto& target = get(view.resource, Texture, ctx.device);
            auto color = memory.read<std::array<float, 4>>(c.arg(2));
            stats.metal_ns += queue->clear(target.texture, color);
            ++stats.metal_commands;
            return 0;
        }
        auto& dst = get(c.arg(1), Texture, ctx.device);
        if (op == "Map") return map(dst, c);
        if (op == "Unmap") {
            if (Dword(c.arg(2))) return invalid;
            unmap(dst);
            return 0;
        }
        if (op == "CopyResource") {
            auto& src = get(c.arg(2), Texture, ctx.device);
            if (src.mapping.address || dst.mapping.address || &src == &dst ||
                src.desc.width != dst.desc.width || src.desc.height != dst.desc.height ||
                src.desc.format != dst.desc.format) return invalid;
            stats.metal_ns += queue->copy(dst.texture, src.texture);
            ++stats.metal_commands;
            return 0;
        }
        return invalid;
    }

    Va method(Name op, Call& c) {
        const auto self = c.arg(0);
        auto& o = get(self);
        if (op == "Release") return release(self);
        if (op == "AddRef") return ++o.references;
        if (op == "QueryInterface") {
            if (!c.arg(2)) return bad_pointer;
            memory.write(c.arg(2), Va{});
            if (!accepts(o.kind, memory.read<Guid>(c.arg(1)))) return no_interface;
            memory.write(c.arg(2), self);
            ++o.references;
            return 0;
        }
        if (op == "GetDevice" || op == "GetResource") {
            const auto target = op == "GetDevice" ? o.device : o.resource;
            if (!target) return invalid;
            memory.write(c.arg(1), target);
            ++get(target).references;
            return 0;
        }
        if (o.kind == Device) {
            if (op == "GetFeatureLevel") return o.level;
            if (op == "GetCreationFlags") return o.flags;
            if (op == "GetDeviceRemovedReason") return 0;
            if (op == "CreateTexture2D") return create_texture(self, c);
            if (op == "CreateRenderTargetView") return create_view(self, c);
            if (op == "GetImmediateContext") {
                memory.write(c.arg(1), Va{});
                memory.write(c.arg(1), immediate(self));
                return 0;
            }
        }
        if (o.kind == Context) return commands(op, o, c);
        if (o.kind == Texture && op == "TextureDescription") memory.write(c.arg(1), o.desc);
        else if (o.kind == Texture && op == "ResourceType") memory.write(c.arg(1), 3u);
        else if (o.kind == View && op == "ViewDescription") {
            const auto format = get(o.resource, Texture).desc.format;
            memory.write(c.arg(1), std::array<Dword, 5>{format, view_texture2d, 0, 0, 0});
        } else return invalid;
        return 0;
    }
};

Graphics::Graphics(Memory& memory, VirtualMemory& vm) : impl_(std::make_unique<Impl>(memory, vm)) {}
Graphics::~Graphics() = default;

void Graphics::bind(RegisterService register_service) {
    std::lock_guard lock(impl_->mutex);
    impl_->register_service = std::move(register_service);
}

bool Graphics::supports(Name name) { return name == "D3D11CreateDevice"; }

std::optional<Va> Graphics::dispatch(Name name, Call& call) {
    if (!supports(name) && !name.starts_with("D3D11.")) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    try {
        if (supports(name)) return impl_->factory(call);
        return impl_->method(name.substr(6), call);
    } catch (const Failure& error) {
        return error.code;
    } catch (const MemoryFault&) {
        return bad_pointer;
    } catch (const std::bad_alloc&) {
        return no_memory;
    }
}

GraphicsStats Graphics::statistics() const {
    std::lock_guard lock(impl_->mutex);
    auto result = impl_->stats;
    result.live_objects = impl_->objects.size();
    return result;
}

} // namespace transmute::win64
