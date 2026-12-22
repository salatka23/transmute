#include "win64/media/muxer.hpp"

#include <algorithm>
#include <cmath>

namespace transmute::win64::media {
namespace {
using namespace mf;

// ---- WAVE --------------------------------------------------------------

class WaveMuxer : public Muxer {
    avi::Stream stream_;
    std::uint64_t bytes_{};
public:
    void open(std::vector<Items> types) override {
        if (!types.empty()) stream_.format = wave_format(types[0]);
    }
    bool add(const WriteAt& out, std::size_t, Packet p) override {
        const auto at = avi::wave_data(stream_) + bytes_;
        bytes_ += p.data.size();
        return out(at, p.data);
    }
    bool finish(const WriteAt& out) override { return avi::write_wave(out, stream_, bytes_); }
};

// ---- AVI ---------------------------------------------------------------

class AviMuxer : public Muxer {
    avi::File file_;
    avi::Writer writer_;
    std::vector<Dword> bytes_; // per second, of sound
public:
    void open(std::vector<Items> types) override {
        file_.header.flags = 0x910; // indexed, interleaved, trustworthy
        for (const auto& t : types) {
            avi::Stream s;
            if (t.id(mt_major_type) == major_audio) {
                s.format = wave_format(t);
                s.header.type = avi::type_audio;
                s.header.scale = s.header.sample_size = std::max(t.u32(mt_block_align, 1), 1u);
                s.header.rate = t.u32(mt_average_bytes, 0);
            } else {
                const auto [width, height] = halves(t.u64(mt_frame_size).value_or(0));
                const auto [rate, scale] = halves(t.u64(mt_frame_rate).value_or(ratio(25, 1)));
                const auto code = t.id(mt_subtype) == video_h264 ? fourcc('H', '2', '6', '4') : first_dword(t.id(mt_subtype).value_or(Guid{}));
                const std::array<Dword, 10> info{40, width, height, 24u << 16 | 1, code, width * height * 3, 0, 0, 0, 0}; // BITMAPINFOHEADER
                s.format.resize(sizeof info);
                std::memcpy(s.format.data(), info.data(), sizeof info);
                s.header.type = avi::type_video;
                s.header.handler = code;
                s.header.scale = std::max(scale, 1u);
                s.header.rate = std::max(rate, 1u);
                s.header.frame = {0, 0, std::int16_t(width), std::int16_t(height)};
                file_.header.width = width;
                file_.header.height = height;
                file_.header.frame_time = Dword(std::uint64_t(1'000'000) * s.header.scale / s.header.rate);
            }
            file_.streams.push_back(std::move(s));
        }
    }
    bool add(const WriteAt& out, std::size_t track, Packet p) override {
        auto& s = file_.streams[track];
        s.header.buffer_size = std::max(s.header.buffer_size, Dword(p.data.size()));
        return writer_.add(out, unsigned(track), s, p.data, p.key || s.header.type == avi::type_audio);
    }
    bool finish(const WriteAt& out) override {
        file_.header.streams = Dword(file_.streams.size());
        for (auto& s : file_.streams) {
            s.header.length = Dword(s.samples());
            if (s.header.type == avi::type_video) file_.header.frames = s.header.length;
        }
        return writer_.finish(out, file_);
    }
};

// ---- Streams that frame themselves -------------------------------------

class PlainMuxer : public Muxer {
    std::uint64_t at_{};
    std::vector<Byte> header_; // for frames of AAC that have none
public:
    explicit PlainMuxer(bool aac) : aac_(aac) {}
    void open(std::vector<Items> types) override {
        if (!aac_ || types.empty() || types[0].u32(mt_aac_payload, 0)) return;
        const auto& t = types[0];
        constexpr Dword rates[]{96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
        const auto rate = unsigned(std::ranges::find(rates, t.u32(mt_rate, 0)) - rates);
        const auto channels = std::min(t.u32(mt_channels, 2), 8u);
        const auto layout = channels == 8 ? 7 : channels;
        // An ADTS header of low complexity AAC (ISO/IEC 13818-7).
        header_ = {0xff, 0xf1, Byte(1 << 6 | (rate & 15) << 2 | layout >> 2), Byte(layout << 6), 0, 0x1f, 0xfc};
    }
    bool add(const WriteAt& out, std::size_t, Packet p) override {
        if (!header_.empty()) {
            auto h = header_;
            const auto size = h.size() + p.data.size();
            h[3] |= Byte(size >> 11 & 3);
            h[4] = Byte(size >> 3);
            h[5] |= Byte(size << 5);
            p.data.insert(p.data.begin(), h.begin(), h.end());
        }
        const auto at = at_;
        at_ += p.data.size();
        return out(at, p.data);
    }
    bool finish(const WriteAt&) override { return true; }
private:
    bool aac_;
};

} // namespace

std::unique_ptr<Muxer> make_muxer(FileKind kind) {
    switch (kind) {
    case FileKind::wave: return std::make_unique<WaveMuxer>();
    case FileKind::avi: return std::make_unique<AviMuxer>();
    case FileKind::mp3: return std::make_unique<PlainMuxer>(false);
    case FileKind::adts: return std::make_unique<PlainMuxer>(true);
    default: return make_mp4_muxer(kind);
    }
}

bool can_hold(FileKind kind, const Items& type) {
    const auto major = type.id(mt_major_type), subtype = type.id(mt_subtype);
    if (!major || !subtype) return false;
    const bool sound = *major == major_audio;
    if (!sound && (*major != major_video || !type.u64(mt_frame_size))) return false;
    if (sound && (!type.u32(mt_rate, 0) || !type.u32(mt_channels, 0))) return false;
    switch (kind) {
    case FileKind::wave: return sound;
    case FileKind::avi: return true;
    case FileKind::mp3: return *subtype == audio_mp3;
    case FileKind::adts: return *subtype == audio_aac;
    default: return *subtype == video_h264 || *subtype == audio_aac || *subtype == audio_mp3;
    }
}

} // namespace transmute::win64::media
