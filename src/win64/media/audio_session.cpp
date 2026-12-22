#include "win64/media/registry.hpp"
#include "win64/media/wasapi.hpp"

#include <algorithm>
#include <cmath>

// Audio sessions, their volumes and those who listen to changes, and the
// volume of the endpoint itself. That one belongs to the amplifier behind
// the output, so it is kept and reported but does not change the samples.
// Listeners are called on the engine's thread.
namespace transmute::win64::media {
namespace {
using namespace wasapi;

constexpr bool share_of_one(float v) { return v >= 0 && v <= 1; }

struct Sessions : State {
    std::vector<std::shared_ptr<Session>> all;
    std::vector<std::shared_ptr<Ptr>> created; // IAudioSessionNotification
    std::vector<std::shared_ptr<Ptr>> ducked;  // never called: there are no streams of a telephone
};

// The GUID that says who made a change, for the listeners.
Guid cause(Context& x, unsigned argument) { return x.arg(argument) ? x.id(argument) : null_guid; }

using Listeners = std::vector<std::shared_ptr<Ptr>>;
void remember(Context& x, Listeners& list, Va object) { list.push_back(std::make_shared<Ptr>(Ptr::add(x, object))); }
bool forget(Listeners& list, Va object) {
    const auto at = std::ranges::find_if(list, [&](const auto& p) { return p->get() == object; });
    if (at == list.end()) return false;
    list.erase(at);
    return true;
}
// Calls `tell` for each listener later.
void announce(Context& x, const Listeners& list, std::function<void(Context&, Va)> tell) {
    if (list.empty()) return;
    x.core.state<Engine>().later(x, [list, tell = std::move(tell)](Context& x) {
        for (const auto& l : list) tell(x, l->get());
    });
}

} // namespace

Dword wasapi::Session::state() const {
    constexpr Dword inactive = 0, active = 1, expired = 2;
    if (streams.empty()) return last == expired ? expired : inactive;
    return std::ranges::any_of(streams, [](const auto& s) { const auto p = s.lock(); return p && p->running; }) ? active : inactive;
}

void wasapi::state_changed(Context& x, const std::shared_ptr<Session>& s) {
    // A session ends with its last stream.
    const auto now = s->streams.empty() ? Dword{2} : s->state();
    if (std::exchange(s->last, now) == now) return;
    constexpr unsigned on_state_changed = 8;
    announce(x, s->events, [now](Context& x, Va to) { x.invoke(to, on_state_changed, now); });
}

void wasapi::overridden(Context& x, const std::shared_ptr<Session>& s) {
    constexpr unsigned on_session_disconnected = 9, exclusive_mode_override = 5;
    announce(x, s->events, [=](Context& x, Va to) { x.invoke(to, on_session_disconnected, exclusive_mode_override); });
}

std::shared_ptr<Session> wasapi::find_session(Context& x, const Guid& id) {
    auto& sessions = x.core.state<Sessions>();
    for (const auto& s : sessions.all) if (s->id == id) return s;
    auto s = std::make_shared<Session>();
    s->id = id;
    s->number = unsigned(sessions.all.size()) + 1;
    const Scratch cell(x, 16);
    x.system("ole32.dll", "CoCreateGuid", Va(cell));
    s->grouping = x.memory.read<Guid>(cell);
    sessions.all.push_back(s);
    constexpr unsigned on_session_created = 3;
    announce(x, sessions.created, [s](Context& x, Va to) {
        const auto control = make_session_control(x, s, nullptr);
        x.invoke(to, on_session_created, control->unknown());
        x.core.release(x, *control);
    });
    return s;
}

namespace {

extern const Interface control2_type, simple_type, channel_type, meter_type;

struct Meter : Object {
    std::shared_ptr<Session> session; // null: the whole device
    std::vector<const Interface*> interfaces() const override { return {&meter_type}; }

    const std::vector<float>& peaks(Context& x) const { return session ? session->peaks : x.core.state<Engine>().peaks; }
    bool sounding(Context& x) const {
        if (session) return session->state() == 1;
        return std::ranges::any_of(x.core.state<Engine>().streams, &Stream::running);
    }
    Va GetPeakValue(Context& x) { return x.put(1, sounding(x) ? std::ranges::max(peaks(x)) : 0.0f) ? s_ok : e_pointer; }
    Va GetMeteringChannelCount(Context& x) { return x.put(1, mix_channels) ? s_ok : e_pointer; }
    Va GetChannelsPeakValues(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1) != mix_channels) return e_invalid_arg;
        for (Dword c = 0; c < mix_channels; ++c) x.memory.write(x.arg(2) + 4 * c, sounding(x) ? peaks(x)[c] : 0.0f);
        return s_ok;
    }
    Va QueryHardwareSupport(Context& x) { return x.put(1, Dword{0}) ? s_ok : e_pointer; }
};

struct Control : Object {
    std::shared_ptr<Session> session;
    std::shared_ptr<Object> owner;
    std::vector<const Interface*> interfaces() const override { return {&control2_type, &simple_type, &channel_type}; }
    void closing(Context& x) override { if (owner) x.core.release(x, *owner); }
    Va query_other(Context& x, const Guid& id, Va out) override {
        if (id != iid_meter) return e_no_interface;
        const auto m = x.core.make<Meter>();
        m->session = session;
        return x.give(out, m, id);
    }

    // ---- IAudioSessionControl and 2 ------------------------------------

    Va GetState(Context& x) { return x.put(1, session->state()) ? s_ok : null_reference; }
    static Va text(Context& x, std::u16string_view value) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, x.task_string(value));
        return s_ok;
    }
    Va change_text(Context& x, std::u16string& value, unsigned slot) {
        if (!x.arg(1)) return null_reference;
        value = x.text(x.arg(1), true);
        announce(x, session->events, [value, slot, why = cause(x, 2)](Context& x, Va to) {
            const Scratch data(x, 16 + 2 * value.size() + 2);
            x.memory.write(data, why);
            put_text(x.memory, data + 16, value.size() + 1, value, true);
            x.invoke(to, slot, data + 16, Va(data));
        });
        return s_ok;
    }
    Va GetDisplayName(Context& x) { return text(x, session->name); }
    Va SetDisplayName(Context& x) { return change_text(x, session->name, 3); }
    Va GetIconPath(Context& x) { return text(x, session->icon); }
    Va SetIconPath(Context& x) { return change_text(x, session->icon, 4); }
    Va GetGroupingParam(Context& x) { return x.put(1, session->grouping) ? s_ok : null_reference; }
    Va SetGroupingParam(Context& x) {
        if (!x.arg(1)) return null_reference;
        session->grouping = x.id(1);
        announce(x, session->events, [group = session->grouping, why = cause(x, 2)](Context& x, Va to) {
            const Scratch data(x, 32);
            x.memory.write(data, group);
            x.memory.write(data + 16, why);
            x.invoke(to, 7, Va(data), data + 16);
        });
        return s_ok;
    }
    Va RegisterAudioSessionNotification(Context& x) {
        if (!x.arg(1)) return e_pointer;
        remember(x, session->events, x.arg(1));
        return s_ok;
    }
    Va UnregisterAudioSessionNotification(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return forget(session->events, x.arg(1)) ? s_ok : e_not_found;
    }
    std::u16string identifier(Context& x) const {
        constexpr Dword native_form = 1, longest = 1024;
        const Scratch s(x, 8 + 2 * longest);
        x.memory.write(s, longest);
        x.kernel("QueryFullProcessImageNameW", Va(-1), native_form, s + 8, Va(s));
        return std::u16string(endpoint_id) + u"|" + x.text(s + 8, true) + u"%b" + guid_text(session->id);
    }
    Va GetSessionIdentifier(Context& x) { return x.arg(1) ? text(x, identifier(x)) : e_pointer; }
    Va GetSessionInstanceIdentifier(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto process = Dword(x.kernel("GetCurrentProcessId"));
        return text(x, identifier(x) + u"|1%b" + widen(std::to_string(process)));
    }
    Va GetProcessId(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, Dword(x.kernel("GetCurrentProcessId")));
        return s_ok;
    }
    Va IsSystemSoundsSession(Context&) { return s_false; }
    Va SetDuckingPreference(Context&) { return s_ok; } // nothing is ever ducked

    // ---- ISimpleAudioVolume --------------------------------------------

    void volume_changed(Context& x, unsigned argument) {
        announce(x, session->events, [v = session->volume, mute = session->mute, why = cause(x, argument)](Context& x, Va to) {
            const Scratch data(x, 16);
            x.memory.write(data, why);
            x.invoke_fp(to, 5, {std::bit_cast<Dword>(v), mute, Va(data)}, {{0, 4, 0, 0}, 0});
        });
    }
    Va SetMasterVolume(Context& x) {
        const auto v = x.call.fp<float>(1);
        if (!share_of_one(v)) return e_invalid_arg;
        if (std::exchange(session->volume, v) != v) volume_changed(x, 2);
        return s_ok;
    }
    Va GetMasterVolume(Context& x) { return x.put(1, session->volume) ? s_ok : null_reference; }
    Va SetMute(Context& x) {
        const bool mute = x.u32(1);
        if (std::exchange(session->mute, mute) != mute) volume_changed(x, 2);
        return s_ok;
    }
    Va GetMute(Context& x) { return x.put(1, Dword{session->mute}) ? s_ok : null_reference; }

    // ---- IChannelAudioVolume -------------------------------------------

    void levels_changed(Context& x, Dword channel, unsigned argument) {
        announce(x, session->events, [levels = session->levels, channel, why = cause(x, argument)](Context& x, Va to) {
            const Scratch data(x, 16 + 4 * levels.size());
            x.memory.write(data, why);
            x.memory.write(data + 16, levels.data(), 4 * levels.size());
            x.invoke(to, 6, levels.size(), data + 16, channel, Va(data));
        });
    }
    Va GetChannelCount(Context& x) { return x.put(1, mix_channels) ? s_ok : null_reference; }
    Va SetChannelVolume(Context& x) {
        const auto v = x.call.fp<float>(2);
        if (x.u32(1) >= mix_channels || !share_of_one(v)) return e_invalid_arg;
        if (std::exchange(session->levels[x.u32(1)], v) != v) levels_changed(x, x.u32(1), 3);
        return s_ok;
    }
    Va GetChannelVolume(Context& x) {
        if (!x.arg(2)) return null_reference;
        if (x.u32(1) >= mix_channels) return e_invalid_arg;
        x.put(2, session->levels[x.u32(1)]);
        return s_ok;
    }
    Va SetAllVolumes(Context& x) {
        if (!x.arg(2)) return null_reference;
        if (x.u32(1) != mix_channels) return e_invalid_arg;
        const auto all = read_array<float>(x.memory, x.arg(2), mix_channels);
        if (!std::ranges::all_of(all, share_of_one)) return e_invalid_arg;
        if (std::exchange(session->levels, all) != all) levels_changed(x, 0xffffffff, 3);
        return s_ok;
    }
    Va GetAllVolumes(Context& x) {
        if (!x.arg(2)) return null_reference;
        if (x.u32(1) != mix_channels) return e_invalid_arg;
        x.memory.write(x.arg(2), session->levels.data(), 4 * mix_channels);
        return s_ok;
    }
};

extern const Interface enumerator_type, manager2_type;

struct SessionList : Object {
    std::vector<std::shared_ptr<Session>> all;
    std::vector<const Interface*> interfaces() const override { return {&enumerator_type}; }
    Va GetCount(Context& x) { return x.put(1, Dword(all.size())) ? s_ok : e_pointer; }
    Va GetSession(Context& x) {
        if (!x.arg(2)) return e_pointer;
        x.put(2, Va{0});
        if (x.u32(1) >= all.size()) return e_invalid_arg;
        return x.give(x.arg(2), make_session_control(x, all[x.u32(1)], nullptr), iid_session_control);
    }
};

struct Manager : Object {
    std::vector<const Interface*> interfaces() const override { return {&manager2_type}; }
    static Va control(Context& x, const Guid& type) {
        if (!x.arg(3)) return e_pointer;
        x.put(3, Va{0});
        return x.give(x.arg(3), make_session_control(x, find_session(x, cause(x, 1)), nullptr), type);
    }
    static Va listen(Context& x, Listeners& list, unsigned argument) {
        if (!x.arg(argument)) return e_pointer;
        remember(x, list, x.arg(argument));
        return s_ok;
    }
    static Va leave(Context& x, Listeners& list) { return !x.arg(1) ? e_pointer : forget(list, x.arg(1)) ? s_ok : e_not_found; }

    Va GetAudioSessionControl(Context& x) { return control(x, iid_session_control); }
    Va GetSimpleAudioVolume(Context& x) { return control(x, iid_simple_volume); }
    Va GetSessionEnumerator(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto list = x.core.make<SessionList>();
        list->all = x.core.state<Sessions>().all;
        return x.give(x.arg(1), list, iid_unknown);
    }
    Va RegisterSessionNotification(Context& x) { return listen(x, x.core.state<Sessions>().created, 1); }
    Va UnregisterSessionNotification(Context& x) { return leave(x, x.core.state<Sessions>().created); }
    Va RegisterDuckNotification(Context& x) { return listen(x, x.core.state<Sessions>().ducked, 2); }
    Va UnregisterDuckNotification(Context& x) { return leave(x, x.core.state<Sessions>().ducked); }
};

// ---- The endpoint ------------------------------------------------------

struct Amplifier : State {
    static constexpr float lowest = -96, step = 1.5f; // decibels
    static constexpr Dword steps = 65;
    std::array<float, mix_channels> decibels{};
    bool mute{};
    Listeners listeners; // IAudioEndpointVolumeCallback

    static float scalar(float db) { return db <= lowest ? 0 : std::pow(10.0f, db / 20); }
    static float level(float scalar) { return scalar <= 0 ? lowest : std::max(lowest, 20 * std::log10(scalar)); }
    float master() const { return std::ranges::max(decibels); }
    // The channels keep their distance to each other.
    void set_master(float db) {
        const auto by = db - master();
        for (auto& d : decibels) d = std::clamp(d + by, lowest, 0.0f);
    }
};

extern const Interface endpoint_volume_type;

struct EndpointVolume : Object {
    std::vector<const Interface*> interfaces() const override { return {&endpoint_volume_type}; }
    static Amplifier& amp(Context& x) { return x.core.state<Amplifier>(); }

    static Va changed(Context& x, unsigned argument) {
        struct { Guid why; Dword mute; float master; Dword channels; std::array<float, mix_channels> levels; } data{
            cause(x, argument), amp(x).mute, Amplifier::scalar(amp(x).master()), mix_channels, {}};
        for (Dword c = 0; c < mix_channels; ++c) data.levels[c] = Amplifier::scalar(amp(x).decibels[c]);
        announce(x, amp(x).listeners, [data](Context& x, Va to) {
            const Scratch cell(x, sizeof data);
            x.memory.write(cell, &data, sizeof data);
            x.invoke(to, 3, Va(cell)); // OnNotify
        });
        return s_ok;
    }
    static bool in_range(float db) { return db >= Amplifier::lowest && db <= 0; }
    static Va set_all(Context& x, float db) {
        if (!in_range(db)) return e_invalid_arg;
        amp(x).set_master(db);
        return changed(x, 2);
    }
    static Va set_one(Context& x, float db) {
        if (!in_range(db) || x.u32(1) >= mix_channels) return e_invalid_arg;
        amp(x).decibels[x.u32(1)] = db;
        return changed(x, 3);
    }
    static Dword position(Context& x) { return Dword(std::lround((amp(x).master() - Amplifier::lowest) / Amplifier::step)); }
    static Va move(Context& x, int by) {
        const auto at = std::clamp(int(position(x)) + by, 0, int(Amplifier::steps) - 1);
        amp(x).set_master(Amplifier::lowest + float(at) * Amplifier::step);
        return changed(x, 1);
    }

    Va RegisterControlChangeNotify(Context& x) {
        if (!x.arg(1)) return e_pointer;
        remember(x, amp(x).listeners, x.arg(1));
        return s_ok;
    }
    Va UnregisterControlChangeNotify(Context& x) { return !x.arg(1) ? e_pointer : forget(amp(x).listeners, x.arg(1)) ? s_ok : e_not_found; }
    Va GetChannelCount(Context& x) { return x.put(1, mix_channels) ? s_ok : e_pointer; }
    Va SetMasterVolumeLevel(Context& x) { return set_all(x, x.call.fp<float>(1)); }
    Va SetMasterVolumeLevelScalar(Context& x) {
        const auto v = x.call.fp<float>(1);
        return share_of_one(v) ? set_all(x, Amplifier::level(v)) : e_invalid_arg;
    }
    Va GetMasterVolumeLevel(Context& x) { return x.put(1, amp(x).master()) ? s_ok : e_pointer; }
    Va GetMasterVolumeLevelScalar(Context& x) { return x.put(1, Amplifier::scalar(amp(x).master())) ? s_ok : e_pointer; }
    Va SetChannelVolumeLevel(Context& x) { return set_one(x, x.call.fp<float>(2)); }
    Va SetChannelVolumeLevelScalar(Context& x) {
        const auto v = x.call.fp<float>(2);
        return share_of_one(v) ? set_one(x, Amplifier::level(v)) : e_invalid_arg;
    }
    Va GetChannelVolumeLevel(Context& x) {
        if (!x.arg(2)) return e_pointer;
        return x.u32(1) < mix_channels ? (x.put(2, amp(x).decibels[x.u32(1)]), s_ok) : e_invalid_arg;
    }
    Va GetChannelVolumeLevelScalar(Context& x) {
        if (!x.arg(2)) return e_pointer;
        return x.u32(1) < mix_channels ? (x.put(2, Amplifier::scalar(amp(x).decibels[x.u32(1)])), s_ok) : e_invalid_arg;
    }
    Va SetMute(Context& x) {
        const bool mute = x.u32(1);
        if (std::exchange(amp(x).mute, mute) == mute) return s_false;
        return changed(x, 2);
    }
    Va GetMute(Context& x) { return x.put(1, Dword{amp(x).mute}) ? s_ok : e_pointer; }
    Va GetVolumeStepInfo(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(1, position(x));
        x.put(2, Amplifier::steps);
        return s_ok;
    }
    Va VolumeStepUp(Context& x) { return move(x, 1); }
    Va VolumeStepDown(Context& x) { return move(x, -1); }
    Va QueryHardwareSupport(Context& x) { return x.put(1, Dword{0}) ? s_ok : e_pointer; }
    static Va range(Context& x, unsigned first) {
        for (unsigned i = 0; i < 3; ++i) if (!x.arg(first + i)) return e_pointer;
        x.put(first, Amplifier::lowest);
        x.put(first + 1, 0.0f);
        x.put(first + 2, Amplifier::step);
        return s_ok;
    }
    Va GetVolumeRange(Context& x) { return range(x, 1); }
    Va GetVolumeRangeChannel(Context& x) { return x.u32(1) < mix_channels ? range(x, 2) : e_invalid_arg; }
};

constexpr Method control_methods[] = {
    MEDIA_METHOD(Control, GetState), MEDIA_METHOD(Control, GetDisplayName), MEDIA_METHOD(Control, SetDisplayName),
    MEDIA_METHOD(Control, GetIconPath), MEDIA_METHOD(Control, SetIconPath), MEDIA_METHOD(Control, GetGroupingParam),
    MEDIA_METHOD(Control, SetGroupingParam), MEDIA_METHOD(Control, RegisterAudioSessionNotification),
    MEDIA_METHOD(Control, UnregisterAudioSessionNotification),
};
constexpr Method control2_methods[] = {
    MEDIA_METHOD(Control, GetSessionIdentifier), MEDIA_METHOD(Control, GetSessionInstanceIdentifier), MEDIA_METHOD(Control, GetProcessId),
    MEDIA_METHOD(Control, IsSystemSoundsSession), MEDIA_METHOD(Control, SetDuckingPreference),
};
constexpr Method simple_methods[] = {
    MEDIA_METHOD(Control, SetMasterVolume), MEDIA_METHOD(Control, GetMasterVolume), MEDIA_METHOD(Control, SetMute), MEDIA_METHOD(Control, GetMute),
};
constexpr Method channel_methods[] = {
    MEDIA_METHOD(Control, GetChannelCount), MEDIA_METHOD(Control, SetChannelVolume), MEDIA_METHOD(Control, GetChannelVolume),
    MEDIA_METHOD(Control, SetAllVolumes), MEDIA_METHOD(Control, GetAllVolumes),
};
constexpr Method meter_methods[] = {
    MEDIA_METHOD(Meter, GetPeakValue), MEDIA_METHOD(Meter, GetMeteringChannelCount), MEDIA_METHOD(Meter, GetChannelsPeakValues),
    MEDIA_METHOD(Meter, QueryHardwareSupport),
};
constexpr Method enumerator_methods[] = {MEDIA_METHOD(SessionList, GetCount), MEDIA_METHOD(SessionList, GetSession)};
constexpr Method manager_methods[] = {MEDIA_METHOD(Manager, GetAudioSessionControl), MEDIA_METHOD(Manager, GetSimpleAudioVolume)};
constexpr Method manager2_methods[] = {
    MEDIA_METHOD(Manager, GetSessionEnumerator), MEDIA_METHOD(Manager, RegisterSessionNotification), MEDIA_METHOD(Manager, UnregisterSessionNotification),
    MEDIA_METHOD(Manager, RegisterDuckNotification), MEDIA_METHOD(Manager, UnregisterDuckNotification),
};
constexpr Method endpoint_volume_methods[] = {
    MEDIA_METHOD(EndpointVolume, RegisterControlChangeNotify), MEDIA_METHOD(EndpointVolume, UnregisterControlChangeNotify),
    MEDIA_METHOD(EndpointVolume, GetChannelCount), MEDIA_METHOD(EndpointVolume, SetMasterVolumeLevel),
    MEDIA_METHOD(EndpointVolume, SetMasterVolumeLevelScalar), MEDIA_METHOD(EndpointVolume, GetMasterVolumeLevel),
    MEDIA_METHOD(EndpointVolume, GetMasterVolumeLevelScalar), MEDIA_METHOD(EndpointVolume, SetChannelVolumeLevel),
    MEDIA_METHOD(EndpointVolume, SetChannelVolumeLevelScalar), MEDIA_METHOD(EndpointVolume, GetChannelVolumeLevel),
    MEDIA_METHOD(EndpointVolume, GetChannelVolumeLevelScalar), MEDIA_METHOD(EndpointVolume, SetMute), MEDIA_METHOD(EndpointVolume, GetMute),
    MEDIA_METHOD(EndpointVolume, GetVolumeStepInfo), MEDIA_METHOD(EndpointVolume, VolumeStepUp), MEDIA_METHOD(EndpointVolume, VolumeStepDown),
    MEDIA_METHOD(EndpointVolume, QueryHardwareSupport), MEDIA_METHOD(EndpointVolume, GetVolumeRange),
};
constexpr Method endpoint_volume_ex_methods[] = {MEDIA_METHOD(EndpointVolume, GetVolumeRangeChannel)};

constexpr Interface control_type{"IAudioSessionControl", iid_session_control, nullptr, control_methods};
constexpr Interface control2_type{"IAudioSessionControl2", guid(0xbfb7ff88, 0x7239, 0x4fc9, {0x8f, 0xa2, 0x07, 0xc9, 0x50, 0xbe, 0x9c, 0x6d}), &control_type, control2_methods};
constexpr Interface simple_type{"ISimpleAudioVolume", iid_simple_volume, nullptr, simple_methods};
constexpr Interface channel_type{"IChannelAudioVolume", iid_channel_volume, nullptr, channel_methods};
constexpr Interface meter_type{"IAudioMeterInformation", iid_meter, nullptr, meter_methods};
constexpr Interface enumerator_type{"IAudioSessionEnumerator", guid(0xe2f5bb11, 0x0570, 0x40ca, {0xac, 0xdd, 0x3a, 0xa0, 0x12, 0x77, 0xde, 0xe8}), nullptr, enumerator_methods};
constexpr Interface manager_type{"IAudioSessionManager", iid_session_manager, nullptr, manager_methods};
constexpr Interface manager2_type{"IAudioSessionManager2", iid_session_manager2, &manager_type, manager2_methods};
constexpr Interface endpoint_volume_base{"IAudioEndpointVolume", iid_endpoint_volume, nullptr, endpoint_volume_methods};
constexpr Interface endpoint_volume_type{"IAudioEndpointVolumeEx", iid_endpoint_volume_ex, &endpoint_volume_base, endpoint_volume_ex_methods};

} // namespace

std::shared_ptr<Object> wasapi::make_session_control(Context& x, std::shared_ptr<Session> session, std::shared_ptr<Object> owner) {
    auto c = x.core.make<Control>();
    c->session = std::move(session);
    if (owner) owner->add_ref();
    c->owner = std::move(owner);
    return c;
}
std::shared_ptr<Object> wasapi::make_session_manager(Context& x) { return x.core.make<Manager>(); }
std::shared_ptr<Object> wasapi::make_endpoint_volume(Context& x) { return x.core.make<EndpointVolume>(); }
std::shared_ptr<Object> wasapi::make_meter(Context& x) { return x.core.make<Meter>(); }

} // namespace transmute::win64::media
