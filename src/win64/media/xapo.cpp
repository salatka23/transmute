#include "win64/media/xapo.hpp"
#include "win64/media/audio_codec.hpp"
#include "win64/media/dsp.hpp"

#include <cstring>
#include <type_traits>

// The effects that come with XAudio2: volume meter, reverberation, and the
// equalizer, limiter, reverberation and echo of XAPOFX. Settings and defaults
// are the documented ones; how they sound is our own simple version of each.
namespace transmute::win64::media::xapo {
namespace {
using namespace dsp;

struct Processor : Object {
    bool old{};  // answers to the names of version 2.7
    Guid id{};
    std::u16string_view name;
    Dword in{}, out{}; // channels, while locked
    double rate{};
    bool changed{true};

    std::vector<const Interface*> interfaces() const override;
    virtual bool takes(Dword channels, Dword sample_rate) const { return channels >= 1 && channels <= 64 && sample_rate >= 1000 && sample_rate <= 200000; }
    virtual bool makes(Dword from, Dword to) const { return from == to; }
    virtual void prepare() {}
    // Interleaved frames; there is room for the wider of both sides.
    virtual void run(std::span<const float> from, std::span<float> to, std::size_t frames) = 0;
    virtual void configure(std::span<const Byte>) {} // XAPO's initialization data
    virtual void set(Context&, std::span<const Byte>) {}
    virtual void get(Context&, Va, std::size_t) {}

    Va GetRegistrationProperties(Context& x) {
        if (!x.arg(1)) return e_pointer;
        std::vector<Byte> about(registration_size);
        std::memcpy(about.data(), id.data(), 16);
        std::memcpy(about.data() + 16, name.data(), 2 * name.size());
        const Dword rest[] = {1, 0, makes(1, 2) ? 0xeu : 0x1fu, 1, 1, 1, 1}; // version, flags, buffers in and out
        std::memcpy(about.data() + 1040, rest, sizeof rest);
        const auto p = x.task_alloc(about.size());
        x.memory.write(p, about.data(), about.size());
        x.put(1, p);
        return s_ok;
    }
    Va supported(Context& x, bool input) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto other = Wave::read(x.memory, x.arg(1)), own = Wave::read(x.memory, x.arg(2));
        const auto from = input ? own.channels : other.channels, to = input ? other.channels : own.channels;
        const bool fits = own.kind() == tag_float && own.bits == 32 && own.rate == other.rate && takes(from, own.rate) && makes(from, to);
        if (fits) return s_ok;
        if (x.arg(3)) x.put(3, Va{0});
        return e_format;
    }
    Va IsInputFormatSupported(Context& x) { return supported(x, true); }
    Va IsOutputFormatSupported(Context& x) { return supported(x, false); }
    Va Initialize(Context& x) {
        if (x.arg(1) && x.u32(2)) configure(read_array<Byte>(x.memory, x.arg(1), x.u32(2)));
        return s_ok;
    }
    Va Reset(Context&) { return changed = true, s_ok; }
    Va LockForProcess(Context& x) {
        if (x.u32(1) != 1 || x.u32(3) != 1 || !x.arg(2) || !x.arg(4)) return e_invalid_arg;
        if (out) return e_fail;
        const auto a = Wave::read(x.memory, x.memory.read<Va>(x.arg(2))), b = Wave::read(x.memory, x.memory.read<Va>(x.arg(4)));
        if (a.rate != b.rate || !takes(a.channels, a.rate) || !makes(a.channels, b.channels)) return e_format;
        in = a.channels;
        out = b.channels;
        rate = a.rate;
        changed = true;
        return s_ok;
    }
    Va UnlockForProcess(Context&) { return in = out = 0, s_ok; }
    Va Process(Context& x) {
        if (!x.arg(2) || !x.arg(4) || !out) return s_ok;
        struct Area { Va data; Dword state, frames; };
        const auto from = x.memory.read<Area>(x.arg(2));
        auto to = x.memory.read<Area>(x.arg(4));
        const std::size_t frames = from.frames;
        auto sound = from.state == buffer_valid ? read_array<float>(x.memory, from.data, frames * in) : std::vector<float>(frames * in);
        std::vector<float> done(frames * out);
        if (std::exchange(changed, false)) prepare();
        if (x.u32(5)) run(sound, done, frames);
        else for (std::size_t i = 0; i < done.size(); ++i) done[i] = sound[i / out * in + i % out % in];
        x.memory.write(to.data, done.data(), 4 * done.size());
        to.frames = from.frames;
        to.state = from.state == buffer_valid || std::ranges::any_of(done, [](float v) { return v != 0; }) ? buffer_valid : buffer_silent;
        x.memory.write(x.arg(4), to);
        return s_ok;
    }
    Va CalcInputFrames(Context& x) { return x.u32(1); }
    Va CalcOutputFrames(Context& x) { return x.u32(1); }

    Va SetParameters(Context& x) {
        if (x.arg(1) && x.u32(2)) set(x, read_array<Byte>(x.memory, x.arg(1), x.u32(2)));
        return s_ok;
    }
    Va GetParameters(Context& x) {
        if (x.arg(1)) get(x, x.arg(1), x.u32(2));
        return s_ok;
    }
};
constexpr Method process_methods[] = {
    MEDIA_METHOD(Processor, GetRegistrationProperties), MEDIA_METHOD(Processor, IsInputFormatSupported), MEDIA_METHOD(Processor, IsOutputFormatSupported),
    MEDIA_METHOD(Processor, Initialize), MEDIA_METHOD(Processor, Reset), MEDIA_METHOD(Processor, LockForProcess), MEDIA_METHOD(Processor, UnlockForProcess),
    MEDIA_METHOD(Processor, Process), MEDIA_METHOD(Processor, CalcInputFrames), MEDIA_METHOD(Processor, CalcOutputFrames),
};
constexpr Method parameter_methods[] = {MEDIA_METHOD(Processor, SetParameters), MEDIA_METHOD(Processor, GetParameters)};
constexpr Interface process_type{"IXAPO", iid_xapo, nullptr, process_methods}, process27_type{"IXAPO", iid_xapo_27, nullptr, process_methods};
constexpr Interface parameters_type{"IXAPOParameters", iid_parameters, nullptr, parameter_methods},
                    parameters27_type{"IXAPOParameters", iid_parameters_27, nullptr, parameter_methods};
std::vector<const Interface*> Processor::interfaces() const {
    if (old) return {&process27_type, &parameters27_type};
    return {&process_type, &parameters_type};
}

// A processor whose parameters are one structure.
template<class P> struct Simple : Processor {
    P value;
    void set(Context&, std::span<const Byte> data) override {
        if (data.size() != sizeof(P)) return;
        std::memcpy(&value, data.data(), sizeof(P));
        changed = true;
    }
    void get(Context& x, Va at, std::size_t size) override { x.memory.write(at, &value, std::min(size, sizeof(P))); }
};

struct Meter : Processor {
    std::vector<float> peaks, means;
    void prepare() override { peaks.assign(in, 0), means.assign(in, 0); }
    void run(std::span<const float> from, std::span<float> to, std::size_t frames) override {
        prepare();
        for (std::size_t i = 0; i < from.size(); ++i) {
            to[i] = from[i];
            peaks[i % in] = std::max(peaks[i % in], std::abs(from[i]));
            means[i % in] += from[i] * from[i] / float(frames);
        }
        for (auto& m : means) m = std::sqrt(m);
    }
    void get(Context& x, Va at, std::size_t size) override {
        if (size < 20) return; // two arrays and their length, packed
        const auto n = 4 * std::min<std::size_t>(x.memory.read<Dword>(at + 16), peaks.size());
        if (const auto p = x.memory.read<Va>(at)) x.memory.write(p, peaks.data(), n);
        if (const auto p = x.memory.read<Va>(at + 8)) x.memory.write(p, means.data(), n);
    }
};

// XAUDIO2FX_REVERB_PARAMETERS. Version 2.8 added the switch at the end, 2.9
// one more delay among the bytes.
struct Reverb : Processor {
    float mix{100};
    Dword early_delay{5};
    std::array<Byte, 13> bytes{5, 5, 5, 6, 6, 27, 27, 8, 8, 8, 4, 8, 4};
    enum { late_delay, rear, side, left, right, matrix_left, matrix_right, early_diffusion, late_diffusion, low_gain, low_cutoff, high_gain, high_cutoff };
    struct { float filter_at{5000}, filter_all{}, filter_high{}, early{}, late{}, decay{1}, density{100}, size{100}; } rest;
    Dword no_late{};
    ReverbTail tail;

    bool takes(Dword channels, Dword sample_rate) const override { return channels <= 2 && sample_rate >= 20000 && sample_rate <= 48000; }
    bool makes(Dword from, Dword to) const override { return to == from || to == 6 || (from == 1 && to == 2); }
    std::vector<Byte> pack(std::size_t size) const {
        std::vector<Byte> out;
        const auto put = [&](const auto& v) {
            const auto* p = reinterpret_cast<const Byte*>(&v);
            out.insert(out.end(), p, p + sizeof v);
        };
        put(mix);
        put(early_delay);
        for (std::size_t i = 0; i < bytes.size(); ++i) if (i != side || size == 57) put(bytes[i]);
        put(rest);
        put(no_late);
        out.resize(std::min(size, out.size()));
        return out;
    }
    void set(Context&, std::span<const Byte> data) override {
        if (data.size() != 52 && data.size() != 56 && data.size() != 57) return;
        const auto get = [&](auto& v) { std::memcpy(&v, data.data(), sizeof v), data = data.subspan(sizeof v); };
        const bool sides = data.size() == 57, ends = data.size() > 52;
        get(mix);
        get(early_delay);
        for (std::size_t i = 0; i < bytes.size(); ++i) if (i != side || sides) get(bytes[i]);
        get(rest);
        if (ends) get(no_late);
        changed = true;
    }
    void get(Context& x, Va at, std::size_t size) override {
        const auto data = pack(size);
        x.memory.write(at, data.data(), data.size());
    }
    void prepare() override {
        const auto decay = std::max(0.1, double(rest.decay));
        tail.build(rate, decay, gain(double(bytes[high_gain]) - 8), (early_delay + double(bytes[late_delay])) / 1000);
        const auto high = std::clamp(gain(rest.filter_high), 1e-4, 1.0);
        for (auto& s : tail.sides) s.tone.tune(high > 0.999 ? rate : rest.filter_at * high / std::sqrt(1.0001 - high * high), rate);
    }
    void run(std::span<const float> from, std::span<float> to, std::size_t frames) override {
        const auto wet = std::clamp(mix, 0.0f, 100.0f) / 100, room = float(gain(rest.filter_all)), early = float(gain(rest.early)),
                   late = no_late ? 0 : float(gain(rest.late));
        for (std::size_t f = 0; f < frames; ++f) {
            float dry[2], ring[2];
            for (int e : {0, 1}) {
                auto& s = tail.sides[e];
                dry[e] = from[f * in + (in == 2 ? std::size_t(e) : 0)];
                s.input.write(float(s.tone.run(dry[e])) * room);
                ring[e] = early * s.input.read(rate * early_delay / 1000)
                        + late * float(tail.tail(e, s.input.read(rate * (early_delay + double(bytes[late_delay])) / 1000)));
            }
            for (Dword c = 0; c < out; ++c) {
                const int e = c & 1;
                const bool front = c < 2, low = c == 3;
                const auto own = out == 1 ? dry[0] : front ? dry[e] : 0;
                to[f * out + c] = own * (1 - wet) + (low || (out == 6 && c == 2) ? 0 : ring[out == 1 ? 0 : e] * wet);
            }
        }
    }
};

struct EqualizerValues { struct { float center, gain, width; } bands[4]{{100, 1, 1}, {800, 1, 1}, {2000, 1, 1}, {10000, 1, 1}}; };
struct Equalizer : Simple<EqualizerValues> {
    std::vector<std::array<Peak, 4>> filters;
    void prepare() override {
        filters.resize(in);
        for (auto& f : filters)
            for (int b = 0; b < 4; ++b) {
                const auto& v = value.bands[b];
                const auto was = f[std::size_t(b)];
                auto& now = f[std::size_t(b)] = {};
                now.tune(std::clamp(v.center, 20.0f, 20000.0f), std::clamp(v.width, 0.1f, 2.0f), 20 * std::log10(std::clamp(v.gain, 0.126f, 7.94f)), rate);
                now.x1 = was.x1, now.x2 = was.x2, now.y1 = was.y1, now.y2 = was.y2;
            }
    }
    void run(std::span<const float> from, std::span<float> to, std::size_t) override {
        for (std::size_t i = 0; i < from.size(); ++i) {
            double v = from[i];
            for (auto& f : filters[i % in]) v = f.run(v);
            to[i] = float(v);
        }
    }
};
struct LimiterValues { Dword release{6}, loudness{1000}; };
struct Limiter : Simple<LimiterValues> {
    double level{};
    void run(std::span<const float> from, std::span<float> to, std::size_t frames) override {
        const auto fall = std::exp(-1 / (rate * std::clamp<Dword>(value.release, 1, 20) / 100));
        const auto push = std::clamp<Dword>(value.loudness, 1, 1800) / 1000.0;
        for (std::size_t f = 0; f < frames; ++f) {
            double now{};
            for (Dword c = 0; c < in; ++c) now = std::max(now, std::abs(from[f * in + c]) * push);
            level = std::max(now, level * fall);
            for (Dword c = 0; c < in; ++c) to[f * in + c] = float(from[f * in + c] * push / std::max(1.0, level));
        }
    }
};
struct RoomValues { float diffusion{0.9f}, size{0.6f}; };
struct Room : Simple<RoomValues> {
    ReverbTail tail;
    bool takes(Dword channels, Dword sample_rate) const override { return channels <= 2 && sample_rate >= 22000 && sample_rate <= 48000; }
    void prepare() override { tail.build(rate, 0.2 + 2 * std::clamp(value.size, 0.0f, 1.0f), 0.5, 0); }
    void run(std::span<const float> from, std::span<float> to, std::size_t) override {
        const auto wet = 0.5f * std::clamp(value.diffusion, 0.0f, 1.0f);
        for (std::size_t i = 0; i < from.size(); ++i) to[i] = from[i] + wet * float(tail.tail(int(i % in), from[i]));
    }
};
struct EchoValues { float mix{0.5f}, feedback{0.5f}, delay{500}; };
struct Echo : Simple<EchoValues> {
    double longest{2000};
    std::vector<Delay> lines;
    double built{};
    void configure(std::span<const Byte> data) override {
        float wanted{};
        if (data.size() == 4) std::memcpy(&wanted, data.data(), 4);
        if (wanted >= 1 && wanted <= 2000) longest = wanted;
    }
    void prepare() override {
        if (lines.size() == in && built == rate) return; // the sound goes on through a change
        lines.assign(in, {});
        for (auto& l : lines) l.resize(rate * longest / 1000);
        built = rate;
    }
    void run(std::span<const float> from, std::span<float> to, std::size_t) override {
        const auto wet = std::clamp(value.mix, 0.0f, 1.0f), feedback = std::clamp(value.feedback, 0.0f, 1.0f);
        const auto back = rate * std::clamp(double(value.delay), 1.0, longest) / 1000 - 1;
        for (std::size_t i = 0; i < from.size(); ++i) {
            auto& l = lines[i % in];
            const auto late = l.read(back);
            l.write(from[i] + feedback * late);
            to[i] = from[i] * (1 - wet) + late * wet;
        }
    }
};

template<class T> std::shared_ptr<Processor> build(Context& x, bool old, const Guid& id, std::u16string_view name) {
    auto p = std::make_shared<T>();
    p->old = old;
    p->id = id;
    p->name = name;
    x.core.adopt(p);
    return p;
}
using Builder = std::shared_ptr<Processor> (*)(Context&, bool, const Guid&, std::u16string_view);
struct Kind { Guid id; std::u16string_view name; Builder build; };
constexpr Guid old_effect(Byte n) { return guid(0xa90bc001, 0xe897, 0xe897, {0x74, 0x39, 0x43, 0x55, 0, 0, 0, n}); }
constexpr Kind effects[] = {
    {old_effect(0), u"FXEQ", build<Equalizer>}, {old_effect(1), u"FXMasteringLimiter", build<Limiter>},
    {old_effect(2), u"FXReverb", build<Room>}, {old_effect(3), u"FXEcho", build<Echo>},
    {guid(0xf5e01117, 0xd6c4, 0x485a, {0xa3, 0xf5, 0x69, 0x51, 0x96, 0xf3, 0xdb, 0xfa}), u"FXEQ", build<Equalizer>},
    {guid(0xc4137916, 0x2be1, 0x46fd, {0x85, 0x99, 0x44, 0x15, 0x36, 0xf4, 0x98, 0x56}), u"FXMasteringLimiter", build<Limiter>},
    {guid(0x7d9aca56, 0xcb68, 0x4807, {0xb6, 0x32, 0xb1, 0x37, 0x35, 0x2e, 0x85, 0x96}), u"FXReverb", build<Room>},
    {guid(0x5039d740, 0xf736, 0x449a, {0x84, 0xd3, 0xa5, 0x62, 0x02, 0x55, 0x7b, 0x87}), u"FXEcho", build<Echo>},
};
// The volume meters and reverberations of versions 2.0 to 2.7.
constexpr Kind built_in[] = {
    {guid(0xc0c56f46, 0x29b1, 0x44e9, {0x99, 0x39, 0xa3, 0x2c, 0xe8, 0x68, 0x67, 0xe2}), u"AudioVolumeMeter", build<Meter>},
    {guid(0xc1e3f122, 0xa2ea, 0x442c, {0x85, 0x4f, 0x20, 0xd9, 0x8f, 0x83, 0x57, 0xa1}), u"AudioVolumeMeter", build<Meter>},
    {guid(0xf5ca7b34, 0x8055, 0x42c0, {0xb8, 0x36, 0x21, 0x61, 0x29, 0xeb, 0x7e, 0x30}), u"AudioVolumeMeter", build<Meter>},
    {guid(0xe180344b, 0xac83, 0x4483, {0x95, 0x9e, 0x18, 0xa5, 0xc5, 0x6a, 0x5e, 0x19}), u"AudioVolumeMeter", build<Meter>},
    {guid(0xc7338b95, 0x52b8, 0x4542, {0xaa, 0x79, 0x42, 0xeb, 0x01, 0x6c, 0x8c, 0x1c}), u"AudioVolumeMeter", build<Meter>},
    {guid(0x2139e6da, 0xc341, 0x4774, {0x9a, 0xc3, 0xb4, 0xe0, 0x26, 0x34, 0x7f, 0x64}), u"AudioVolumeMeter", build<Meter>},
    {guid(0xe48c5a3f, 0x93ef, 0x43bb, {0xa0, 0x92, 0x2c, 0x7c, 0xeb, 0x94, 0x6f, 0x27}), u"AudioVolumeMeter", build<Meter>},
    {guid(0xcac1105f, 0x619b, 0x4d04, {0x83, 0x1a, 0x44, 0xe1, 0xcb, 0xf1, 0x2d, 0x57}), u"AudioVolumeMeter", build<Meter>},
    {guid(0x6f6ea3a9, 0x2cf5, 0x41cf, {0x91, 0xc1, 0x21, 0x70, 0xb1, 0x54, 0x00, 0x63}), u"AudioReverb", build<Reverb>},
    {guid(0xf4769300, 0xb949, 0x4df9, {0xb3, 0x33, 0x00, 0xd3, 0x39, 0x32, 0xe9, 0xa6}), u"AudioReverb", build<Reverb>},
    {guid(0x629cf0de, 0x3ecc, 0x41e7, {0x99, 0x26, 0xf7, 0xe4, 0x3e, 0xeb, 0xec, 0x51}), u"AudioReverb", build<Reverb>},
    {guid(0x9cab402c, 0x1d37, 0x44b4, {0x88, 0x6d, 0xfa, 0x4f, 0x36, 0x17, 0x0a, 0x4c}), u"AudioReverb", build<Reverb>},
    {guid(0x8bb7778b, 0x645b, 0x4475, {0x9a, 0x73, 0x1d, 0xe3, 0x17, 0x0b, 0xd3, 0xaf}), u"AudioReverb", build<Reverb>},
    {guid(0xd06df0d0, 0x8518, 0x441e, {0x82, 0x2f, 0x54, 0x51, 0xd5, 0xc5, 0x95, 0xb8}), u"AudioReverb", build<Reverb>},
    {guid(0xcecec95a, 0xd894, 0x491a, {0xbe, 0xe3, 0x5e, 0x10, 0x6f, 0xb5, 0x9f, 0x2d}), u"AudioReverb", build<Reverb>},
    {guid(0x6a93130e, 0x1d53, 0x41d1, {0xa9, 0xcf, 0xe7, 0x58, 0x80, 0x0b, 0xb1, 0x79}), u"AudioReverb", build<Reverb>},
};

template<bool old> Va CreateFX(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_invalid_arg;
    x.put(1, Va{0});
    const auto wanted = x.id(0);
    const auto made = [&](const Kind& k) {
        const auto p = k.build(x, old, k.id, k.name);
        if (!old && x.arg(2) && x.u32(3)) p->configure(read_array<Byte>(x.memory, x.arg(2), x.u32(3)));
        return x.give(x.arg(1), p, iid_unknown);
    };
    for (const auto& k : effects) if (k.id == wanted) return made(k);
    if (old) for (const auto& k : built_in) if (k.id == wanted) return made(k);
    return class_not_registered;
}
template<class T> Va create_built_in(Context& x, const Guid& id, std::u16string_view name) {
    if (!x.arg(0)) return e_pointer;
    return x.give(x.arg(0), build<T>(x, false, id, name), iid_unknown);
}
Va CreateAudioVolumeMeter(Context& x) {
    return create_built_in<Meter>(x, guid(0x4fc3b166, 0x972a, 0x40cf, {0xbc, 0x37, 0x7d, 0xb0, 0x3d, 0xb2, 0xfb, 0xa3}), u"AudioVolumeMeter");
}
Va CreateAudioReverb(Context& x) {
    return create_built_in<Reverb>(x, guid(0xc2633b16, 0x471b, 0x4498, {0xb8, 0xc5, 0x4f, 0x09, 0x59, 0xe2, 0xec, 0x09}), u"AudioReverb");
}

template<std::size_t n> std::shared_ptr<Object> create(Context& x) { return built_in[n].build(x, true, built_in[n].id, built_in[n].name); }

} // namespace
} // namespace transmute::win64::media::xapo

namespace transmute::win64::media {
using namespace xapo;

std::span<const Export> xapo_exports() {
    static constexpr Export exports[] = {
        {"xapofx1_1.dll", "CreateFX", CreateFX<true>}, {"xapofx1_2.dll", "CreateFX", CreateFX<true>}, {"xapofx1_3.dll", "CreateFX", CreateFX<true>},
        {"xapofx1_4.dll", "CreateFX", CreateFX<true>}, {"xapofx1_5.dll", "CreateFX", CreateFX<true>},
        {"xaudio2_8.dll", "CreateFX", CreateFX<false>, 4}, {"xaudio2_8.dll", "CreateAudioVolumeMeter", CreateAudioVolumeMeter, 3},
        {"xaudio2_8.dll", "CreateAudioReverb", CreateAudioReverb, 2},
        {"xaudio2_9.dll", "CreateFX", CreateFX<false>, 4}, {"xaudio2_9.dll", "CreateAudioVolumeMeter", CreateAudioVolumeMeter, 3},
        {"xaudio2_9.dll", "CreateAudioReverb", CreateAudioReverb, 2},
    };
    return exports;
}
std::span<const Class> xapo_classes() {
    static const auto classes = []<std::size_t... n>(std::index_sequence<n...>) {
        return std::array{Class{built_in[n].id, create<n>, false}...};
    }(std::make_index_sequence<std::size(built_in)>{});
    return classes;
}

} // namespace transmute::win64::media
