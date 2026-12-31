#include "win64/gui/accessibility.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>

namespace transmute::win64::accessibility {
namespace {

using Word = std::uint32_t;

constexpr Word s_ok = 0, e_notimpl = 0x80004001u, e_pointer = 0x80004003u, e_fail = 0x80004005u;
constexpr Word e_invalidarg = 0x80070057u;

constexpr std::string_view names[]{
    "LresultFromObject", "ObjectFromLresult", "CreateStdAccessibleObject", "CreateStdAccessibleProxyW",
    "CreateStdAccessibleProxyA", "AccessibleObjectFromWindow"};

struct State {
    std::mutex lock;
    std::map<Va, Va> issued; // reference -> interface holding one reference
};
State& state() { // created on first use, not at launch
    static State value;
    return value;
}
Va next_reference = 1;

Va method(Call& c, Va object, int slot) {
    return c.memory.read<Va>(c.memory.read<Va>(object) + Va(slot) * 8);
}

Va query(Call& c, Va object, Va iid, Va out) {
    return c.callback(method(c, object, 0), std::array<Va, 3>{object, iid, out});
}

void release(Call& c, Va object) {
    c.callback(method(c, object, 2), std::array<Va, 1>{object});
}

// ObjectFromLresult: consumes the reference and returns the interface.
Va resolve(Call& c, Va reference, Va iid, Va out) {
    if (!out) return e_pointer;
    c.memory.write<Va>(out, 0);
    if (!iid) return e_invalidarg;
    Va object{};
    {
        auto& [lock, issued] = state();
        std::lock_guard guard(lock);
        auto it = issued.find(reference);
        if (it == issued.end()) return e_invalidarg;
        object = it->second;
        issued.erase(it);
    }
    const auto hr = Word(query(c, object, iid, out));
    release(c, object);
    return hr;
}

} // namespace

bool supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> dispatch(std::string_view name, Call& c, const Host& host) {
    if (!supports(name)) return std::nullopt;
    if (name == "LresultFromObject") {
        // (riid, wParam, punk): a positive LRESULT, or a failure HRESULT.
        if (!c.arg(0) || !c.arg(2)) return Va(std::int64_t(std::int32_t(e_invalidarg)));
        Va object{};
        const auto hr = Word(host.with_slot([&](Va slot) {
            c.memory.write<Va>(slot, 0);
            const auto result = query(c, c.arg(2), c.arg(0), slot);
            object = c.memory.read<Va>(slot);
            return result;
        }));
        if (hr != s_ok || !object) return Va(std::int64_t(std::int32_t(hr ? hr : e_fail)));
        auto& [lock, issued] = state();
        std::lock_guard guard(lock);
        const auto reference = next_reference++;
        if (next_reference > 0x7fffffff) next_reference = 1;
        issued[reference] = object;
        return reference;
    }
    if (name == "ObjectFromLresult") return resolve(c, c.arg(0), c.arg(1), c.arg(3));
    if (name == "AccessibleObjectFromWindow") {
        // (hwnd, object id, riid, ppv)
        if (!c.arg(3)) return e_pointer;
        c.memory.write<Va>(c.arg(3), 0);
        if (!c.arg(2)) return e_invalidarg;
        const auto id = Va(std::int64_t(std::int32_t(Word(c.arg(1)))));
        const auto answer = host.get_object(c.arg(0), id);
        if (!answer) return e_invalidarg;
        if (std::int64_t(*answer) > 0) return resolve(c, *answer, c.arg(2), c.arg(3));
        if (std::int64_t(*answer) < 0) return Word(*answer);
        return e_notimpl; // no standard proxy to fall back on
    }
    // CreateStdAccessibleObject(hwnd, id, riid, ppv) and the proxy forms
    // (hwnd, class, id, riid, ppv).
    const auto out = name == "CreateStdAccessibleObject" ? c.arg(3) : c.arg(4);
    if (!out) return e_pointer;
    c.memory.write<Va>(out, 0);
    return e_notimpl;
}

} // namespace transmute::win64::accessibility
