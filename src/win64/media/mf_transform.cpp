#include "win64/media/mf.hpp"
#include "win64/media/registry.hpp"

#include <algorithm>
#include <cstring>

// The registry of Media Foundation transforms and the objects that activate them.
namespace transmute::win64::media::mf {

// ---- Activation --------------------------------------------------------

Va Activate::ActivateObject(Context& x) {
    if (!x.arg(2)) return e_pointer;
    x.memory.write<Va>(x.arg(2), 0);
    if (!object) {
        Ptr made;
        if (const auto hr = create ? create(x, *this, made) : e_not_impl; failed(hr)) return hr;
        if (!object) object = std::move(made);
    }
    return Dword(x.invoke(object.get(), 0, x.arg(1), x.arg(2)));
}
Va Activate::ShutdownObject(Context& x) {
    const auto made = std::move(object);
    if (!made) return s_ok;
    if (const auto shutdown = x.query(made.get(), iid_shutdown)) x.invoke(shutdown.get(), 3);
    return s_ok;
}
Va Activate::DetachObject(Context&) { return object.reset(), s_ok; }

namespace {
constexpr Method activate_methods[] = {
    MEDIA_METHOD(Activate, ActivateObject), MEDIA_METHOD(Activate, ShutdownObject), MEDIA_METHOD(Activate, DetachObject),
};
} // namespace
constexpr Interface activate_type{"IMFActivate", iid_activate, &attributes_type, activate_methods};

// ---- The registry ------------------------------------------------------

namespace {

enum : Dword {
    flag_sync = 1, flag_async = 2, flag_hardware = 4, flag_field_of_use = 8, flag_local = 0x10, flag_transcode = 0x20,
    flag_sort = 0x40, flag_kinds = 0x2f,
};
constexpr Dword error_not_found = hresult(1168), error_no_file = hresult(2);

struct Local {
    TransformInfo info;
    Ptr factory; // or none, for a class
};
struct Registered : State {
    std::vector<std::shared_ptr<Local>> local;
};

constexpr std::u16string_view transforms = u"MediaFoundation\\Transforms", categories = u"MediaFoundation\\Transforms\\Categories";
std::u16string transform_path(const Guid& id) { return std::u16string(transforms) + u'\\' + guid_text(id, false); }
std::u16string category_path(const Guid& id) { return std::u16string(categories) + u'\\' + guid_text(id, false); }

std::vector<Byte> as_bytes(const std::vector<TypeInfo>& types) {
    std::vector<Byte> out(sizeof(TypeInfo) * types.size());
    if (!out.empty()) std::memcpy(out.data(), types.data(), out.size());
    return out;
}
std::vector<TypeInfo> read_types(Context& x, unsigned count, unsigned types) {
    return x.arg(types) ? read_array<TypeInfo>(x.memory, x.arg(types), x.u32(count)) : std::vector<TypeInfo>{};
}
std::vector<TypeInfo> read_types(const RegistryKey& key, std::u16string_view name) {
    const auto bytes = key.bytes(name);
    if (!bytes) return {};
    std::vector<TypeInfo> out(bytes->size() / sizeof(TypeInfo));
    if (!out.empty()) std::memcpy(out.data(), bytes->data(), sizeof(TypeInfo) * out.size());
    return out;
}

std::optional<TransformInfo> read_transform(Context& x, const Guid& id) {
    if (const auto key = RegistryKey::open(x, RegistryKey::classes, transform_path(id))) {
        TransformInfo info{id, {}, key.text(u"").value_or(u""), key.number(u"MFTFlags").value_or(flag_sync),
                           read_types(key, u"InputTypes"), read_types(key, u"OutputTypes")};
        if (!(info.flags & flag_kinds)) info.flags |= flag_sync;
        return info;
    }
    for (const auto& own : own_transforms())
        if (own.id == id) return own;
    return {};
}

bool takes(const std::vector<TypeInfo>& types, const TypeInfo* wanted) {
    if (!wanted) return true;
    const auto fits = [](const Guid& a, const Guid& b) { return a == b || a == null_guid || b == null_guid; };
    return std::ranges::any_of(types, [&](const TypeInfo& t) { return fits(t[0], (*wanted)[0]) && fits(t[1], (*wanted)[1]); });
}
bool wanted(const TransformInfo& info, Dword flags, const TypeInfo* input, const TypeInfo* output) {
    if (info.flags & flag_hardware ? !(flags & flag_hardware) : info.flags & flag_async ? !(flags & flag_async) : !(flags & flag_sync)) return false;
    if (info.flags & ~flags & (flag_field_of_use | flag_transcode)) return false;
    return takes(info.inputs, input) && takes(info.outputs, output);
}

std::vector<TransformInfo> registered(Context& x, const Guid& category, Dword flags, const TypeInfo* input, const TypeInfo* output) {
    std::vector<TransformInfo> out;
    for (const auto& name : RegistryKey::open(x, RegistryKey::classes, category_path(category)).keys())
        if (const auto id = parse_guid(name))
            if (auto info = read_transform(x, *id); info && wanted(*info, flags, input, output)) out.push_back(std::move(*info));
    for (const auto& own : own_transforms())
        if (own.category == category && wanted(own, flags, input, output) &&
            std::ranges::none_of(out, [&](const TransformInfo& i) { return i.id == own.id; }))
            out.push_back(own);
    return out;
}

Dword create_class(Context& x, const Guid& id, Ptr& out) {
    const Scratch s(x, 40);
    x.memory.write(s, id);
    x.memory.write(s + 16, iid_transform);
    const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", s, 0, 1, s + 16, s + 32));
    if (!failed(hr)) out = Ptr::take(x.memory.read<Va>(s + 32));
    return hr;
}

std::shared_ptr<Activate> make_activate(Context& x, const Guid& category, const TransformInfo& info, std::shared_ptr<Local> local = {}) {
    const auto a = x.core.make<Activate>();
    if (!local || !local->factory) a->items.set(mft_clsid, Value::id(info.id));
    a->items.set(mft_category, Value::id(category));
    a->items.set(mft_flags, info.flags);
    if (!info.name.empty()) a->items.set(mft_name, Value::string(info.name));
    if (!info.inputs.empty()) a->items.set(mft_input_types, Value::bytes(as_bytes(info.inputs)));
    if (!info.outputs.empty()) a->items.set(mft_output_types, Value::bytes(as_bytes(info.outputs)));
    if (!local) {
        // What was stored with it belongs to the activation object.
        if (const auto blob = RegistryKey::open(x, RegistryKey::classes, transform_path(info.id)).bytes(u"Attributes"); blob && !blob->empty()) {
            const Scratch s(x, blob->size());
            x.memory.write(s, blob->data(), blob->size());
            x.system("mfplat.dll", "MFInitAttributesFromBlob", a->pointer(activate_type), s, blob->size());
        }
    }
    a->create = [local](Context& x, Activate& self, Ptr& out) -> Dword {
        if (local && local->factory) {
            const Scratch s(x, 24);
            x.memory.write(s, iid_transform);
            const auto hr = Dword(x.invoke(local->factory.get(), 3, 0, s, s + 16));
            if (!failed(hr)) out = Ptr::take(x.memory.read<Va>(s + 16));
            return hr;
        }
        const auto id = self.items.id(mft_clsid);
        return id ? create_class(x, *id, out) : e_no_attribute;
    };
    return a;
}

Va register_transform(Context& x) {
    const auto id = x.id(0);
    if (!x.arg(2)) return e_invalid_arg;
    const auto key = RegistryKey::create(x, RegistryKey::classes, transform_path(id));
    if (!key) return e_access_denied;
    key.set(u"", x.text(x.arg(2), true));
    key.set(u"MFTFlags", x.u32(3));
    if (const auto t = read_types(x, 4, 5); !t.empty()) key.set(u"InputTypes", as_bytes(t));
    if (const auto t = read_types(x, 6, 7); !t.empty()) key.set(u"OutputTypes", as_bytes(t));
    if (const auto attributes = x.arg(8)) {
        const Scratch size(x, 8);
        if (const auto hr = Dword(x.system("mfplat.dll", "MFGetAttributesAsBlobSize", attributes, size)); failed(hr)) return hr;
        std::vector<Byte> blob(x.memory.read<Dword>(size));
        const Scratch s(x, blob.size() + 1);
        if (const auto hr = Dword(x.system("mfplat.dll", "MFGetAttributesAsBlob", attributes, s, blob.size())); failed(hr)) return hr;
        x.memory.read(s, blob.data(), blob.size());
        key.set(u"Attributes", blob);
    }
    return RegistryKey::create(x, RegistryKey::classes, category_path(x.id(1)) + u'\\' + guid_text(id, false)) ? s_ok : e_access_denied;
}

Va unregister_transform(Context& x) {
    const auto name = guid_text(x.id(0), false);
    for (const auto& c : RegistryKey::open(x, RegistryKey::classes, categories).keys())
        RegistryKey::erase(x, RegistryKey::classes, std::u16string(categories) + u'\\' + c + u'\\' + name);
    RegistryKey::erase(x, RegistryKey::classes, std::u16string(transforms) + u'\\' + name);
    return s_ok;
}

struct Wanted {
    std::optional<TypeInfo> in, out;
    Wanted(Context& x, unsigned first) {
        if (x.arg(first)) in = x.memory.read<TypeInfo>(x.arg(first));
        if (x.arg(first + 1)) out = x.memory.read<TypeInfo>(x.arg(first + 1));
    }
    const TypeInfo* input() const { return in ? &*in : nullptr; }
    const TypeInfo* output() const { return out ? &*out : nullptr; }
};

Va enum_transforms(Context& x) {
    if (!x.arg(5) || !x.arg(6)) return e_pointer;
    const Wanted types(x, 2);
    const auto found = registered(x, x.id(0), flag_sync, types.input(), types.output());
    Va list{};
    if (!found.empty()) {
        list = x.task_alloc(16 * found.size());
        for (std::size_t i = 0; i < found.size(); ++i) x.memory.write(list + 16 * i, found[i].id);
    }
    x.put(5, list);
    x.put(6, Dword(found.size()));
    return s_ok;
}

Va give_transforms(Context& x, unsigned out) {
    if (!x.arg(out) || !x.arg(out + 1)) return e_pointer;
    const Wanted types(x, 2);
    const auto found = find_transforms(x, x.id(0), x.u32(1), types.input(), types.output());
    Va list{};
    if (!found.empty()) {
        list = x.task_alloc(8 * found.size());
        for (std::size_t i = 0; i < found.size(); ++i) x.give(list + 8 * i, found[i], activate_type);
    }
    x.put(out, list);
    x.put(out + 1, Dword(found.size()));
    return s_ok;
}
Va enum_transforms_ex(Context& x) { return give_transforms(x, 4); }
Va enum_transforms_2(Context& x) { return give_transforms(x, 5); } // the attributes name an adapter for hardware ones

Va transform_info(Context& x) {
    const auto id = x.id(0);
    const auto info = read_transform(x, id);
    if (!info) return error_no_file;
    x.put(1, x.arg(1) ? x.task_string(info->name) : 0);
    const auto copy = [&](unsigned out, const std::vector<TypeInfo>& types) {
        Va list{};
        if (x.arg(out) && !types.empty()) {
            const auto bytes = as_bytes(types);
            x.memory.write(list = x.task_alloc(bytes.size()), bytes.data(), bytes.size());
        }
        x.put(out, list);
        x.put(out + 1, x.arg(out) ? Dword(types.size()) : 0);
    };
    copy(2, info->inputs);
    copy(4, info->outputs);
    if (x.arg(6)) {
        const auto a = x.core.make<PlainAttributes>();
        x.give(x.arg(6), a, attributes_type);
        if (const auto blob = RegistryKey::open(x, RegistryKey::classes, transform_path(id)).bytes(u"Attributes"); blob && !blob->empty()) {
            const Scratch s(x, blob->size());
            x.memory.write(s, blob->data(), blob->size());
            x.system("mfplat.dll", "MFInitAttributesFromBlob", a->pointer(attributes_type), s, blob->size());
        }
    }
    return s_ok;
}

// ---- Transforms of the process -----------------------------------------

std::shared_ptr<Local> read_local(Context& x) {
    auto l = std::make_shared<Local>();
    l->info.category = x.id(1);
    if (x.arg(2)) l->info.name = x.text(x.arg(2), true);
    l->info.flags = x.u32(3) & flag_kinds ? x.u32(3) : x.u32(3) | flag_sync;
    l->info.inputs = read_types(x, 4, 5);
    l->info.outputs = read_types(x, 6, 7);
    return l;
}
Va register_local(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    auto l = read_local(x);
    l->factory = Ptr::add(x, x.arg(0));
    auto& all = x.core.state<Registered>().local;
    std::erase_if(all, [&](const auto& o) { return o->factory && o->factory.get() == l->factory.get() && o->info.category == l->info.category; });
    all.push_back(std::move(l));
    return s_ok;
}
Va register_local_class(Context& x) {
    auto l = read_local(x);
    l->info.id = x.id(0);
    auto& all = x.core.state<Registered>().local;
    std::erase_if(all, [&](const auto& o) { return !o->factory && o->info.id == l->info.id && o->info.category == l->info.category; });
    all.push_back(std::move(l));
    return s_ok;
}
Va unregister_local(Context& x) {
    const auto factory = x.arg(0);
    const auto gone = std::erase_if(x.core.state<Registered>().local, [&](const auto& l) { return !factory || l->factory.get() == factory; });
    return gone || !factory ? s_ok : error_not_found;
}
Va unregister_local_class(Context& x) {
    const auto id = x.id(0);
    return std::erase_if(x.core.state<Registered>().local, [&](const auto& l) { return !l->factory && l->info.id == id; }) ? s_ok : error_not_found;
}

Va create_activate(Context& x) {
    if (!x.arg(0)) return e_pointer;
    const auto a = x.core.make<Activate>();
    a->create = [](Context& x, Activate& self, Ptr& out) -> Dword {
        const auto id = self.items.id(mft_clsid);
        return id ? create_class(x, *id, out) : e_no_attribute;
    };
    return x.give(x.arg(0), a, activate_type);
}

constexpr Name plat = "mfplat.dll";
constexpr Export exports[] = {
    {plat, "MFTRegister", register_transform}, {plat, "MFTUnregister", unregister_transform}, {plat, "MFTEnum", enum_transforms},
    {plat, "MFTEnumEx", enum_transforms_ex}, {plat, "MFTEnum2", enum_transforms_2}, {plat, "MFTGetInfo", transform_info},
    {plat, "MFTRegisterLocal", register_local}, {plat, "MFTRegisterLocalByCLSID", register_local_class},
    {plat, "MFTUnregisterLocal", unregister_local}, {plat, "MFTUnregisterLocalByCLSID", unregister_local_class},
    {plat, "MFCreateTransformActivate", create_activate},
};

} // namespace

std::vector<std::shared_ptr<Activate>> find_transforms(Context& x, const Guid& category, Dword flags, const TypeInfo* input, const TypeInfo* output) {
    if (!flags) flags = flag_sync | flag_local | flag_sort;
    std::vector<std::shared_ptr<Activate>> out;
    // Those of the process may replace what the system has.
    if (flags & flag_local)
        for (const auto locals = x.core.state<Registered>().local; const auto& l : locals)
            if (l->info.category == category && wanted(l->info, flags | flag_kinds, input, output)) out.push_back(make_activate(x, category, l->info, l));
    for (const auto& info : registered(x, category, flags, input, output)) out.push_back(make_activate(x, category, info));
    return out;
}

std::span<const TransformInfo> own_transforms() { return {}; }

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_transform_exports() { return mf::exports; }
} // namespace transmute::win64::media
