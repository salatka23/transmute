#include "win64/media/mf.hpp"

#include <algorithm>

// Descriptors of streams and presentations and the handlers of their types.
namespace transmute::win64::media::mf {
namespace {

// Two types that agree on what the media is.
bool same_kind(const Items& a, const Items& b) {
    const auto major = a.id(mt_major_type), subtype = a.id(mt_subtype);
    return major && subtype && major == b.id(mt_major_type) && subtype == b.id(mt_subtype);
}

struct TypeHandler {
    virtual ~TypeHandler() = default;
    Ptr current;

    virtual Va IsMediaTypeSupported(Context&) = 0;
    virtual Va GetMediaTypeCount(Context&) = 0;
    virtual Va GetMediaTypeByIndex(Context&) = 0;
    virtual Va SetCurrentMediaType(Context&) = 0;
    virtual Va GetCurrentMediaType(Context&) = 0;
    virtual Va GetMajorType(Context&) = 0;

    static Va give_type(Context& x, unsigned out, Va type) {
        if (type) x.add_ref(type);
        x.put(out, type);
        return s_ok;
    }
    static Va give_major(Context& x, Va type) {
        const auto major = read_items(x, type).id(mt_major_type);
        if (!major) return e_no_attribute;
        return x.put(1, *major) ? s_ok : e_pointer;
    }
};
constexpr Method type_handler_methods[] = {
    MEDIA_METHOD(TypeHandler, IsMediaTypeSupported), MEDIA_METHOD(TypeHandler, GetMediaTypeCount), MEDIA_METHOD(TypeHandler, GetMediaTypeByIndex),
    MEDIA_METHOD(TypeHandler, SetCurrentMediaType), MEDIA_METHOD(TypeHandler, GetCurrentMediaType), MEDIA_METHOD(TypeHandler, GetMajorType),
};
constexpr Interface type_handler_type{"IMFMediaTypeHandler", iid_type_handler, nullptr, type_handler_methods};

// ---- Handler without a stream ------------------------------------------

struct SimpleHandler : Object, TypeHandler {
    std::vector<const Interface*> interfaces() const override { return {&type_handler_type}; }

    Va IsMediaTypeSupported(Context& x) override {
        x.put(2, Va{});
        if (!current) return e_mf_unexpected;
        if (!x.arg(1)) return e_invalid_arg;
        const auto type = read_items(x, x.arg(1)), own = read_items(x, current.get());
        const auto major = type.id(mt_major_type);
        if (!major) return e_invalid_arg;
        return major == own.id(mt_major_type) && type.id(mt_subtype) == own.id(mt_subtype) ? s_ok : e_fail;
    }
    Va GetMediaTypeCount(Context& x) override { return x.put(1, Dword(1)) ? s_ok : e_pointer; }
    Va GetMediaTypeByIndex(Context& x) override {
        if (x.u32(1)) return e_no_more_types;
        return x.arg(2) ? give_type(x, 2, current.get()) : e_pointer;
    }
    Va SetCurrentMediaType(Context& x) override { return current = Ptr::add(x, x.arg(1)), s_ok; }
    Va GetCurrentMediaType(Context& x) override { return x.arg(1) ? give_type(x, 1, current.get()) : e_pointer; }
    Va GetMajorType(Context& x) override { return current ? give_major(x, current.get()) : e_not_initialized; }
};

// ---- Stream descriptor -------------------------------------------------

struct StreamDescriptor : Object, Attributes, TypeHandler {
    Dword id{};
    std::vector<Ptr> types;
    std::vector<const Interface*> interfaces() const override;

    Va GetStreamIdentifier(Context& x) { return x.put(1, id) ? s_ok : e_pointer; }
    Va GetMediaTypeHandler(Context& x) {
        if (!x.arg(1)) return e_pointer;
        add_ref();
        x.put(1, pointer(type_handler_type));
        return s_ok;
    }

    Va IsMediaTypeSupported(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        x.put(2, Va{});
        const auto type = read_items(x, x.arg(1));
        bool fits = current && same_kind(type, read_items(x, current.get()));
        for (std::size_t i = 0; !fits && i < types.size(); ++i) fits = same_kind(type, read_items(x, types[i].get()));
        return fits ? s_ok : e_media_type;
    }
    Va GetMediaTypeCount(Context& x) override { return x.put(1, Dword(types.size())) ? s_ok : e_pointer; }
    Va GetMediaTypeByIndex(Context& x) override {
        if (x.u32(1) >= types.size()) return e_no_more_types;
        return x.arg(2) ? give_type(x, 2, types[x.u32(1)].get()) : e_pointer;
    }
    Va SetCurrentMediaType(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        current = Ptr::add(x, x.arg(1));
        return s_ok;
    }
    Va GetCurrentMediaType(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        return current ? give_type(x, 1, current.get()) : e_not_initialized;
    }
    Va GetMajorType(Context& x) override { return give_major(x, current ? current.get() : types[0].get()); }
};
constexpr Method stream_descriptor_methods[] = {
    MEDIA_METHOD(StreamDescriptor, GetStreamIdentifier), MEDIA_METHOD(StreamDescriptor, GetMediaTypeHandler),
};
constexpr Interface stream_descriptor_type{"IMFStreamDescriptor", iid_stream_descriptor, &attributes_type, stream_descriptor_methods};
std::vector<const Interface*> StreamDescriptor::interfaces() const { return {&stream_descriptor_type, &type_handler_type}; }

// ---- Presentation descriptor -------------------------------------------

struct Presentation : Object, Attributes {
    std::vector<std::pair<Ptr, bool>> streams; // and whether they are selected
    std::vector<const Interface*> interfaces() const override;

    Va GetStreamDescriptorCount(Context& x) { return x.put(1, Dword(streams.size())) ? s_ok : e_pointer; }
    Va GetStreamDescriptorByIndex(Context& x) {
        if (x.u32(1) >= streams.size()) return e_invalid_arg;
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        const auto& [stream, selected] = streams[x.u32(1)];
        x.put(2, Dword(selected));
        x.add_ref(stream.get());
        x.put(3, stream.get());
        return s_ok;
    }
    Va select(Context& x, bool on) {
        if (x.u32(1) >= streams.size()) return e_invalid_arg;
        streams[x.u32(1)].second = on;
        return s_ok;
    }
    Va SelectStream(Context& x) { return select(x, true); }
    Va DeselectStream(Context& x) { return select(x, false); }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto copy = x.core.make<Presentation>();
        for (const auto& [stream, selected] : streams) copy->streams.emplace_back(Ptr::add(x, stream.get()), selected);
        copy->items = items.copy(x);
        return x.give(x.arg(1), copy, iid_presentation_descriptor);
    }
};
constexpr Method presentation_methods[] = {
    MEDIA_METHOD(Presentation, GetStreamDescriptorCount), MEDIA_METHOD(Presentation, GetStreamDescriptorByIndex),
    MEDIA_METHOD(Presentation, SelectStream), MEDIA_METHOD(Presentation, DeselectStream), MEDIA_METHOD(Presentation, Clone),
};
constexpr Interface presentation_type{"IMFPresentationDescriptor", iid_presentation_descriptor, &attributes_type, presentation_methods};
std::vector<const Interface*> Presentation::interfaces() const { return {&presentation_type}; }

// ---- Exports -----------------------------------------------------------

Va create_stream_descriptor(Context& x) {
    if (!x.u32(1) || !x.arg(2)) return e_invalid_arg;
    if (!x.arg(3)) return e_pointer;
    const auto list = read_array<Va>(x.memory, x.arg(2), x.u32(1));
    if (std::ranges::find(list, Va{}) != list.end()) return e_invalid_arg;
    std::vector<Ptr> types;
    for (const auto type : list) types.push_back(Ptr::add(x, type));
    x.put(3, make_stream_descriptor(x, x.u32(0), std::move(types)).detach());
    return s_ok;
}
Va create_presentation_descriptor(Context& x) {
    if (!x.arg(2)) return e_pointer;
    const auto list = x.arg(1) ? read_array<Va>(x.memory, x.arg(1), x.u32(0)) : std::vector<Va>{};
    if (std::ranges::find(list, Va{}) != list.end()) return e_invalid_arg;
    std::vector<Ptr> streams;
    for (const auto stream : list) streams.push_back(Ptr::add(x, stream));
    x.put(2, make_presentation(x, std::move(streams)).detach());
    return s_ok;
}
Va create_simple_handler(Context& x) { return x.arg(0) ? x.give(x.arg(0), x.core.make<SimpleHandler>(), type_handler_type) : e_pointer; }

// Asks any object for a service of its.
Va get_service(Context& x) {
    if (!x.arg(0)) return e_pointer;
    Ptr provider;
    if (const auto hr = x.query(x.arg(0), iid_get_service, provider); failed(hr)) return hr;
    return Dword(x.invoke(provider.get(), 3, x.arg(1), x.arg(2), x.arg(3)));
}
// Shuts an object down that can be; others have nothing to do.
Va shut_down_object(Context& x) {
    if (const auto object = x.arg(0) ? x.query(x.arg(0), iid_shutdown) : Ptr{}) x.invoke(object.get(), 3);
    return s_ok;
}

constexpr Export exports[] = {
    {"mf.dll", "MFGetService", get_service}, {"mf.dll", "MFShutdownObject", shut_down_object},
    {"mfplat.dll", "MFCreateStreamDescriptor", create_stream_descriptor},
    {"mfplat.dll", "MFCreatePresentationDescriptor", create_presentation_descriptor},
    {"mf.dll", "MFCreateSimpleTypeHandler", create_simple_handler},
};

} // namespace

Ptr make_stream_descriptor(Context& x, Dword id, std::vector<Ptr> types, Items items) {
    const auto s = x.core.make<StreamDescriptor>();
    s->id = id;
    s->types = std::move(types);
    s->items = std::move(items);
    return Ptr::take(s->pointer(stream_descriptor_type));
}
Ptr make_presentation(Context& x, std::vector<Ptr> streams, Items items) {
    const auto p = x.core.make<Presentation>();
    for (auto& stream : streams) p->streams.emplace_back(std::move(stream), false);
    p->items = std::move(items);
    return Ptr::take(p->pointer(presentation_type));
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_presentation_exports() { return mf::exports; }
} // namespace transmute::win64::media
