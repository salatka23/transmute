#include "win64/media/container.hpp"

#include "win64/media/avi.hpp"
#include "win64/media/dib.hpp"
#include "win64/media/wave.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>

namespace transmute::win64::media {
namespace {
using namespace mf;

constexpr Time second = 10'000'000;
Time scaled(Va units, Va numerator, Va denominator) { return denominator ? Time(static_cast<unsigned __int128>(units) * numerator / denominator) : 0; }

// ---- WAVE --------------------------------------------------------------

class WaveFile : public Container {
    StreamReader in_;
    Va start_, size_, at_{};
    Dword align_, average_, piece_;
public:
    WaveFile(StreamReader in, const avi::Stream& s) : in_(std::move(in)), start_(s.chunks[0].offset), size_(std::min<Va>(s.chunks[0].size, in_.size() - std::min(in_.size(), start_))) {
        const auto w = Wave::parse(s.format);
        align_ = std::max<Dword>(1, w.align);
        average_ = w.average ? w.average : w.rate * align_;
        // Pieces of a tenth of a second, no smaller than a block.
        piece_ = std::max(align_, average_ / 10 / align_ * align_);
        duration = scaled(size_, second, average_);
        auto type = audio_type(s.format);
        type.set(mt_independent, 1);
        tracks.push_back({1, std::move(type), {}, duration});
        mime = u"audio/wav";
    }
    bool read(Context& x, std::size_t, Packet& out) override {
        if (at_ >= size_) return false;
        out.data = in_.bytes(x, start_ + at_, std::min<Va>(piece_, size_ - at_));
        if (out.data.empty()) return false;
        out.time = scaled(at_, second, average_);
        at_ += out.data.size();
        out.duration = scaled(at_, second, average_) - out.time;
        out.key = true;
        return true;
    }
    void seek(Context&, Time time) override { at_ = std::min(size_, Va(scaled(Va(std::max<Time>(0, time)), average_, second)) / align_ * align_); }
};

// ---- AVI ---------------------------------------------------------------

class AviFile : public Container {
    StreamReader in_;
    std::vector<avi::Stream> streams_;
    std::vector<std::size_t> at_; // the next chunk of each

    // Time of a chunk, in the units of its stream.
    static Time time_of(const avi::Stream& s, std::size_t chunk) {
        const auto unit = s.header.sample_size ? chunk < s.starts.size() ? s.starts[chunk] : s.samples() : chunk;
        return scaled(unit + s.header.start, Va(second) * s.header.scale, s.header.rate);
    }
public:
    AviFile(Context& x, StreamReader in, avi::File file) : in_(std::move(in)) {
        for (auto& s : file.streams) {
            if (!s.header.rate || !s.header.scale || s.chunks.empty()) continue;
            Track t{Dword(tracks.size()), {}, {}, time_of(s, s.chunks.size())};
            if (s.header.type == avi::type_audio && s.format.size() >= 14) {
                t.type = audio_type(s.format);
                t.type.set(mt_independent, 1);
            } else if (s.header.type == avi::type_video && s.format.size() >= sizeof(BitmapHeader)) {
                const auto frame = scaled(second, s.header.scale, s.header.rate);
                std::vector<Byte> info(48);
                std::memcpy(info.data() + 40, &frame, 8);
                info.insert(info.end(), s.format.begin(), s.format.end());
                if (failed(video_type(x, info, t.type))) continue;
                const auto common = std::gcd(s.header.rate, s.header.scale);
                t.type.set(mt_frame_rate, Value::u64(ratio(s.header.rate / common, s.header.scale / common)));
                if (!t.type.find(mt_aspect)) t.type.set(mt_aspect, Value::u64(ratio(1, 1)));
                if (std::ranges::all_of(s.chunks, &avi::Chunk::key)) t.type.set(mt_independent, 1);
            } else continue;
            duration = std::max(duration, t.duration);
            tracks.push_back(std::move(t));
            streams_.push_back(std::move(s));
        }
        at_.resize(tracks.size());
        mime = u"video/avi";
    }
    bool read(Context& x, std::size_t track, Packet& out) override {
        const auto& s = streams_[track];
        auto& at = at_[track];
        if (at >= s.chunks.size()) return false;
        const auto& c = s.chunks[at];
        out.data = in_.bytes(x, c.offset, c.size);
        out.time = time_of(s, at);
        out.duration = s.header.type == avi::type_video ? scaled(1, Va(second) * s.header.scale, s.header.rate) : time_of(s, at + 1) - out.time;
        out.key = c.key;
        ++at;
        return true;
    }
    void seek(Context&, Time time) override {
        for (std::size_t i = 0; i < streams_.size(); ++i) {
            const auto& s = streams_[i];
            auto& at = at_[i];
            at = 0;
            for (std::size_t c = 0; c < s.chunks.size() && time_of(s, c) <= time; ++c)
                if (s.chunks[c].key || s.header.type == avi::type_audio) at = c;
        }
    }
};

// ---- MPEG audio and AAC ------------------------------------------------

// Frames that follow each other, each with the same number of samples. A file
// is searched for all of them at once. What comes from a network is searched
// as it is read, and its length and the places in it are estimates then.
class FrameFile : public Container {
public:
    // What starts at a place: `skip` bytes that are not passed on come first.
    struct Frame { Va at; Dword size, skip; };
    using Parse = std::function<std::optional<Frame>(Context&, StreamReader&, Va)>;
private:
    StreamReader in_;
    Parse parse_;
    Va start_, end_; // the place of the first frame, and where the search goes on
    Va samples_;
    Dword rate_, slack_; // slack: how many bytes between frames to pass over
    std::vector<Frame> frames_;
    Va first_{};         // the number of the first one in the list
    Va next_{};
    Va bytes_{};
    Va total_{};         // how many there are, as far as that is known
    std::optional<Va> wanted_;
    Time time_of(Va frame) const { return scaled(frame * samples_, second, rate_); }

    bool more(Context& x) {
        for (Dword lost = 0; end_ + 4 <= in_.size() && lost < slack_; ++end_, ++lost) {
            const auto f = parse_(x, in_, end_);
            if (!f) {
                if (in_.bytes(x, end_, 1).empty()) return false;
                continue;
            }
            if (end_ + f->size > in_.size()) return false;
            frames_.push_back(*f);
            bytes_ += f->size - f->skip;
            end_ += f->size;
            return true;
        }
        return false;
    }
    // Goes to a frame that may be far from those that are known.
    void go(Context& x, Va frame) {
        next_ = frame;
        if (frame >= first_ && frame <= first_ + frames_.size()) return;
        if (!in_.distant()) {
            next_ = std::min<Va>(frame, frames_.size());
            return;
        }
        if (total_ && in_.size() != StreamReader::unknown_size) {
            frames_.clear();
            first_ = next_ = std::min(frame, total_);
            end_ = start_ + Va(static_cast<unsigned __int128>(in_.size() - start_) * first_ / total_);
            // Bytes that look like a frame are one only if another follows.
            for (Dword n = 0; n < 0x10000; ++n, ++end_) {
                const auto f = parse_(x, in_, end_);
                if (f && (end_ + f->size + 4 > in_.size() || parse_(x, in_, end_ + f->size))) return;
            }
            return;
        }
        while (first_ + frames_.size() < frame && more(x)) {}
        next_ = std::min<Va>(frame, first_ + frames_.size());
    }
public:
    FrameFile(StreamReader in, Items type, Va samples, Dword rate, Va start, Dword slack, Parse parse)
        : in_(std::move(in)), parse_(std::move(parse)), start_(start), end_(start), samples_(samples), rate_(rate), slack_(slack) {
        tracks.push_back({0, std::move(type), {}, 0});
    }
    // Finds the frames, or the first one of a distant file, whose header may say how many there are.
    bool search(Context& x, Va told) {
        if (!in_.distant()) {
            while (more(x)) {}
            total_ = frames_.size();
        } else if (more(x)) {
            const auto& f = frames_[0];
            total_ = told ? told : in_.size() == StreamReader::unknown_size ? 0 : std::max<Va>(1, (in_.size() - start_) / f.size);
            bytes_ = (f.size - f.skip) * std::max<Va>(1, total_);
        }
        duration = tracks[0].duration = time_of(total_);
        return !frames_.empty();
    }
    // Bytes in a second, times a factor.
    Dword average(unsigned factor = 1) const { return duration ? Dword(scaled(factor * bytes_, second, Va(duration))) : 0; }
    bool read(Context& x, std::size_t, Packet& out) override {
        if (const auto frame = std::exchange(wanted_, {})) go(x, *frame);
        if (next_ >= first_ + frames_.size() && !(in_.distant() && more(x))) return false;
        const auto f = frames_[next_ - first_];
        out.data = in_.bytes(x, f.at + f.skip, f.size - f.skip);
        if (out.data.size() < f.size - f.skip) return false;
        out.time = time_of(next_);
        out.duration = time_of(++next_) - out.time;
        out.key = true;
        return true;
    }
    // Reads nothing itself: another thread may be reading.
    void seek(Context&, Time time) override { wanted_ = Va(scaled(Va(std::max<Time>(0, time)), rate_, Va(second) * samples_)); }
};

Va skip_tags(Context& x, StreamReader& in) {
    Va at{};
    for (;;) {
        const auto h = in.bytes(x, at, 10);
        if (h.size() < 10 || std::memcmp(h.data(), "ID3", 3)) return at;
        at += 10 + (Va(h[6] & 0x7f) << 21 | Va(h[7] & 0x7f) << 14 | Va(h[8] & 0x7f) << 7 | (h[9] & 0x7f)) + (h[5] & 0x10 ? 10 : 0);
    }
}

std::unique_ptr<Container> open_mpeg_audio(Context& x, StreamReader& in) {
    auto at = skip_tags(x, in);
    const auto header = [&](Va where) { return MpegAudioHeader::parse(in.bytes(x, where, 4)); };
    // The first of two headers at the right distance.
    std::optional<MpegAudioHeader> h;
    for (const auto limit = at + 0x10000; at < limit; ++at) {
        h = header(at);
        if (!h) continue;
        const auto next = header(at + h->size);
        if (at + h->size >= in.size() ? at < 16 : next && next->rate == h->rate && next->layer == h->layer) break;
        h.reset();
    }
    if (!h) return {};
    Items type;
    if (h->layer == 3) {
        Wave w;
        w.tag = tag_mp3;
        w.channels = h->channels;
        w.rate = h->rate;
        w.average = h->bitrate / 8;
        w.align = 1;
        w.extra = {1, 0, 2, 0, 0, 0, Byte(h->size), Byte(h->size >> 8), 1, 0, 0, 0}; // MPEGLAYER3WAVEFORMAT
        type = audio_type(w.bytes());
    } else {
        Wave w;
        w.tag = 0x50; // WAVE_FORMAT_MPEG
        w.channels = h->channels;
        w.rate = h->rate;
        w.average = h->bitrate / 8;
        w.align = Word(h->size);
        type = audio_type(w.bytes());
    }
    // A first frame that only describes the others, with their number.
    Va told{};
    if (h->layer == 3) {
        const auto frame = in.bytes(x, at, h->size);
        const auto side = 4 + (h->version == 1 ? h->channels == 1 ? 17 : 32 : h->channels == 1 ? 9 : 17);
        if (frame.size() > std::size_t(side) + 12 && (!std::memcmp(&frame[side], "Xing", 4) || !std::memcmp(&frame[side], "Info", 4))) {
            if (frame[side + 7] & 1) told = be32(&frame[side + 8]);
            at += h->size;
        } else if (frame.size() > 54 && !std::memcmp(&frame[36], "VBRI", 4)) {
            told = be32(&frame[50]);
            at += h->size;
        }
    }
    auto file = std::make_unique<FrameFile>(std::move(in), std::move(type), h->samples, h->rate, at, 0x10000,
        [rate = h->rate, layer = h->layer](Context& x, StreamReader& in, Va at) -> std::optional<FrameFile::Frame> {
            const auto f = MpegAudioHeader::parse(in.bytes(x, at, 4));
            if (!f || f->rate != rate || f->layer != layer) return {};
            return FrameFile::Frame{at, f->size, 0};
        });
    if (!file->search(x, told)) return {};
    if (file->duration) file->tracks[0].type.set(mt_average_bytes, file->average());
    file->mime = u"audio/mpeg";
    return file;
}

std::unique_ptr<Container> open_adts(Context& x, StreamReader& in) {
    auto at = skip_tags(x, in);
    struct Head { Dword size{}, skip{}, rate_index{}, channels{}, object{}; };
    const auto header = [](Context& x, StreamReader& from, Va where) -> std::optional<Head> {
        const auto b = from.bytes(x, where, 7);
        if (b.size() < 7 || b[0] != 0xff || (b[1] & 0xf6) != 0xf0) return {};
        Head h{Dword(b[3] & 3) << 11 | Dword(b[4]) << 3 | Dword(b[5] >> 5), b[1] & 1 ? 7u : 9u, Dword(b[2] >> 2 & 15), Dword(b[2] & 1) << 2 | Dword(b[3] >> 6), Dword(b[2] >> 6) + 1};
        if (h.size <= h.skip || h.rate_index > 12) return {};
        return h;
    };
    const auto first = header(x, in, at);
    if (!first || (at + first->size < in.size() && !header(x, in, at + first->size))) return {};
    const std::array<Byte, 2> config{Byte(first->object << 3 | first->rate_index >> 1), Byte(first->rate_index << 7 | first->channels << 3)};
    const auto parsed = AacConfig::parse(config);
    if (!parsed) return {};
    auto file = std::make_unique<FrameFile>(std::move(in), Items{}, 1024, parsed->rate, at, 1,
        [header](Context& x, StreamReader& in, Va at) -> std::optional<FrameFile::Frame> {
            const auto h = header(x, in, at);
            if (!h) return {};
            return FrameFile::Frame{at, h->size, h->skip};
        });
    (void)file->search(x, 0);
    file->tracks[0].type = aac_type(config, *parsed, file->average(8));
    file->mime = u"audio/aac";
    return file;
}

} // namespace

std::optional<MpegAudioHeader> MpegAudioHeader::parse(std::span<const Byte> b) {
    if (b.size() < 4 || b[0] != 0xff || (b[1] & 0xe0) != 0xe0) return {};
    constexpr Dword rates[]{44100, 48000, 32000, 0};
    // In kbit/s, for version 1 layers 1 to 3 and for lower rates layer 1 and the others.
    constexpr Word bits[5][16]{{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0},
                               {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0},
                               {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
                               {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0},
                               {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0}};
    const unsigned version = b[1] >> 3 & 3, layer = 4 - (b[1] >> 1 & 3);
    if (version == 1 || layer == 4) return {};
    MpegAudioHeader h;
    h.version = version == 3 ? 1 : version == 2 ? 2 : 25;
    h.layer = layer;
    h.rate = rates[b[2] >> 2 & 3] / (version == 3 ? 1 : version == 2 ? 2 : 4);
    h.bitrate = bits[version == 3 ? layer - 1 : layer == 1 ? 3 : 4][b[2] >> 4] * 1000u;
    if (!h.rate || !h.bitrate) return {};
    h.channels = b[3] >> 6 == 3 ? 1 : 2;
    h.samples = layer == 1 ? 384 : layer == 2 || version == 3 ? 1152 : 576;
    const Dword padding = b[2] >> 1 & 1;
    h.size = layer == 1 ? (12 * h.bitrate / h.rate + padding) * 4 : h.samples / 8 * h.bitrate / h.rate + padding;
    return h;
}

std::optional<AacConfig> AacConfig::parse(std::span<const Byte> bytes) {
    std::size_t at{};
    const auto bits = [&](unsigned count) {
        Dword v{};
        for (; count--; ++at) v = v << 1 | (at / 8 < bytes.size() ? bytes[at / 8] >> (7 - at % 8) & 1 : 0);
        return v;
    };
    constexpr Dword rates[]{96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    if (bytes.size() < 2) return {};
    AacConfig c;
    c.object_type = bits(5);
    if (c.object_type == 31) c.object_type = 32 + bits(6);
    const auto index = bits(4);
    if (index == 15) c.rate = bits(24);
    else if (index < std::size(rates)) c.rate = rates[index];
    const auto layout = bits(4);
    c.channels = layout == 7 ? 8 : layout;
    if (!c.rate) return {};
    return c;
}

Items aac_type(std::span<const Byte> config, const AacConfig& parsed, Dword bitrate) {
    Items t;
    t.set(mt_major_type, Value::id(major_audio));
    t.set(mt_subtype, Value::id(audio_aac));
    t.set(mt_am_format, Value::id(format_wave));
    t.set(mt_channels, Dword(parsed.channels ? parsed.channels : 2));
    t.set(mt_rate, parsed.rate);
    t.set(mt_bits, 16);
    t.set(mt_block_align, 1);
    if (bitrate) {
        t.set(mt_average_bytes, bitrate / 8);
        t.set(mt_bitrate, bitrate / 8 * 8);
    }
    t.set(mt_prefer_wfx, 1);
    t.set(mt_aac_profile, 0);
    t.set(mt_aac_payload, 0);
    t.set(mt_fixed_size, 1);
    t.set(mt_independent, 1);
    std::vector<Byte> tail(12); // the end of HEAACWAVEINFO
    tail.insert(tail.end(), config.begin(), config.end());
    t.set(mt_user_data, Value::bytes(std::move(tail)));
    return t;
}

std::unique_ptr<Container> open_container(Context& x, Va byte_stream) {
    StreamReader in(x, byte_stream);
    const auto head = in.bytes(x, 0, 16);
    if (head.size() < 4) return {};
    const auto tag = [&](std::size_t at) { return at + 4 <= head.size() ? first_dword({head[at], head[at + 1], head[at + 2], head[at + 3]}) : 0; };
    const auto read = [&](std::uint64_t at, std::span<Byte> to) {
        const auto b = in.bytes(x, at, to.size());
        if (!b.empty()) std::memcpy(to.data(), b.data(), b.size());
        return b.size();
    };
    if (tag(0) == fourcc('R', 'I', 'F', 'F')) {
        if (tag(8) == fourcc('W', 'A', 'V', 'E')) {
            avi::Stream s;
            if (!avi::read_wave(read, in.size(), s) || s.chunks.empty()) return {};
            return std::make_unique<WaveFile>(std::move(in), s);
        }
        avi::File file;
        if (!file.read(read, in.size())) return {};
        auto out = std::make_unique<AviFile>(x, std::move(in), std::move(file));
        if (out->tracks.empty()) return {};
        return out;
    }
    constexpr std::array boxes{fourcc('f', 't', 'y', 'p'), fourcc('m', 'o', 'o', 'v'), fourcc('m', 'd', 'a', 't'), fourcc('w', 'i', 'd', 'e'), fourcc('f', 'r', 'e', 'e'), fourcc('s', 'k', 'i', 'p')};
    if (std::ranges::find(boxes, tag(4)) != boxes.end()) return open_mp4(x, std::move(in));
    if (tag(0) == 0x75b22630) return open_asf(x, std::move(in));
    if (auto out = open_adts(x, in)) return out;
    if (head[0] == 'I' || head[0] == 0xff) return open_mpeg_audio(x, in);
    return {};
}

} // namespace transmute::win64::media
