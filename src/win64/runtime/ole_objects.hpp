#pragma once

// COM objects that live in guest memory and are implemented by CoreOps
// services. An object is one block: a count, then for each interface its
// vtable pointer and the address of the block. The host keeps what else a
// class needs in its own map, keyed by the block.
#include "win64/runtime/service_util.hpp"

namespace transmute::win64::ole {

using Context = CoreOps::Context;
using Dword = std::uint32_t;
using Guid = std::array<std::uint8_t,16>;

constexpr Guid guid(std::uint32_t a, std::uint16_t b, std::uint16_t c, std::uint64_t d) {
    Guid out{};
    for (int i = 0; i < 4; ++i) out[i] = std::uint8_t(a >> 8*i);
    for (int i = 0; i < 2; ++i) out[4+i] = std::uint8_t(b >> 8*i), out[6+i] = std::uint8_t(c >> 8*i);
    for (int i = 0; i < 8; ++i) out[8+i] = std::uint8_t(d >> (56-8*i));
    return out;
}
constexpr std::uint64_t com_tail = 0xc000000000000046;
constexpr Guid iid_unknown = guid(0,0,0,com_tail), iid_dispatch = guid(0x20400,0,0,com_tail),
               iid_persist = guid(0x10c,0,0,com_tail), iid_persist_stream = guid(0x109,0,0,com_tail),
               iid_connection_points = guid(0xb196b284,0xbab4,0x101a,0xb69c00aa00341d07),
               iid_connection_point = guid(0xb196b286,0xbab4,0x101a,0xb69c00aa00341d07);

constexpr Dword ok = 0, no = 1, not_implemented = 0x80004001, no_interface = 0x80004002, bad_pointer = 0x80004003,
                failed = 0x80004005, unexpected = 0x8000ffff, no_memory = 0x8007000e, invalid = 0x80070057;
constexpr bool bad(Dword hr) { return hr >> 31; }

struct Interface {
    std::span<const Guid> ids;                  // the first interface also answers IUnknown
    std::span<const std::string_view> methods;  // after the three of IUnknown, names of CoreOps services
};
struct Class {
    std::string_view library;                   // the private library of the methods
    std::span<const Interface> interfaces;
    void (*destroy)(Context&, Va block);
};

// Methods are entries {library, "name"}; the base services come from here.
Va create(Context& x, const Class& type);       // one reference; 0 when memory runs out
inline Va face(Va block, unsigned index = 0) { return block+16+16*index; }
inline Va block_of(Context& x, Va object) { return x.m.read<Va>(object+8); }
inline Va self(Context& x) { return block_of(x,x.arg(0)); }
// Whether an interface pointer is the given interface of an object of that class.
bool is(Context& x, Va object, const Class& type, unsigned index = 0);
Dword query(Context& x, Va block, const Guid& id, Va out);
Dword add_ref(Context& x, Va block);
Dword release(Context& x, Va block);

// Calls through a guest interface.
template <class... Args> Dword call(Context& x, Va object, unsigned slot, Args... args) {
    const std::array<Va,1+sizeof...(Args)> list{object,Va(args)...};
    return Dword(x.c.callback(x.m.read<Va>(x.m.read<Va>(object)+8*slot),list));
}
inline Dword com_query(Context& x, Va object, const Guid& id, Va& out) {
    const auto block = CoreOps::scratch(x,32);
    x.m.write(block.address,id);
    x.m.write<Va>(block.address+16,0);
    const auto hr = call(x,object,0,block.address,block.address+16);
    out = bad(hr) ? 0 : x.m.read<Va>(block.address+16);
    return hr;
}
inline void com_add_ref(Context& x, Va object) { if (object) call(x,object,1); }
inline void com_release(Context& x, Va object) { if (object) call(x,object,2); }

// Task memory with a copy of a string; the callee's result in COM.
Va task_string(Context& x, std::u16string_view text);
inline void task_free(Context& x, Va block) { CoreOps::invoke(x,"ole32.dll","CoTaskMemFree",{block}); }

// Guest copies of host data that live as long as this object.
struct Local {
    Context& x;
    std::vector<decltype(CoreOps::scratch(std::declval<Context&>(),0))> held;
    explicit Local(Context& context) : x(context) {}
    Va bytes(const void* data, std::size_t size, std::size_t room = 0) {
        held.push_back(CoreOps::scratch(x,std::max<std::size_t>({size,room,8})));
        if (size) x.m.write(held.back().address,data,size);
        return held.back().address;
    }
    Va text(std::u16string_view value) {
        const auto data = service::encoded(value,true);
        return bytes(data.data(),data.size());
    }
    template <class T> Va value(const T& data) { return bytes(&data,sizeof(data)); }
    Va room(std::size_t size) { return bytes(nullptr,0,size); }
};

// Everything left in an IStream, or `size` bytes of it.
Dword read_stream(Context& x, Va stream, std::optional<std::size_t> size, service::Bytes& out);
Dword write_stream(Context& x, Va stream, std::span<const std::uint8_t> data);

// The connection points of an object. Sinks are the interface asked for.
struct Sinks {
    struct Sink { Dword cookie{}; Va object{}; };
    Dword next{};
    std::vector<Sink> list;
};
// A point for `id`, whose container is `owner`'s interface `container`. The
// sinks are kept by the host under (owner, id) until drop_points.
Va connection_point(Context& x, Va owner, unsigned container, const Guid& id);
std::vector<Va> sinks(Context& x, Va owner, const Guid& id); // borrowed
void drop_points(Context& x, Va owner);

} // namespace transmute::win64::ole
