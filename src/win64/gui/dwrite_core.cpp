#include "win64/gui/dwrite_core.hpp"

#include <algorithm>
#include <charconv>
#include <utility>

namespace transmute::win64::dwrite {

Object::~Object() { host.forget(*this); }

void Object::unref() {
    if (--refs) return;
    ++pins; // stays while it reacts
    shown(false);
    if (!--pins && !refs) delete this;
}
void Object::unpin() {
    if (!--pins && !refs) delete this;
}

Host::~Host() {
    store.reset();
    for (auto& [address, entry] : objects) if (!entry.facet) vm.release(address);
    for (auto& [name, address] : tables) vm.release(address);
}

Va Host::table(const Facet& facet) {
    auto [it, fresh] = tables.try_emplace(std::string(facet.name));
    if (!fresh) return it->second;
    if (!service) throw Failure{unsupported};
    std::vector<Va> methods;
    for (unsigned i = 0; i < facet.slots; ++i)
        methods.push_back(service("DWrite." + std::string(facet.name) + '.' + std::to_string(i)));
    const auto address = allocate(methods.size() * 8);
    memory.write(address, methods.data(), methods.size() * 8);
    return it->second = address;
}

void Host::publish(Object& object) {
    std::vector<Va> heads;
    for (const auto& facet : object.type.facets) heads.push_back(table(facet));
    object.address = allocate(heads.size() * 8);
    memory.write(object.address, heads.data(), heads.size() * 8);
    for (unsigned i = 0; i < heads.size(); ++i) objects[object.address + 8 * i] = {&object, i};
}

void Host::forget(Object& object) {
    if (!object.address) return;
    for (unsigned i = 0; i < object.type.facets.size(); ++i) objects.erase(object.address + 8 * i);
    vm.release(std::exchange(object.address, 0));
}

void Host::drain(Call& c) {
    for (const auto& [name, handle] : std::exchange(later, {})) system(c, name, {handle});
    while (!dropped.empty()) {
        const auto address = dropped.back();
        dropped.pop_back();
        Com::invoke(c, address, 2, {});
    }
}

Va Host::dispatch(Name name, Call& c) {
    // DWrite.<facet>.<slot>
    const auto dot = name.rfind('.');
    unsigned slot{};
    const auto* end = name.data() + name.size();
    if (dot < 7 || std::from_chars(name.data() + dot + 1, end, slot).ptr != end) return invalid;
    const auto* entry = find(c.arg(0));
    if (!entry) return invalid;
    const auto facet = entry->facet;
    if (entry->object->type.facets[facet].name != name.substr(7, dot - 7)) return invalid;
    Pin<Object> object(entry->object);
    switch (slot) {
    case 0: {
        put(c, 2, Va{});
        if (!c.arg(1)) return bad_pointer;
        const auto id = memory.read<Guid>(c.arg(1));
        const auto match = std::ranges::find(object->type.ids, id, &Interface::id);
        if (id == unknown_id || match != object->type.ids.end()) {
            put(c, 2, object->address + 8 * (match != object->type.ids.end() ? match->facet : 0));
            object->ref();
            return ok;
        }
        return object->query(c, id, 2) ? ok : no_interface;
    }
    case 1: return object->ref();
    case 2:
        if (!object->refs) return 0;
        object->unref();
        return object->refs;
    default: return object->method(c, facet, slot);
    }
}

void Com::add(Call& c) const {
    if (auto* entry = host_->find(address_)) entry->object->ref();
    else invoke(c, address_, 1, {});
}

void Com::reset() {
    const auto address = std::exchange(address_, 0);
    if (!address) return;
    if (auto* entry = host_->find(address)) entry->object->unref();
    else host_->dropped.push_back(address);
}

Va Com::invoke(Call& c, Va object, unsigned slot, std::initializer_list<Va> args) {
    const auto target = c.memory.read<Va>(c.memory.read<Va>(object) + 8 * slot);
    std::vector<Va> all{object};
    all.insert(all.end(), args);
    return c.callback(target, all);
}

Va Com::invoke_fp(Call& c, Va object, unsigned slot, std::initializer_list<Va> args, unsigned single_mask) {
    const auto target = c.memory.read<Va>(c.memory.read<Va>(object) + 8 * slot);
    std::vector<Va> all{object};
    all.insert(all.end(), args);
    CallbackFp layout{};
    for (unsigned i = 0; i < 4; ++i) if (single_mask & (1u << i)) layout.slot_bytes[i] = 4;
    return c.callback_fp(target, all, layout);
}

Com query(Host& h, Call& c, Va object, const Guid& id) {
    Block block(h, 32);
    block.write(0, id);
    const auto hr = Word(Com::invoke(c, object, 0, {block, block + 16}));
    const auto out = block.read<Va>(16);
    return (hr & 0x80000000u) || !out ? Com() : Com(h, c, out, true);
}

Com Com::query(Call& c, const Guid& id) const {
    return address_ ? dwrite::query(*host_, c, address_, id) : Com();
}

} // namespace transmute::win64::dwrite
