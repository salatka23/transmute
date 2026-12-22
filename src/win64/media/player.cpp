#include "win64/media/player.hpp"

#include <algorithm>

namespace transmute::win64::media {
namespace {

struct AviMovie : Movie {
    avi::Stream stream_;
    std::unique_ptr<VideoDecoder> decoder_;
    Dib format_;
    std::int64_t shown_{-1}; // the frame in the decoder
    std::int64_t frames() const override { return std::int64_t(stream_.chunks.size()); }
    Long width() const override { return format_.h.width; }
    Long height() const override { return Long(rows(format_.h)); }
    const Picture* at(Context& x, std::int64_t index) override;
};

} // namespace

std::unique_ptr<Movie> Movie::open(std::shared_ptr<GuestFile> file, const avi::Stream& stream) {
    if (stream.format.size() < sizeof(BitmapHeader) || !stream.header.scale || !stream.header.rate || stream.chunks.empty()) return nullptr;
    auto movie = std::make_unique<AviMovie>();
    auto& f = movie->format_;
    std::memcpy(&f.h, stream.format.data(), sizeof(f.h));
    if (!sane(f.h)) return nullptr;
    const auto table = std::span(stream.format).subspan(std::min<std::size_t>(std::max<std::size_t>(f.h.size, sizeof(f.h)), stream.format.size()));
    f.colors.resize(std::min(f.palette_size(), table.size() / 4));
    if (!f.colors.empty()) std::memcpy(f.colors.data(), table.data(), f.colors.size() * 4);
    if (f.h.compression == bi_bitfields && table.size() >= 12) std::memcpy(f.masks.data(), table.data(), 12);
    if (!f.plain() && !(movie->decoder_ = open_decoder(f))) return nullptr;
    movie->stream_ = stream;
    movie->file = std::move(file);
    movie->rate = double(stream.header.rate) / stream.header.scale;
    if (!movie->decoder_) { // uncompressed
        struct Plain : VideoDecoder {
            Dib format;
            bool decode(std::span<const Byte> data) override {
                if (data.size() < image_bytes(format.h)) return false;
                frame = Picture::load(format, data);
                return true;
            }
        };
        auto plain = std::make_unique<Plain>();
        plain->format = f;
        movie->decoder_ = std::move(plain);
    }
    return movie;
}

const Picture* AviMovie::at(Context& x, std::int64_t index) {
    index = std::clamp<std::int64_t>(index, 0, frames() - 1);
    if (index != shown_) {
        auto first = index;
        while (first > 0 && !stream_.chunks[first].key) --first;
        if (shown_ >= first && shown_ < index) first = shown_ + 1;
        for (auto i = first; i <= index; ++i) {
            const auto chunk = stream_.chunks[i];
            // An empty chunk repeats the picture before it.
            if (chunk.size) decoder_->decode(file->bytes(x, chunk.offset, std::min<Dword>(chunk.size, 64 << 20)));
            shown_ = i;
        }
    }
    const auto& f = decoder_->frame;
    return f.width ? &f : nullptr;
}

std::optional<Sound> decode_mp3(std::span<const Byte> file) {
    if (file.size() > 10 && file[0] == 'I' && file[1] == 'D' && file[2] == '3') { // ID3v2
        const auto size = 10 + (std::size_t(file[6] & 0x7f) << 21 | std::size_t(file[7] & 0x7f) << 14 | std::size_t(file[8] & 0x7f) << 7 | (file[9] & 0x7f)) +
                          (file[5] & 0x10 ? 10 : 0);
        if (size >= file.size()) return {};
        file = file.subspan(size);
    }
    if (file.size() > 128 && file[file.size() - 128] == 'T' && file[file.size() - 127] == 'A' && file[file.size() - 126] == 'G')
        file = file.first(file.size() - 128);
    // The first of two frame headers at the right distance.
    constexpr Word high[]{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    constexpr Word low[]{0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    constexpr Dword rates[]{44100, 48000, 32000, 0};
    struct Head { Dword rate{}, bits{}, size{}; Word channels{}; };
    const auto parse = [&](std::size_t at) -> Head {
        if (at + 4 > file.size() || file[at] != 0xff || (file[at + 1] & 0xe6) != 0xe2) return {}; // layer 3
        const auto version = file[at + 1] >> 3 & 3; // 0: 2.5, 2: 2, 3: 1
        const auto rate = rates[file[at + 2] >> 2 & 3];
        const auto bits = (version == 3 ? high : low)[file[at + 2] >> 4] * 1000u;
        if (version == 1 || !rate || !bits) return {};
        Head h{version == 3 ? rate : version == 2 ? rate / 2 : rate / 4, bits, 0, Word(file[at + 3] >> 6 == 3 ? 1 : 2)};
        h.size = (version == 3 ? 144 : 72) * bits / h.rate + (file[at + 2] >> 1 & 1);
        return h;
    };
    for (std::size_t at = 0; at + 4 < file.size() && at < 1 << 20; ++at) {
        const auto h = parse(at);
        if (!h.size || (at + h.size + 4 < file.size() && parse(at + h.size).rate != h.rate)) continue;
        Wave w;
        w.tag = tag_mp3;
        w.channels = h.channels;
        w.rate = h.rate;
        w.average = h.bits / 8;
        w.align = 1;
        w.extra = {1, 0, 2, 0, 0, 0, Byte(h.size), Byte(h.size >> 8), 1, 0, 0x71, 5}; // MPEGLAYER3WAVEFORMAT
        return decode_sound(w, file.subspan(at));
    }
    return {};
}

ClipError open_clip(Context& x, const std::u16string& path, Clip& out, bool mpeg) {
    auto file = std::make_shared<GuestFile>();
    if (!file->open(x, path, GuestFile::read, 1, GuestFile::open_existing)) return ClipError::not_found;
    const auto size = file->size(x);
    const auto in = [&](std::uint64_t at, std::span<Byte> to) { return file->read_at(x, at, to); };
    const auto finish = [&](ClipError e) { file->close(x); return e; };
    const auto head = file->bytes(x, 0, 12);
    const auto word = [&](std::size_t at) { return head.size() >= at + 4 ? fourcc(head[at], head[at + 1], head[at + 2], head[at + 3]) : 0; };
    constexpr std::uint64_t limit = 1ull << 30;
    if (word(0) == fourcc('R', 'I', 'F', 'F') && word(8) == fourcc('W', 'A', 'V', 'E')) {
        avi::Stream s;
        if (!avi::read_wave(in, size, s) || s.format.size() < 16) return finish(ClipError::invalid);
        out.format = s.format;
        if (!s.chunks.empty()) out.data = file->bytes(x, s.chunks[0].offset, std::min<std::uint64_t>(s.chunks[0].size, limit));
        out.sound = decode_sound(Wave::parse(s.format), out.data);
        return finish(out.sound ? ClipError::none : ClipError::unknown_format);
    }
    if (word(0) == fourcc('R', 'I', 'F', 'F') && word(8) == fourcc('A', 'V', 'I', ' ')) {
        avi::File f;
        if (!f.read(in, size)) return finish(ClipError::invalid);
        for (const auto& s : f.streams) {
            if (s.header.type == avi::type_video && !out.movie) out.movie = Movie::open(file, s);
            if (s.header.type == avi::type_audio && !out.sound && s.format.size() >= 16) {
                std::vector<Byte> data;
                for (const auto& c : s.chunks) {
                    if (data.size() + c.size > limit) break;
                    const auto piece = file->bytes(x, c.offset, c.size);
                    data.insert(data.end(), piece.begin(), piece.end());
                }
                out.sound = decode_sound(Wave::parse(s.format), data);
            }
        }
        return out.movie ? ClipError::none : finish(out.sound ? ClipError::none : ClipError::unknown_format);
    }
    if (mpeg && size <= limit) {
        if (open_mpeg_clip(in, size, out)) {
            if (!out.movie) return finish(ClipError::none);
            out.movie->file = file;
            return ClipError::none;
        }
        out.sound = decode_mp3(file->bytes(x, 0, size));
        if (out.sound) return finish(ClipError::none);
    }
    return finish(ClipError::invalid);
}

void paint(Context& x, Va dc, const Picture& picture, Area source, Area target) {
    BitmapHeader h;
    h.width = picture.width;
    h.height = -picture.height;
    h.bits = 32;
    Dib format;
    format.h = h;
    std::vector<Byte> bits(image_bytes(h));
    picture.store(format, bits);
    Scratch memory(x, 48 + bits.size());
    x.memory.write(memory, h);
    x.memory.write(memory + 48, bits.data(), bits.size());
    x.gdi("SetStretchBltMode", dc, 3); // COLORONCOLOR
    // Rows of the source are counted from the bottom of the picture.
    x.gdi("StretchDIBits", dc, target.x, target.y, target.width, target.height, source.x, picture.height - source.y - source.height, source.width, source.height, memory + 48,
          Va(memory), 0, 0x00cc0020);
}

} // namespace transmute::win64::media
