#include "win64/media/sound.hpp"
#include "win64/media/transform.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

// The standard effects of DirectSound: DirectX media objects that change
// sound in place. Their settings, ranges and defaults are the documented
// ones; how they sound is our own simple version of each.
namespace transmute::win64::media {
namespace {
using namespace mf;

constexpr double pi = std::numbers::pi;
double gain(double decibels) { return std::pow(10.0, decibels / 20); }

struct Setting { float low, high, start; bool whole{}; };

// A line of past samples to read from at any distance.
class Delay {
    std::vector<float> line_;
    std::size_t at_{};
public:
    void resize(double samples) { line_.assign(std::size_t(std::max(1.0, samples)) + 2, 0); at_ = 0; }
    float read(double back) const {
        back = std::clamp(back, 0.0, double(line_.size() - 2));
        const auto whole = std::size_t(back);
        const auto a = line_[(at_ + line_.size() - whole) % line_.size()], b = line_[(at_ + line_.size() - whole - 1) % line_.size()];
        return a + float(back - double(whole)) * (b - a);
    }
    void write(float value) { at_ = (at_ + 1) % line_.size(); line_[at_] = value; }
};

struct LowPass {
    double keep{}, last{};
    void tune(double cutoff, double rate) { keep = std::exp(-2 * pi * cutoff / rate); }
    double run(double in) { return last = in + keep * (last - in); }
};

// A second order filter that raises or lowers a band.
struct Peak {
    double b0{1}, b1{}, b2{}, a1{}, a2{}, x1{}, x2{}, y1{}, y2{};
    void tune(double center, double octaves, double decibels, double rate) {
        const auto w = 2 * pi * std::min(center, rate * 0.49) / rate, a = std::pow(10.0, decibels / 40);
        const auto alpha = std::sin(w) * std::sinh(std::numbers::ln2 / 2 * octaves * w / std::sin(w)), a0 = 1 + alpha / a;
        b0 = (1 + alpha * a) / a0;
        b1 = a1 = -2 * std::cos(w) / a0;
        b2 = (1 - alpha * a) / a0;
        a2 = (1 - alpha / a) / a0;
    }
    double run(double in) {
        const auto out = b0 * in + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = std::exchange(x1, in);
        y2 = std::exchange(y1, out);
        return out;
    }
};

extern const Interface in_place_type;

struct SoundEffect : ByteTransform, MediaObjectView {
    const std::span<const Setting> settings;
    std::vector<double> value;
    double rate{};
    unsigned channels{};
    bool changed{true};

    explicit SoundEffect(std::span<const Setting> s) : settings(s) { for (const auto& x : s) value.push_back(x.start); }
    void setup(Context&) {}
    ByteTransform& transform() override { return *this; }
    virtual const Interface& own() const = 0;
    std::vector<const Interface*> interfaces() const override { return {&media_object_type, &in_place_type, &own()}; }

    // Rebuilds what depends on the settings and forgets past sound.
    virtual void prepare() = 0;
    // One frame, of one or two channels.
    virtual void run(float* frame) = 0;

    // ---- Types: 8 and 16 bit, mono and stereo, the same on both sides.
    std::vector<Items> input_types() override {
        std::vector<Items> list;
        for (const Dword bits : {16, 8})
            for (const Dword n : {2, 1}) list.push_back(pcm_type(audio_pcm, n, 44100, bits));
        return list;
    }
    std::vector<Items> output_types() override {
        std::vector<Items> list;
        list.push_back(pcm_type(audio_pcm, *in->u32(mt_channels), *in->u32(mt_rate), *in->u32(mt_bits)));
        return list;
    }
    Dword accept_input(Items& type) override {
        const auto l = sound_layout(type);
        if (!same_id(type, mt_major_type, major_audio) || !l || l->channels < 1 || l->channels > 2 || !l->rate) return e_media_type;
        const auto bits = type.u32(mt_bits, 0);
        return bits == 8 || bits == 16 || (bits == 32 && same_id(type, mt_subtype, audio_float)) ? s_ok : e_media_type;
    }
    Dword accept_output(Items& type) override {
        if (const auto hr = accept_input(type)) return hr;
        for (const auto& key : {mt_channels, mt_rate, mt_bits})
            if (type.u32(key) != in->u32(key)) return e_media_type;
        return s_ok;
    }
    void input_changed() override {
        ByteTransform::input_changed();
        changed = true;
    }
    Parts parts() const override {
        const auto l = sound_layout(*out);
        return {l->frame(), l->frame() * l->rate};
    }
    Dword input_info(StreamInfo& i) override {
        i.size = sound_layout(*in)->frame();
        return s_ok;
    }
    Dword output_info(StreamInfo& i) override { return input_info(i); }

    std::vector<Byte> convert(std::span<const Byte> data) {
        const auto l = *sound_layout(*in);
        if (std::exchange(changed, false)) {
            rate = l.rate;
            channels = l.channels;
            prepare();
        }
        std::vector<float> sound;
        load_sound(data.first(data.size() / l.frame() * l.frame()), l, sound);
        for (std::size_t i = 0; i + channels <= sound.size(); i += channels) {
            run(&sound[i]);
            for (unsigned c = 0; c < channels; ++c) sound[i + c] = std::clamp(sound[i + c], -1.0f, 1.0f);
        }
        return store_sound(sound, l);
    }
    Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time> length) override {
        ready.push_back({convert(data), time, length, true});
        return s_ok;
    }
    void restart() override { changed = true; }

    // ---- IMediaObjectInPlace
    Va Process(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (!in || !out) return 0x80040203; // DMO_E_TYPE_NOT_SET
        if (x.u32(4) & 1 && !rings()) return s_false; // DMO_INPLACE_ZERO: silence after the end
        const auto done = convert(read_array<Byte>(x.memory, x.arg(2), x.u32(1)));
        x.memory.write(x.arg(2), done.data(), done.size());
        return rings() ? s_ok : s_false;
    }
    virtual bool rings() const { return false; } // sound goes on after the input
    Va GetLatency(Context& x) { return x.put(1, Time{0}) ? s_ok : e_pointer; }

    // ---- The settings
    Va SetAllParameters(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto raw = read_array<Dword>(x.memory, x.arg(1), settings.size());
        std::vector<double> wanted;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            const double v = settings[i].whole ? double(Long(raw[i])) : double(std::bit_cast<float>(raw[i]));
            if (!(v >= settings[i].low && v <= settings[i].high)) return e_invalid_arg;
            wanted.push_back(v);
        }
        if (wanted != value) changed = true;
        value = std::move(wanted);
        return s_ok;
    }
    Va GetAllParameters(Context& x) {
        if (!x.arg(1)) return e_pointer;
        for (std::size_t i = 0; i < value.size(); ++i)
            x.memory.write(x.arg(1) + 4 * i, settings[i].whole ? Dword(Long(value[i])) : std::bit_cast<Dword>(float(value[i])));
        return s_ok;
    }
};
constexpr Method in_place_methods[] = {MEDIA_METHOD(SoundEffect, Process), MEDIA_MISSING(Clone), MEDIA_METHOD(SoundEffect, GetLatency)};
constexpr Interface in_place_type{"IMediaObjectInPlace", guid(0x651b9ad0, 0x0fc7, 0x4aa9, {0x95, 0x38, 0xd8, 0x99, 0x31, 0x01, 0x07, 0x41}), nullptr, in_place_methods};
constexpr Method setting_methods[] = {MEDIA_METHOD(SoundEffect, SetAllParameters), MEDIA_METHOD(SoundEffect, GetAllParameters)};
constexpr Method reverb_methods[] = {
    MEDIA_METHOD(SoundEffect, SetAllParameters), MEDIA_METHOD(SoundEffect, GetAllParameters), MEDIA_MISSING(SetPreset), MEDIA_MISSING(GetPreset),
    MEDIA_MISSING(SetQuality), MEDIA_MISSING(GetQuality),
};
constexpr Interface gargle_type{"IDirectSoundFXGargle", guid(0xd616f352, 0xd622, 0x11ce, {0xaa, 0xc5, 0x00, 0x20, 0xaf, 0x0b, 0x99, 0xa3}), nullptr, setting_methods};
constexpr Interface chorus_type{"IDirectSoundFXChorus", guid(0x880842e3, 0x145f, 0x43e6, {0xa9, 0x34, 0xa7, 0x18, 0x06, 0xe5, 0x05, 0x47}), nullptr, setting_methods};
constexpr Interface flanger_type{"IDirectSoundFXFlanger", guid(0x903e9878, 0x2c92, 0x4072, {0x9b, 0x2c, 0xea, 0x68, 0xf5, 0x39, 0x67, 0x83}), nullptr, setting_methods};
constexpr Interface echo_type{"IDirectSoundFXEcho", guid(0x8bd28edf, 0x50db, 0x4e92, {0xa2, 0xbd, 0x44, 0x54, 0x88, 0xd1, 0xed, 0x42}), nullptr, setting_methods};
constexpr Interface distortion_type{"IDirectSoundFXDistortion", guid(0x8ecf4326, 0x455f, 0x4d8b, {0xbd, 0xa9, 0x8d, 0x5d, 0x3e, 0x9e, 0x3e, 0x0b}), nullptr, setting_methods};
constexpr Interface compressor_type{"IDirectSoundFXCompressor", guid(0x4bbd1154, 0x62f6, 0x4e2c, {0xa1, 0x5c, 0xd3, 0xb6, 0xc4, 0x17, 0xf7, 0xa0}), nullptr, setting_methods};
constexpr Interface equalizer_type{"IDirectSoundFXParamEq", guid(0xc03ca9fe, 0xfe90, 0x4204, {0x80, 0x78, 0x82, 0x33, 0x4c, 0xd1, 0x77, 0xda}), nullptr, setting_methods};
constexpr Interface room_type{"IDirectSoundFXI3DL2Reverb", guid(0x4b166a6a, 0x0d66, 0x43f3, {0x80, 0xe3, 0xee, 0x62, 0x80, 0xde, 0xe1, 0xa4}), nullptr, reverb_methods};
constexpr Interface reverb_type{"IDirectSoundFXWavesReverb", guid(0x46858c3a, 0x0dc6, 0x45e3, {0xb7, 0x60, 0xd4, 0xee, 0xf1, 0x6c, 0xb3, 0x25}), nullptr, setting_methods};

struct Gargle : SoundEffect {
    static constexpr Setting list[] = {{1, 1000, 20, true}, {0, 1, 0, true}}; // rate; triangle or square
    double phase{};
    Gargle() : SoundEffect(list) {}
    const Interface& own() const override { return gargle_type; }
    void prepare() override { phase = 0; }
    void run(float* f) override {
        const auto level = value[1] != 0 ? double(phase < 0.5) : std::abs(1 - 2 * phase);
        for (unsigned c = 0; c < channels; ++c) f[c] *= float(level);
        phase = std::fmod(phase + value[0] / rate, 1.0);
    }
};

// Chorus and flanger: a copy whose delay swings.
struct Swing : SoundEffect {
    enum { mix, depth, feedback, frequency, sine, delay, phase };
    Delay lines[2];
    double at{};
    using SoundEffect::SoundEffect;
    void prepare() override {
        for (auto& l : lines) l.resize(rate * (value[delay] * 2 + 1) / 1000);
        at = 0;
    }
    void run(float* f) override {
        for (unsigned c = 0; c < channels; ++c) {
            const auto p = std::fmod(at + (c ? (value[phase] - 2) / 4 + 1 : 0), 1.0); // -180, -90, 0, 90 and 180 degrees
            const auto swing = value[sine] != 0 ? std::sin(2 * pi * p) : 4 * std::abs(p - 0.5) - 1;
            const auto late = lines[c].read(rate * value[delay] / 1000 * (1 + swing * value[depth] / 100));
            lines[c].write(float(f[c] + late * value[feedback] / 100));
            f[c] = float(f[c] * (1 - value[mix] / 100) + late * value[mix] / 100);
        }
        at = std::fmod(at + value[frequency] / rate, 1.0);
    }
};
struct Chorus : Swing {
    static constexpr Setting list[] = {{0, 100, 50}, {0, 100, 10}, {-99, 99, 25}, {0, 10, 1.1f}, {0, 1, 1, true}, {0, 20, 16}, {0, 4, 3, true}};
    Chorus() : Swing(list) {}
    const Interface& own() const override { return chorus_type; }
};
struct Flanger : Swing {
    static constexpr Setting list[] = {{0, 100, 50}, {0, 100, 100}, {-99, 99, -50}, {0, 10, 0.25f}, {0, 1, 1, true}, {0, 4, 2}, {0, 4, 2, true}};
    Flanger() : Swing(list) {}
    const Interface& own() const override { return flanger_type; }
};

struct Echo : SoundEffect {
    static constexpr Setting list[] = {{0, 100, 50}, {0, 100, 50}, {1, 2000, 500}, {1, 2000, 500}, {0, 1, 0, true}}; // mix, feedback, left, right, swap
    Delay lines[2];
    Echo() : SoundEffect(list) {}
    const Interface& own() const override { return echo_type; }
    bool rings() const override { return true; }
    void prepare() override { for (int c : {0, 1}) lines[c].resize(rate * value[2 + c] / 1000); }
    void run(float* f) override {
        float late[2];
        for (unsigned c = 0; c < channels; ++c) late[c] = lines[c].read(rate * value[2 + c] / 1000 - 1);
        for (unsigned c = 0; c < channels; ++c) {
            lines[c].write(float(f[c] + late[value[4] != 0 && channels == 2 ? 1 - c : c] * value[1] / 100));
            f[c] = float(f[c] * (1 - value[0] / 100) + late[c] * value[0] / 100);
        }
    }
};

struct Distortion : SoundEffect {
    static constexpr Setting list[] = {{-60, 0, -18}, {0, 100, 15}, {100, 8000, 2400}, {100, 8000, 2400}, {100, 8000, 8000}}; // gain, edge, center, width, cutoff
    LowPass before[2];
    Peak after[2];
    Distortion() : SoundEffect(list) {}
    const Interface& own() const override { return distortion_type; }
    void prepare() override {
        const auto octaves = std::clamp(2 * std::asinh(value[3] / (2 * value[2])) / std::numbers::ln2, 0.05, 6.0);
        for (auto& l : before) l = {}, l.tune(value[4], rate);
        for (auto& p : after) p = {}, p.tune(value[2], octaves, 6, rate);
    }
    void run(float* f) override {
        const auto edge = std::sin(std::min(value[1], 99.0) / 100 * pi / 2), k = 2 * edge / (1 - edge), level = gain(value[0]);
        for (unsigned c = 0; c < channels; ++c) {
            auto v = before[c].run(f[c]);
            for (int i = 0; i < 3; ++i) v = (1 + k) * v / (1 + k * std::abs(v));
            f[c] = float(after[c].run(v) * level);
        }
    }
};

struct Compressor : SoundEffect {
    static constexpr Setting list[] = {{-60, 60, 0}, {0.01f, 500, 10}, {50, 3000, 200}, {-60, 0, -20}, {1, 100, 3}, {0, 4, 4}}; // gain, attack, release, threshold, ratio, predelay
    Delay lines[2];
    double level{};
    Compressor() : SoundEffect(list) {}
    const Interface& own() const override { return compressor_type; }
    void prepare() override {
        for (auto& l : lines) l.resize(rate * value[5] / 1000);
        level = 0;
    }
    void run(float* f) override {
        double peak{};
        for (unsigned c = 0; c < channels; ++c) peak = std::max(peak, double(std::abs(f[c])));
        const auto keep = std::exp(-1000 / (rate * value[peak > level ? 1 : 2]));
        level = peak + keep * (level - peak);
        const auto over = level > 0 ? 20 * std::log10(level) - value[3] : 0;
        const auto factor = gain(value[0] - (over > 0 ? over * (1 - 1 / value[4]) : 0));
        for (unsigned c = 0; c < channels; ++c) {
            lines[c].write(f[c]);
            f[c] = float(lines[c].read(rate * value[5] / 1000) * factor);
        }
    }
};

struct Equalizer : SoundEffect {
    static constexpr Setting list[] = {{80, 16000, 8000}, {1, 36, 12}, {-15, 15, 0}}; // center, width in semitones, gain
    Peak filters[2];
    Equalizer() : SoundEffect(list) {}
    const Interface& own() const override { return equalizer_type; }
    void prepare() override { for (auto& f : filters) f = {}, f.tune(value[0], value[1] / 12, value[2], rate); }
    void run(float* f) override { for (unsigned c = 0; c < channels; ++c) f[c] = float(filters[c].run(f[c])); }
};

// Both reverberations: comb filters whose loops lose the high tones faster,
// and two all-pass filters to blur them.
struct Reverb : SoundEffect {
    using SoundEffect::SoundEffect;
    static constexpr double combs[] = {29.7, 37.1, 41.1, 43.7}, blurs[] = {5.0, 1.7}; // milliseconds
    struct Side {
        Delay input, comb[4], blur[2];
        LowPass damp[4], tone;
    } sides[2];
    double loop[4]{};
    bool rings() const override { return true; }
    void build(double seconds, double high_ratio, double longest) {
        for (int s : {0, 1}) {
            sides[s] = {};
            sides[s].input.resize(rate * longest);
            for (int i = 0; i < 4; ++i) {
                const auto time = combs[i] / 1000 * (s ? 1.03 : 1); // the ears differ a little
                sides[s].comb[i].resize(rate * time);
                loop[i] = std::pow(10.0, -3 * time / seconds);
                // The part of the loop's gain that is left at 5 kHz.
                const auto high = std::clamp(std::pow(10.0, -3 * time / (seconds * std::max(0.001, high_ratio))) / loop[i], 1e-4, 1.0);
                sides[s].damp[i].tune(high > 0.999 ? rate : 5000 * high / std::sqrt(1.0001 - high * high), rate);
            }
            for (int i = 0; i < 2; ++i) sides[s].blur[i].resize(rate * blurs[i] / 1000);
        }
    }
    double tail(int s, double in) {
        auto& side = sides[s];
        double sum{};
        for (int i = 0; i < 4; ++i) {
            const auto late = side.comb[i].read(rate * combs[i] / 1000 * (s ? 1.03 : 1) - 1);
            side.comb[i].write(float(in + side.damp[i].run(late) * loop[i]));
            sum += late / 4;
        }
        for (int i = 0; i < 2; ++i) {
            const auto late = side.blur[i].read(rate * blurs[i] / 1000 - 1), entry = float(sum + 0.7 * late);
            side.blur[i].write(entry);
            sum = late - 0.7 * entry;
        }
        return sum;
    }
};
struct Room : Reverb {
    // Room, its high tones, rolloff, decay time and its ratio for high
    // tones, reflections and their delay, reverberation and its delay,
    // diffusion, density, and where high tones begin.
    static constexpr Setting list[] = {
        {-10000, 0, -1000, true}, {-10000, 0, -100, true}, {0, 10, 0}, {0.1f, 20, 1.49f}, {0.1f, 2, 0.83f}, {-10000, 1000, -2602, true},
        {0, 0.3f, 0.007f}, {-10000, 2000, 200, true}, {0, 0.1f, 0.011f}, {0, 100, 100}, {0, 100, 100}, {20, 20000, 5000},
    };
    Room() : Reverb(list) {}
    const Interface& own() const override { return room_type; }
    void prepare() override {
        build(value[3], value[4], value[6] + value[8]);
        const auto high = std::clamp(gain(value[1] / 100), 1e-4, 1.0);
        for (auto& s : sides) s.tone.tune(high > 0.999 ? rate : value[11] * high / std::sqrt(1.0001 - high * high), rate);
    }
    void run(float* f) override {
        const auto room = gain(value[0] / 100), early = gain(value[5] / 100), late = gain(value[7] / 100);
        for (unsigned c = 0; c < channels; ++c) {
            auto& s = sides[c];
            s.input.write(float(s.tone.run(f[c]) * room));
            f[c] += float(early * s.input.read(rate * value[6]) + late * tail(int(c), s.input.read(rate * (value[6] + value[8]))));
        }
    }
};
struct Waves : Reverb {
    static constexpr Setting list[] = {{-96, 0, 0}, {-96, 0, 0}, {0.001f, 3000, 1000}, {0.001f, 0.999f, 0.001f}}; // gain, mix, time, high tones
    Waves() : Reverb(list) {}
    const Interface& own() const override { return reverb_type; }
    void prepare() override { build(std::max(0.001, value[2] / 1000), value[3], 0); }
    void run(float* f) override {
        for (unsigned c = 0; c < channels; ++c) {
            const auto in = f[c] * gain(value[0]);
            f[c] = float(in + gain(value[1]) * tail(int(c), in));
        }
    }
};

template<class T> std::shared_ptr<Object> make_effect(Context& x) { return x.core.make<T>(); }

} // namespace

std::span<const Class> dsound_effect_classes() {
    static constexpr Class classes[] = {
        {guid(0xdafd8210, 0x5711, 0x4b91, {0x9f, 0xe3, 0xf7, 0x5b, 0x7a, 0xe2, 0x79, 0xbf}), make_effect<Gargle>},
        {guid(0xefe6629c, 0x81f7, 0x4281, {0xbd, 0x91, 0xc9, 0xd6, 0x04, 0xa9, 0x5a, 0xf6}), make_effect<Chorus>},
        {guid(0xefca3d92, 0xdfd8, 0x4672, {0xa6, 0x03, 0x74, 0x20, 0x89, 0x4b, 0xad, 0x98}), make_effect<Flanger>},
        {guid(0xef3e932c, 0xd40b, 0x4f51, {0x8c, 0xcf, 0x3f, 0x98, 0xf1, 0xb2, 0x9d, 0x5d}), make_effect<Echo>},
        {guid(0xef114c90, 0xcd1d, 0x484e, {0x96, 0xe5, 0x09, 0xcf, 0xaf, 0x91, 0x2a, 0x21}), make_effect<Distortion>},
        {guid(0xef011f79, 0x4000, 0x406d, {0x87, 0xaf, 0xbf, 0xfb, 0x3f, 0xc3, 0x9d, 0x57}), make_effect<Compressor>},
        {guid(0x120ced89, 0x3bf4, 0x4173, {0xa1, 0x32, 0x3c, 0xb4, 0x06, 0xcf, 0x32, 0x31}), make_effect<Equalizer>},
        {guid(0xef985e71, 0xd5c7, 0x42d4, {0xba, 0x4d, 0x2d, 0x07, 0x3e, 0x2e, 0x96, 0xf4}), make_effect<Room>},
        {guid(0x87fc0268, 0x9a55, 0x4360, {0x95, 0xaa, 0x00, 0x4a, 0x1d, 0x9d, 0xe2, 0x6c}), make_effect<Waves>},
    };
    return classes;
}

} // namespace transmute::win64::media
