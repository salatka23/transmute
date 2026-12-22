#include "win64/media/registry.hpp"

#include <algorithm>
#include <cstring>

// msdmo.dll: the registry of DirectX media objects and their media types.
namespace transmute::win64::media {
namespace {

using Type = std::array<Guid, 2>; // DMO_PARTIAL_MEDIATYPE

// Names, flags and types are values of a key per object. Categories list
// their objects as subkeys.
constexpr std::u16string_view objects = u"DirectShow\\MediaObjects", categories = u"DirectShow\\MediaObjects\\Categories";
std::u16string object_path(const Guid& id) { return std::u16string(objects) + u'\\' + guid_text(id, false); }
std::u16string category_path(const Guid& id) { return std::u16string(categories) + u'\\' + guid_text(id, false); }

std::span<const Byte> as_bytes(const std::vector<Type>& types) { return {reinterpret_cast<const Byte*>(types.data()), sizeof(Type) * types.size()}; }
std::vector<Type> read_types(const RegistryKey& key, std::u16string_view name) {
    const auto bytes = key.bytes(name);
    if (!bytes) return {};
    std::vector<Type> out(bytes->size() / sizeof(Type));
    if (!out.empty()) std::memcpy(out.data(), bytes->data(), sizeof(Type) * out.size());
    return out;
}
bool match(const std::vector<Type>& wanted, const std::vector<Type>& have) {
    const auto fits = [](const Guid& a, const Guid& b) { return a == b || a == null_guid || b == null_guid; };
    return wanted.empty() || std::ranges::any_of(wanted, [&](const Type& w) {
        return std::ranges::any_of(have, [&](const Type& h) { return fits(w[0], h[0]) && fits(w[1], h[1]); });
    });
}

Va DMORegister(Context& x) {
    const auto category = x.id(2);
    if (category == null_guid) return e_invalid_arg;
    const auto id = x.id(1);
    const auto object = RegistryKey::create(x, RegistryKey::classes, object_path(id));
    if (!object) return e_fail;
    object.set(u"", x.text(x.arg(0), true));
    if (x.u32(3) & 1) object.set(u"Keyed", Dword(1)); // DMO_REGISTERF_IS_KEYED
    if (x.u32(4)) object.set(u"InputTypes", as_bytes(read_array<Type>(x.memory, x.arg(5), x.u32(4))));
    if (x.u32(6)) object.set(u"OutputTypes", as_bytes(read_array<Type>(x.memory, x.arg(7), x.u32(6))));
    return RegistryKey::create(x, RegistryKey::classes, category_path(category) + u'\\' + guid_text(id, false)) ? s_ok : e_fail;
}

Va DMOUnregister(Context& x) {
    const auto name = guid_text(x.id(0), false);
    const auto category = x.id(1);
    bool found{}, listed{};
    for (const auto& c : RegistryKey::open(x, RegistryKey::classes, categories).keys()) {
        const auto path = std::u16string(categories) + u'\\' + c + u'\\' + name;
        if (category == null_guid || parse_guid(c) == category) found |= RegistryKey::erase(x, RegistryKey::classes, path);
        else listed |= bool(RegistryKey::open(x, RegistryKey::classes, path));
    }
    if (found && !listed) RegistryKey::erase(x, RegistryKey::classes, std::u16string(objects) + u'\\' + name);
    return found ? s_ok : s_false;
}

Va DMOGetName(Context& x) {
    const auto name = RegistryKey::open(x, RegistryKey::classes, object_path(x.id(0))).text(u"");
    if (!name || !x.arg(1)) return e_fail;
    put_text(x.memory, x.arg(1), 80, *name, true);
    return s_ok;
}

Va DMOGetTypes(Context& x) {
    const auto key = RegistryKey::open(x, RegistryKey::classes, object_path(x.id(0)));
    if (!key) return e_fail;
    const auto copy = [&](std::u16string_view name, unsigned first) {
        const auto types = read_types(key, name);
        const auto count = std::min<std::size_t>(types.size(), x.u32(first));
        x.memory.write(x.arg(first + 2), types.data(), count * sizeof(Type));
        x.put(first + 1, Dword(count));
    };
    copy(u"InputTypes", 1);
    copy(u"OutputTypes", 4);
    return s_ok;
}

struct EnumDmo : Object {
    std::vector<std::pair<Guid, std::u16string>> found;
    std::size_t at{};
    std::vector<const Interface*> interfaces() const override;

    Va Next(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto wanted = x.u32(1);
        if (wanted > 1 && !x.arg(4)) return e_invalid_arg;
        Dword count = 0;
        for (; count < wanted && at < found.size(); ++count, ++at) {
            x.memory.write(x.arg(2) + 16 * count, found[at].first);
            if (x.arg(3)) x.memory.write(x.arg(3) + 8 * count, x.task_string(found[at].second));
        }
        x.put(4, count);
        return count == wanted ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        const auto left = found.size() - at;
        at += std::min<std::size_t>(left, x.u32(1));
        return x.u32(1) <= left ? s_ok : s_false;
    }
    Va Reset(Context&) { return at = 0, s_ok; }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto copy = x.core.make<EnumDmo>();
        copy->found = found;
        copy->at = at;
        return x.give(x.arg(1), copy, *interfaces().front());
    }
};
constexpr Method enum_methods[] = {MEDIA_METHOD(EnumDmo, Next), MEDIA_METHOD(EnumDmo, Skip), MEDIA_METHOD(EnumDmo, Reset), MEDIA_METHOD(EnumDmo, Clone)};
constexpr Interface enum_type{"IEnumDMO", guid(0x2c3cd98a, 0x2bfa, 0x4a53, {0x9c, 0x27, 0x52, 0x49, 0xba, 0x64, 0xba, 0x0f}), nullptr, enum_methods};
std::vector<const Interface*> EnumDmo::interfaces() const { return {&enum_type}; }

Va DMOEnum(Context& x) {
    if (!x.arg(6)) return e_pointer;
    const auto category = x.id(0);
    const auto inputs = read_array<Type>(x.memory, x.arg(3), x.u32(2)), outputs = read_array<Type>(x.memory, x.arg(5), x.u32(4));
    const auto list = x.core.make<EnumDmo>();
    for (const auto& c : RegistryKey::open(x, RegistryKey::classes, categories).keys()) {
        if (category != null_guid && parse_guid(c) != category) continue;
        for (const auto& name : RegistryKey::open(x, RegistryKey::classes, std::u16string(categories) + u'\\' + c).keys()) {
            const auto id = parse_guid(name);
            if (!id || std::ranges::any_of(list->found, [&](const auto& f) { return f.first == *id; })) continue;
            const auto object = RegistryKey::open(x, RegistryKey::classes, object_path(*id));
            if (!object || (object.number(u"Keyed") && !(x.u32(1) & 1))) continue;
            if (match(inputs, read_types(object, u"InputTypes")) && match(outputs, read_types(object, u"OutputTypes")))
                list->found.emplace_back(*id, object.text(u"").value_or(u""));
        }
    }
    return x.give(x.arg(6), list, enum_type);
}

// ---- DMO_MEDIA_TYPE, which is AM_MEDIA_TYPE ----------------------------

enum : Dword { type_size = 88, unknown_at = 64, format_size_at = 72, format_at = 80 };

Va MoInitMediaType(Context& x) {
    if (!x.arg(0)) return e_pointer;
    x.put(0, std::array<Byte, type_size>{});
    if (const auto size = x.u32(1)) {
        x.memory.write(x.arg(0) + format_at, x.task_alloc(size));
        x.memory.write(x.arg(0) + format_size_at, size);
    }
    return s_ok;
}
Va free_type(Context& x, Va type) {
    if (!type) return e_pointer;
    x.task_free(x.memory.read<Va>(type + format_at));
    if (const auto unknown = x.memory.read<Va>(type + unknown_at)) x.release(unknown);
    x.memory.write(type + unknown_at, Va{});
    x.memory.write(type + format_size_at, Dword(0));
    x.memory.write(type + format_at, Va{});
    return s_ok;
}
Va MoFreeMediaType(Context& x) { return free_type(x, x.arg(0)); }
Va copy_type(Context& x, Va to, Va from) {
    if (!to || !from) return e_pointer;
    x.memory.write(to, x.memory.read<std::array<Byte, type_size>>(from));
    const auto size = x.memory.read<Dword>(from + format_size_at);
    const auto format = x.memory.read<Va>(from + format_at);
    Va copy{};
    if (size && format) {
        copy = x.task_alloc(size);
        const auto bytes = read_array<Byte>(x.memory, format, size);
        x.memory.write(copy, bytes.data(), size);
    }
    x.memory.write(to + format_at, copy);
    if (const auto unknown = x.memory.read<Va>(from + unknown_at)) x.add_ref(unknown);
    return s_ok;
}
Va MoCopyMediaType(Context& x) { return copy_type(x, x.arg(0), x.arg(1)); }
Va MoCreateMediaType(Context& x) {
    if (!x.arg(0)) return e_pointer;
    const auto type = x.task_alloc(type_size);
    x.memory.write(type, std::array<Byte, type_size>{});
    if (const auto size = x.u32(1)) {
        x.memory.write(type + format_at, x.task_alloc(size));
        x.memory.write(type + format_size_at, size);
    }
    x.put(0, type);
    return s_ok;
}
Va MoDeleteMediaType(Context& x) {
    if (!x.arg(0)) return e_pointer;
    free_type(x, x.arg(0));
    x.task_free(x.arg(0));
    return s_ok;
}
Va MoDuplicateMediaType(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_pointer;
    const auto type = x.task_alloc(type_size);
    copy_type(x, type, x.arg(1));
    x.put(0, type);
    return s_ok;
}

#define E(name) {"msdmo.dll", #name, name}
constexpr Export exports[] = {E(DMORegister), E(DMOUnregister), E(DMOEnum), E(DMOGetTypes), E(DMOGetName), E(MoInitMediaType), E(MoFreeMediaType),
                              E(MoCopyMediaType), E(MoCreateMediaType), E(MoDeleteMediaType), E(MoDuplicateMediaType)};
#undef E

} // namespace

std::span<const Export> dmo_exports() { return exports; }

} // namespace transmute::win64::media
