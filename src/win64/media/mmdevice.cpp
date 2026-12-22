#include "win64/media/mf.hpp"
#include "win64/media/registry.hpp"
#include "win64/media/wasapi.hpp"

#include <algorithm>

// mmdevapi.dll: one device that plays, the offline output, and none that
// records. The device can neither come nor go, so those who register for
// such news hear nothing.
namespace transmute::win64::media {

std::vector<Byte> wasapi::stereo_format(bool real) {
    const Word bits = real ? 32 : 16, align = mix_channels * bits / 8;
    const struct { Word tag, channels; Dword rate, average; Word align, bits, extra, valid; Dword mask; Guid type; } f{
        tag_extensible, mix_channels, mix_rate, mix_rate * align, align, bits, 22, bits, 3, media_guid(real ? tag_float : tag_pcm)};
    static_assert(sizeof f == 40);
    const auto* p = reinterpret_cast<const Byte*>(&f);
    return {p, p + sizeof f};
}

namespace {
using namespace wasapi;

constexpr Dword flow_render = 0, flow_capture = 1, flow_all = 2, state_active = 1, all_states = 0xf;
constexpr Guid render_interface = guid(0xe6327cad, 0xdcec, 0x4949, {0xae, 0x8a, 0x99, 0x1e, 0x97, 0x6a, 0x79, 0xd2});
constexpr Guid sound_device = guid(0x6d6d7063, 0, 0x4000, {0x80, 0, 0, 0, 0, 0, 0, 1});

std::u16string interface_path() { return u"\\\\?\\SWD#MMDEVAPI#" + std::u16string(endpoint_id) + u"#" + guid_text(render_interface); }

// ---- Properties --------------------------------------------------------

struct Key {
    Guid set;
    Dword number;
    bool operator==(const Key&) const = default;
};
struct Property { Key key; mf::Value (*value)(); };

constexpr Guid device_set = guid(0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}),
               endpoint_set = guid(0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e});
mf::Value name_value() { return mf::Value::string(std::u16string(endpoint_name)); }
constexpr Property properties[] = {
    {{device_set, 14}, name_value}, // PKEY_Device_FriendlyName
    {{device_set, 2}, [] { return mf::Value::string(u"Speakers"); }}, // PKEY_Device_DeviceDesc
    {{device_set, 24}, [] { return mf::Value::string(u"MMDEVAPI"); }}, // PKEY_Device_EnumeratorName
    {{guid(0x026e516e, 0xb814, 0x414b, {0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22}), 2}, name_value}, // PKEY_DeviceInterface_FriendlyName
    {{guid(0x233164c8, 0x1b2c, 0x4c7d, {0xbc, 0x68, 0xb6, 0x71, 0x68, 0x7a, 0x25, 0x67}), 1}, [] { return mf::Value::string(interface_path()); }},
    {{endpoint_set, 0}, [] { return mf::Value(1); }}, // PKEY_AudioEndpoint_FormFactor: speakers
    {{endpoint_set, 3}, [] { return mf::Value(3); }}, // PKEY_AudioEndpoint_PhysicalSpeakers: left and right
    {{endpoint_set, 4}, [] { return mf::Value::string(guid_text(sound_device)); }}, // PKEY_AudioEndpoint_GUID
    {{guid(0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}), 0}, [] { return mf::Value::bytes(stereo_format(false)); }}, // PKEY_AudioEngine_DeviceFormat
};

extern const Interface device_type, endpoint_type, collection_type, enumerator_type, properties_type, operation_type;

struct Properties : Object {
    std::vector<const Interface*> interfaces() const override { return {&properties_type}; }
    Va GetCount(Context& x) { return x.put(1, Dword(std::size(properties))) ? s_ok : e_pointer; }
    Va GetAt(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) >= std::size(properties)) return e_invalid_arg;
        x.put(2, properties[x.u32(1)].key);
        return s_ok;
    }
    Va GetValue(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto found = std::ranges::find(properties, x.memory.read<Key>(x.arg(1)), &Property::key);
        const auto value = found == std::end(properties) ? mf::Value() : found->value();
        write_variant(x, x.arg(2), value);
        if (constexpr Word blob = 65; value.type == mf::vt_blob) x.put(2, blob); // VT_BLOB, which has the layout of a vector
        return s_ok;
    }
    Va SetValue(Context&) { return 0x80030005; } // STG_E_ACCESSDENIED
    Va Commit(Context&) { return 0x80030005; }
};

// ---- Devices -----------------------------------------------------------

constexpr Guid iid_sound = guid(0x279afa83, 0x4981, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}),
               iid_sound8 = guid(0xc50a7e93, 0xf395, 0x4834, {0x9e, 0xf6, 0x7f, 0xa9, 0x9d, 0xe5, 0x09, 0x66}),
               iid_filter = guid(0x56a86895, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}),
               class_sound_renderer = guid(0x79376820, 0x07d0, 0x11cf, {0xa2, 0x4d, 0x00, 0x20, 0xaf, 0xd7, 0x97, 0x67});

Dword activate(Context& x, const Guid& id, Va out) {
    const auto give = [&](std::shared_ptr<Object> made) { return x.give(out, made, id); };
    if (id == iid_audio_client || id == iid_audio_client2 || id == iid_audio_client3) return give(make_audio_client(x));
    if (id == iid_session_manager || id == iid_session_manager2) return give(make_session_manager(x));
    if (id == iid_endpoint_volume || id == iid_endpoint_volume_ex) return give(make_endpoint_volume(x));
    if (id == iid_meter) return give(make_meter(x));
    const auto load = [&](std::u16string_view library) { // so that the program finds it
        const Scratch name(x, 64);
        put_text(x.memory, name, 32, library, true);
        x.kernel("LoadLibraryW", Va(name));
    };
    if (id == iid_sound || id == iid_sound8) {
        load(u"dsound.dll");
        return Dword(x.system("dsound.dll", id == iid_sound ? "DirectSoundCreate" : "DirectSoundCreate8", 0, out, 0));
    }
    if (id == iid_filter) {
        load(u"quartz.dll");
        const Scratch ids(x, 32);
        x.memory.write(ids, class_sound_renderer);
        x.memory.write(ids + 16, id);
        return Dword(x.system("ole32.dll", "CoCreateInstance", Va(ids), 0, 1, ids + 16, out));
    }
    return e_no_interface;
}

struct Device : Object {
    std::vector<const Interface*> interfaces() const override { return {&device_type, &endpoint_type}; }
    Va Activate(Context& x) {
        if (!x.arg(1) || !x.arg(4)) return e_pointer;
        x.put(4, Va{0});
        return activate(x, x.id(1), x.arg(4));
    }
    Va OpenPropertyStore(Context& x) {
        const auto access = x.u32(1);
        if (!x.arg(2)) return e_pointer;
        if (access > 2) return e_invalid_arg;
        if (access) return e_access_denied; // only administrators may write
        return x.give(x.arg(2), x.core.make<Properties>(), iid_unknown);
    }
    Va GetId(Context& x) { return x.arg(1) ? (x.put(1, x.task_string(endpoint_id)), s_ok) : e_pointer; }
    Va GetState(Context& x) { return x.put(1, state_active) ? s_ok : e_pointer; }
    Va GetDataFlow(Context& x) { return x.put(1, flow_render) ? s_ok : e_pointer; }
};

struct Collection : Object {
    Dword count{};
    std::vector<const Interface*> interfaces() const override { return {&collection_type}; }
    Va GetCount(Context& x) { return x.put(1, count) ? s_ok : e_pointer; }
    Va Item(Context& x) {
        if (!x.put(2, Va{0})) return e_pointer;
        return x.u32(1) < count ? Va(x.give(x.arg(2), x.core.make<Device>(), iid_unknown)) : e_invalid_arg;
    }
};

struct Enumerator : Object {
    std::vector<Va> listeners; // without a reference, as documented
    std::vector<const Interface*> interfaces() const override { return {&enumerator_type}; }

    Va EnumAudioEndpoints(Context& x) {
        const auto flow = x.u32(1), states = x.u32(2);
        if (!x.put(3, Va{0})) return e_pointer;
        if (flow > flow_all || states & ~all_states) return e_invalid_arg;
        const auto all = x.core.make<Collection>();
        all->count = flow != flow_capture && states & state_active;
        return x.give(x.arg(3), all, iid_unknown);
    }
    Va GetDefaultAudioEndpoint(Context& x) {
        if (!x.put(3, Va{0})) return e_pointer;
        if (x.u32(1) >= flow_all || x.u32(2) > 2) return e_invalid_arg;
        return x.u32(1) == flow_render ? Va(x.give(x.arg(3), x.core.make<Device>(), iid_unknown)) : e_not_found;
    }
    Va GetDevice(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(2, Va{0});
        const auto id = x.text(x.arg(1), true);
        if (id == endpoint_id) return x.give(x.arg(2), x.core.make<Device>(), iid_unknown);
        return id.starts_with(u"{0.0.") ? e_not_found : e_invalid_arg;
    }
    Va RegisterEndpointNotificationCallback(Context& x) {
        if (!x.arg(1)) return e_pointer;
        listeners.push_back(x.arg(1));
        return s_ok;
    }
    Va UnregisterEndpointNotificationCallback(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto at = std::ranges::find(listeners, x.arg(1));
        if (at == listeners.end()) return e_not_found;
        listeners.erase(at);
        return s_ok;
    }
};

// Every program shares one enumerator, which the DLL keeps a reference on.
struct Devices : State { std::shared_ptr<Enumerator> enumerator; };
std::shared_ptr<Object> make_enumerator(Context& x) {
    auto& one = x.core.state<Devices>().enumerator;
    if (!one) one = x.core.make<Enumerator>();
    one->add_ref();
    return one;
}

// ---- Asynchronous activation -------------------------------------------

struct Operation : Object {
    Dword result{e_unexpected};
    bool done{};
    Ptr made;
    std::vector<const Interface*> interfaces() const override { return {&operation_type}; }
    Va GetActivateResult(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(2, Va{0});
        if (!done) return 0x8000000e; // E_ILLEGAL_METHOD_CALL
        x.put(1, result);
        if (made) x.put(2, Ptr::add(x, made.get()).detach());
        return s_ok;
    }
};

Va ActivateAudioInterfaceAsync(Context& x) {
    const auto handler = x.arg(3), out = x.arg(4);
    if (!x.arg(0) || !x.arg(1) || !handler || !out) return e_pointer;
    x.memory.write(out, Va{0});
    constexpr Guid agile = guid(0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90});
    if (!x.query(handler, agile)) return 0x8000000e;
    const auto path = x.text(x.arg(0), true);
    const auto same = [&](std::u16string_view other) {
        const auto lower = [](char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; };
        return std::ranges::equal(path, other, {}, lower, lower);
    };
    const bool ours = same(guid_text(render_interface)) || same(interface_path());
    const auto operation = x.core.make<Operation>();
    x.give(out, operation, operation_type);
    operation->add_ref(); // the task's
    x.core.state<Engine>().later(x, [operation, ours, id = x.id(1), to = std::make_shared<Ptr>(Ptr::add(x, handler))](Context& x) {
        operation->result = hresult(2); // ERROR_FILE_NOT_FOUND
        if (ours) {
            const Scratch cell(x, 8);
            operation->result = activate(x, id, cell);
            if (!failed(operation->result)) operation->made = Ptr::take(x.memory.read<Va>(cell));
        }
        operation->done = true;
        x.invoke(to->get(), 3, operation->pointer(operation_type)); // ActivateCompleted
        x.core.release(x, *operation);
    });
    return s_ok;
}

constexpr Class classes[] = {
    {guid(0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}), make_enumerator, false},
};
Va DllGetClassObject(Context& x) { return class_object(x, classes); }
Va DllCanUnloadNow(Context&) { return s_false; }

constexpr Method property_methods[] = {
    MEDIA_METHOD(Properties, GetCount), MEDIA_METHOD(Properties, GetAt), MEDIA_METHOD(Properties, GetValue), MEDIA_METHOD(Properties, SetValue),
    MEDIA_METHOD(Properties, Commit),
};
constexpr Method device_methods[] = {
    MEDIA_METHOD(Device, Activate), MEDIA_METHOD(Device, OpenPropertyStore), MEDIA_METHOD(Device, GetId), MEDIA_METHOD(Device, GetState),
};
constexpr Method endpoint_methods[] = {MEDIA_METHOD(Device, GetDataFlow)};
constexpr Method collection_methods[] = {MEDIA_METHOD(Collection, GetCount), MEDIA_METHOD(Collection, Item)};
constexpr Method enumerator_methods[] = {
    MEDIA_METHOD(Enumerator, EnumAudioEndpoints), MEDIA_METHOD(Enumerator, GetDefaultAudioEndpoint), MEDIA_METHOD(Enumerator, GetDevice),
    MEDIA_METHOD(Enumerator, RegisterEndpointNotificationCallback), MEDIA_METHOD(Enumerator, UnregisterEndpointNotificationCallback),
};
constexpr Method operation_methods[] = {MEDIA_METHOD(Operation, GetActivateResult)};

constexpr Interface properties_type{"IPropertyStore.Endpoint", guid(0x886d8eeb, 0x8cf2, 0x4446, {0x8d, 0x02, 0xcd, 0xba, 0x1d, 0xbd, 0xcf, 0x99}), nullptr, property_methods};
constexpr Interface device_type{"IMMDevice", guid(0xd666063f, 0x1587, 0x4e43, {0x81, 0xf1, 0xb9, 0x48, 0xe8, 0x07, 0x36, 0x3f}), nullptr, device_methods};
constexpr Interface endpoint_type{"IMMEndpoint", guid(0x1be09788, 0x6894, 0x4089, {0x85, 0x86, 0x9a, 0x2a, 0x6c, 0x26, 0x5a, 0xc5}), nullptr, endpoint_methods};
constexpr Interface collection_type{"IMMDeviceCollection", guid(0x0bd7a1be, 0x7a1a, 0x44db, {0x83, 0x97, 0xcc, 0x53, 0x92, 0x38, 0x7b, 0x5e}), nullptr, collection_methods};
constexpr Interface enumerator_type{"IMMDeviceEnumerator", guid(0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}), nullptr, enumerator_methods};
constexpr Interface operation_type{"IActivateAudioInterfaceAsyncOperation", guid(0x72a22d78, 0xcde4, 0x431d, {0xb8, 0xcc, 0x84, 0x3a, 0x71, 0x19, 0x9b, 0x6d}), nullptr, operation_methods};

} // namespace

std::span<const Export> mmdevice_exports() {
    static constexpr Name dll = "mmdevapi.dll";
    static constexpr Export exports[] = {
        {dll, "ActivateAudioInterfaceAsync", ActivateAudioInterfaceAsync, 17}, {dll, "DllCanUnloadNow", DllCanUnloadNow},
        {dll, "DllGetClassObject", DllGetClassObject},
    };
    return exports;
}
std::span<const Class> mmdevice_classes() { return classes; }

} // namespace transmute::win64::media
