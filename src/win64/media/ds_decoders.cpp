#include "win64/media/container.hpp"
#include "win64/media/ds_transform.hpp"
#include "win64/media/host_codec.hpp"
#include "win64/media/raster.hpp"
#include "win64/media/vfw.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

// The decoders of DirectShow: installable compressors for video and audio
// behind filters, and MPEG-1.
namespace transmute::win64::media::ds {
namespace {

Scratch bytes_of(Context& x, std::span<const Byte> data) {
    Scratch s(x, std::max<std::size_t>(data.size(), 1));
    x.memory.write(s, data.data(), data.size());
    return s;
}

// The uncompressed types a video decoder can be asked for.
struct Raw { Guid sub; Dword compression; Word bits; };
Format raw_format(const Raw& raw, const VideoFormat& in, Dword size) {
    VideoFormat v;
    v.frame_time = in.frame_time;
    v.bitmap.width = in.bitmap.width;
    v.bitmap.height = Long(rows(in.bitmap));
    v.bitmap.planes = in.bitmap.planes;
    v.bitmap.bits = raw.bits;
    v.bitmap.compression = raw.compression;
    v.bitmap.image_size = size;
    if (raw.compression == bi_bitfields) {
        constexpr Dword masks[] = {0xf800, 0x07e0, 0x001f};
        v.tail.resize(sizeof masks);
        std::memcpy(v.tail.data(), masks, sizeof masks);
    }
    Format f;
    f.major = major_video, f.sub = raw.sub, f.kind = format_video;
    f.sample_size = size;
    f.block = v.block();
    return f;
}

// ---- AVI Decompressor --------------------------------------------------

struct AviDecompressor : Transform {
    VideoFormat from, to;
    Va ic{};
    bool extended{}; // parts of the pictures are shown
    bool waits{};    // for a picture that needs no other

    AviDecompressor() { class_id = class_avi_decompressor; }
    void closing(Context& x) override {
        close(x);
        Filter::closing(x);
    }
    void close(Context& x) { if (const auto old = std::exchange(ic, 0)) vfw::close(x, old); }

    // The messages for a whole picture and for parts have no fixed distance.
    static Dword for_parts(Dword message) { return message == vfw::icm_decompress_query ? vfw::icm_decompress_ex_query : vfw::icm_decompress_ex_begin; }

    static Va locate(Context& x, const VideoFormat& v) {
        if (v.bitmap.compression == bi_rgb || v.bitmap.compression == bi_bitfields) return 0;
        const auto header = bytes_of(x, v.header());
        return vfw::locate(x, vfw::type_video, v.bitmap.compression, header, 0, vfw::mode_decompress);
    }
    Dword takes(Context& x, const Format& f) override {
        if (f.major != major_video || f.kind != format_video) return s_false;
        const auto v = VideoFormat::parse(f);
        if (!v || f.sub == null_guid || f.sub != bitmap_subtype(v->bitmap, v->tail)) return s_false;
        const auto found = locate(x, *v);
        if (!found) return s_false;
        vfw::close(x, found);
        return s_ok;
    }
    void taken(Context& x) override {
        close(x);
        from = *VideoFormat::parse(in->format);
        ic = locate(x, from);
    }

    static bool whole(const std::array<Long, 4>& r, const VideoFormat& v) {
        return r == std::array<Long, 4>{} || r == std::array{Long(0), Long(0), v.bitmap.width, Long(rows(v.bitmap))};
    }
    static bool in_parts(const VideoFormat& v, const VideoFormat& from) {
        return !(whole(v.source, from) && whole(v.target, v) && v.bitmap.width == from.bitmap.width) && !(whole(v.source, v) && whole(v.target, v));
    }
    struct Extended { // ICDECOMPRESSEX
        Dword flags{}, gap{};
        Va in{}, data{}, out{}, bits{};
        Long to_x{}, to_y{}, to_width{}, to_height{}, from_x{}, from_y{}, from_width{}, from_height{};
    };
    static Extended parts(const VideoFormat& v, const VideoFormat& from) {
        const auto s = whole(v.source, from) ? std::array{Long(0), Long(0), from.bitmap.width, Long(rows(from.bitmap))} : v.source;
        const auto t = whole(v.target, v) ? std::array{Long(0), Long(0), v.bitmap.width, Long(rows(v.bitmap))} : v.target;
        return {0, 0, 0, 0, 0, 0, t[0], t[1], t[2] - t[0], t[3] - t[1], s[0], s[1], s[2] - s[0], s[3] - s[1]};
    }
    Long ask(Context& x, Dword message, const VideoFormat& v) {
        const auto a = bytes_of(x, from.header()), b = bytes_of(x, v.header());
        if (!in_parts(v, from)) return Long(vfw::send(x, ic, message, a, b));
        auto p = parts(v, from);
        p.in = a, p.out = b;
        Scratch call(x, sizeof p);
        x.memory.write(call, p);
        return Long(vfw::send(x, ic, for_parts(message), call, sizeof p));
    }
    Dword makes(Context& x, const Format& f) override {
        if (!ic || f.major != major_video || f.kind != format_video) return s_false;
        const auto v = VideoFormat::parse(f);
        return v && ask(x, vfw::icm_decompress_query, *v) == vfw::ok ? s_ok : s_false;
    }
    std::vector<Format> proposals(Context& x) override {
        static constexpr Raw kinds[] = {
            {media_guid(fourcc('C', 'L', 'J', 'R')), fourcc('C', 'L', 'J', 'R'), 8}, {media_guid(fourcc('U', 'Y', 'V', 'Y')), fourcc('U', 'Y', 'V', 'Y'), 16},
            {media_guid(fourcc('Y', 'U', 'Y', '2')), fourcc('Y', 'U', 'Y', '2'), 16}, {rgb32, bi_rgb, 32}, {rgb24, bi_rgb, 24}, {rgb565, bi_bitfields, 16},
            {rgb555, bi_rgb, 16}, {rgb8, bi_rgb, 8}, {media_guid(fourcc('I', '4', '2', '0')), fourcc('I', '4', '2', '0'), 12}};
        std::vector<Format> list;
        for (const auto& k : kinds) {
            list.push_back(raw_format(k, from, Dword(row_bytes(from.bitmap.width, k.bits) * rows(from.bitmap))));
            if (k.bits != 8 || k.compression != bi_rgb) continue;
            // The colors are for the driver to choose.
            auto& f = list.back();
            f.block.resize(f.block.size() + 1024);
            const auto a = bytes_of(x, from.header()), b = bytes_of(x, std::span(f.block).subspan(48));
            if (vfw::send(x, ic, vfw::icm_decompress_get_palette, a, b) == vfw::ok) x.memory.read(b + 40, f.block.data() + 88, 1024);
            else f.block.resize(88);
        }
        return list;
    }
    void buffers(Properties& p) override {
        // Drivers that decode differences count on finding the picture before.
        p.count = 1;
        p.size = out->format.fixed ? Long(out->format.sample_size) : 0;
    }

    Dword begin(Context& x) override {
        if (!ic) return e_unexpected;
        to = *VideoFormat::parse(out->format);
        extended = in_parts(to, from);
        waits = true;
        return ask(x, vfw::icm_decompress_begin, to) == vfw::ok ? s_ok : e_fail;
    }
    void end(Context& x) override { if (ic) vfw::send(x, ic, extended ? vfw::icm_decompress_ex_end : vfw::icm_decompress_end); }
    Dword change(Context& x, const Format& f) override {
        if (f == out->format) return s_ok;
        const auto v = f.major == major_video && f.kind == format_video ? VideoFormat::parse(f) : std::nullopt;
        if (!v) return e_type_not_accepted;
        end(x);
        const auto old = std::exchange(to, *v);
        extended = in_parts(to, from);
        if (ask(x, vfw::icm_decompress_begin, to) == vfw::ok) return out->format = f, s_ok;
        to = old;
        extended = in_parts(to, from);
        ask(x, vfw::icm_decompress_begin, to);
        return e_type_not_accepted;
    }
    Dword receive(Context& x, SampleInfo& info) override {
        if (info.gap) waits = true;
        if (waits && !info.sync) return s_ok;
        Ptr sample;
        Va bits{};
        Dword room{};
        if (const auto hr = fresh(x, sample, bits, room); failed(hr)) return hr;
        const auto size = to.bitmap.image_size ? to.bitmap.image_size : Dword(image_bytes(to.bitmap));
        if (size > room) return e_overflow;
        auto header = from;
        header.bitmap.image_size = info.size;
        const auto a = bytes_of(x, header.header()), b = bytes_of(x, to.header());
        const Dword flags = (info.sync ? 0 : 0x10000000) | (info.preroll ? 0x20000000 : 0); // ICDECOMPRESS_NOTKEYFRAME, _PREROLL
        Long result;
        if (extended) {
            auto p = parts(to, from);
            p.flags = flags, p.in = a, p.data = info.data, p.out = b, p.bits = bits;
            Scratch call(x, sizeof p);
            x.memory.write(call, p);
            result = Long(vfw::send(x, ic, vfw::icm_decompress_ex, call, sizeof p));
        } else {
            result = vfw::decompress(x, ic, flags, a, info.data, b, bits);
        }
        // A damaged picture is left out, and those that build on it.
        if (result < 0) return waits = true, s_ok;
        waits = false;
        if (info.preroll) return s_ok;
        x.invoke(sample.get(), 12, size);
        SampleInfo o;
        o.start = info.start, o.stop = info.stop;
        o.sync = true, o.gap = info.gap;
        describe_sample(x, sample.get(), o);
        return out->deliver(x, sample.get());
    }
    void flush() override { waits = true; }
};

// ---- ACM Wrapper -------------------------------------------------------

struct AcmWrapper : Transform {
    Wave from;
    Va stream{};
    std::vector<Byte> held;
    std::optional<Time> next;
    AcmWrapper() { class_id = class_acm_wrapper; }
    std::array<std::u16string, 2> pin_names() const override { return {u"Input", u"Output"}; }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &persist_bag_type}; }

    static Dword open(Context& x, const Wave& a, const Wave& b, Va result) {
        const auto f = bytes_of(x, a.bytes()), t = bytes_of(x, b.bytes());
        return Dword(x.system("msacm32.dll", "acmStreamOpen", result, 0, f, t, 0, 0, 0, result ? 4 : 5)); // not in real time; only a question
    }
    static std::optional<Wave> suggested(Context& x, const Wave& a) {
        const auto f = bytes_of(x, a.bytes());
        auto wanted = Wave::pcm(a.channels, a.rate, 16).bytes();
        wanted.resize(64);
        const auto t = bytes_of(x, wanted);
        if (x.system("msacm32.dll", "acmFormatSuggest", 0, f, t, wanted.size(), 0x10000)) return {}; // ACM_FORMATSUGGESTF_WFORMATTAG
        return Wave::read(x.memory, t);
    }
    Dword takes(Context& x, const Format& f) override {
        const auto w = wave_of(f);
        if (!w || !w->channels || !w->rate || !w->align) return s_false;
        return suggested(x, *w) ? s_ok : s_false;
    }
    void taken(Context&) override { from = *wave_of(in->format); }
    Dword makes(Context& x, const Format& f) override {
        const auto w = wave_of(f);
        return w && w->kind() == tag_pcm && w->align && f.sub == audio_pcm && !open(x, from, *w, 0) ? s_ok : s_false;
    }
    std::vector<Format> proposals(Context& x) override {
        std::vector<Format> list;
        if (const auto w = suggested(x, from)) list.push_back(sound_format(*w));
        for (const Word bits : {Word(16), Word(8)}) {
            auto f = sound_format(Wave::pcm(from.channels, from.rate, bits));
            if (std::ranges::find(list, f) == list.end()) list.push_back(std::move(f));
        }
        return list;
    }
    void buffers(Properties& p) override {
        const auto w = *wave_of(out->format);
        p.count = std::max(p.count, Long(8));
        p.size = std::max(p.size, Long(std::max<Dword>(w.align, w.average / 8 / w.align * w.align)));
    }
    Dword begin(Context& x) override {
        Scratch cell(x, 8);
        next.reset();
        if (open(x, from, *wave_of(out->format), cell)) return e_fail;
        stream = x.memory.read<Va>(cell);
        return s_ok;
    }
    void end(Context& x) override { if (const auto old = std::exchange(stream, 0)) x.system("msacm32.dll", "acmStreamClose", old, 0); }
    void flush() override { held.clear(), next.reset(); }

    Dword receive(Context& x, SampleInfo& info) override {
        if (info.gap) held.clear();
        if (info.start) next = info.start;
        const auto at = held.size();
        held.resize(at + info.size);
        x.memory.read(info.data, held.data() + at, info.size);
        const auto hr = convert(x, 4, info.gap);
        return hr;
    }
    void drain(Context& x) override { convert(x, 0x20, false), held.clear(); } // ACM_STREAMCONVERTF_END

    Dword convert(Context& x, Dword flags, bool gap) {
        const auto w = *wave_of(out->format);
        for (bool first = true; stream && !held.empty(); first = false) {
            Ptr sample;
            Va bits{};
            Dword room{}, needed{};
            if (const auto hr = fresh(x, sample, bits, room); failed(hr)) return hr;
            // As much as fits into the sample.
            Scratch cell(x, 8);
            if (x.system("msacm32.dll", "acmStreamSize", stream, room, cell, 1)) return e_fail;
            const auto part = std::min<std::size_t>(held.size(), std::max<Dword>(x.memory.read<Dword>(cell), from.align));
            if (x.system("msacm32.dll", "acmStreamSize", stream, part, cell, 0)) return e_fail;
            needed = std::max(x.memory.read<Dword>(cell), room);
            // A block may make more than one sample holds.
            const auto data = bytes_of(x, std::span(held).first(part));
            const Scratch target(x, needed), header(x, 128);
            x.memory.write(header, std::array<Byte, 128>{});
            x.memory.write(header, Dword(128));
            x.memory.write(header + 16, Va(data));
            x.memory.write(header + 24, Dword(part));
            x.memory.write(header + 40, Va(target));
            x.memory.write(header + 48, needed);
            if (x.system("msacm32.dll", "acmStreamPrepareHeader", stream, header, 0)) return e_fail;
            const auto error = x.system("msacm32.dll", "acmStreamConvert", stream, header, flags);
            const auto used = x.memory.read<Dword>(header + 28), made = x.memory.read<Dword>(header + 52);
            x.memory.write(header + 24, Dword(part)), x.memory.write(header + 48, needed);
            x.system("msacm32.dll", "acmStreamUnprepareHeader", stream, header, 0);
            if (error) return e_fail;
            held.erase(held.begin(), held.begin() + std::ptrdiff_t(std::min<std::size_t>(used, held.size())));
            if (made) {
                std::vector<Byte> result(made);
                x.memory.read(target, result.data(), made);
                for (std::size_t done = 0; done < result.size();) {
                    if (!sample) if (const auto hr = fresh(x, sample, bits, room); failed(hr)) return hr;
                    const auto n = std::min<std::size_t>(room / w.align * w.align, result.size() - done);
                    if (!n) return e_overflow;
                    x.memory.write(bits, result.data() + done, n);
                    x.invoke(sample.get(), 12, n);
                    SampleInfo o;
                    o.sync = true, o.gap = gap && first && !done;
                    if (next) {
                        o.start = *next;
                        next = o.stop = *next + Time(n / w.align) * second / w.rate;
                    }
                    describe_sample(x, sample.get(), o);
                    if (const auto hr = out->deliver(x, sample.get()); hr != s_ok) return hr;
                    sample.reset();
                    x.settle();
                    done += n;
                }
            }
            if (!used) break; // less than a block
        }
        return s_ok;
    }
};

// ---- MPEG audio --------------------------------------------------------

std::vector<Byte> to_pcm(std::span<const float> in, Word bits) {
    std::vector<Byte> out(in.size() * (bits / 8));
    for (std::size_t i = 0; i < in.size(); ++i) {
        const auto v = std::clamp(long(std::lrint(in[i] * 32768)), -32768l, 32767l);
        if (bits == 8) { out[i] = Byte((v >> 8) + 128); continue; }
        out[2 * i] = Byte(v), out[2 * i + 1] = Byte(v >> 8);
    }
    return out;
}

struct MpegSound : Transform {
    Wave from;
    Gathered input;
    std::unique_ptr<SoundDecoder> decoder;
    std::optional<MpegAudioHeader> opened;
    std::optional<Time> next;
    bool gap{};
    virtual unsigned samples() const = 0; // in a frame of the format connected

    void taken(Context&) override { from = *wave_of(in->format); }
    Dword begin(Context&) override { return next.reset(), gap = false, s_ok; }
    void end(Context&) override { decoder.reset(), opened.reset(); }
    void flush() override {
        input.clear();
        if (decoder) decoder->reset();
    }
    Dword receive(Context& x, SampleInfo& info) override {
        if (info.gap) flush(), gap = true;
        std::vector<Byte> data(info.size);
        x.memory.read(info.data, data.data(), data.size());
        input.add(data, info.start);
        const auto w = *wave_of(out->format);
        std::size_t at = 0;
        const auto finish = [&](Dword hr) { return input.drop(at), hr; };
        while (at + 4 <= input.data.size()) {
            const auto h = MpegAudioHeader::parse(std::span(input.data).subspan(at));
            if (!h || h->rate != from.rate || h->channels != from.channels) { ++at; continue; }
            if (at + h->size > input.data.size()) break;
            const auto time = input.take_time(at);
            if (!decoder || opened->layer != h->layer) {
                constexpr SoundFormat formats[] = {SoundFormat::mpeg1, SoundFormat::mpeg2, SoundFormat::mpeg3};
                decoder = SoundDecoder::open(formats[h->layer - 1], h->rate, h->channels, {});
                if (!decoder) return finish(e_fail);
                opened = h;
            }
            std::vector<float> sound;
            decoder->decode(std::span(input.data).subspan(at, h->size), sound);
            // The decoder fills up first; what it does not have yet is silent.
            sound.insert(sound.begin(), std::size_t(h->samples) * h->channels - std::min(std::size_t(h->samples) * h->channels, sound.size()), 0.f);
            at += h->size;
            const auto start = time.value_or(next.value_or(0));
            const auto pcm = to_pcm(sound, w.bits);
            // Others may call while the frame is passed on.
            input.drop(std::exchange(at, 0));
            Ptr sample;
            Va bits{};
            Dword room{};
            if (const auto hr = fresh(x, sample, bits, room); failed(hr)) return hr;
            if (room < pcm.size()) return e_overflow;
            x.memory.write(bits, pcm.data(), pcm.size());
            x.invoke(sample.get(), 12, pcm.size());
            SampleInfo o;
            o.sync = true, o.gap = std::exchange(gap, false);
            o.start = start;
            next = o.stop = start + Time(pcm.size() / w.align) * second / w.rate;
            describe_sample(x, sample.get(), o);
            if (const auto hr = out->deliver(x, sample.get()); hr != s_ok) return hr;
            sample.reset();
            x.settle();
        }
        return finish(s_ok);
    }
};

extern const Interface mpeg_audio_type;
struct MpegAudioDecoder : MpegSound { // layers 1 and 2
    MpegAudioDecoder() { class_id = class_mpeg_audio_decoder; }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &mpeg_audio_type}; }
    unsigned layer() const { return from.extra.empty() ? 2 : from.extra[0] == 1 ? 1 : from.extra[0] == 2 ? 2 : 3; }
    unsigned samples() const override { return layer() == 1 ? 384 : 1152; }

    Dword takes(Context&, const Format& f) override {
        const auto w = wave_of(f);
        if (!w || w->tag != 0x50 || w->extra.size() < 22 || !w->rate || (w->channels != 1 && w->channels != 2)) return s_false;
        if (f.sub != audio_mpeg1_payload && f.sub != mpeg1_payload && f.sub != mpeg1_packet && f.sub != null_guid) return s_false;
        // Packets with their headers are named by the format too, but no splitter here makes them.
        return w->extra[0] == 1 || w->extra[0] == 2 ? s_ok : s_false;
    }
    Dword makes(Context&, const Format& f) override {
        const auto w = wave_of(f);
        if (!w || f.sub != audio_pcm || (w->bits != 8 && w->bits != 16)) return s_false;
        return *w == Wave::pcm(from.channels, from.rate, w->bits) ? s_ok : s_false;
    }
    std::vector<Format> proposals(Context&) override {
        return {sound_format(Wave::pcm(from.channels, from.rate, word_size)), sound_format(Wave::pcm(from.channels, from.rate, Word(24 - word_size)))};
    }
    void buffers(Properties& p) override {
        p.count = 8;
        p.size = Long(4 * samples() * wave_of(out->format)->align);
    }

    // IMpegAudioDecoder. Sound is decoded as well as possible at the full rate only.
    Word word_size{16};
    Dword accuracy{2}, integers{}, dual{};
    Va FrequencyDivider(Context& x) { return x.put(1, Dword{1}) ? s_ok : e_pointer; }
    Va SetFrequencyDivider(Context& x) { return x.u32(1) == 1 ? s_ok : e_not_impl; }
    Va DecoderAccuracy(Context& x) { return x.put(1, accuracy) ? s_ok : e_pointer; }
    Va SetDecoderAccuracy(Context& x) { return x.u32(1) <= 2 ? accuracy = x.u32(1), s_ok : e_invalid_arg; }
    Va Stereo(Context& x) { return x.put(1, Dword{2}) ? s_ok : e_pointer; }
    Va SetStereo(Context& x) { return x.u32(1) == 2 ? s_ok : e_not_impl; }
    Va DecoderWordSize(Context& x) { return x.put(1, Dword(word_size)) ? s_ok : e_pointer; }
    Va SetDecoderWordSize(Context& x) {
        if (x.u32(1) != 8 && x.u32(1) != 16) return e_invalid_arg;
        return word_size = Word(x.u32(1)), s_ok;
    }
    Va IntegerDecode(Context& x) { return x.put(1, integers) ? s_ok : e_pointer; }
    Va SetIntegerDecode(Context& x) { return integers = x.u32(1), s_ok; }
    Va DualMode(Context& x) { return x.put(1, dual) ? s_ok : e_pointer; }
    Va SetDualMode(Context& x) { return x.u32(1) == 0 ? s_ok : e_not_impl; }
    Va AudioFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!in->connected()) return e_not_connected;
        const auto b = from.bytes();
        x.memory.write(x.arg(1), b.data(), std::min<std::size_t>(b.size(), 40));
        return s_ok;
    }
};
constexpr Method mpeg_audio_methods[] = {
    MEDIA_METHOD(MpegAudioDecoder, FrequencyDivider), MEDIA_METHOD(MpegAudioDecoder, SetFrequencyDivider), MEDIA_METHOD(MpegAudioDecoder, DecoderAccuracy),
    MEDIA_METHOD(MpegAudioDecoder, SetDecoderAccuracy), MEDIA_METHOD(MpegAudioDecoder, Stereo), MEDIA_METHOD(MpegAudioDecoder, SetStereo),
    MEDIA_METHOD(MpegAudioDecoder, DecoderWordSize), MEDIA_METHOD(MpegAudioDecoder, SetDecoderWordSize), MEDIA_METHOD(MpegAudioDecoder, IntegerDecode),
    MEDIA_METHOD(MpegAudioDecoder, SetIntegerDecode), MEDIA_METHOD(MpegAudioDecoder, DualMode), MEDIA_METHOD(MpegAudioDecoder, SetDualMode),
    MEDIA_METHOD(MpegAudioDecoder, AudioFormat)};
constexpr Interface mpeg_audio_type{"IMpegAudioDecoder", guid(0xb45dd570, 0x3c77, 0x11d1, {0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}), nullptr,
                                    mpeg_audio_methods};

struct Mp3Decoder : MpegSound {
    Mp3Decoder() { class_id = class_mp3_decoder; }
    unsigned samples() const override { return from.rate < 32000 ? 576 : 1152; }
    Dword takes(Context&, const Format& f) override {
        const auto w = wave_of(f);
        return w && w->tag == tag_mp3 && w->rate && (w->channels == 1 || w->channels == 2) ? s_ok : s_false;
    }
    Dword makes(Context&, const Format& f) override {
        const auto w = wave_of(f);
        return w && f.sub == audio_pcm && (w->bits == 8 || w->bits == 16) && *w == Wave::pcm(from.channels, from.rate, w->bits) ? s_ok : s_false;
    }
    // Only looks at the types.
    Dword claims(Context&, const Format& f) override { return f.major == major_audio && f.sub == audio_pcm ? s_ok : s_false; }
    std::vector<Format> proposals(Context&) override {
        auto f = sound_format(Wave::pcm(from.channels, from.rate, 16));
        f.sample_size = samples() * 2 * from.channels;
        return {std::move(f)};
    }
    void buffers(Properties& p) override {
        p.count = 8;
        p.size = Long(std::max<Dword>(4 * out->format.sample_size, out->format.sample_size < 256 ? samples() * wave_of(out->format)->align : 0));
    }
};

// ---- MPEG-1 video ------------------------------------------------------

struct MpegVideoDecoder : Transform {
    MpegVideoDecoder() { class_id = class_mpeg_video_decoder; }
    std::array<std::u16string, 2> pin_names() const override { return {u"Input", u"Output"}; }
    bool passes_quality() const override { return false; }
    static constexpr Raw kinds[] = {
        {media_guid(fourcc('Y', 'V', '1', '2')), fourcc('Y', 'V', '1', '2'), 12}, {media_guid(fourcc('Y', '4', '1', 'P')), fourcc('Y', '4', '1', 'P'), 12},
        {media_guid(fourcc('Y', 'U', 'Y', '2')), fourcc('Y', 'U', 'Y', '2'), 16}, {media_guid(fourcc('U', 'Y', 'V', 'Y')), fourcc('U', 'Y', 'V', 'Y'), 16},
        {rgb24, bi_rgb, 24}, {rgb32, bi_rgb, 32}, {rgb565, bi_bitfields, 16}, {rgb555, bi_rgb, 16}, {rgb8, bi_rgb, 8}};

    VideoFormat from;
    Format target; // what is made now
    Gathered input;
    std::unique_ptr<HostVideoDecoder> decoder;
    Dword width{}, height{};
    struct Shown { VideoFrame frame; std::optional<Time> time; bool alone{}; };
    std::optional<Shown> held; // a picture that later ones refer to is shown after those between
    std::optional<Time> next;
    bool gap{};

    Dword takes(Context&, const Format& f) override {
        if (f.major != major_video || f.kind != format_mpeg1 || (f.sub != mpeg1_payload && f.sub != mpeg1_packet)) return s_false;
        const auto v = VideoFormat::parse(f);
        return v && v->bitmap.width > 0 && v->bitmap.height && v->bitmap.width <= 4095 && rows(v->bitmap) <= 4095 ? s_ok : s_false;
    }
    void taken(Context&) override { from = *VideoFormat::parse(in->format); }

    static const Raw* raw(const Format& f) {
        const auto k = std::ranges::find(kinds, f.sub, &Raw::sub);
        return k == std::end(kinds) ? nullptr : k;
    }
    Dword makes(Context&, const Format& f) override {
        if (f.major != major_video || f.kind != format_video) return s_false;
        const auto v = VideoFormat::parse(f);
        const auto k = raw(f);
        // Planes are offered, but not taken by the original either.
        if (!v || !k || k->bits != v->bitmap.bits || k == &kinds[0]) return s_false;
        return v->bitmap.width >= from.bitmap.width && rows(v->bitmap) >= rows(from.bitmap) ? s_ok : s_false;
    }
    std::vector<Format> proposals(Context&) override {
        std::vector<Format> list;
        for (const auto& k : kinds) {
            const auto size = Dword(from.bitmap.width) * Dword(rows(from.bitmap)) * k.bits / 8;
            auto f = raw_format(k, from, size);
            auto v = *VideoFormat::parse(f);
            v.source = {0, 0, from.bitmap.width, Long(rows(from.bitmap))};
            v.bit_rate = Dword(from.frame_time ? std::uint64_t(size) * 8 * second / from.frame_time : 0);
            v.bitmap.planes = 1;
            v.bitmap.x_density = v.bitmap.y_density = 2000;
            if (k.bits == 8) {
                v.bitmap.colors_used = 256;
                v.tail = colors();
            }
            f.block = v.block();
            list.push_back(std::move(f));
        }
        return list;
    }
    static std::vector<Byte> colors() { // six levels of each, and greys
        std::vector<Byte> p;
        for (unsigned i = 0; i < 216; ++i) p.insert(p.end(), {Byte(i % 6 * 51), Byte(i / 6 % 6 * 51), Byte(i / 36 * 51), 0});
        for (unsigned i = 0; i < 40; ++i) { const auto g = Byte(i * 255 / 39); p.insert(p.end(), {g, g, g, 0}); }
        return p;
    }
    void buffers(Properties& p) override {
        const auto v = *VideoFormat::parse(out->format);
        p.count = std::max(p.count, Long(1));
        p.size = std::max(Long(v.bitmap.image_size ? v.bitmap.image_size : row_bytes(v.bitmap.width, v.bitmap.bits) * rows(v.bitmap)), p.size);
    }

    Dword begin(Context&) override {
        target = out->format;
        next.reset(), gap = false;
        return s_ok;
    }
    void end(Context&) override { decoder.reset(); }
    void flush() override { input.clear(), held.reset(); }
    Dword change(Context& x, const Format& f) override {
        if (makes(x, f) != s_ok) return e_type_not_accepted;
        target = f;
        return s_ok;
    }

    static std::uint32_t code(std::span<const Byte> b, std::size_t i) { return b[i] | b[i + 1] | (b[i + 2] ^ 1) ? 0 : 0x100u | b[i + 3]; }
    // Takes out the next whole picture with the headers before it. At the end what is left is whole.
    std::vector<Byte> next_picture(bool all, std::optional<Time>& time, unsigned& type) {
        const auto b = std::span<const Byte>(input.data);
        std::optional<std::size_t> begin, picture;
        for (std::size_t i = 0; i + 4 <= b.size(); ++i) {
            const auto c = code(b, i);
            if (!c) continue;
            const bool heads = c == 0x1b3 || c == 0x1b8 || c == 0x100;
            if (picture && (heads || c == 0x1b7)) {
                std::vector<Byte> out(b.begin() + std::ptrdiff_t(*begin), b.begin() + std::ptrdiff_t(i));
                input.drop(i);
                return out;
            }
            if (!begin && heads) begin = i;
            if (c == 0x100 && begin && i + 6 <= b.size()) {
                picture = i;
                time = input.take_time(i);
                type = b[i + 5] >> 3 & 7;
            }
        }
        if (!all || !picture) return {};
        std::vector<Byte> out(b.begin() + std::ptrdiff_t(*begin), b.end());
        input.clear();
        return out;
    }
    Dword receive(Context& x, SampleInfo& info) override {
        if (info.gap) flush(), gap = true, next.reset();
        std::vector<Byte> data(info.size);
        x.memory.read(info.data, data.data(), data.size());
        input.add(data, info.start);
        return decode(x, false);
    }
    void drain(Context& x) override {
        decode(x, true);
        if (auto last = std::exchange(held, std::nullopt)) show(x, *last);
    }
    Dword decode(Context& x, bool all) {
        for (;;) {
            std::optional<Time> time;
            unsigned type = 0;
            const auto times = input.times;
            const auto data = next_picture(all, time, type);
            if (data.empty()) {
                input.times = times;
                return s_ok;
            }
            if (code(data, 0) == 0x1b3 && data.size() >= 8) {
                const auto w = Dword(data[4] << 4 | data[5] >> 4), h = Dword((data[5] & 15) << 8 | data[6]);
                if (!decoder || w != width || h != height) {
                    width = w, height = h;
                    decoder = HostVideoDecoder::open(0x6d703176, width, height, {}); // 'mp1v'
                    if (!decoder) return e_fail;
                }
            }
            if (!decoder) continue; // not from the beginning of a sequence
            auto frame = decoder->decode(data, 0);
            if (!frame) continue;
            Shown now{std::move(*frame), time, type == 1};
            if (type != 3) { // not between others
                std::optional<Shown> before(std::move(now));
                std::swap(before, held);
                if (!before) continue;
                now = std::move(*before);
            }
            if (const auto hr = show(x, now); hr != s_ok) return hr;
        }
    }
    Dword show(Context& x, const Shown& picture) {
        // Without any time, only pictures that stand alone are shown.
        if (!picture.time && !next && !picture.alone) return s_ok;
        Ptr sample;
        Va bits{};
        Dword room{};
        if (const auto hr = fresh(x, sample, bits, room); failed(hr)) return hr;
        const auto result = convert(picture.frame);
        if (result.empty()) return e_type_not_accepted;
        if (result.size() > room) return e_overflow;
        x.memory.write(bits, result.data(), result.size());
        x.invoke(sample.get(), 12, result.size());
        SampleInfo o;
        o.sync = true, o.gap = std::exchange(gap, false);
        // Pictures are shown until the next one, so that they have no length.
        o.start = o.stop = picture.time.value_or(next.value_or(0));
        if (picture.time || next) next = *o.start + from.frame_time;
        describe_sample(x, sample.get(), o);
        return out->deliver(x, sample.get());
    }
    std::vector<Byte> convert(const VideoFrame& f) const {
        const auto v = *VideoFormat::parse(target);
        const auto w = Dword(v.bitmap.width), h = Dword(rows(v.bitmap));
        const Plane source{media_guid(fourcc('N', 'V', '1', '2')), f.width, f.height, std::ptrdiff_t(f.width), 0};
        const Box part{0, 0, std::min(f.width, Dword(from.bitmap.width)), std::min(f.height, Dword(rows(from.bitmap)))}, place{0, 0, part.width, part.height};
        const auto make = [&](const Guid& sub, std::ptrdiff_t stride, bool bottom_up, std::size_t size) {
            std::vector<Byte> out(size);
            const Plane to{sub, w, h, bottom_up ? -stride : stride, bottom_up ? stride * std::ptrdiff_t(h - 1) : 0};
            return convert_picture(source, part, {}, f.nv12, to, place, {}, out) ? out : std::vector<Byte>();
        };
        const auto stride = std::ptrdiff_t(row_bytes(v.bitmap.width, v.bitmap.bits));
        if (target.sub == rgb8) {
            const auto rgb = make(mf::video_rgb32, std::ptrdiff_t(w) * 4, false, std::size_t(w) * h * 4);
            if (rgb.empty()) return {};
            Picture p{Long(w), Long(h)};
            std::memcpy(p.pixels.data(), rgb.data(), rgb.size());
            auto table = v.tail.size() >= 1024 ? v.tail : colors();
            Dib d{v.bitmap, std::vector<Dword>(256), {}};
            for (std::size_t i = 0; i < 256; ++i) d.colors[i] = Dword(table[4 * i] | table[4 * i + 1] << 8 | table[4 * i + 2] << 16);
            std::vector<Byte> out(image_bytes(v.bitmap));
            p.store(d, out);
            return out;
        }
        if (target.sub == kinds[1].sub) { // Y41P: chroma for four pixels, in groups of eight
            const auto yuy2 = make(kinds[2].sub, std::ptrdiff_t(w) * 2, false, std::size_t(w) * h * 2);
            if (yuy2.empty()) return {};
            std::vector<Byte> out(std::size_t(w) * h * 12 / 8);
            for (Dword y = 0; y < h; ++y) for (Dword i = 0; i + 8 <= w; i += 8) {
                const auto* s = &yuy2[std::size_t(y) * w * 2 + i * 2];
                auto* d = &out[(std::size_t(y) * w + i) * 12 / 8];
                const auto mean = [&](unsigned at) { return Byte((s[at] + s[at + 4] + 1) / 2); };
                const Byte group[] = {mean(1), s[0], mean(3), s[2], mean(9), s[4], mean(11), s[6], s[8], s[10], s[12], s[14]};
                std::memcpy(d, group, sizeof group);
            }
            return out;
        }
        const bool packed = v.bitmap.compression != bi_rgb && v.bitmap.compression != bi_bitfields;
        const auto sub = target.sub == rgb24 ? mf::video_rgb24 : target.sub == rgb32 ? mf::video_rgb32 : target.sub == rgb565 ? mf::video_rgb565
                         : target.sub == rgb555 ? mf::video_rgb555 : target.sub;
        return make(sub, packed ? std::ptrdiff_t(w) * 2 : stride, !packed && v.bitmap.height > 0, std::size_t(packed ? std::ptrdiff_t(w) * 2 : stride) * h);
    }
};

} // namespace

std::span<const Class> ds_decoder_classes() {
    static constexpr Class classes[] = {{class_avi_decompressor, make_transform_filter<AviDecompressor>}, {class_acm_wrapper, make_transform_filter<AcmWrapper>},
                                        {class_mpeg_audio_decoder, make_transform_filter<MpegAudioDecoder>}, {class_mp3_decoder, make_transform_filter<Mp3Decoder>},
                                        {class_mpeg_video_decoder, make_transform_filter<MpegVideoDecoder>}};
    return classes;
}

} // namespace transmute::win64::media::ds
