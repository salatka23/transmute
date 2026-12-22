#include "win64/media/container.hpp"
#include "win64/media/ds_track.hpp"
#include "win64/media/host_codec.hpp"
#include "win64/media/player.hpp"
#include "win64/media/raster.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

// MPEG-1 for players. All pictures are found first, so that any of them can be shown.
namespace transmute::win64::media {
namespace {

constexpr Dword codec_mpeg1 = 0x6d703176; // 'mp1v'
constexpr Byte sequence_code = 0xb3, group_code = 0xb8, picture_code = 0, sequence_end = 0xb7;
constexpr unsigned type_i = 1, type_b = 3;

struct MpegMovie : Movie {
    struct Coded {
        std::size_t begin, end; // with the headers before it
        unsigned type;
    };
    std::vector<Byte> data;
    std::vector<Byte> sequence; // the first sequence header
    std::vector<Coded> coded;
    std::vector<std::size_t> order; // of being shown
    Dword wide{}, high{};
    std::unique_ptr<HostVideoDecoder> decoder;
    std::size_t begun{};             // the first picture the decoder was given
    std::optional<std::size_t> done; // and the last
    std::optional<std::int64_t> shown;
    Picture picture{};

    std::int64_t frames() const override { return std::int64_t(order.size()); }
    Long width() const override { return Long(wide); }
    Long height() const override { return Long(high); }

    bool parse() {
        std::optional<std::size_t> begin, start;
        const auto finish = [&](std::size_t end) {
            if (start && *start + 6 <= end) coded.push_back({*begin, end, data[*start + 5] >> 3 & 7u});
            begin.reset(), start.reset();
        };
        for (std::size_t i = 0; i + 4 <= data.size(); ++i) {
            if (data[i] || data[i + 1] || data[i + 2] != 1) continue;
            const auto code = data[i + 3];
            const bool heads = code == sequence_code || code == group_code || code == picture_code;
            if (start && (heads || code == sequence_end)) finish(i);
            if (heads && !begin) begin = i;
            if (code == picture_code) start = i;
            if (code == sequence_code && sequence.empty() && i + 12 <= data.size()) {
                std::size_t length = 12; // and two quantiser matrices that may follow
                if (data[i + 11] & 2) length += 64;
                if (i + length <= data.size() && data[i + length - 1] & 1) length += 64;
                if (i + length > data.size()) return false;
                sequence.assign(data.begin() + std::ptrdiff_t(i), data.begin() + std::ptrdiff_t(i + length));
            }
            i += 3;
        }
        finish(data.size());
        if (sequence.empty()) return false;
        const auto& s = sequence;
        wide = Dword(s[4] << 4 | s[5] >> 4), high = Dword((s[5] & 15) << 8 | s[6]);
        constexpr double rates[] = {24000. / 1001, 24, 25, 30000. / 1001, 30, 50, 60000. / 1001, 60};
        const unsigned r = s[7] & 15;
        if (!wide || !high || !r || r > std::size(rates)) return false;
        rate = rates[r - 1];
        // Decoding has to begin with a picture that stands alone. One that
        // later ones refer to is shown after those between.
        coded.erase(coded.begin(), std::ranges::find(coded, type_i, &Coded::type));
        std::optional<std::size_t> held;
        for (std::size_t i = 0; i < coded.size(); ++i) {
            if (coded[i].type == type_b) { order.push_back(i); continue; }
            if (held) order.push_back(*held);
            held = i;
        }
        if (held) order.push_back(*held);
        return !order.empty();
    }

    // Where to begin for a picture. One between two others needs both.
    std::size_t start_for(std::size_t i) const {
        const auto alone = [&](std::size_t from) {
            while (from && coded[from].type != type_i) --from;
            return from;
        };
        if (coded[i].type != type_b) return alone(i);
        auto reference = i;
        for (unsigned n = 0; n < 2 && reference; ++n) {
            --reference;
            while (reference && coded[reference].type == type_b) --reference;
        }
        return alone(reference);
    }

    const Picture* at(Context&, std::int64_t index) override {
        index = std::clamp<std::int64_t>(index, 0, frames() - 1);
        if (shown == index) return picture.width ? &picture : nullptr;
        const auto wanted = order[std::size_t(index)];
        auto first = start_for(wanted);
        // What the decoder has seen helps only when nothing was left out.
        if (decoder && begun <= first && *done < wanted && *done + 1 >= first) first = *done + 1;
        else decoder.reset(), begun = first;
        std::optional<VideoFrame> frame;
        for (auto i = first; i <= wanted; ++i) {
            const auto& c = coded[i];
            std::vector<Byte> packet;
            if (!decoder) {
                decoder = HostVideoDecoder::open(codec_mpeg1, wide, high, {});
                if (!decoder) return nullptr;
                if (data[c.begin + 3] != sequence_code) packet = sequence;
            }
            packet.insert(packet.end(), data.begin() + std::ptrdiff_t(c.begin), data.begin() + std::ptrdiff_t(c.end));
            frame = decoder->decode(packet, std::int64_t(i));
            done = i;
        }
        shown = index;
        // A damaged picture leaves the one before it.
        if (frame && frame->width && frame->height) show(*frame);
        return picture.width ? &picture : nullptr;
    }
    void show(const VideoFrame& f) {
        const Plane from{mf::video_nv12, f.width, f.height, std::ptrdiff_t(f.width), 0};
        const Plane to{mf::video_rgb32, wide, high, std::ptrdiff_t(wide) * 4, 0};
        const Box part{0, 0, std::min(f.width, wide), std::min(f.height, high)};
        std::vector<Byte> rgb(std::size_t(wide) * high * 4);
        if (!convert_picture(from, part, {}, f.nv12, to, part, {}, rgb)) return;
        picture = Picture{Long(wide), Long(high)};
        std::memcpy(picture.pixels.data(), rgb.data(), rgb.size());
    }
};

// Frames one after another. Null when there is none.
std::optional<Sound> decode_frames(std::span<const Byte> data) {
    constexpr SoundFormat layers[] = {SoundFormat::mpeg1, SoundFormat::mpeg2, SoundFormat::mpeg3};
    std::unique_ptr<SoundDecoder> decoder;
    std::optional<MpegAudioHeader> kind;
    std::vector<float> samples;
    for (std::size_t at = 0; at + 4 <= data.size();) {
        const auto h = MpegAudioHeader::parse(data.subspan(at));
        // Other data can look like a header, but is not followed by another.
        if (!h || h->size < 4 || at + h->size > data.size() || (kind && (h->rate != kind->rate || h->layer != kind->layer || h->channels != kind->channels)) ||
            (at + h->size + 4 <= data.size() && !MpegAudioHeader::parse(data.subspan(at + h->size)))) {
            ++at;
            continue;
        }
        if (!decoder) {
            decoder = SoundDecoder::open(layers[h->layer - 1], h->rate, h->channels, {});
            if (!decoder) return {};
            kind = h;
        }
        decoder->decode(data.subspan(at, h->size), samples);
        at += h->size;
    }
    if (samples.empty()) return {};
    const auto whole = Wave::pcm(kind->channels, kind->rate, 16);
    std::vector<Byte> pcm(samples.size() * 2);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto v = std::int16_t(std::lround(std::clamp(samples[i] * 32768.f, -32768.f, 32767.f)));
        std::memcpy(&pcm[2 * i], &v, 2);
    }
    return decode_sound(whole, pcm);
}

} // namespace

std::unique_ptr<Movie> Movie::open_mpeg(std::vector<Byte> video) {
    auto movie = std::make_unique<MpegMovie>();
    movie->data = std::move(video);
    if (!movie->parse()) return nullptr;
    return movie;
}

bool open_mpeg_clip(const avi::ReadAt& in, std::uint64_t size, Clip& out) {
    std::array<Byte, 4> head{};
    if (in(0, head) == 4 && head == std::array<Byte, 4>{0, 0, 1, sequence_code}) { // only video
        std::vector<Byte> data(size);
        data.resize(in(0, data));
        out.movie = Movie::open_mpeg(std::move(data));
        return out.movie != nullptr;
    }
    const bool packets = head == std::array<Byte, 4>{0, 0, 1, 0xba};
    for (const auto& [name, track] : ds::open_mpeg(in, size)) {
        const bool picture = track->formats[0].major == ds::major_video;
        // Files of layer 3 frames have their own decoder with tags and offsets.
        if (!picture && track->formats.size() > 2 && track->formats[2].sub == ds::audio_mp3 && !packets) continue;
        std::vector<Byte> data;
        ds::Piece piece;
        for (const auto cursor = track->from(0); cursor->next(in, piece);) data.insert(data.end(), piece.data.begin(), piece.data.end());
        if (picture) out.movie = Movie::open_mpeg(std::move(data));
        else out.sound = decode_frames(data);
    }
    return out.movie || out.sound;
}

} // namespace transmute::win64::media
