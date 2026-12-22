#include "win64/media/am.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

// Streams of sound: IAudioMediaStream, its samples and the memory they fill.
namespace transmute::win64::media::am {
namespace {

using Pcm = std::array<Byte, 18>; // WAVEFORMATEX
Pcm pcm(Word channels, Dword rate, Word bits) {
    Pcm out{};
    std::ranges::copy(Wave::pcm(channels, rate, bits).bytes(), out.begin());
    return out;
}
bool plain(const Pcm& f) { return f[0] == 1 && !f[1]; }
Dword bytes_a_second(const Pcm& f) {
    Dword n;
    std::memcpy(&n, f.data() + 8, sizeof n);
    return n;
}

extern const Interface audio_data_type, audio_stream_type, audio_sample_type;

struct AudioData : Object {
    Pcm format = pcm(1, 11025, 16);
    Va data{};
    Dword size{}, actual{};
    std::optional<Scratch> own;
    std::vector<const Interface*> interfaces() const override { return {&audio_data_type}; }

    Va SetBuffer(Context& x) {
        if (!x.u32(1)) return e_invalid_arg;
        own.reset();
        size = x.u32(1), data = x.arg(2), actual = 0;
        if (!data) data = own.emplace(x, size);
        return s_ok;
    }
    Va GetInfo(Context& x) {
        if (!data) return e_not_init;
        x.put(1, size), x.put(2, data), x.put(3, actual);
        return s_ok;
    }
    Va SetActual(Context& x) {
        if (x.u32(1) > size) return e_invalid_arg;
        actual = x.u32(1);
        return s_ok;
    }
    Va GetFormat(Context& x) { return x.put(1, format) ? s_ok : e_pointer; }
    Va SetFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto f = x.memory.read<Pcm>(x.arg(1));
        if (!plain(f)) return e_invalid_arg;
        format = f;
        return s_ok;
    }
};
constexpr Method data_methods[] = {MEDIA_METHOD(AudioData, SetBuffer), MEDIA_METHOD(AudioData, GetInfo), MEDIA_METHOD(AudioData, SetActual),
                                   MEDIA_METHOD(AudioData, GetFormat), MEDIA_METHOD(AudioData, SetFormat)};
constexpr Interface audio_data_type{"IAudioData", iid_audio_data, nullptr, data_methods};

struct AudioSample : Sample {
    Ptr data; // IAudioData, maybe the program's own
    Va buffer{};
    Dword size{}, filled{};
    std::vector<const Interface*> interfaces() const override { return {&audio_sample_type}; }

    Dword prepare(Context& x) override {
        Scratch cells(x, 16);
        const auto hr = Dword(x.invoke(data.get(), 4, cells, cells + 8, 0));
        if (failed(hr) || status == ms_pending) return failed(hr) ? hr : s_ok;
        size = x.memory.read<Dword>(cells), buffer = x.memory.read<Va>(cells + 8);
        filled = 0;
        return s_ok;
    }
    Va GetAudioData(Context& x) {
        if (!x.put(1, data.get())) return e_pointer;
        x.add_ref(data.get());
        return s_ok;
    }
};
constexpr Method sample_methods[] = {MEDIA_METHOD(AudioSample, GetAudioData)};
constexpr Interface audio_sample_type{"IAudioStreamSample", iid_audio_sample, &stream_sample_type, sample_methods};

struct AudioStream : Stream {
    // Received and not yet passed on. The samples are kept, which limits how far the source gets ahead.
    struct Piece { Ptr sample; Va data{}; Dword size{}, at{}; Time start{}; };
    std::deque<Piece> pieces;
    std::optional<Pcm> chosen; // by SetFormat
    std::optional<Pcm> connection;
    Time next{}; // where a piece without a time begins

    std::vector<const Interface*> interfaces() const override { return {&media_stream_type, &audio_stream_type, &stream_pin_type, &stream_input_type}; }

    Format proposed() override {
        auto f = sound_format(Wave::pcm(1, 11025, 16));
        f.sub = null_guid;
        return f;
    }
    Dword accept(Context&, const Format& f) override {
        if (f.major != major_audio || f.kind != format_wave || f.block.size() < sizeof(Pcm)) return e_type_not_accepted;
        const auto pcm = first(f);
        return !plain(pcm) || (chosen && *chosen != pcm) ? e_invalid_arg : s_ok;
    }
    static Pcm first(const Format& f) {
        Pcm pcm;
        std::copy_n(f.block.begin(), pcm.size(), pcm.begin());
        return pcm;
    }
    void joined(Context&) override { connection = first(format); }
    void parted(Context&) override { connection.reset(); }
    Va QueryAccept(Context&) override { return e_not_impl; }

    void drop_data(Context&) override { pieces.clear(); }
    bool has_data() const override { return !pieces.empty(); }

    Va Receive(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        if (state == State::stopped) return e_wrong_state;
        if (flushing) return s_false;
        const auto info = read_sample(x, x.arg(1));
        if (state == State::stopped || flushing) return s_false;
        pieces.push_back({Ptr::add(x, x.arg(1)), info.data, info.size, 0, info.start.value_or(next)});
        next = time_at(pieces.back(), info.size);
        serve(x);
        return s_ok;
    }
    Time time_at(const Piece& p, Dword offset) const {
        const auto rate = connection ? bytes_a_second(*connection) : 0;
        return rate ? p.start + Time(std::llround(double(offset) * double(second) / rate)) : p.start;
    }

    // Copies between the two queues until one is empty.
    void serve(Context& x) override {
        while (!waiting.empty()) {
            const auto s = std::static_pointer_cast<AudioSample>(waiting.front());
            if (!pieces.empty()) {
                auto& p = pieces.front();
                const auto n = std::min(s->size - s->filled, p.size - p.at);
                if (!s->filled) s->start = segment.start + time_at(p, p.at);
                std::vector<Byte> bytes(n);
                x.memory.read(p.data + p.at, bytes.data(), n);
                x.memory.write(s->buffer + s->filled, bytes.data(), n);
                p.at += n, s->filled += n;
                if (n) s->stop = segment.start + time_at(p, p.at);
                if (p.at == p.size) pieces.pop_front();
                if (s->filled < s->size) continue;
            } else if (!ended) {
                return;
            }
            waiting.pop_front();
            const auto got = std::exchange(s->filled, 0);
            x.invoke(s->data.get(), 5, got);
            s->complete(x, got ? s_ok : ms_end_of_stream);
        }
    }

    Va GetFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!connection) return e_no_stream;
        x.put(1, *connection);
        return s_ok;
    }
    Va SetFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto f = x.memory.read<Pcm>(x.arg(1));
        if (!plain(f) || (chosen && *chosen != f) || (connection && *connection != f)) return e_invalid_arg;
        chosen = f;
        return s_ok;
    }
    Va CreateSample(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_pointer;
        const auto s = x.core.make<AudioSample>();
        s->stream = std::static_pointer_cast<Stream>(shared_from_this());
        s->held = Ptr::add(x, face());
        s->data = Ptr::add(x, x.arg(1));
        return x.give(x.arg(3), s, audio_sample_type);
    }
};
constexpr Method stream_methods[] = {MEDIA_METHOD(AudioStream, GetFormat), MEDIA_METHOD(AudioStream, SetFormat), MEDIA_METHOD(AudioStream, CreateSample)};
constexpr Interface audio_stream_type{"IAudioMediaStream", iid_audio_stream, &stream_base_type, stream_methods};

} // namespace

std::shared_ptr<Stream> make_audio_stream(Context& x) { return x.core.make<AudioStream>(); }
std::shared_ptr<Object> make_audio_data(Context& x) { return x.core.make<AudioData>(); }

} // namespace transmute::win64::media::am
