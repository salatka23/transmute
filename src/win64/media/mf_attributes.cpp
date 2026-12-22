#include "win64/media/mf.hpp"

#include <algorithm>
#include <cstring>

// Attribute stores, collections, property stores and events.
namespace transmute::win64::media::mf {

// ---- Variants ----------------------------------------------------------

Value Value::copy(Context& x) const {
    Value v;
    v.type = type;
    v.raw = raw;
    v.guid = guid;
    v.text = text;
    v.blob = blob;
    v.unknown = Ptr::add(x, unknown.get());
    return v;
}

bool Value::operator==(const Value& o) const {
    return type == o.type && raw == o.raw && guid == o.guid && text == o.text && blob == o.blob && unknown.get() == o.unknown.get();
}

Value read_variant(Context& x, Va address) {
    Value v;
    if (!address) return v;
    v.type = x.memory.read<Word>(address);
    const auto first = x.memory.read<Va>(address + 8);
    switch (v.type) {
    case vt_empty: break;
    case vt_ui4: v.raw[0] = Dword(first); break;
    case vt_ui8: case vt_r8: case vt_i8: v.raw[0] = first; break;
    case vt_clsid: if (first) v.guid = x.memory.read<Guid>(first); break;
    case vt_string: if (first) v.text = x.text(first, true); break;
    case vt_blob: v.blob = read_array<Byte>(x.memory, x.memory.read<Va>(address + 16), Dword(first)); break;
    case vt_unknown: v.unknown = Ptr::add(x, first); break;
    default: v.raw = {first, x.memory.read<Va>(address + 16)};
    }
    return v;
}

void write_variant(Context& x, Va address, const Value& v) {
    if (!address) return;
    std::array<Va, 3> out{v.type, v.raw[0], v.raw[1]};
    switch (v.type) {
    case vt_clsid:
        out[1] = x.task_alloc(16);
        x.memory.write(out[1], v.guid);
        break;
    case vt_string: out[1] = x.task_string(v.text); break;
    case vt_blob:
        out[1] = v.blob.size();
        out[2] = v.blob.empty() ? 0 : x.task_alloc(v.blob.size());
        x.memory.write(out[2], v.blob.data(), v.blob.size());
        break;
    case vt_unknown:
        out[1] = v.unknown.get();
        if (out[1]) x.add_ref(out[1]);
        break;
    default: break;
    }
    x.memory.write(address, out);
}

// ---- Items -------------------------------------------------------------

const Value* Items::find(const Guid& key) const {
    const auto it = std::ranges::find(list, key, [](const auto& i) -> const Guid& { return i.first; });
    return it == list.end() ? nullptr : &it->second;
}
void Items::set(const Guid& key, Value value) {
    if (auto* found = const_cast<Value*>(find(key))) *found = std::move(value);
    else list.emplace_back(key, std::move(value));
}
bool Items::erase(const Guid& key) {
    return std::erase_if(list, [&](const auto& i) { return i.first == key; });
}
std::optional<Dword> Items::u32(const Guid& key) const {
    const auto* v = find(key);
    return v && v->type == vt_ui4 ? std::optional(Dword(v->raw[0])) : std::nullopt;
}
std::optional<Va> Items::u64(const Guid& key) const {
    const auto* v = find(key);
    return v && v->type == vt_ui8 ? std::optional(v->raw[0]) : std::nullopt;
}
std::optional<Guid> Items::id(const Guid& key) const {
    const auto* v = find(key);
    return v && v->type == vt_clsid ? std::optional(v->guid) : std::nullopt;
}
const std::vector<Byte>* Items::blob(const Guid& key) const {
    const auto* v = find(key);
    return v && v->type == vt_blob ? &v->blob : nullptr;
}
Items Items::copy(Context& x) const {
    Items out;
    out.list.reserve(list.size());
    for (const auto& [key, value] : list) out.list.emplace_back(key, value.copy(x));
    return out;
}

Items read_items(Context& x, Va attributes) {
    if (!attributes) return {};
    if (const auto ours = x.core.as<Attributes>(attributes)) return ours->items.copy(x);
    Items out;
    Scratch cell(x, 48);
    x.invoke(attributes, 30, cell);
    const auto count = x.memory.read<Dword>(cell);
    for (Dword i = 0; i < count; ++i) {
        x.memory.write(cell, std::array<Va, 6>{});
        if (failed(Dword(x.invoke(attributes, 31, i, cell, cell + 16)))) break;
        out.set(x.memory.read<Guid>(cell), read_variant(x, cell + 16));
        x.system("ole32.dll", "PropVariantClear", cell + 16);
    }
    return out;
}

void store_items(Context& x, Va attributes, const Items& items) {
    if (const auto ours = x.core.as<Attributes>(attributes)) {
        ours->items = items.copy(x);
        return;
    }
    Scratch cell(x, 48);
    x.invoke(attributes, 20);
    for (const auto& [key, value] : items.list) {
        x.memory.write(cell, key);
        write_variant(x, cell + 16, value);
        x.invoke(attributes, 18, cell, cell + 16);
        x.system("ole32.dll", "PropVariantClear", cell + 16);
    }
}

// ---- IMFAttributes -----------------------------------------------------

namespace {

bool storable(Word type) {
    return type == vt_ui4 || type == vt_ui8 || type == vt_r8 || type == vt_clsid || type == vt_string || type == vt_blob || type == vt_unknown;
}

// Finds an item of one type for the typed getters.
Dword typed(const Attributes& a, Context& x, Word type, const Value*& out) {
    if (!x.arg(1)) return e_pointer;
    out = a.items.find(x.id(1));
    return !out ? e_no_attribute : out->type != type ? e_value_type : s_ok;
}

} // namespace

Va Attributes::GetItem(Context& x) {
    const auto* v = items.find(x.id(1));
    if (!v) return e_no_attribute;
    write_variant(x, x.arg(2), *v);
    return s_ok;
}
Va Attributes::GetItemType(Context& x) {
    const auto* v = items.find(x.id(1));
    if (!v) return e_no_attribute;
    return x.put(2, Dword(v->type)) ? s_ok : e_pointer;
}
Va Attributes::CompareItem(Context& x) {
    const auto* v = items.find(x.id(1));
    if (!x.arg(3)) return e_pointer;
    x.put(3, Dword(v && *v == read_variant(x, x.arg(2))));
    return s_ok;
}
Va Attributes::Compare(Context& x) {
    enum { ours, theirs, all, intersection, smaller };
    if (!x.arg(1)) return e_invalid_arg;
    const auto match = x.u32(2);
    if (match > smaller) return e_invalid_arg;
    const auto other = read_items(x, x.arg(1));
    const auto within = [](const Items& a, const Items& b) {
        return std::ranges::all_of(a.list, [&](const auto& i) {
            const auto* v = b.find(i.first);
            return v && *v == i.second;
        });
    };
    bool equal{};
    switch (match) {
    case ours: equal = within(items, other); break;
    case theirs: equal = within(other, items); break;
    case all: equal = items.list.size() == other.list.size() && within(items, other); break;
    case intersection:
        equal = std::ranges::all_of(items.list, [&](const auto& i) {
            const auto* v = other.find(i.first);
            return !v || *v == i.second;
        });
        break;
    default: equal = items.list.size() <= other.list.size() ? within(items, other) : within(other, items);
    }
    return x.put(3, Dword(equal)) ? s_ok : e_pointer;
}

Va Attributes::GetUINT32(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_ui4, v)) return hr;
    return x.put(2, Dword(v->raw[0])) ? s_ok : e_pointer;
}
Va Attributes::GetUINT64(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_ui8, v)) return hr;
    return x.put(2, v->raw[0]) ? s_ok : e_pointer;
}
Va Attributes::GetDouble(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_r8, v)) return hr;
    return x.put(2, v->raw[0]) ? s_ok : e_pointer;
}
Va Attributes::GetGUID(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_clsid, v)) return hr;
    return x.put(2, v->guid) ? s_ok : e_pointer;
}
Va Attributes::GetStringLength(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_string, v)) return hr;
    return x.put(2, Dword(v->text.size())) ? s_ok : e_pointer;
}
Va Attributes::GetString(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_string, v)) return hr;
    x.put(4, Dword(v->text.size()));
    if (x.u32(3) <= v->text.size()) return insufficient_buffer;
    put_text(x.memory, x.arg(2), x.u32(3), v->text, true);
    return s_ok;
}
Va Attributes::GetAllocatedString(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_string, v)) return hr;
    if (!x.arg(2)) return e_pointer;
    x.put(3, Dword(v->text.size()));
    x.put(2, x.task_string(v->text));
    return s_ok;
}
Va Attributes::GetBlobSize(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_blob, v)) return hr;
    return x.put(2, Dword(v->blob.size())) ? s_ok : e_pointer;
}
Va Attributes::GetBlob(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_blob, v)) return hr;
    x.put(4, Dword(v->blob.size()));
    if (x.u32(3) < v->blob.size()) return insufficient_buffer;
    x.memory.write(x.arg(2), v->blob.data(), v->blob.size());
    return s_ok;
}
Va Attributes::GetAllocatedBlob(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_blob, v)) return hr;
    if (!x.arg(2)) return e_pointer;
    const auto out = x.task_alloc(std::max<std::size_t>(1, v->blob.size()));
    x.memory.write(out, v->blob.data(), v->blob.size());
    x.put(2, out);
    x.put(3, Dword(v->blob.size()));
    return s_ok;
}
Va Attributes::GetUnknown(Context& x) {
    const Value* v;
    if (const auto hr = typed(*this, x, vt_unknown, v)) return hr;
    if (!v->unknown) return e_value_type;
    return Dword(x.invoke(v->unknown.get(), 0, x.arg(2), x.arg(3)));
}

Va Attributes::SetItem(Context& x) {
    auto value = read_variant(x, x.arg(2));
    const bool good = storable(value.type);
    items.set(x.id(1), good ? std::move(value) : Value{});
    changed();
    return good ? s_ok : e_value_type;
}
Va Attributes::DeleteItem(Context& x) {
    items.erase(x.id(1));
    changed();
    return s_ok;
}
Va Attributes::DeleteAllItems(Context&) {
    items = {};
    changed();
    return s_ok;
}
Va Attributes::SetUINT32(Context& x) {
    items.set(x.id(1), x.u32(2));
    changed();
    return s_ok;
}
Va Attributes::SetUINT64(Context& x) {
    items.set(x.id(1), Value::u64(x.arg(2)));
    changed();
    return s_ok;
}
Va Attributes::SetDouble(Context& x) {
    items.set(x.id(1), Value::real(x.call.fp<double>(2)));
    changed();
    return s_ok;
}
Va Attributes::SetGUID(Context& x) {
    items.set(x.id(1), Value::id(x.id(2)));
    changed();
    return s_ok;
}
Va Attributes::SetString(Context& x) {
    items.set(x.id(1), Value::string(x.text(x.arg(2), true)));
    changed();
    return s_ok;
}
Va Attributes::SetBlob(Context& x) {
    items.set(x.id(1), Value::bytes(read_array<Byte>(x.memory, x.arg(2), x.u32(3))));
    changed();
    return s_ok;
}
Va Attributes::SetUnknown(Context& x) {
    items.set(x.id(1), Value::object(Ptr::add(x, x.arg(2))));
    changed();
    return s_ok;
}
Va Attributes::LockStore(Context&) { return s_ok; } // every method is atomic already
Va Attributes::UnlockStore(Context&) { return s_ok; }
Va Attributes::GetCount(Context& x) { return x.put(1, Dword(items.list.size())) ? s_ok : e_pointer; }
Va Attributes::GetItemByIndex(Context& x) {
    if (x.u32(1) >= items.list.size()) return e_invalid_arg;
    const auto& [key, value] = items.list[x.u32(1)];
    x.put(2, key);
    write_variant(x, x.arg(3), value);
    return s_ok;
}
Va Attributes::CopyAllItems(Context& x) {
    if (!x.arg(1)) return e_pointer;
    store_items(x, x.arg(1), items);
    return s_ok;
}

constexpr Method attribute_methods[] = {
    MEDIA_METHOD(Attributes, GetItem), MEDIA_METHOD(Attributes, GetItemType), MEDIA_METHOD(Attributes, CompareItem),
    MEDIA_METHOD(Attributes, Compare), MEDIA_METHOD(Attributes, GetUINT32), MEDIA_METHOD(Attributes, GetUINT64),
    MEDIA_METHOD(Attributes, GetDouble), MEDIA_METHOD(Attributes, GetGUID), MEDIA_METHOD(Attributes, GetStringLength),
    MEDIA_METHOD(Attributes, GetString), MEDIA_METHOD(Attributes, GetAllocatedString), MEDIA_METHOD(Attributes, GetBlobSize),
    MEDIA_METHOD(Attributes, GetBlob), MEDIA_METHOD(Attributes, GetAllocatedBlob), MEDIA_METHOD(Attributes, GetUnknown),
    MEDIA_METHOD(Attributes, SetItem), MEDIA_METHOD(Attributes, DeleteItem), MEDIA_METHOD(Attributes, DeleteAllItems),
    MEDIA_METHOD(Attributes, SetUINT32), MEDIA_METHOD(Attributes, SetUINT64), MEDIA_METHOD(Attributes, SetDouble),
    MEDIA_METHOD(Attributes, SetGUID), MEDIA_METHOD(Attributes, SetString), MEDIA_METHOD(Attributes, SetBlob),
    MEDIA_METHOD(Attributes, SetUnknown), MEDIA_METHOD(Attributes, LockStore), MEDIA_METHOD(Attributes, UnlockStore),
    MEDIA_METHOD(Attributes, GetCount), MEDIA_METHOD(Attributes, GetItemByIndex), MEDIA_METHOD(Attributes, CopyAllItems)};
constexpr Interface attributes_type{"IMFAttributes", iid_attributes, nullptr, attribute_methods};

// ---- Events ------------------------------------------------------------

namespace {

struct Event : Object, Attributes {
    EventData data;
    std::vector<const Interface*> interfaces() const override;

    Va GetType(Context& x) { return x.put(1, data.type) ? s_ok : e_pointer; }
    Va GetExtendedType(Context& x) { return x.put(1, data.extended) ? s_ok : e_pointer; }
    Va GetStatus(Context& x) { return x.put(1, data.status) ? s_ok : e_pointer; }
    Va GetValue(Context& x) {
        if (!x.arg(1)) return e_pointer;
        write_variant(x, x.arg(1), data.value);
        return s_ok;
    }
};
constexpr Method event_methods[] = {MEDIA_METHOD(Event, GetType), MEDIA_METHOD(Event, GetExtendedType), MEDIA_METHOD(Event, GetStatus),
                                    MEDIA_METHOD(Event, GetValue)};
constexpr Interface event_type{"IMFMediaEvent", iid_media_event, &attributes_type, event_methods};
std::vector<const Interface*> Event::interfaces() const { return {&event_type}; }

// ---- Collections -------------------------------------------------------

struct Collection : Object {
    std::vector<Ptr> elements;
    std::vector<const Interface*> interfaces() const override;

    Va GetElementCount(Context& x) { return x.put(1, Dword(elements.size())) ? s_ok : e_pointer; }
    Va GetElement(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) >= elements.size()) return e_invalid_arg;
        const auto element = elements[x.u32(1)].get();
        x.put(2, element);
        if (!element) return e_unexpected;
        x.add_ref(element);
        return s_ok;
    }
    Va AddElement(Context& x) {
        elements.push_back(Ptr::add(x, x.arg(1)));
        return s_ok;
    }
    Va RemoveElement(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) >= elements.size()) return e_invalid_arg;
        x.put(2, elements[x.u32(1)].detach());
        elements.erase(elements.begin() + x.u32(1));
        return s_ok;
    }
    Va InsertElementAt(Context& x) {
        if (x.u32(1) >= 1u << 20) return e_out_of_memory;
        auto element = Ptr::add(x, x.arg(2));
        if (x.u32(1) >= elements.size()) elements.resize(x.u32(1) + 1);
        else elements.emplace(elements.begin() + x.u32(1));
        elements[x.u32(1)] = std::move(element);
        return s_ok;
    }
    Va RemoveAllElements(Context&) {
        elements.clear();
        return s_ok;
    }
};
constexpr Method collection_methods[] = {
    MEDIA_METHOD(Collection, GetElementCount), MEDIA_METHOD(Collection, GetElement), MEDIA_METHOD(Collection, AddElement),
    MEDIA_METHOD(Collection, RemoveElement), MEDIA_METHOD(Collection, InsertElementAt), MEDIA_METHOD(Collection, RemoveAllElements)};
constexpr Interface collection_type{"IMFCollection", iid_collection, nullptr, collection_methods};
std::vector<const Interface*> Collection::interfaces() const { return {&collection_type}; }

} // namespace

// ---- Property stores ---------------------------------------------------

namespace {
auto entry(PropertyStore& s, const PropertyStore::Key& key) {
    return std::ranges::find(s.values, key, [](const auto& v) -> const PropertyStore::Key& { return v.first; });
}
} // namespace
Va PropertyStore::GetCount(Context& x) { return x.put(1, Dword(values.size())) ? s_ok : e_invalid_arg; }
Va PropertyStore::GetAt(Context& x) {
    if (x.u32(1) >= values.size() || !x.arg(2)) return e_invalid_arg;
    x.put(2, values[x.u32(1)].first);
    return s_ok;
}
Va PropertyStore::GetValue(Context& x) {
    if (!x.arg(2)) return e_invalid_arg;
    if (!x.arg(1)) return s_false;
    const auto it = entry(*this, x.memory.read<Key>(x.arg(1)));
    if (it == values.end()) return s_false;
    write_variant(x, x.arg(2), it->second);
    return s_ok;
}
Va PropertyStore::SetValue(Context& x) {
    const auto key = x.memory.read<Key>(x.arg(1));
    auto value = read_variant(x, x.arg(2));
    if (const auto it = entry(*this, key); it != values.end()) it->second = std::move(value);
    else values.emplace_back(key, std::move(value));
    return s_ok;
}
constexpr Method property_methods[] = {MEDIA_METHOD(PropertyStore, GetCount), MEDIA_METHOD(PropertyStore, GetAt),
                                       MEDIA_METHOD(PropertyStore, GetValue), MEDIA_METHOD(PropertyStore, SetValue), MEDIA_MISSING(Commit)};
constexpr Interface plain_store_type{"IPropertyStore", iid_property_store, nullptr, property_methods};

namespace {

// ---- Exports -----------------------------------------------------------

Va create_attributes(Context& x) {
    if (!x.arg(0)) return e_pointer;
    return x.give(x.arg(0), x.core.make<PlainAttributes>(), attributes_type);
}
Va create_collection(Context& x) {
    if (!x.arg(0)) return e_pointer;
    return x.give(x.arg(0), x.core.make<Collection>(), collection_type);
}
Va create_property_store(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    return x.give(x.arg(0), x.core.make<PropertyStore>(), plain_store_type);
}
Va create_media_event(Context& x) {
    if (!x.arg(4)) return e_pointer;
    x.put(4, make_event(x, {x.u32(0), x.arg(1) ? x.id(1) : null_guid, x.u32(2), read_variant(x, x.arg(3))}).detach());
    return s_ok;
}

// The blob is private to MFGetAttributesAsBlob and MFInitAttributesFromBlob:
// a mark, the number of items, then key, type, size and bytes of each.
constexpr Dword blob_mark = fourcc('T', 'M', 'A', '1');
struct Writer {
    std::vector<Byte> out;
    void bytes(const void* p, std::size_t n) { out.insert(out.end(), static_cast<const Byte*>(p), static_cast<const Byte*>(p) + n); }
    template<class T> void put(const T& v) { bytes(&v, sizeof v); }
};
std::vector<Byte> serialize(const Items& items) {
    Writer w;
    w.put(blob_mark);
    w.put(Dword(std::ranges::count_if(items.list, [](const auto& i) { return i.second.type != vt_unknown && i.second.type != vt_empty; })));
    for (const auto& [key, v] : items.list) {
        if (v.type == vt_unknown || v.type == vt_empty) continue; // objects cannot be stored
        w.put(key);
        w.put(Dword(v.type));
        const auto put = [&](const void* p, std::size_t n) {
            w.put(Dword(n));
            w.bytes(p, n);
        };
        if (v.type == vt_clsid) put(v.guid.data(), 16);
        else if (v.type == vt_string) put(v.text.data(), 2 * v.text.size());
        else if (v.type == vt_blob) put(v.blob.data(), v.blob.size());
        else put(v.raw.data(), 8);
    }
    return w.out;
}
std::optional<Items> deserialize(std::span<const Byte> in) {
    std::size_t at = 0;
    const auto take = [&](void* out, std::size_t n) {
        if (in.size() - at < n) return false;
        if (n) std::memcpy(out, in.data() + at, n);
        at += n;
        return true;
    };
    Dword mark, count;
    if (!take(&mark, 4) || mark != blob_mark || !take(&count, 4)) return {};
    Items items;
    while (count--) {
        Guid key;
        Dword type, size;
        if (!take(&key, 16) || !take(&type, 4) || !take(&size, 4) || in.size() - at < size) return {};
        Value v;
        v.type = Word(type);
        if (type == vt_clsid) { if (size != 16 || !take(&v.guid, 16)) return {}; }
        else if (type == vt_string) { v.text.resize(size / 2); if (size % 2 || !take(v.text.data(), size)) return {}; }
        else if (type == vt_blob) { v.blob.resize(size); take(v.blob.data(), size); }
        else if (!storable(v.type) || type == vt_unknown || size != 8 || !take(v.raw.data(), 8)) return {};
        items.set(key, std::move(v));
    }
    return items;
}

Va blob_size(Context& x) {
    return x.put(1, Dword(serialize(read_items(x, x.arg(0))).size())) ? s_ok : e_pointer;
}
Va to_blob(Context& x) {
    const auto blob = serialize(read_items(x, x.arg(0)));
    if (x.u32(2) < blob.size()) return e_buffer_small;
    x.memory.write(x.arg(1), blob.data(), blob.size());
    return s_ok;
}
Va from_blob(Context& x) {
    const auto items = deserialize(read_array<Byte>(x.memory, x.arg(1), x.u32(2)));
    if (!items) return e_invalid_arg;
    store_items(x, x.arg(0), *items);
    return s_ok;
}

Va wrap_type(Context& x) {
    if (!x.arg(3)) return e_pointer;
    Items items;
    items.set(mt_major_type, Value::id(x.id(1)));
    items.set(mt_subtype, Value::id(x.id(2)));
    items.set(mt_wrapped_type, Value::bytes(serialize(read_items(x, x.arg(0)))));
    return x.give(x.arg(3), make_media_type(x, std::move(items)), media_type_type);
}
Va unwrap_type(Context& x) {
    const auto items = read_items(x, x.arg(0));
    const auto* blob = items.blob(mt_wrapped_type);
    if (!blob) return e_no_attribute;
    auto inner = deserialize(*blob);
    if (!inner) return e_invalid_arg;
    return x.give(x.arg(1), make_media_type(x, std::move(*inner)), media_type_type);
}

constexpr Name plat = "mfplat.dll";
constexpr Export exports[] = {
    {plat, "MFCreateAttributes", create_attributes}, {plat, "MFCreateCollection", create_collection},
    {plat, "CreatePropertyStore", create_property_store}, {plat, "MFCreateMediaEvent", create_media_event},
    {plat, "MFGetAttributesAsBlobSize", blob_size}, {plat, "MFGetAttributesAsBlob", to_blob},
    {plat, "MFInitAttributesFromBlob", from_blob}, {plat, "MFWrapMediaType", wrap_type}, {plat, "MFUnwrapMediaType", unwrap_type},
};

} // namespace

Ptr make_event(Context& x, EventData data, Items items) {
    const auto event = x.core.make<Event>();
    event->data = std::move(data);
    event->items = std::move(items);
    return Ptr::take(event->pointer(event_type));
}

Ptr make_collection(Context& x, std::vector<Ptr> elements) {
    const auto c = x.core.make<Collection>();
    c->elements = std::move(elements);
    return Ptr::take(c->pointer(collection_type));
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_attribute_exports() { return mf::exports; }
} // namespace transmute::win64::media
