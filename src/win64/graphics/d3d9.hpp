#pragma once

#include "win64/abi/call.hpp"
#include "win64/graphics/graphics.hpp"
#include "win64/graphics/metal.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace transmute::win64 {
class VirtualMemory;
}

// Built-in d3d9.dll: IDirect3D9(Ex), its device and resources, rendered by
// the same Metal queue, statistics and window presentation as D3D11. The
// device core also serves d3d8.dll and DirectDraw's immediate mode, which
// call its methods by name.
namespace transmute::win64::d3d9 {

struct Guid {
    std::uint32_t first;
    std::uint16_t second, third;
    std::array<std::uint8_t,8> last;
    bool operator==(const Guid&) const = default;
    bool operator<(const Guid& o) const { return std::memcmp(this, &o, sizeof(Guid)) < 0; }
};
static_assert(sizeof(Guid) == 16);

enum Kind : unsigned {
    Direct3D, Device, SwapChain, Surface, Texture, CubeTexture, VolumeTexture, Volume, VertexBuffer,
    IndexBuffer, DeclarationObject, VertexShader, PixelShader, StateBlock, Query, Validator, KindCount
};

// The interface family an object's vtable belongs to.
enum class Api : unsigned { D3D9, D3D8, Count };

// Arguments of one method, `this` first: a guest call, or values a front
// end passes on to the core.
class Args {
    Call* call_{};
    std::array<Va,12> values_{};

public:
    explicit Args(Call& call) : call_(&call) {}
    Args(std::initializer_list<Va> values) { std::copy(values.begin(), values.end(), values_.begin()); }
    Va arg(unsigned index) const { return call_ ? call_->arg(index) : values_.at(index); }
    template<class T> T fp(unsigned index) const {
        if (call_) return call_->fp<T>(index);
        T value;
        std::memcpy(&value, &values_.at(index), sizeof(T));
        return value;
    }
    template<class T> void return_float(T value) { if (call_) call_->return_float(value); }
};

// Another DLL's vtables over the core's objects. Methods are registered
// under `prefix` and reach that front end first.
struct Front {
    std::string_view prefix;
    std::function<std::vector<std::string_view>(Kind)> methods;
    std::function<bool(Kind, const Guid&)> accepts;
};

struct ObjectInfo {
    Kind kind{};
    Va device{}, container{};
    std::uint32_t format{}, usage{}, pool{}, width{}, height{}, depth{}, levels{}, size{}, fvf{}, multisample{};
};

struct Host {
    Memory& memory;
    VirtualMemory& vm;
    std::function<metal::Queue&()> queue;
    // A CPU-only device may have no Metal queue yet.
    std::function<void()> flush;
    std::function<Va(std::string_view)> register_service;
    std::function<bool(Va, unsigned&, unsigned&, bool, std::span<const std::byte>)> present;
    GraphicsStats& stats;
};

class Runtime {
public:
    explicit Runtime(Host host);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    static bool exports(std::string_view name);
    // Exports by name and COM methods as "D3D9.<method>".
    Va dispatch(std::string_view name, Call& call);
    std::size_t live() const;

    // The core for the front ends. Methods return their HRESULT or value.
    void front(Api api, Front front);
    Va create_direct3d(Api api);
    Va invoke(std::string_view method, Args args);
    std::optional<ObjectInfo> describe(Va object) const;
    // All depth values of a depth surface, row by row.
    std::vector<float> read_depth(Va surface);
    void write_depth(Va surface, std::span<const float> values);
    // Guest memory for structures handed to `invoke`, reused by every call.
    Va scratch();
    static constexpr std::size_t scratch_size = 4096;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::d3d9
