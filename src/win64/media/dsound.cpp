#include "win64/media/dsound.hpp"

#include "win64/runtime/text.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

// dsound.dll: one playback device, the offline output, and no capture device.
namespace transmute::win64::media {
namespace {
using namespace dsound;

constexpr Guid device_id(unsigned n) { return guid(0xdef00000 + n, 0x9c6d, 0x47ed, {0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03}); }
constexpr Guid default_playback = device_id(0), default_voice_playback = device_id(2);
// The endpoint waveOutMessage names too.
constexpr Guid playback_device = guid(0x6d6d7063, 0, 0x4000, {0x80, 0, 0, 0, 0, 0, 0, 1});
constexpr std::u16string_view device_name = u"Transmute Offline PCM", device_module = u"{0.0.0.00000000}.{6d6d7063-0000-4000-8000-000000000001}";

constexpr Dword level_normal = 1, level_priority = 2, level_write_primary = 4;
constexpr Dword primary_bytes = 32768;
constexpr Dword no_offset = 0xffffffff;

bool playback(Context& x, Va id) {
    if (!id) return true;
    const auto g = x.memory.read<Guid>(id);
    return g == default_playback || g == default_voice_playback || g == playback_device || g == null_guid;
}

// Checks a format, and completes it as GetFormat reports it.
Dword check_format(Wave& w, bool primary) {
    if (!w.channels || !w.rate || !w.average || !w.align || !w.bits) return e_invalid_arg;
    if (w.tag == tag_extensible) {
        if (w.extra.size() < 22) return e_invalid_arg;
        const auto valid = Word(w.extra[0] | w.extra[1] << 8);
        if (valid > w.bits) return e_invalid_arg;
        if (!valid) w.extra[0] = Byte(w.bits), w.extra[1] = Byte(w.bits >> 8);
    } else if (w.tag != tag_pcm && w.tag != tag_float) return primary ? s_ok : ds_bad_format;
    if (!renderable(w)) return e_invalid_arg;
    if (w.channels > 2 && w.tag != tag_extensible) return primary ? ds_allocated : e_invalid_arg;
    return s_ok;
}
Byte silence(const Wave& w) { return w.bits == 8 ? 0x80 : 0; }

class Buffer;

// What a DirectSound object and its buffers share.
struct Sound3d {
    std::shared_ptr<Device> device = std::make_shared<Device>();
    Listener listener, next_listener; // applied, and with the deferred settings
    std::vector<std::weak_ptr<Buffer>> buffers;
    Dword level{};
    bool open{};
};

// ---- Buffers -----------------------------------------------------------

struct BufferCaps { Dword size, flags, bytes, transfer_rate, overhead; };

extern const Interface buffer_type, buffer8_type, source_type, listener_type, notify_type, property_type;

class Buffer : public Object {
public:
    std::shared_ptr<Sound3d> owner;
    std::shared_ptr<Voice> voice = std::make_shared<Voice>();
    Dword flags{};
    const bool primary;
    bool acquired{};  // a buffer whose place is chosen when it plays has one
    Source3d source, next_source;

    Buffer(std::shared_ptr<Sound3d> o, bool p) : owner(std::move(o)), primary(p) {}

    std::vector<const Interface*> interfaces() const override {
        if (primary) return {&buffer_type, &listener_type, &property_type};
        return {&buffer8_type, &source_type, &notify_type, &property_type};
    }
    bool offers(const Interface& t) const override {
        if (&t == &listener_type || &t == &source_type) return flags & caps_3d;
        return &t != &notify_type || flags & caps_notify;
    }
    int counter(const Interface& t) const override {
        return &t == &listener_type || &t == &source_type ? 1 : &t == &notify_type ? 2 : &t == &property_type ? 3 : 0;
    }
    void closing(Context&) override {
        stop(*owner->device, *voice);
        voice->effects.clear();
    }

    void setup(Dword wanted) {
        flags = wanted;
        voice->mute_far = flags & caps_mute_far;
        source = next_source = {};
        voice->source = flags & caps_3d && !primary ? std::optional(source) : std::nullopt;
    }
    void apply_level() {
        if (primary) voice->silent = owner->level != level_write_primary || !renderable(voice->format);
    }
    bool blocked() const { return primary && owner->level != level_write_primary; }

    // ---- IDirectSoundBuffer
    Va GetCaps(Context& x) {
        if (!x.arg(1) || x.memory.read<Dword>(x.arg(1)) < sizeof(BufferCaps)) return e_invalid_arg;
        auto f = flags;
        if (!primary && !(f & (caps_defer | caps_hardware))) f |= caps_software;
        x.memory.write(x.arg(1), BufferCaps{sizeof(BufferCaps), f, voice->samples->size, 0, 0});
        return s_ok;
    }
    Va GetCurrentPosition(Context& x) {
        if (!x.arg(1) && !x.arg(2)) return e_invalid_arg;
        advance(x, owner->device);
        const auto& v = *voice;
        const auto at = v.offset();
        // What comes within the next hundredth of a second may be mixed already.
        const auto lead = v.playing ? (v.frequency / 100 + 1) % v.length() : 0;
        x.put(1, at);
        x.put(2, Dword((v.frame() + lead) % v.length() * v.format.align));
        return s_ok;
    }
    Va GetFormat(Context& x) {
        if (!x.arg(1) && !x.arg(3)) return e_invalid_arg;
        const auto bytes = voice->format.bytes();
        const auto size = std::min<std::size_t>(bytes.size(), x.arg(1) ? x.u32(2) : bytes.size());
        if (x.arg(1)) x.memory.write(x.arg(1), bytes.data(), size);
        x.put(3, Dword(size));
        return s_ok;
    }
    Va get_control(Context& x, Dword control, Dword value) {
        if (!x.arg(1)) return e_invalid_arg;
        if (!(flags & control)) return ds_no_control;
        x.put(1, value);
        return s_ok;
    }
    Va GetVolume(Context& x) { return get_control(x, caps_volume, Dword(primary ? owner->device->volume : voice->volume)); }
    Va GetPan(Context& x) { return get_control(x, caps_pan, Dword(primary ? owner->device->pan : voice->pan)); }
    Va GetFrequency(Context& x) { return get_control(x, primary ? 0 : caps_frequency, voice->frequency); }
    Va GetStatus(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        advance(x, owner->device);
        enum : Dword { is_playing = 1, is_looping = 4, in_software = 0x10 };
        x.put(1, Dword((voice->playing ? is_playing | (voice->looping ? is_looping : 0) : 0) | (flags & caps_defer && acquired ? in_software : 0)));
        return s_ok;
    }
    Va Initialize(Context&) { return ds_initialized; }

    Va Lock(Context& x) {
        enum : Dword { from_write_cursor = 1, entire_buffer = 2 };
        if (!x.arg(3)) return e_invalid_arg;
        x.put(3, Va{0});
        if (!x.arg(4)) return e_invalid_arg;
        x.put(4, Dword(0));
        x.put(5, Va{0});
        x.put(6, Dword(0));
        if (blocked()) return ds_need_priority;
        auto& s = *voice->samples;
        auto offset = x.u32(1), bytes = x.u32(2);
        if (x.u32(7) & from_write_cursor) {
            advance(x, owner->device);
            offset = Dword((voice->frame() + (voice->playing ? voice->frequency / 100 + 1 : 0)) % voice->length() * voice->format.align);
        }
        if (x.u32(7) & entire_buffer) bytes = s.size;
        if (offset >= s.size || !bytes || bytes > s.size) return e_invalid_arg;
        const auto first = std::min(bytes, s.size - offset), second = bytes - first;
        const auto taken = [&](Dword from, Dword length) {
            return length && std::ranges::any_of(s.locked, [&](const auto& l) { return l.first < from + length && from < l.first + l.second; });
        };
        if (taken(offset, first) || taken(0, second)) return e_invalid_arg;
        s.locked[offset] = first;
        if (second) s.locked[0] = second;
        x.put(3, s.address + offset);
        x.put(4, first);
        if (second) x.put(5, s.address);
        x.put(6, second);
        return s_ok;
    }
    Va Unlock(Context& x) {
        if (blocked()) return ds_need_priority;
        auto& s = *voice->samples;
        if (!x.arg(1) && !x.arg(3)) return e_invalid_arg;
        // The lengths do not matter, and a wrong pointer ends it.
        for (const auto p : {x.arg(1), x.arg(3)})
            if (p && (p < s.address || p - s.address >= s.size || !s.locked.erase(Dword(p - s.address)))) return e_invalid_arg;
        return s_ok;
    }

    Va Play(Context& x) {
        const bool loop = x.u32(3) & 1; // DSBPLAY_LOOPING
        if (x.u32(1) || (x.u32(2) && !(flags & caps_defer)) || (primary && !loop)) return e_invalid_arg;
        if (!primary && owner->level == level_write_primary) return ds_invalid_call;
        advance(x, owner->device);
        acquired = true;
        voice->looping = loop;
        if (voice->playing) return s_ok;
        for (const auto& e : keep_effects(x)) x.invoke(e.get(), discontinuity, 0);
        media::dsound::play(x, owner->device, voice);
        return s_ok;
    }
    Va Stop(Context& x) {
        advance(x, owner->device);
        if (!voice->playing) return s_ok;
        stop(*owner->device, *voice);
        signal_end(x, *voice);
        return s_ok;
    }
    Va SetCurrentPosition(Context& x) {
        if (primary) return ds_invalid_call;
        if (x.u32(1) >= voice->samples->size) return e_invalid_arg;
        advance(x, owner->device);
        voice->move(x.u32(1) / voice->format.align);
        return s_ok;
    }
    Va SetFormat(Context& x) {
        if (!primary) return ds_invalid_call;
        if (!x.arg(1)) return e_invalid_arg;
        if (owner->level < level_priority) return ds_need_priority;
        auto wanted = Wave::read(x.memory, x.arg(1));
        if (const auto hr = check_format(wanted, true)) return hr;
        advance(x, owner->device);
        set_format(wanted);
        return s_ok;
    }
    void set_format(const Wave& w) {
        voice->format = w;
        voice->frequency = w.rate;
        voice->samples->silence(silence(w));
        voice->move(0);
        apply_level();
        auto& d = *owner->device;
        d.rate = std::clamp<Dword>(w.rate, 8000, 192000);
        d.origin = now_seconds();
        d.done = 0;
    }
    Va SetVolume(Context& x) {
        if (!(flags & caps_volume)) return ds_no_control;
        if (x.i32(1) > 0 || x.i32(1) < -10000) return e_invalid_arg;
        advance(x, owner->device);
        (primary ? owner->device->volume : voice->volume) = x.i32(1);
        return s_ok;
    }
    Va SetPan(Context& x) {
        if (!(flags & caps_pan)) return ds_no_control;
        if (x.i32(1) > 10000 || x.i32(1) < -10000) return e_invalid_arg;
        advance(x, owner->device);
        (primary ? owner->device->pan : voice->pan) = x.i32(1);
        return s_ok;
    }
    Va SetFrequency(Context& x) {
        if (primary || !(flags & caps_frequency)) return ds_no_control;
        const auto wanted = x.u32(1);
        if (wanted && (wanted < 100 || wanted > 200000)) return e_invalid_arg;
        advance(x, owner->device);
        voice->frequency = wanted ? wanted : voice->format.rate;
        return s_ok;
    }
    Va Restore(Context&) { return s_ok; } // nothing takes the memory away

    // ---- IDirectSoundBuffer8
    static constexpr unsigned set_input_type = 8, set_output_type = 9, discontinuity = 17; // IMediaObject
    std::vector<Ptr> keep_effects(Context& x) {
        std::vector<Ptr> out;
        for (const auto& e : voice->effects) out.push_back(Ptr::add(x, e.object.get()));
        return out;
    }
    Va SetFX(Context& x) {
        enum : Dword { present = 0, software = 2, unknown = 5 };
        struct Wanted { Dword size, flags; Guid id; Va reserved1, reserved2; }; // DSEFFECTDESC
        static_assert(sizeof(Wanted) == 40);
        const auto count = x.u32(1);
        if (!(flags & caps_effects)) return ds_no_control;
        if (count ? !x.arg(2) : x.arg(2) || x.arg(3)) return e_invalid_arg;
        advance(x, owner->device);
        if (voice->playing || !voice->samples->locked.empty()) return ds_invalid_call;
        const auto wanted = read_array<Wanted>(x.memory, x.arg(2), count);
        if (std::ranges::any_of(wanted, [](const Wanted& w) { return w.size != sizeof(Wanted); })) return e_invalid_arg;
        const auto results = x.arg(3);
        const auto result = [&](Dword i, Dword value) { if (results) x.memory.write(results + 4 * i, value); };
        voice->effects.clear();
        std::vector<Effect> made(count);
        Dword hr = s_ok;
        for (Dword i = 0; i < count; ++i) {
            const Scratch cells(x, 40);
            x.memory.write(cells, wanted[i].id);
            x.memory.write(cells + 16, iid_media_object);
            const auto error = Dword(x.system("ole32.dll", "CoCreateInstance", Va{cells}, 0, 1, cells + 16, cells + 32));
            if (failed(error)) {
                hr = class_not_registered;
                result(i, unknown);
                continue;
            }
            result(i, present);
            made[i].id = wanted[i].id;
            made[i].object = Ptr::take(x.memory.read<Va>(cells + 32));
            made[i].in_place = x.query(made[i].object.get(), iid_in_place);
            if (!made[i].in_place) hr = class_not_registered;
        }
        if (hr) return hr;
        // DMO_MEDIA_TYPE, and the format after it.
        struct Type { Guid major, subtype; Dword fixed, temporal, sample_size; Guid format; Dword pad; Va unknown; Dword bytes, pad2; Va data; };
        static_assert(sizeof(Type) == 88);
        constexpr Guid audio = guid(0x73647561, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}),
                       wave = guid(0x05589f81, 0xc356, 0x11ce, {0xbf, 0x01, 0, 0xaa, 0, 0x55, 0x59, 0x5a});
        const auto bytes = voice->format.bytes();
        const Scratch type(x, sizeof(Type) + bytes.size());
        x.memory.write(type, Type{audio, media_guid(voice->format.kind()), 1, 0, voice->format.align, wave, 0, 0, Dword(bytes.size()), 0, type + sizeof(Type)});
        x.memory.write(type + sizeof(Type), bytes.data(), bytes.size());
        for (Dword i = 0; i < count; ++i) {
            auto error = Dword(x.invoke(made[i].object.get(), set_input_type, 0, type, 0));
            if (!failed(error)) error = Dword(x.invoke(made[i].object.get(), set_output_type, 0, type, 0));
            result(i, failed(error) ? unknown : software);
            if (failed(error) && !hr) hr = error;
        }
        if (hr) return hr;
        voice->effects = std::move(made);
        return s_ok;
    }
    Va AcquireResources(Context& x) {
        acquired = true;
        if (x.arg(3))
            for (Dword i = 0; i < std::min<std::size_t>(x.u32(2), voice->effects.size()); ++i) x.memory.write(x.arg(3) + 4 * i, Dword(2)); // DSFXR_LOCSOFTWARE
        return s_ok;
    }
    Va GetObjectInPath(Context& x) {
        constexpr Guid any = guid(0xaa114de5, 0xc262, 0x4169, {0xa1, 0xc8, 0x23, 0xd6, 0x98, 0xcc, 0x73, 0xb5});
        if (!x.arg(4)) return e_invalid_arg;
        if (!(flags & caps_effects)) return ds_no_control;
        const auto wanted = x.id(1);
        auto index = x.u32(2);
        for (const auto& e : voice->effects) {
            if (wanted != any && wanted != e.id) continue;
            if (index--) continue;
            const auto keep = Ptr::add(x, e.object.get());
            x.put(4, Va{0});
            return x.invoke(keep.get(), 0, x.arg(3), x.arg(4));
        }
        return ds_not_found;
    }

    // ---- IDirectSoundNotify
    Va SetNotificationPositions(Context& x) {
        struct Position { Dword offset, pad; Va event; };
        const auto count = x.u32(1);
        if (count && !x.arg(2)) return e_invalid_arg;
        if (count > 100000) return e_invalid_arg; // DSBNOTIFICATIONS_MAX
        advance(x, owner->device);
        if (voice->playing) return ds_invalid_call;
        const auto wanted = read_array<Position>(x.memory, x.arg(2), count);
        if (std::ranges::any_of(wanted, [&](const Position& p) { return p.offset != no_offset && p.offset >= voice->samples->size; })) return e_invalid_arg;
        voice->notices.clear();
        for (const auto& p : wanted) voice->notices.push_back({p.offset, p.event});
        return s_ok;
    }

    // ---- IDirectSound3DBuffer
    void refresh() { if (!primary) voice->source = source; }
    template<class F> Va change(Context& x, unsigned at, F edit) {
        advance(x, owner->device);
        edit(next_source);
        if (!(x.u32(at) & 1)) { // DS3D_DEFERRED
            edit(source);
            refresh();
        }
        return s_ok;
    }
    template<class T> Va answer(Context& x, const T& value) { return x.put(1, value) ? s_ok : e_invalid_arg; }
    static Vector vector_of(Context& x, unsigned at) { return {x.call.fp<float>(at), x.call.fp<float>(at + 1), x.call.fp<float>(at + 2)}; }
    static bool valid(const Source3d& s) {
        return s.inside <= 360 && s.outside <= 360 && s.inside <= s.outside && s.outside_volume <= 0 && s.outside_volume >= -10000 && s.mode <= 2;
    }
    Va GetAllParameters(Context& x) {
        if (!x.arg(1) || x.memory.read<Dword>(x.arg(1)) < sizeof(Source3d)) return e_invalid_arg;
        return answer(x, source);
    }
    Va GetConeAngles(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        x.put(2, source.outside);
        return answer(x, source.inside);
    }
    Va GetConeOrientation(Context& x) { return answer(x, source.cone); }
    Va GetConeOutsideVolume(Context& x) { return answer(x, source.outside_volume); }
    Va GetMaxDistance(Context& x) { return answer(x, source.farthest); }
    Va GetMinDistance(Context& x) { return answer(x, source.nearest); }
    Va GetMode(Context& x) { return answer(x, source.mode); }
    Va GetPosition(Context& x) { return answer(x, source.position); }
    Va GetVelocity(Context& x) { return answer(x, source.velocity); }
    Va SetAllParameters(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        const auto wanted = x.memory.read<Source3d>(x.arg(1));
        if (wanted.size < sizeof(Source3d) || !valid(wanted)) return e_invalid_arg;
        return change(x, 2, [&](Source3d& s) { s = wanted; s.size = sizeof(Source3d); });
    }
    Va SetConeAngles(Context& x) {
        if (x.u32(2) > 360 || x.u32(1) > x.u32(2)) return e_invalid_arg;
        return change(x, 3, [&](Source3d& s) { s.inside = x.u32(1); s.outside = x.u32(2); });
    }
    Va SetConeOrientation(Context& x) { return change(x, 4, [&](Source3d& s) { s.cone = vector_of(x, 1); }); }
    Va SetConeOutsideVolume(Context& x) {
        if (x.i32(1) > 0 || x.i32(1) < -10000) return e_invalid_arg;
        return change(x, 2, [&](Source3d& s) { s.outside_volume = x.i32(1); });
    }
    Va SetMaxDistance(Context& x) { return change(x, 2, [&](Source3d& s) { s.farthest = x.call.fp<float>(1); }); }
    Va SetMinDistance(Context& x) { return change(x, 2, [&](Source3d& s) { s.nearest = x.call.fp<float>(1); }); }
    Va SetMode(Context& x) {
        if (x.u32(1) > 2) return e_invalid_arg;
        return change(x, 2, [&](Source3d& s) { s.mode = x.u32(1); });
    }
    Va SetPosition(Context& x) { return change(x, 4, [&](Source3d& s) { s.position = vector_of(x, 1); }); }
    Va SetVelocity(Context& x) { return change(x, 4, [&](Source3d& s) { s.velocity = vector_of(x, 1); }); }

    // ---- IDirectSound3DListener
    template<class F> Va change_listener(Context& x, unsigned at, F edit) {
        advance(x, owner->device);
        edit(owner->next_listener);
        if (!(x.u32(at) & 1)) {
            edit(owner->listener);
            owner->device->listener = owner->listener;
        }
        return s_ok;
    }
    // Two directions that are not the same make front and top, and top is
    // turned until it is upright on front.
    static bool orient(Vector& front, Vector& top) {
        const auto scale = [](Vector& v) {
            const auto size = std::sqrt(double(v.x) * v.x + double(v.y) * v.y + double(v.z) * v.z);
            if (!(size > 0) || !std::isfinite(size)) return false;
            v = {float(v.x / size), float(v.y / size), float(v.z / size)};
            return true;
        };
        if (!scale(front) || !scale(top)) return false;
        const auto along = front.x * top.x + front.y * top.y + front.z * top.z;
        if (std::abs(along) > 0.9999999f) return false;
        top = {top.x - along * front.x, top.y - along * front.y, top.z - along * front.z};
        return scale(top);
    }
    Va GetAllListener(Context& x) {
        if (!x.arg(1) || x.memory.read<Dword>(x.arg(1)) < sizeof(Listener)) return e_invalid_arg;
        return answer(x, owner->listener);
    }
    Va GetDistanceFactor(Context& x) { return answer(x, owner->listener.distance); }
    Va GetDopplerFactor(Context& x) { return answer(x, owner->listener.doppler); }
    Va GetOrientation(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        x.put(2, owner->listener.top);
        return answer(x, owner->listener.front);
    }
    Va GetListenerPosition(Context& x) { return answer(x, owner->listener.position); }
    Va GetRolloffFactor(Context& x) { return answer(x, owner->listener.rolloff); }
    Va GetListenerVelocity(Context& x) { return answer(x, owner->listener.velocity); }
    static bool factor(float value) { return value >= 0 && value <= 10; }
    Va SetAllListener(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        auto wanted = x.memory.read<Listener>(x.arg(1));
        if (wanted.size < sizeof(Listener) || !orient(wanted.front, wanted.top) || !(wanted.distance > 0) || !factor(wanted.rolloff) || !factor(wanted.doppler))
            return e_invalid_arg;
        return change_listener(x, 2, [&](Listener& l) { l = wanted; l.size = sizeof(Listener); });
    }
    Va SetDistanceFactor(Context& x) {
        const auto value = x.call.fp<float>(1);
        if (!(value > 0)) return e_invalid_arg;
        return change_listener(x, 2, [&](Listener& l) { l.distance = value; });
    }
    Va SetDopplerFactor(Context& x) {
        const auto value = x.call.fp<float>(1);
        if (!factor(value)) return e_invalid_arg;
        return change_listener(x, 2, [&](Listener& l) { l.doppler = value; });
    }
    Va SetOrientation(Context& x) {
        auto front = vector_of(x, 1), top = vector_of(x, 4);
        if (!orient(front, top)) return e_invalid_arg;
        return change_listener(x, 7, [&](Listener& l) { l.front = front; l.top = top; });
    }
    Va SetListenerPosition(Context& x) { return change_listener(x, 4, [&](Listener& l) { l.position = vector_of(x, 1); }); }
    Va SetRolloffFactor(Context& x) {
        const auto value = x.call.fp<float>(1);
        if (!factor(value)) return e_invalid_arg;
        return change_listener(x, 2, [&](Listener& l) { l.rolloff = value; });
    }
    Va SetListenerVelocity(Context& x) { return change_listener(x, 4, [&](Listener& l) { l.velocity = vector_of(x, 1); }); }
    Va CommitDeferredSettings(Context& x) {
        advance(x, owner->device);
        owner->device->listener = owner->listener = owner->next_listener;
        for (const auto& weak : owner->buffers)
            if (const auto b = weak.lock(); b && b->flags & caps_3d) {
                b->source = b->next_source;
                b->refresh();
            }
        return s_ok;
    }

    // ---- IKsPropertySet: no property of a sound card
    Va GetProperty(Context&) { return 0x80070492; } // E_PROP_SET_UNSUPPORTED
    Va QuerySupport(Context& x) {
        x.put(3, Dword(0));
        return 0x80070492;
    }
};

constexpr Method buffer_methods[] = {
    MEDIA_METHOD(Buffer, GetCaps), MEDIA_METHOD(Buffer, GetCurrentPosition), MEDIA_METHOD(Buffer, GetFormat), MEDIA_METHOD(Buffer, GetVolume),
    MEDIA_METHOD(Buffer, GetPan), MEDIA_METHOD(Buffer, GetFrequency), MEDIA_METHOD(Buffer, GetStatus), MEDIA_METHOD(Buffer, Initialize),
    MEDIA_METHOD(Buffer, Lock), MEDIA_METHOD(Buffer, Play), MEDIA_METHOD(Buffer, SetCurrentPosition), MEDIA_METHOD(Buffer, SetFormat),
    MEDIA_METHOD(Buffer, SetVolume), MEDIA_METHOD(Buffer, SetPan), MEDIA_METHOD(Buffer, SetFrequency), MEDIA_METHOD(Buffer, Stop),
    MEDIA_METHOD(Buffer, Unlock), MEDIA_METHOD(Buffer, Restore),
};
constexpr Method buffer8_methods[] = {MEDIA_METHOD(Buffer, SetFX), MEDIA_METHOD(Buffer, AcquireResources), MEDIA_METHOD(Buffer, GetObjectInPath)};
constexpr Method source_methods[] = {
    MEDIA_METHOD(Buffer, GetAllParameters), MEDIA_METHOD(Buffer, GetConeAngles), MEDIA_METHOD(Buffer, GetConeOrientation),
    MEDIA_METHOD(Buffer, GetConeOutsideVolume), MEDIA_METHOD(Buffer, GetMaxDistance), MEDIA_METHOD(Buffer, GetMinDistance), MEDIA_METHOD(Buffer, GetMode),
    MEDIA_METHOD(Buffer, GetPosition), MEDIA_METHOD(Buffer, GetVelocity), MEDIA_METHOD(Buffer, SetAllParameters), MEDIA_METHOD(Buffer, SetConeAngles),
    MEDIA_METHOD(Buffer, SetConeOrientation), MEDIA_METHOD(Buffer, SetConeOutsideVolume), MEDIA_METHOD(Buffer, SetMaxDistance),
    MEDIA_METHOD(Buffer, SetMinDistance), MEDIA_METHOD(Buffer, SetMode), MEDIA_METHOD(Buffer, SetPosition), MEDIA_METHOD(Buffer, SetVelocity),
};
constexpr Method listener_methods[] = {
    MEDIA_METHOD(Buffer, GetAllListener), MEDIA_METHOD(Buffer, GetDistanceFactor), MEDIA_METHOD(Buffer, GetDopplerFactor),
    MEDIA_METHOD(Buffer, GetOrientation), MEDIA_METHOD(Buffer, GetListenerPosition), MEDIA_METHOD(Buffer, GetRolloffFactor),
    MEDIA_METHOD(Buffer, GetListenerVelocity), MEDIA_METHOD(Buffer, SetAllListener), MEDIA_METHOD(Buffer, SetDistanceFactor),
    MEDIA_METHOD(Buffer, SetDopplerFactor), MEDIA_METHOD(Buffer, SetOrientation), MEDIA_METHOD(Buffer, SetListenerPosition),
    MEDIA_METHOD(Buffer, SetRolloffFactor), MEDIA_METHOD(Buffer, SetListenerVelocity), MEDIA_METHOD(Buffer, CommitDeferredSettings),
};
constexpr Method notify_methods[] = {MEDIA_METHOD(Buffer, SetNotificationPositions)};
constexpr Method property_methods[] = {
    MEDIA_METHOD(Buffer, GetProperty), {"Set", &bound<Buffer, &Buffer::GetProperty>}, MEDIA_METHOD(Buffer, QuerySupport),
};
constexpr Guid sound_iid(Dword first) { return guid(first, 0x4981, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}); }
constexpr Guid capture_iid(Dword first) { return guid(first, 0x89cd, 0x11d0, {0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16}); }
constexpr Guid iid_property_set = guid(0x31efac30, 0x515c, 0x11d0, {0xa9, 0xaa, 0x00, 0xaa, 0x00, 0x61, 0xbe, 0x93});
constexpr Interface buffer_type{"IDirectSoundBuffer", sound_iid(0x279afa85), nullptr, buffer_methods};
constexpr Interface buffer8_type{"IDirectSoundBuffer8", guid(0x6825a449, 0x7524, 0x4d82, {0x92, 0x0f, 0x50, 0xe3, 0x6a, 0xb3, 0xab, 0x1e}), &buffer_type, buffer8_methods};
constexpr Interface source_type{"IDirectSound3DBuffer", sound_iid(0x279afa86), nullptr, source_methods};
constexpr Interface listener_type{"IDirectSound3DListener", sound_iid(0x279afa84), nullptr, listener_methods};
constexpr Interface notify_type{"IDirectSoundNotify", capture_iid(0xb0210783), nullptr, notify_methods};
constexpr Interface property_type{"BufferPropertySet", iid_property_set, nullptr, property_methods};

// ---- DirectSound -------------------------------------------------------

struct BufferDesc { // DSBUFFERDESC, and with 24 bytes its first version
    Dword size, flags, bytes, reserved;
    Va format;
    Guid algorithm;
};
static_assert(sizeof(BufferDesc) == 40);

extern const Interface sound_unknown, sound_type, sound8_type;

// Keeps the multithreaded apartment the device's work lives in.
struct Apartment {
    Va cookie{};
    void enter(Context& x) {
        const Scratch cell(x, 8);
        if (!failed(Dword(x.system("ole32.dll", "CoIncrementMTAUsage", Va{cell})))) cookie = x.memory.read<Va>(cell);
    }
    void leave(Context& x) { if (const auto c = std::exchange(cookie, 0)) x.system("ole32.dll", "CoDecrementMTAUsage", c); }
};

class DirectSound : public Object {
public:
    const bool eight;
    std::shared_ptr<Sound3d> shared = std::make_shared<Sound3d>();
    std::shared_ptr<Buffer> primary; // one reference is ours
    Dword speakers{0x00140004};      // DSSPEAKER_STEREO, _GEOMETRY_WIDE
    Apartment apartment;

    explicit DirectSound(bool e) : eight(e) {}
    std::vector<const Interface*> interfaces() const override { return {&sound_unknown, eight ? &sound8_type : &sound_type}; }
    int counter(const Interface& t) const override { return &t != &sound_unknown; }
    void closing(Context& x) override {
        // The buffers end with the device, though the objects may live on.
        for (const auto& weak : shared->buffers)
            if (const auto b = weak.lock()) stop(*shared->device, *b->voice);
        if (primary) x.core.release(x, *std::exchange(primary, nullptr));
        apartment.leave(x);
    }

    Dword start(Context& x, Va id) {
        if (shared->open) return ds_initialized;
        if (!playback(x, id)) return ds_no_driver;
        shared->open = true;
        shared->level = level_normal;
        apartment.enter(x);
        return s_ok;
    }

    Va CreateSoundBuffer(Context& x) {
        if (!shared->open) return ds_uninitialized;
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        x.put(2, Va{0});
        if (x.arg(3)) return class_no_aggregation;
        BufferDesc d{};
        d.size = x.memory.read<Dword>(x.arg(1));
        if (d.size != 24 && d.size != sizeof(BufferDesc)) return e_invalid_arg;
        x.memory.read(x.arg(1), &d, d.size);
        if ((d.flags & caps_hardware) && (d.flags & caps_software)) return e_invalid_arg;
        if (d.flags & caps_primary) {
            if (d.format || d.flags & caps_effects) return e_invalid_arg;
            if (!primary) {
                primary = x.core.make<Buffer>(shared, true);
                primary->voice->samples = std::make_shared<Samples>(x, primary_bytes);
                primary->set_format(Wave::pcm(2, 44100, 16));
                primary->setup(d.flags);
            } else if (primary->references() == 1) primary->setup(d.flags); // nobody uses it now
            const auto face = primary->pointer(buffer_type);
            primary->add_ref(face);
            x.put(2, face);
            return s_ok;
        }
        if (!d.format || d.bytes < 4 || d.bytes > 0x0fffffff) return e_invalid_arg;
        auto format = Wave::read(x.memory, d.format);
        if (const auto hr = check_format(format, false)) return hr;
        // DirectSound 8 moves only single channels through space.
        if (eight && d.flags & caps_3d && (d.flags & caps_pan || format.channels != 1)) return e_invalid_arg;
        if (d.flags & caps_hardware) return ds_invalid_call; // there is no hardware mixer
        const auto b = x.core.make<Buffer>(shared, false);
        b->voice->format = format;
        b->voice->frequency = format.rate;
        b->voice->samples = std::make_shared<Samples>(x, (d.bytes + format.align - 1) / format.align * format.align);
        if (silence(format)) b->voice->samples->silence(silence(format));
        b->setup(d.flags);
        return adopt(x, b, 2);
    }
    Va adopt(Context& x, const std::shared_ptr<Buffer>& b, unsigned out) {
        std::erase_if(shared->buffers, [](const auto& w) { return w.expired(); });
        shared->buffers.push_back(b);
        return x.give(x.arg(out), b, buffer_type);
    }
    Va GetCaps(Context& x) {
        if (!shared->open) return ds_uninitialized;
        struct Caps { // DSCAPS
            Dword size, flags, lowest_rate, highest_rate, primaries, hardware[15], transfer_rate, overhead, reserved[2];
        };
        static_assert(sizeof(Caps) == 96);
        if (!x.arg(1) || x.memory.read<Dword>(x.arg(1)) < sizeof(Caps)) return e_invalid_arg;
        // Mono and stereo, 8 and 16 bit, in both kinds of buffer, at any
        // rate; certified, and nothing done by hardware.
        x.memory.write(x.arg(1), Caps{sizeof(Caps), 0xf5f, 100, 200000, 1, {}, 0, 0, {}});
        return s_ok;
    }
    Va DuplicateSoundBuffer(Context& x) {
        if (!shared->open) return ds_uninitialized;
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        x.put(2, Va{0});
        const auto from = x.core.as<Buffer>(x.arg(1));
        if (!from) return e_invalid_arg;
        if (from->primary || from->flags & caps_effects) return ds_invalid_call;
        const auto b = x.core.make<Buffer>(shared, false);
        auto& v = *b->voice;
        v.format = from->voice->format;
        v.samples = from->voice->samples;
        v.frequency = from->voice->frequency;
        v.volume = from->voice->volume;
        v.pan = from->voice->pan;
        b->setup(from->flags);
        b->source = b->next_source = from->source;
        if (b->flags & caps_3d) b->refresh();
        return adopt(x, b, 2);
    }
    Va SetCooperativeLevel(Context& x) {
        if (!shared->open) return ds_uninitialized;
        const auto level = x.u32(2);
        if (level < level_normal || level > level_write_primary || !x.user("IsWindow", x.arg(1))) return e_invalid_arg;
        advance(x, shared->device);
        if (level == level_write_primary)
            for (const auto& weak : shared->buffers)
                if (const auto b = weak.lock()) stop(*shared->device, *b->voice);
        shared->level = level;
        if (primary) primary->apply_level();
        return s_ok;
    }
    Va Compact(Context&) { return !shared->open ? ds_uninitialized : shared->level < level_priority ? ds_need_priority : s_ok; }
    Va GetSpeakerConfig(Context& x) {
        if (!shared->open) return ds_uninitialized;
        return x.put(1, speakers) ? s_ok : e_invalid_arg;
    }
    Va SetSpeakerConfig(Context& x) {
        if (!shared->open) return ds_uninitialized;
        speakers = x.u32(1);
        return s_ok;
    }
    Va Initialize(Context& x) { return start(x, x.arg(1)); }
    Va VerifyCertification(Context& x) {
        if (!shared->open) return ds_uninitialized;
        return x.put(1, Dword(0)) ? s_ok : e_invalid_arg; // DS_CERTIFIED
    }
};
constexpr Method sound_methods[] = {
    MEDIA_METHOD(DirectSound, CreateSoundBuffer), MEDIA_METHOD(DirectSound, GetCaps), MEDIA_METHOD(DirectSound, DuplicateSoundBuffer),
    MEDIA_METHOD(DirectSound, SetCooperativeLevel), MEDIA_METHOD(DirectSound, Compact), MEDIA_METHOD(DirectSound, GetSpeakerConfig),
    MEDIA_METHOD(DirectSound, SetSpeakerConfig), MEDIA_METHOD(DirectSound, Initialize),
};
constexpr Method sound8_methods[] = {MEDIA_METHOD(DirectSound, VerifyCertification)};
constexpr Interface sound_unknown{"SoundUnknown", iid_unknown, nullptr, {}};
constexpr Interface sound_type{"IDirectSound", sound_iid(0x279afa83), nullptr, sound_methods};
constexpr Interface sound8_type{"IDirectSound8", guid(0xc50a7e93, 0xf395, 0x4834, {0x9e, 0xf6, 0x7f, 0xa9, 0x9d, 0xe5, 0x09, 0x66}), &sound_type, sound8_methods};

Dword create_sound(Context& x, bool eight) {
    if (!x.arg(1)) return e_invalid_arg;
    if (x.arg(2)) return class_no_aggregation;
    x.put(1, Va{0});
    const auto s = x.core.make<DirectSound>(eight);
    if (const auto hr = s->start(x, x.arg(0))) {
        x.core.release(x, *s);
        return hr;
    }
    return Dword(x.give(x.arg(1), s, sound_type));
}
Va DirectSoundCreate(Context& x) { return create_sound(x, false); }
Va DirectSoundCreate8(Context& x) { return create_sound(x, true); }

// ---- Recording: there is no device -------------------------------------

extern const Interface capture_type, duplex_type;

struct Capture : Object {
    std::vector<const Interface*> interfaces() const override { return {&sound_unknown, &capture_type}; }
    int counter(const Interface& t) const override { return &t != &sound_unknown; }
    Va Closed(Context&) { return ds_uninitialized; }
    Va Initialize(Context&) { return ds_no_driver; }
};
constexpr Method capture_methods[] = {
    {"CreateCaptureBuffer", &bound<Capture, &Capture::Closed>}, {"GetCaps", &bound<Capture, &Capture::Closed>}, MEDIA_METHOD(Capture, Initialize),
};
constexpr Interface capture_type{"IDirectSoundCapture", capture_iid(0xb0210781), nullptr, capture_methods};

struct Duplex : Object {
    std::vector<const Interface*> interfaces() const override { return {&sound_unknown, &duplex_type}; }
    int counter(const Interface& t) const override { return &t != &sound_unknown; }
    Va Initialize(Context& x) {
        if (!x.arg(3) || !x.arg(4) || !x.arg(7) || !x.arg(8)) return e_invalid_arg;
        x.put(7, Va{0});
        x.put(8, Va{0});
        return ds_no_driver;
    }
};
constexpr Method duplex_methods[] = {MEDIA_METHOD(Duplex, Initialize)};
constexpr Interface duplex_type{"IDirectSoundFullDuplex", guid(0xedcb4c7a, 0xdaab, 0x4216, {0xa4, 0x2e, 0x6c, 0x50, 0x59, 0x6d, 0xdc, 0x1d}), nullptr, duplex_methods};

Va DirectSoundCaptureCreate(Context& x) {
    if (!x.arg(1)) return e_invalid_arg;
    if (x.arg(2)) return class_no_aggregation;
    x.put(1, Va{0});
    return ds_no_driver;
}
Va DirectSoundFullDuplexCreate(Context& x) {
    if (x.arg(9)) return class_no_aggregation;
    if (!x.arg(2) || !x.arg(3) || !x.arg(6) || !x.arg(7) || !x.arg(8)) return e_invalid_arg;
    for (const auto out : {6, 7, 8}) x.put(out, Va{0});
    return ds_no_driver;
}
Va DirectSoundCaptureEnumerate(Context& x) { return x.arg(0) ? s_ok : e_invalid_arg; } // nothing to tell about

// ---- Devices -----------------------------------------------------------

Va text_in(Context& x, std::vector<Scratch>& keep, std::u16string_view text, bool wide) {
    keep.emplace_back(x, 2 * text.size() + 2);
    put_text(x.memory, keep.back(), text.size() + 1, text, wide);
    return keep.back();
}

template<bool wide> Va DirectSoundEnumerate(Context& x) {
    const auto callback = x.arg(0), context = x.arg(1);
    if (!callback) return e_invalid_arg;
    std::vector<Scratch> texts;
    const Scratch id(x, 16);
    x.memory.write(id, playback_device);
    const auto main = text_in(x, texts, u"Primary Sound Driver", wide), none = text_in(x, texts, u"", wide);
    if (!Dword(x.guest(callback, {0, main, none, context}))) return s_ok;
    const auto name = text_in(x, texts, device_name, wide), module = text_in(x, texts, device_module, wide);
    x.guest(callback, {Va{id}, name, module, context});
    return s_ok;
}
Va GetDeviceID(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_invalid_arg;
    if (!playback(x, x.arg(0))) return ds_no_driver;
    x.put(1, playback_device);
    return s_ok;
}

// The properties of the devices, for dxdiag and programs that look closer
// than DirectSoundEnumerate allows.
extern const Interface device_property_type;
struct DeviceProperties : Object {
    std::vector<Scratch> texts; // of the last description
    std::vector<const Interface*> interfaces() const override { return {&device_property_type}; }

    enum : Dword { mapping_a = 1, description_1, enumerate_1, mapping_w, description_a, description_w, enumerate_a, enumerate_w };
    static constexpr Guid set = guid(0x84624f82, 0x25ec, 0x11d1, {0xa4, 0xd8, 0x00, 0xc0, 0x4f, 0xc2, 0x8a, 0xca});
    static constexpr Dword size_of(Dword id) {
        switch (id) {
        case description_1: return 1580;
        case description_a: case description_w: return 56;
        case mapping_a: case mapping_w: return 32;
        default: return 16;
        }
    }
    static constexpr Dword wdm = 2; // DIRECTSOUNDDEVICE_TYPE_WDM; the data flow is render, zero

    // DSPROPERTY_DIRECTSOUNDDEVICE_DESCRIPTION_1_DATA, with both kinds of text.
    static void describe_both(Context& x, Va out) {
        x.memory.write(out, playback_device);
        put_text(x.memory, out + 16, 256, device_name, false);
        put_text(x.memory, out + 272, 256, device_name, true);
        put_text(x.memory, out + 784, 260, device_module, false);
        put_text(x.memory, out + 1044, 260, device_module, true);
        x.memory.write(out + 1564, std::array<Dword, 4>{wdm, 0, 0, 0});
    }
    void describe(Context& x, Va out, bool wide) {
        texts.clear();
        struct Description { Dword type, flow; Guid id; Va description, module, interface; Dword wave, pad; };
        static_assert(sizeof(Description) == 56);
        const auto name = text_in(x, texts, device_name, wide), module = text_in(x, texts, device_module, wide);
        const auto path = text_in(x, texts, u"\\\\?\\SWD#MMDEVAPI#" + std::u16string(device_module) + u"#{e6327cad-dcec-4949-ae8a-991e976a79d2}", wide);
        x.memory.write(out, Description{wdm, 0, playback_device, name, module, path, 0, 0});
    }
    Va Get(Context& x) {
        if (!x.arg(1) || x.id(1) != set) return 0x80070492;
        const auto id = x.u32(2);
        if (id < mapping_a || id > enumerate_w) return 0x80070490; // E_PROP_ID_UNSUPPORTED
        const auto size = size_of(id);
        const auto data = x.arg(5);
        x.put(7, size);
        if (!data || x.u32(6) < size) return e_invalid_arg;
        switch (id) {
        case mapping_a: case mapping_w: {
            const auto name = x.memory.read<Va>(data);
            if (!name) return e_invalid_arg;
            if (x.memory.read<Dword>(data + 8) || x.text(name, id == mapping_w) != device_name) return ds_no_driver;
            x.memory.write(data + 12, playback_device);
            return s_ok;
        }
        case description_1: case description_a: case description_w: {
            const auto at = data + (id == description_1 ? 0 : 8);
            if (!playback(x, at)) return ds_no_driver;
            id == description_1 ? describe_both(x, data) : describe(x, data, id == description_w);
            return s_ok;
        }
        default: {
            const auto callback = x.memory.read<Va>(data), context = x.memory.read<Va>(data + 8);
            if (!callback) return e_invalid_arg;
            const auto described = id == enumerate_1 ? description_1 : description_a;
            const Scratch block(x, size_of(described));
            id == enumerate_1 ? describe_both(x, block) : describe(x, block, id == enumerate_w);
            x.guest(callback, {Va{block}, context});
            return s_ok;
        }
        }
    }
    Va Set(Context&) { return 0x80070490; }
    Va QuerySupport(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        x.put(3, Dword(0));
        if (x.id(1) != set) return 0x80070492;
        if (x.u32(2) < mapping_a || x.u32(2) > enumerate_w) return 0x80070490;
        x.put(3, Dword(1)); // KSPROPERTY_SUPPORT_GET
        return s_ok;
    }
};
constexpr Method device_property_methods[] = {
    MEDIA_METHOD(DeviceProperties, Get), MEDIA_METHOD(DeviceProperties, Set), MEDIA_METHOD(DeviceProperties, QuerySupport),
};
constexpr Interface device_property_type{"DevicePropertySet", iid_property_set, nullptr, device_property_methods};

// ---- Classes -----------------------------------------------------------

template<bool eight> std::shared_ptr<Object> new_sound(Context& x) { return x.core.make<DirectSound>(eight); }
template<class T> std::shared_ptr<Object> new_object(Context& x) { return x.core.make<T>(); }

constexpr Guid class_private = guid(0x11ab3ec0, 0x25ec, 0x11d1, {0xa4, 0xd8, 0x00, 0xc0, 0x4f, 0xc2, 0x8a, 0xca});
constexpr Class classes[] = {
    {guid(0x47d4d946, 0x62e8, 0x11cf, {0x93, 0xbc, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}), new_sound<false>, false},
    {guid(0x3901cc3f, 0x84b5, 0x4fa4, {0xba, 0x35, 0xaa, 0x81, 0x72, 0xb8, 0xa0, 0x9b}), new_sound<true>, false},
    {capture_iid(0xb0210780), new_object<Capture>, false},
    {guid(0xe4bcac13, 0x7f99, 0x4908, {0x9a, 0x8e, 0x74, 0xe3, 0xbf, 0x24, 0xb6, 0xe1}), new_object<Capture>, false},
    {guid(0xfea4300c, 0x7959, 0x4147, {0xb2, 0x6a, 0x23, 0x77, 0xb9, 0xe7, 0xa9, 0x1d}), new_object<Duplex>, false},
};
// Not registered; only DllGetClassObject knows it.
constexpr Class private_class{class_private, new_object<DeviceProperties>, false};

extern const Interface factory_type;
struct Factory : Object {
    const Class& made;
    explicit Factory(const Class& c) : made(c) {}
    std::vector<const Interface*> interfaces() const override { return {&factory_type}; }
    Va CreateInstance(Context& x) {
        if (!x.arg(3)) return e_invalid_arg;
        x.put(3, Va{0});
        if (x.arg(1)) return class_no_aggregation;
        return x.give(x.arg(3), made.create(x), x.id(2));
    }
    Va LockServer(Context&) { return s_ok; }
};
constexpr Method factory_methods[] = {MEDIA_METHOD(Factory, CreateInstance), MEDIA_METHOD(Factory, LockServer)};
constexpr Interface factory_type{"SoundClassFactory", guid(1, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}), nullptr, factory_methods};

Va DllGetClassObject(Context& x) {
    if (!x.arg(2)) return e_invalid_arg;
    x.put(2, Va{0});
    const auto id = x.id(0);
    const auto* found = id == class_private ? &private_class : nullptr;
    for (const auto& c : classes)
        if (c.id == id) found = &c;
    if (!found) return 0x80040111; // CLASS_E_CLASSNOTAVAILABLE
    return x.give(x.arg(2), x.core.make<Factory>(*found), x.id(1));
}
Va DllCanUnloadNow(Context&) { return s_false; }

} // namespace

std::span<const Export> dsound_exports() {
    static constexpr Name dll = "dsound.dll";
    static constexpr Export exports[] = {
        {dll, "DirectSoundCreate", DirectSoundCreate, 1}, {dll, "DirectSoundEnumerateA", DirectSoundEnumerate<false>, 2},
        {dll, "DirectSoundEnumerateW", DirectSoundEnumerate<true>, 3}, {dll, "DllCanUnloadNow", DllCanUnloadNow, 4},
        {dll, "DllGetClassObject", DllGetClassObject, 5}, {dll, "DirectSoundCaptureCreate", DirectSoundCaptureCreate, 6},
        {dll, "DirectSoundCaptureEnumerateA", DirectSoundCaptureEnumerate, 7}, {dll, "DirectSoundCaptureEnumerateW", DirectSoundCaptureEnumerate, 8},
        {dll, "GetDeviceID", GetDeviceID, 9}, {dll, "DirectSoundFullDuplexCreate", DirectSoundFullDuplexCreate, 10},
        {dll, "DirectSoundCreate8", DirectSoundCreate8, 11}, {dll, "DirectSoundCaptureCreate8", DirectSoundCaptureCreate, 12},
    };
    return exports;
}
std::span<const Class> dsound_classes() { return classes; }

} // namespace transmute::win64::media
