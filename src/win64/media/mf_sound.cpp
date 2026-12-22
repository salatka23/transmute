#include "win64/media/container.hpp"
#include "win64/media/host_codec.hpp"
#include "win64/media/mp3_object.hpp"
#include "win64/media/sound.hpp"
#include "win64/media/transform.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

// Media Foundation transforms for sound: the AAC and MP3 decoders, the AAC
// encoder and the converter between uncompressed formats.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword clean = 0x01000000;

// Gives sound without times of its own the ones that follow from its length.
class SoundClock {
    Time next_{};
public:
    void at(Time time) { next_ = time; }
    Time now() const { return next_; }
    Outcome stamp(std::vector<Byte> data, const SoundLayout& l) {
        const auto length = frames_time(data.size() / l.frame(), l.rate);
        Outcome o{std::move(data), next_, length, true};
        next_ += length;
        return o;
    }
    void reset() { next_ = 0; }
};

// ---- AAC decoder -------------------------------------------------------

struct AacDecoder : ByteTransform {
    std::unique_ptr<SoundDecoder> decoder;
    std::vector<Byte> config; // what the decoder was opened with
    SoundClock clock;
    Dword framing{};          // MF_MT_AAC_PAYLOAD_TYPE; 1: ADTS
    void setup(Context& x) {
        attributes = x.core.make<PlainAttributes>();
        attributes->items.set(mft_dynamic_change, 0);
    }
    std::vector<const Interface*> interfaces() const override { return {&transform_type}; }

    std::vector<Items> input_types() override {
        std::vector<Items> list;
        const auto add = [&](const Guid& subtype, std::optional<Dword> payload) {
            auto t = typed(major_audio, subtype);
            t.set(mt_prefer_wfx, 1);
            t.set(mt_bits, 32);
            t.set(mt_channels, 6);
            t.set(mt_block_align, 24);
            t.set(mt_rate, 48000);
            t.set(mt_average_bytes, 1152000);
            if (payload) {
                t.set(mt_aac_profile, 0);
                t.set(mt_aac_payload, *payload);
                std::vector<Byte> tail(12);
                tail[0] = Byte(*payload);
                t.set(mt_user_data, Value::bytes(std::move(tail)));
            }
            list.push_back(std::move(t));
        };
        add(audio_aac, 0);
        add(audio_raw_aac, {});
        add(audio_aac, 1);
        add(audio_aac, 3);
        add(audio_adts, {});
        return list;
    }

    static std::span<const Byte> config_of(const Items& type) {
        const auto* data = type.blob(mt_user_data);
        if (!data) return {};
        const std::size_t skip = same_id(type, mt_subtype, audio_aac) ? 12 : 0;
        return data->size() > skip ? std::span(*data).subspan(skip) : std::span<const Byte>{};
    }
    static Dword channels_of(const Items& type) { return std::max(1u, type.u32(mt_channels, 2) ? type.u32(mt_channels, 2) : 2u); }

    Dword accept_input(Items& type) override {
        if (!type.id(mt_major_type) || !type.id(mt_subtype)) return e_no_attribute;
        const auto subtype = *type.id(mt_subtype);
        if (type.id(mt_major_type) != major_audio || (subtype != audio_aac && subtype != audio_raw_aac && subtype != audio_adts)) return e_media_type;
        if (!type.u32(mt_rate)) return e_no_attribute;
        if (channels_of(type) > 6) return e_media_type;
        const auto payload = subtype == audio_adts ? 1 : subtype == audio_aac ? type.u32(mt_aac_payload, 0) : 0;
        if (payload > 1) return e_media_type; // LATM and LOAS
        if (payload == 1) return s_ok;        // the stream describes itself
        if (!type.blob(mt_user_data)) return e_no_attribute;
        const auto config = config_of(type);
        const auto parsed = AacConfig::parse(config);
        // A rate outside the table takes three more bytes.
        if (!parsed || (((config[0] & 7) << 1 | config[1] >> 7) == 15 && config.size() < 5)) return e_media_type;
        if (parsed->rate == type.u32(mt_rate, 0)) return s_ok;
        const auto decoder = SoundDecoder::open(SoundFormat::aac, parsed->rate, Word(parsed->channels), config);
        return decoder && decoder->rate() == type.u32(mt_rate, 0) ? s_ok : e_media_type;
    }
    void input_changed() override {
        ByteTransform::input_changed();
        flush();
        decoder.reset();
        if (!in) return;
        framing = same_id(*in, mt_subtype, audio_adts) ? 1 : in->u32(mt_aac_payload, 0);
        const auto c = config_of(*in);
        if (!framing) open(std::vector(c.begin(), c.end()));
    }
    bool open(std::vector<Byte> wanted) {
        if (decoder && config == wanted) return true;
        config = std::move(wanted);
        const auto parsed = AacConfig::parse(config);
        decoder = parsed ? SoundDecoder::open(SoundFormat::aac, parsed->rate, Word(parsed->channels), config) : nullptr;
        return decoder != nullptr;
    }

    std::vector<Items> output_types() override {
        std::vector<Items> list;
        const auto channels = channels_of(*in), rate = decoder ? decoder->rate() : in->u32(mt_rate, 0);
        for (const auto n : {channels, 2u}) {
            for (const bool real : {true, false}) {
                auto t = pcm_type(real ? audio_float : audio_pcm, n, rate, real ? 32 : 16);
                if (const auto mask = usual_speakers(n)) t.set(mt_channel_mask, mask);
                else t.set(mt_prefer_wfx, 1);
                list.push_back(std::move(t));
            }
            if (channels <= 2) break;
        }
        return list;
    }
    Dword accept_output(Items& type) override {
        if (!type.id(mt_major_type) || !type.id(mt_subtype) || !type.u32(mt_bits) || !type.u32(mt_channels) || !type.u32(mt_rate)) return e_no_attribute;
        for (const auto& t : output_types())
            if (same_id(type, mt_major_type, major_audio) && type.id(mt_subtype) == t.id(mt_subtype) && type.u32(mt_bits) == t.u32(mt_bits) &&
                type.u32(mt_channels) == t.u32(mt_channels) && type.u32(mt_rate) == t.u32(mt_rate)) return s_ok;
        return e_media_type;
    }

    Dword input_info(StreamInfo& i) override { return i.flags = 0xf, s_ok; }
    Dword output_info(StreamInfo& i) override {
        i.flags = 1;
        i.size = 0xc000;
        return s_ok;
    }
    Dword empty_status() const override { return 0x300; } // MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE
    bool accepting() override { return ready.empty(); }

    Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time>) override {
        if (time) clock.at(*time);
        if (!framing) {
            packet(data);
            return s_ok;
        }
        while (data.size() >= 7 && data[0] == 0xff && (data[1] & 0xf6) == 0xf0) {
            const std::size_t skip = data[1] & 1 ? 7 : 9, size = Dword(data[3] & 3) << 11 | Dword(data[4]) << 3 | data[5] >> 5;
            if (size <= skip || size > data.size()) break;
            const auto object = (data[2] >> 6) + 1, rate = data[2] >> 2 & 15, channels = (data[2] & 1) << 2 | data[3] >> 6;
            if (open({Byte(object << 3 | rate >> 1), Byte(rate << 7 | channels << 3)})) packet(data.subspan(skip, size - skip));
            data = data.subspan(size);
        }
        return s_ok;
    }
    void packet(std::span<const Byte> data) {
        const auto layout = sound_layout(*out);
        if (!decoder || !layout) return;
        std::vector<float> sound;
        // A damaged packet leaves a gap in the stream, which goes on.
        if (!decoder->decode(data, sound) || sound.empty()) return;
        if (decoder->channels() != layout->channels)
            sound = mix_sound(sound, decoder->channels(), layout->channels, usual_mix(decoder->channels(), layout->channels));
        ready.push_back(clock.stamp(store_sound(sound, *layout), *layout));
    }
    void restart() override {
        if (decoder) decoder->reset();
        clock.reset();
    }
};

// ---- MP3 decoder -------------------------------------------------------

struct Mp3Decoder : ByteTransform, MediaObjectView, Mp3MediaObject {
    std::unique_ptr<SoundDecoder> decoder;
    std::vector<Byte> kept;   // input up to a whole frame
    std::vector<float> sound; // output up to a whole block
    SoundClock clock;
    bool started{};
    static constexpr Dword block = 1152;
    void setup(Context&) {}
    void closing(Context& x) override {
        release_buffer();
        ByteTransform::closing(x);
    }
    ByteTransform& transform() override { return *this; }
    std::vector<const Interface*> interfaces() const override { return {&transform_type, &mp3_object_type, &property_store_type}; }

    std::vector<Items> input_types() override {
        auto t = typed(major_audio, audio_mp3);
        t.set(mt_independent, 1);
        std::vector<Items> list;
        list.push_back(std::move(t));
        return list;
    }
    Dword accept_input(Items& type) override {
        if (!type.id(mt_major_type) || !type.id(mt_subtype) || !type.u32(mt_channels)) return e_no_attribute;
        if (type.id(mt_major_type) != major_audio || type.id(mt_subtype) != audio_mp3) return e_media_type;
        if (const auto n = *type.u32(mt_channels); n < 1 || n > 2) return e_media_type;
        if (!type.u32(mt_rate)) type.set(mt_rate, 44100);
        type.set(mt_prefer_wfx, 1);
        return s_ok;
    }
    void input_changed() override {
        ByteTransform::input_changed();
        flush();
        decoder.reset();
    }
    std::vector<Items> output_types() override {
        std::vector<Items> list;
        const auto channels = in->u32(mt_channels, 2), rate = in->u32(mt_rate, 0);
        for (auto n = channels; n; --n)
            for (const Dword bits : {32, 16, 8}) {
                auto t = pcm_type(bits == 32 ? audio_float : audio_pcm, n, rate, bits);
                if (bits == 32) t.set(mt_channel_mask, n == 1 ? 4 : 3);
                list.push_back(std::move(t));
            }
        return list;
    }
    Dword accept_output(Items& type) override {
        for (const auto& key : {mt_major_type, mt_subtype})
            if (!type.id(key)) return e_no_attribute;
        for (const auto& key : {mt_bits, mt_channels, mt_rate, mt_block_align, mt_average_bytes})
            if (!type.u32(key)) return e_no_attribute;
        const auto l = sound_layout(type);
        if (!same_id(type, mt_major_type, major_audio) || !l || l->channels > in->u32(mt_channels, 2) || l->rate != in->u32(mt_rate, 0)) return e_media_type;
        type.set(mt_independent, 1);
        type.set(mt_prefer_wfx, 1);
        return s_ok;
    }
    Dword input_info(StreamInfo& i) override {
        if (!in || !out) return e_type_not_set;
        i.alignment = 1;
        return s_ok;
    }
    Dword output_info(StreamInfo& i) override {
        if (!in || !out) return e_type_not_set;
        i.size = block * sound_layout(*out)->frame();
        i.alignment = 1;
        return s_ok;
    }
    Parts parts() const override {
        const auto l = sound_layout(*out);
        return {l->frame(), l->frame() * l->rate};
    }

    Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time>) override {
        const auto layout = *sound_layout(*out);
        if (time && kept.empty()) clock.at(*time - frames_time(sound.size() / layout.channels, layout.rate));
        kept.insert(kept.end(), data.begin(), data.end());
        std::size_t at = 0;
        while (at + 4 <= kept.size()) {
            const auto rest = std::span<const Byte>(kept).subspan(at);
            const auto h = MpegAudioHeader::parse(rest);
            if (!h || h->size < 8) { ++at; continue; }
            if (h->size > rest.size()) break;
            // Bytes that only look like a header are not followed by another.
            if (h->size + 4 <= rest.size() && !MpegAudioHeader::parse(rest.subspan(h->size))) { ++at; continue; }
            frame(*h, rest.first(h->size), layout);
            at += h->size;
        }
        kept.erase(kept.begin(), kept.begin() + std::ptrdiff_t(at));
        const std::size_t whole = block * layout.channels;
        // The first block is short by the delay of the decoder.
        while (true) {
            const auto size = whole - (first ? 528 * layout.channels : 0);
            if (sound.size() < size) break;
            ready.push_back(clock.stamp(store_sound(std::span(sound).first(size), layout), layout));
            sound.erase(sound.begin(), sound.begin() + std::ptrdiff_t(size));
            first = false;
        }
        return s_ok;
    }
    bool first{true};
    void frame(const MpegAudioHeader& h, std::span<const Byte> data, const SoundLayout& layout) {
        if (!decoder || decoder->rate() != h.rate || decoder->channels() != h.channels)
            decoder = SoundDecoder::open(h.layer == 1 ? SoundFormat::mpeg1 : h.layer == 2 ? SoundFormat::mpeg2 : SoundFormat::mpeg3, h.rate, h.channels, {});
        std::vector<float> decoded;
        if (!decoder || !decoder->decode(data, decoded)) return;
        if (h.channels != layout.channels) decoded = mix_sound(decoded, h.channels, layout.channels, usual_mix(h.channels, layout.channels));
        // The host leaves out its delay of 529 frames; the first block here lacks only 528.
        if (!std::exchange(started, true)) sound.assign(layout.channels, 0);
        sound.insert(sound.end(), decoded.begin(), decoded.end());
    }
    void finish() override {
        if (sound.empty()) return;
        const auto layout = *sound_layout(*out);
        ready.push_back(clock.stamp(store_sound(sound, layout), layout));
        sound.clear();
        begin();
    }
    void begin() {
        kept.clear();
        sound.clear();
        first = true;
        started = false;
        if (decoder) decoder->reset();
    }
    void restart() override {
        begin();
        clock.reset();
    }
};

// ---- Converter ---------------------------------------------------------

struct Converter;
extern const Interface resampler_type;
struct Converter : ByteTransform, MediaObjectView {
    std::optional<SoundLayout> from, to;
    std::unique_ptr<Resampler> resampler;
    std::vector<float> matrix, wanted_matrix;
    std::vector<Byte> kept; // part of a frame
    SoundClock clock;
    unsigned half{32};
    void setup(Context&) {}
    ByteTransform& transform() override { return *this; }
    std::vector<const Interface*> interfaces() const override {
        return {&transform_type, &media_object_type, &property_store_type, &property_bag_type, &resampler_type};
    }

    bool lists_early() const override { return true; }
    std::vector<Items> input_types() override {
        std::vector<Items> list;
        for (const auto& subtype : {audio_float, audio_pcm}) {
            auto t = typed(major_audio, subtype);
            t.set(mt_independent, 1);
            list.push_back(std::move(t));
        }
        return list;
    }
    std::vector<Items> output_types() override {
        auto list = input_types();
        for (const Dword bits : {32, 16}) {
            auto t = pcm_type(bits == 32 ? audio_float : audio_pcm, 2, 48000, bits);
            t.set(mt_prefer_wfx, 1);
            list.push_back(std::move(t));
        }
        return list;
    }
    static Dword accept(Items& type) {
        for (const auto& key : {mt_major_type, mt_subtype})
            if (!type.id(key)) return e_media_type;
        for (const auto& key : {mt_bits, mt_channels, mt_rate, mt_block_align, mt_average_bytes})
            if (!type.u32(key)) return e_media_type;
        const auto l = sound_layout(type);
        if (!same_id(type, mt_major_type, major_audio) || !l || type.u32(mt_block_align) != l->frame()) return e_media_type;
        type.set(mt_independent, 1);
        return s_ok;
    }
    Dword accept_input(Items& type) override {
        const auto hr = accept(type);
        if (!failed(hr) && !type.u32(mt_channel_mask))
            if (const auto n = *type.u32(mt_channels); n <= 2) type.set(mt_channel_mask, n == 1 ? 4 : 3);
        return hr;
    }
    Dword accept_output(Items& type) override {
        const auto hr = accept(type);
        if (!failed(hr)) type.set(mt_prefer_wfx, 1);
        return hr;
    }
    void input_changed() override { ByteTransform::input_changed(); prepare(); }
    void output_changed() override { prepare(); }
    void prepare() {
        flush();
        from = in ? sound_layout(*in) : std::nullopt;
        to = out ? sound_layout(*out) : std::nullopt;
        if (!from || !to) return;
        matrix = wanted_matrix.size() == std::size_t(from->channels) * to->channels ? wanted_matrix : usual_mix(from->channels, to->channels);
        begin();
    }
    void begin() { resampler = std::make_unique<Resampler>(from->rate, to->rate, to->channels, half); }

    Dword input_info(StreamInfo& i) override { return info(i, from); }
    Dword output_info(StreamInfo& i) override { return info(i, to); }
    Dword info(StreamInfo& i, const std::optional<SoundLayout>& l) const {
        if (!in || !out) return e_type_not_set;
        i.size = l->frame();
        i.alignment = 1;
        return s_ok;
    }
    Parts parts() const override { return to ? Parts{to->frame(), to->frame() * to->rate} : Parts{}; }

    Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time>) override {
        if (time && !running) clock.at(*time);
        running = true;
        kept.insert(kept.end(), data.begin(), data.end());
        const auto whole = kept.size() / from->frame() * from->frame();
        std::vector<float> sound, made;
        load_sound(std::span(kept).first(whole), *from, sound);
        kept.erase(kept.begin(), kept.begin() + std::ptrdiff_t(whole));
        resampler->push(mix_sound(sound, from->channels, to->channels, matrix), made);
        hand_out(made, 0);
        return s_ok;
    }
    bool running{};
    void hand_out(const std::vector<float>& sound, Dword status) {
        if (sound.empty()) return;
        ready.push_back(clock.stamp(store_sound(sound, *to), *to));
        ready.back().status = status;
    }
    void finish() override {
        std::vector<float> made;
        resampler->finish(made);
        hand_out(made, clean);
        running = false;
    }
    void restart() override {
        kept.clear();
        running = false;
        if (from && to) begin();
        clock.reset();
    }

    // IWMResamplerProps
    Va SetHalfFilterLength(Context& x) {
        if (x.i32(1) < 1 || x.i32(1) > 60) return e_invalid_arg;
        half = x.u32(1);
        if (from && to) begin();
        return s_ok;
    }
    Va SetUserChannelMtx(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!from || !to) return e_type_not_set;
        wanted_matrix = read_array<float>(x.memory, x.arg(1), std::size_t(from->channels) * to->channels);
        matrix = wanted_matrix;
        return s_ok;
    }
};
constexpr Method resampler_methods[] = {MEDIA_METHOD(Converter, SetHalfFilterLength), MEDIA_METHOD(Converter, SetUserChannelMtx)};
const Interface resampler_type{"IWMResamplerProps", guid(0xe7e9984f, 0xf09f, 0x4da4, {0x90, 0x3f, 0x6e, 0x2e, 0x0e, 0xfe, 0x56, 0xb5}), nullptr, resampler_methods};

// ---- AAC encoder -------------------------------------------------------

struct AacEncoder : ByteTransform {
    std::unique_ptr<SoundEncoder> encoder;
    SoundClock clock;
    std::optional<Time> length; // of a packet
    static constexpr Dword byte_rates[] = {12000, 16000, 20000, 24000};
    void setup(Context&) {}
    std::vector<const Interface*> interfaces() const override { return {&transform_type}; }

    bool output_first() const override { return true; }
    std::vector<Items> input_types() override {
        std::vector<Items> list;
        for (const Dword channels : {1, 2, 6})
            for (const Dword rate : {44100, 48000}) {
                if (out && (out->u32(mt_channels) != channels || out->u32(mt_rate) != rate)) continue;
                auto t = pcm_type(audio_pcm, channels, rate, 16);
                t.set(mt_prefer_wfx, 1);
                list.push_back(std::move(t));
            }
        return list;
    }
    static Items coded_type(Dword channels, Dword rate, Dword bytes) {
        constexpr Dword rates[] = {96000, 88200, 64000, 48000, 44100};
        const auto index = Dword(std::ranges::find(rates, rate) - std::begin(rates));
        const std::array<Byte, 2> config{Byte(2 << 3 | index >> 1), Byte(index << 7 | channels << 3)};
        AacConfig parsed;
        parsed.object_type = 2;
        parsed.channels = channels;
        parsed.rate = rate;
        auto t = aac_type(config, parsed, 8 * bytes);
        t.set(mt_aac_profile, 41);
        t.set(mt_compressed, 1);
        t.set(mt_fixed_size, 0);
        t.erase(mt_independent);
        std::vector<Byte> tail(12);
        tail[2] = 41;
        tail.insert(tail.end(), config.begin(), config.end());
        t.set(mt_user_data, Value::bytes(std::move(tail)));
        return t;
    }
    std::vector<Items> output_types() override {
        std::vector<Items> list;
        for (const Dword channels : {1, 2, 6})
            for (const Dword rate : {44100, 48000})
                for (const auto bytes : byte_rates)
                    if (!in || (in->u32(mt_channels) == channels && in->u32(mt_rate) == rate)) list.push_back(coded_type(channels, rate, channels > 2 ? 3 * bytes : bytes));
        return list;
    }
    static bool usable(const Items& t) {
        const auto channels = t.u32(mt_channels, 0), rate = t.u32(mt_rate, 0);
        return same_id(t, mt_major_type, major_audio) && t.u32(mt_bits, 0) == 16 && (channels == 1 || channels == 2 || channels == 6) && (rate == 44100 || rate == 48000);
    }
    static bool alike(const Items& a, const std::optional<Items>& b) {
        return !b || (a.u32(mt_channels) == b->u32(mt_channels) && a.u32(mt_rate) == b->u32(mt_rate));
    }
    Dword accept_input(Items& type) override {
        if (!same_id(type, mt_subtype, audio_pcm) || !usable(type) || !alike(type, out)) return e_media_type;
        const auto l = *sound_layout(type);
        type.set(mt_am_format, Value::id(format_wave));
        type.set(mt_block_align, l.frame());
        type.set(mt_average_bytes, l.frame() * l.rate);
        type.set(mt_bitrate, 8 * l.frame() * l.rate);
        type.set(mt_compressed, 0);
        type.set(mt_fixed_size, 1);
        type.set(mt_independent, 1);
        type.set(mt_prefer_wfx, 1);
        return s_ok;
    }
    Dword accept_output(Items& type) override {
        if (!same_id(type, mt_subtype, audio_aac) || !usable(type) || !type.u32(mt_average_bytes) || !alike(type, in) ||
            type.u32(mt_aac_payload, 0) > 1) return e_media_type;
        const auto channels = type.u32(mt_channels, 0), bytes = type.u32(mt_average_bytes, 0);
        if (std::ranges::find(byte_rates, channels > 2 ? bytes / 3 : bytes) == std::end(byte_rates)) return e_media_type;
        const auto complete = coded_type(channels, type.u32(mt_rate, 0), bytes);
        for (const auto& [key, value] : complete.list)
            if (!type.find(key) || key == mt_user_data) {
                if (value.type == vt_ui4) type.set(key, Dword(value.raw[0]));
                else if (value.type == vt_clsid) type.set(key, Value::id(value.guid));
                else type.set(key, Value::bytes(value.blob));
            }
        return s_ok;
    }
    void input_changed() override { flush(); encoder.reset(); }
    void output_changed() override { flush(); encoder.reset(); }
    Dword output_info(StreamInfo& i) override {
        if (in && out) i.size = 768 * std::max(2u, out->u32(mt_channels, 2));
        return s_ok;
    }

    Dword take(std::span<const Byte> data, std::optional<Time> time, std::optional<Time> duration) override {
        const auto layout = *sound_layout(*in);
        if (!encoder) encoder = SoundEncoder::open(layout.rate, Word(layout.channels), 8 * out->u32(mt_average_bytes, 0));
        if (!encoder) return e_fail;
        const auto frames = data.size() / layout.frame();
        if (time && !running) clock.at(*time);
        running = true;
        length = duration.value_or(0) > 0 && frames ? Time(double(*duration) * SoundEncoder::frames / double(frames) + 0.5) : frames_time(SoundEncoder::frames, layout.rate);
        std::vector<float> sound;
        load_sound(data, layout, sound);
        std::vector<std::vector<Byte>> packets;
        if (!encoder->encode(sound, packets)) return e_fail;
        hand_out(packets);
        return s_ok;
    }
    bool running{}, primed{};
    void hand_out(std::vector<std::vector<Byte>>& packets) {
        for (auto& p : packets) {
            // The first packet ends before the sound begins: it is all delay.
            if (!std::exchange(primed, true)) continue;
            if (out->u32(mt_aac_payload, 0) == 1) {
                const auto head = adts(p.size());
                p.insert(p.begin(), head.begin(), head.end());
            }
            ready.push_back({std::move(p), clock.now(), length, true});
            clock.at(clock.now() + *length);
        }
    }
    std::array<Byte, 7> adts(std::size_t size) const {
        const auto channels = out->u32(mt_channels, 2), index = out->u32(mt_rate, 0) == 48000 ? 3u : 4u;
        const auto whole = Dword(size + 7);
        return {0xff, 0xf1, Byte(1 << 6 | index << 2 | channels >> 2), Byte(channels << 6 | whole >> 11), Byte(whole >> 3), Byte(whole << 5 | 0x1f), 0xfc};
    }
    void finish() override {
        if (!encoder || !length) return;
        std::vector<std::vector<Byte>> packets;
        encoder->finish(packets);
        hand_out(packets);
        running = primed = false;
    }
    void restart() override {
        encoder.reset();
        running = primed = false;
        clock.reset();
    }
};

} // namespace

std::vector<OwnTransform> sound_transforms() {
    const auto types = [](std::initializer_list<Guid> subtypes) {
        std::vector<TypeInfo> list;
        for (const auto& s : subtypes) list.push_back({major_audio, s});
        return list;
    };
    std::vector<OwnTransform> list;
    list.push_back({{class_aac_decoder, category_audio_decoder, u"Microsoft AAC Audio Decoder MFT", 1, types({audio_aac, audio_raw_aac, audio_adts}),
                     types({audio_float, audio_pcm})}, make_transform<AacDecoder>, u""});
    list.push_back({{class_mp3_decoder, category_audio_decoder, u"MP3 Decoder MFT", 1, types({audio_mp3}), types({audio_pcm})},
                    make_transform<Mp3Decoder>, u"MP3 Decoder DMO"});
    list.push_back({{class_resampler, category_audio_effect, u"Resampler MFT", 1, types({audio_pcm, audio_float}), types({audio_pcm, audio_float})},
                    make_transform<Converter>, u"Resampler DMO"});
    list.push_back({{class_aac_encoder, category_audio_encoder, u"Microsoft AAC Audio Encoder MFT", 1, types({audio_pcm}), types({audio_aac})},
                    make_transform<AacEncoder>, u""});
    return list;
}

} // namespace transmute::win64::media::mf
