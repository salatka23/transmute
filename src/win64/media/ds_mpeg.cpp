#include "win64/media/container.hpp"
#include "win64/media/ds_track.hpp"

#include <algorithm>
#include <cstring>

// MPEG-1 for the splitter: system streams (ISO/IEC 11172-1) and files of audio frames.
namespace transmute::win64::media::ds {
namespace {

// A file through a window, as its structure is found by looking at all of it.
class Window {
public:
    Window(const avi::ReadAt& in, std::uint64_t size) : in_(in), size_(size) {}
    std::uint64_t size() const { return size_; }
    // Up to `n` bytes, fewer at the end.
    std::span<const Byte> at(std::uint64_t where, std::size_t n) {
        if (where < start_ || where + n > start_ + held_.size()) {
            held_.resize(std::max<std::size_t>(0x10000, n));
            start_ = where;
            held_.resize(in_(where, held_));
        }
        const auto skip = std::min<std::uint64_t>(where - start_, held_.size());
        return std::span(held_).subspan(skip, std::min<std::size_t>(n, held_.size() - skip));
    }
    // The start code (00 00 01 xx) at or after `where`.
    std::uint64_t code_from(std::uint64_t where) {
        while (where + 4 <= size_) {
            const auto b = at(where, std::size_t(std::min<std::uint64_t>(0x10000, size_ - where)));
            if (b.size() < 4) break;
            for (std::size_t i = 0; i + 4 <= b.size(); ++i) if (!b[i] && !b[i + 1] && b[i + 2] == 1) return where + i;
            where += b.size() - 3;
        }
        return size_;
    }
private:
    const avi::ReadAt& in_;
    std::uint64_t size_, start_{};
    std::vector<Byte> held_;
};

// ---- Audio -------------------------------------------------------------

// The types for frames with the header `h`, whose bytes are `head`.
std::vector<Format> frame_formats(const MpegAudioHeader& h, std::span<const Byte, 4> head) {
    Wave w;
    w.tag = 0x50; // WAVE_FORMAT_MPEG
    w.channels = h.channels, w.rate = h.rate, w.average = h.bitrate / 8, w.align = Word(h.size);
    // MPEG1WAVEFORMAT says in flags what the header says.
    const unsigned mode = head[3] >> 6, extension = head[3] >> 4 & 3;
    w.extra.resize(22);
    const auto word = [&](std::size_t i, unsigned v) { w.extra[i] = Byte(v), w.extra[i + 1] = Byte(v >> 8); };
    word(0, 1u << (h.layer - 1));
    std::memcpy(&w.extra[2], &h.bitrate, 4);
    word(6, 1u << mode); // stereo, joint stereo, two channels, one channel
    word(8, 1u << extension);
    word(10, (head[3] & 3) + 1u);
    word(12, (head[2] & 1u) | (head[3] & 8 ? 2 : 0) | (head[3] & 4) | (head[1] & 1 ? 8 : 0) | (h.version == 1 ? 0x10 : 0));
    std::vector<Format> out;
    Format f;
    f.major = major_audio, f.kind = format_wave;
    f.sub = audio_mpeg1_payload;
    f.block = w.bytes();
    out.push_back(f);
    f.sub = mpeg1_payload;
    out.push_back(f);
    if (h.layer == 3) {
        w.tag = tag_mp3;
        w.align = 1;
        w.extra = {1, 0, 0, 0, 0, 0, Byte(h.size), Byte(h.size >> 8), 1, 0, 0, 0}; // MPEGLAYER3WAVEFORMAT
        f.sub = audio_mp3;
        f.block = w.bytes();
        out.push_back(f);
    }
    return out;
}

struct FrameTrack : Track {
    struct Frame { std::uint64_t at; Dword size; };
    std::vector<Frame> frames;
    Dword samples{}, rate{};
    Time time_of(std::size_t f) const { return Time(static_cast<unsigned __int128>(f) * samples * second / rate); }
    struct Walk : Cursor {
        const FrameTrack& t;
        std::size_t at;
        Walk(const FrameTrack& track, std::size_t first) : t(track), at(first) {}
        bool next(const avi::ReadAt& in, Piece& out) override {
            if (at >= t.frames.size()) return false;
            out.data.resize(t.frames[at].size);
            out.data.resize(in(t.frames[at].at, out.data));
            out.start = t.time_of(at), out.stop = t.time_of(at + 1);
            out.first = std::int64_t(at) * t.samples, out.last = out.first + t.samples;
            ++at;
            return true;
        }
    };
    std::unique_ptr<Cursor> from(Time time) const override {
        const auto f = static_cast<unsigned __int128>(std::max<Time>(0, time)) * rate / samples / second;
        return std::make_unique<Walk>(*this, std::min<std::size_t>(std::size_t(f), frames.size()));
    }
};

Tracks open_frames(Window& file) {
    std::uint64_t at{};
    for (;;) { // ID3 tags
        const auto h = file.at(at, 10);
        if (h.size() < 10 || std::memcmp(h.data(), "ID3", 3)) break;
        at += 10 + (Dword(h[6] & 0x7f) << 21 | Dword(h[7] & 0x7f) << 14 | Dword(h[8] & 0x7f) << 7 | (h[9] & 0x7f)) + (h[5] & 0x10 ? 10 : 0);
    }
    const auto header = [&](std::uint64_t where) { return MpegAudioHeader::parse(file.at(where, 4)); };
    std::optional<MpegAudioHeader> h;
    const auto begin = at;
    for (const auto limit = at + 0x10000; at < limit && at + 4 <= file.size(); ++at) {
        h = header(at);
        if (!h) continue;
        // Other data can look like a frame, and at times like two. What is
        // at the start needs one more after it and what is found later three.
        auto where = at + h->size;
        const unsigned wanted = at == begin ? 1 : 3;
        unsigned more{};
        for (; more < wanted && where < file.size(); ++more) {
            const auto next = header(where);
            if (!next || next->rate != h->rate || next->layer != h->layer || next->version != h->version) break;
            where += next->size;
        }
        if (more == wanted || where >= file.size()) break;
        h.reset();
    }
    if (!h) return {};
    std::array<Byte, 4> head;
    std::ranges::copy(file.at(at, 4), head.begin());
    auto t = std::make_shared<FrameTrack>();
    t->code = 0xc0;
    t->samples = h->samples, t->rate = h->rate;
    // Lost synchronisation is searched for up to the end of the file.
    while (at + 4 <= file.size()) {
        const auto f = header(at);
        if (!f || f->rate != h->rate || f->layer != h->layer) { ++at; continue; }
        if (at + f->size > file.size()) break;
        t->frames.push_back({at, f->size});
        t->largest = std::max(t->largest, f->size);
        at += f->size;
    }
    if (t->frames.empty()) return {};
    t->duration = t->time_of(t->frames.size());
    t->spare = 15;
    t->formats = frame_formats(*h, head);
    return {{u"Audio", std::move(t)}};
}

// ---- System streams ----------------------------------------------------

struct PacketTrack : Track {
    struct Packet {
        std::uint64_t at;
        Dword size;
        std::optional<Time> time;
        bool key; // decoding can start here
    };
    std::vector<Packet> packets;
    std::vector<Byte> begin; // of the stream, to find its format
    Time unit{};             // how long what is shown last lasts
    struct Walk : Cursor {
        const PacketTrack& t;
        std::size_t at;
        Time now{};
        Walk(const PacketTrack& track, std::size_t first) : t(track), at(first) {}
        bool next(const avi::ReadAt& in, Piece& out) override {
            if (at >= t.packets.size()) return false;
            const auto& p = t.packets[at];
            out.data.resize(p.size);
            out.data.resize(in(p.at, out.data));
            out.timed = p.time.has_value();
            out.start = now = p.time.value_or(now);
            // Pictures are stored in another order than they are shown in.
            out.stop = out.start + t.unit;
            if (at + 1 < t.packets.size() && t.packets[at + 1].time.value_or(0) > out.start) out.stop = *t.packets[at + 1].time;
            out.first = std::int64_t(at), out.last = out.first + 1;
            out.sync = p.key;
            ++at;
            return true;
        }
    };
    std::unique_ptr<Cursor> from(Time time) const override {
        std::size_t first = 0;
        for (std::size_t i = 0; i < packets.size() && packets[i].time.value_or(0) <= time; ++i) if (packets[i].key && packets[i].time) first = i;
        return std::make_unique<Walk>(*this, first);
    }
};

// MPEG1VIDEOINFO for a stream that begins with a sequence header.
bool picture_format(PacketTrack& t, Dword start_code) {
    const auto& b = t.begin;
    constexpr Byte sequence[] = {0, 0, 1, 0xb3};
    const auto at = std::size_t(std::ranges::search(b, sequence).begin() - b.begin());
    if (at + 12 > b.size()) return false;
    const auto s = std::span(b).subspan(at);
    VideoFormat v;
    v.bitmap.planes = 0;
    v.bitmap.size = sizeof(BitmapHeader);
    v.bitmap.width = Long(s[4] << 4 | s[5] >> 4);
    v.bitmap.height = Long((s[5] & 15) << 8 | s[6]);
    v.bitmap.x_density = v.bitmap.y_density = 2000;
    constexpr std::pair<Dword, Dword> rates[] = {{24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1}};
    const unsigned rate = s[7] & 15;
    if (!v.bitmap.width || !v.bitmap.height || !rate || rate > std::size(rates)) return false;
    v.frame_time = second * rates[rate - 1].second / rates[rate - 1].first;
    const auto bits = Dword(s[8] << 10 | s[9] << 2 | s[10] >> 6);
    if (bits != 0x3ffff) v.bit_rate = bits * 400; // else it varies
    v.source = {0, 0, v.bitmap.width, v.bitmap.height};
    std::size_t length = 12; // and two quantiser matrices of 64 bytes that may follow
    if (s[11] & 2) length += 64;
    if (length <= s.size() && s[length - 1] & 1) length += 64;
    length = std::min(length, s.size());
    const auto size = Dword(length);
    v.tail.resize(8);
    std::memcpy(v.tail.data(), &start_code, 4);
    std::memcpy(v.tail.data() + 4, &size, 4);
    v.tail.insert(v.tail.end(), s.begin(), s.begin() + std::ptrdiff_t(length));
    Format f;
    f.major = major_video, f.sub = mpeg1_payload, f.kind = format_mpeg1;
    f.block = v.block();
    t.formats = {std::move(f)};
    t.unit = v.frame_time;
    t.count_format = time_frames;
    t.count_unit = double(v.frame_time);
    return true;
}

bool sound_format(PacketTrack& t) {
    const auto b = std::span<const Byte>(t.begin);
    for (std::size_t i = 0; i + 4 <= b.size(); ++i) {
        const auto h = MpegAudioHeader::parse(b.subspan(i));
        if (!h) continue;
        if (const auto next = i + h->size; next + 4 <= b.size() && !MpegAudioHeader::parse(b.subspan(next))) continue;
        t.formats = frame_formats(*h, b.subspan(i).first<4>());
        t.unit = Time(h->samples) * second / h->rate;
        t.count_format = time_samples;
        t.count_unit = double(second) / h->rate;
        return true;
    }
    return false;
}

// 33 bits in units of 1/90000 s, with marker bits between.
std::int64_t clock(std::span<const Byte> b) {
    return std::int64_t(b[0] >> 1 & 7) << 30 | b[1] << 22 | (b[2] >> 1) << 15 | b[3] << 7 | b[4] >> 1;
}

Tracks open_system(Window& file, std::uint64_t at) {
    std::array<std::shared_ptr<PacketTrack>, 2> tracks; // pictures and sound
    std::optional<std::int64_t> zero;
    std::array<std::int64_t, 2> last{};
    for (;;) {
        at = file.code_from(at);
        const auto h = file.at(at, 4 + 2 + 16 + 12);
        if (h.size() < 6) break;
        const auto code = h[3];
        if (code == 0xb9) break; // the end
        if (code == 0xba) {
            if (h[4] >> 4 != 2) return {}; // MPEG-2
            if (!zero && h.size() >= 9) zero = clock(h.subspan(4)); // the decoder's clock starts with the file
            at += 12;
            continue;
        }
        if (code < 0xbb) { at += 4; continue; }
        const auto end = at + 6 + (h[4] << 8 | h[5]);
        const bool picture = code >> 4 == 0xe, sound = code >> 5 == 6;
        if (end > file.size() || (!picture && !sound)) { at = std::min(end, file.size()); continue; }
        auto& t = tracks[sound];
        if (!t) t = std::make_shared<PacketTrack>(), t->code = code;
        if (t->code != code) { at = end; continue; }

        std::size_t i = 6;
        while (i < h.size() && h[i] == 0xff) ++i; // stuffing
        if (i < h.size() && h[i] >> 6 == 1) i += 2; // the size of the decoder's buffer
        std::optional<std::int64_t> stamp;
        if (i + 5 <= h.size() && (h[i] >> 4 == 2 || h[i] >> 4 == 3)) {
            stamp = clock(h.subspan(i));
            i += h[i] >> 4 == 2 ? 5 : 10;
        } else ++i;
        const auto data = at + i;
        if (data >= end) { at = end; continue; }
        PacketTrack::Packet p{data, Dword(end - data), {}, sound};
        if (picture || t->begin.size() < 0x2000) {
            const auto bytes = file.at(data, p.size);
            if (picture) for (std::size_t k = 0; k + 4 <= bytes.size() && !p.key; ++k)
                p.key = !bytes[k] && !bytes[k + 1] && bytes[k + 2] == 1 && (bytes[k + 3] == 0xb3 || bytes[k + 3] == 0xb8);
            if (t->begin.size() < 0x2000) t->begin.insert(t->begin.end(), bytes.begin(), bytes.end());
        }
        if (stamp) {
            zero = std::min(zero.value_or(*stamp), *stamp);
            last[sound] = std::max(last[sound], *stamp);
            p.time = *stamp; // for now by the clock of the file
        }
        t->largest = std::max(t->largest, p.size);
        t->packets.push_back(p);
        at = end;
    }
    Tracks out;
    for (const bool sound : {false, true}) {
        auto& t = tracks[sound];
        if (!t || !(sound ? sound_format(*t) : picture_format(*t, Dword(zero.value_or(0))))) continue;
        const auto time = [&](std::int64_t stamp) { return (stamp - zero.value_or(0)) * 1000 / 9; };
        for (auto& p : t->packets) if (p.time) p.time = time(*p.time);
        t->duration = (zero ? time(last[sound]) : 0) + t->unit;
        t->spare = 15;
        out.emplace_back(sound ? u"Audio" : u"Video", std::move(t));
    }
    return out;
}

} // namespace

Tracks open_mpeg(const avi::ReadAt& in, std::uint64_t size) {
    Window file(in, size);
    // A pack comes first, on a Video CD after the header of the file and of a sector.
    const auto at = file.code_from(0);
    const auto h = file.at(at, 4);
    if (h.size() == 4 && h[3] == 0xba && at < 0x1000) return open_system(file, at);
    return open_frames(file);
}

} // namespace transmute::win64::media::ds
