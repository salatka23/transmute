#include "win64/media/h264.hpp"
#include "win64/media/muxer.hpp"

#include <algorithm>
#include <ctime>

// Writes MPEG-4 files (ISO/IEC 14496-12, -14 and -15), whole or in fragments.
namespace transmute::win64::media {
namespace {
using namespace mf;

class Writer {
public:
    std::vector<Byte> bytes;
    Writer& u8(unsigned v) { bytes.push_back(Byte(v)); return *this; }
    Writer& u16(unsigned v) { return u8(v >> 8).u8(v); }
    Writer& u32(Dword v) { return u16(v >> 16).u16(v); }
    Writer& u64(Va v) { return u32(Dword(v >> 32)).u32(Dword(v)); }
    Writer& zeros(std::size_t n) { bytes.resize(bytes.size() + n); return *this; }
    Writer& raw(std::span<const Byte> v) { bytes.insert(bytes.end(), v.begin(), v.end()); return *this; }
    Writer& tag(const char (&name)[5]) { for (unsigned i = 0; i < 4; ++i) u8(Byte(name[i])); return *this; }
    // A box around what `body` writes.
    template<class F> Writer& box(const char (&name)[5], F&& body) {
        const auto at = bytes.size();
        u32(0).tag(name);
        body();
        const auto size = Dword(bytes.size() - at);
        for (unsigned i = 0; i < 4; ++i) bytes[at + i] = Byte(size >> (24 - 8 * i));
        return *this;
    }
    template<class F> Writer& full_box(const char (&name)[5], unsigned version, Dword flags, F&& body) {
        return box(name, [&] { u32(version << 24 | flags); body(); });
    }
};

struct Sample {
    std::uint64_t at{};
    Dword size{};
    Time decode{}, present{}, duration{};
    bool key{};
};

struct Track {
    Items type;
    bool video{}, h264{}, strips_adts{};
    Dword id{}, scale{};
    std::vector<Sample> samples; // of the file, or of the fragment
    std::vector<std::vector<Byte>> data; // of the fragment
    std::vector<std::vector<Byte>> sps, pps;
    Time start{}, end{};
    bool started{};

    std::int64_t units(Time t) const { return std::int64_t((static_cast<__int128>(t) * scale + (t < 0 ? -5'000'000 : 5'000'000)) / 10'000'000); }
    // Decode times count from the first sample.
    std::int64_t decode(const Sample& s) const { return units(s.decode - start); }
    Dword duration(std::size_t i) const {
        const auto end_time = i + 1 < samples.size() ? samples[i + 1].decode : samples[i].decode + samples[i].duration;
        return Dword(std::max<std::int64_t>(0, units(end_time - start) - decode(samples[i])));
    }
};

class Mp4Muxer : public Muxer {
    FileKind kind_;
    std::vector<Track> tracks_;
    std::uint64_t at_{}, data_start_{};
    Dword sequence_{};
    Time base_{}, fragment_start_{};
    bool begun_{};

    bool fragments() const { return kind_ == FileKind::mp4_fragments; }
    static Dword seconds() { return Dword(std::time(nullptr) + 2'082'844'800); } // since 1904
    static constexpr Dword movie_scale = 1000;

    static void add_set(std::vector<std::vector<Byte>>& sets, std::span<const Byte> unit) {
        std::vector<Byte> set(unit.begin(), unit.end());
        if (sets.size() < 31 && std::ranges::find(sets, set) == sets.end()) sets.push_back(std::move(set));
    }
    // Lengths take the place of start codes, and parameter sets go to the header.
    static void repack(Track& t, std::vector<Byte>& data) {
        Writer w;
        for (auto unit : h264::split(data)) {
            while (unit.size() > 1 && !unit.back()) unit = unit.first(unit.size() - 1);
            const auto kind = unit.empty() ? 0 : unit[0] & 31;
            if (kind == 7) add_set(t.sps, unit);
            else if (kind == 8) add_set(t.pps, unit);
            else if (kind && kind != 9) w.u32(Dword(unit.size())).raw(unit);
        }
        data = std::move(w.bytes);
    }

    // ---- Descriptions ---------------------------------------------------

    static void descriptor(Writer& w, Byte tag, std::span<const Byte> body) {
        w.u8(tag);
        for (int shift = 21; shift >= 0; shift -= 7) w.u8(Dword(body.size() >> shift & 0x7f) | (shift ? 0x80 : 0));
        w.raw(body);
    }
    static std::vector<Byte> sound_config(const Items& t) {
        if (const auto* user = t.blob(mt_user_data); user && user->size() >= 14) return {user->begin() + 12, user->end()}; // after HEAACWAVEINFO
        constexpr Dword rates[]{96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
        const auto rate = unsigned(std::ranges::find(rates, t.u32(mt_rate, 0)) - rates) & 15;
        const auto channels = t.u32(mt_channels, 2);
        return {Byte(2 << 3 | rate >> 1), Byte(rate << 7 | (channels == 8 ? 7 : channels) << 3)};
    }
    static void describe(Writer& w, const Track& t) {
        w.full_box("stsd", 0, 0, [&] {
            w.u32(1);
            if (t.video) {
                const auto [width, height] = halves(*t.type.u64(mt_frame_size));
                w.box("avc1", [&, width = width, height = height] {
                    w.zeros(6).u16(1).zeros(16).u16(width).u16(height).u32(0x480000).u32(0x480000).u32(0).u16(1).zeros(32).u16(24).u16(0xffff);
                    w.box("avcC", [&] {
                        w.raw(h264::avc_config(t.sps, t.pps));
                        // The high profiles say more about their samples.
                        if (t.sps.empty()) return;
                        const auto sps = h264::Sps::parse(t.sps[0]);
                        if (sps && (sps->profile == 100 || sps->profile == 110 || sps->profile == 122 || sps->profile == 244)) w.u8(0xfc | sps->chroma).u8(0xf8).u8(0xf8).u8(0);
                    });
                    const auto [x, y] = halves(t.type.u64(mt_aspect).value_or(ratio(1, 1)));
                    if (x && y && x != y) w.box("pasp", [&, x = x, y = y] { w.u32(x).u32(y); });
                });
                return;
            }
            w.box("mp4a", [&] {
                w.zeros(6).u16(1).zeros(8).u16(t.type.u32(mt_channels, 2)).u16(16).u32(0).u32(t.type.u32(mt_rate, 0) << 16);
                w.full_box("esds", 0, 0, [&] {
                    const bool mp3 = t.type.id(mt_subtype) == audio_mp3;
                    const auto bitrate = 8 * t.type.u32(mt_average_bytes, 0);
                    Writer decoder, stream, sync;
                    decoder.u8(mp3 ? 0x6b : 0x40).u8(0x15).u8(0).u16(0).u32(bitrate).u32(bitrate);
                    if (!mp3) descriptor(decoder, 5, sound_config(t.type));
                    sync.u8(2);
                    stream.u16(t.id).u8(0);
                    descriptor(stream, 4, decoder.bytes);
                    descriptor(stream, 6, sync.bytes);
                    descriptor(w, 3, stream.bytes);
                });
            });
        });
    }
    // The samples of a file that is written whole.
    static void list(Writer& w, const Track& t) {
        const auto& s = t.samples;
        // Runs of equal values.
        const auto runs = [&](const char (&name)[5], unsigned version, auto&& value) {
            std::vector<std::pair<Dword, Dword>> list;
            for (std::size_t i = 0; i < s.size(); ++i) {
                const Dword v = value(i);
                if (list.empty() || list.back().second != v) list.emplace_back(0, v);
                ++list.back().first;
            }
            w.full_box(name, version, 0, [&] {
                w.u32(Dword(list.size()));
                for (const auto& [count, v] : list) w.u32(count).u32(v);
            });
        };
        runs("stts", 0, [&](std::size_t i) { return t.duration(i); });
        if (std::ranges::any_of(s, [](const Sample& a) { return a.present != a.decode; }))
            runs("ctts", 1, [&](std::size_t i) { return Dword(t.units(s[i].present - t.start) - t.decode(s[i])); });
        if (t.video && !std::ranges::all_of(s, &Sample::key))
            w.full_box("stss", 0, 0, [&] {
                w.u32(Dword(std::ranges::count_if(s, &Sample::key)));
                for (std::size_t i = 0; i < s.size(); ++i) if (s[i].key) w.u32(Dword(i + 1));
            });
        w.full_box("stsz", 0, 0, [&] {
            w.u32(0).u32(Dword(s.size()));
            for (const auto& a : s) w.u32(a.size);
        });
        // Samples that follow each other are one chunk.
        std::vector<std::pair<std::uint64_t, Dword>> chunks;
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (!i || s[i - 1].at + s[i - 1].size != s[i].at) chunks.emplace_back(s[i].at, 0);
            ++chunks.back().second;
        }
        w.full_box("stsc", 0, 0, [&] {
            std::vector<std::pair<Dword, Dword>> changes;
            for (std::size_t i = 0; i < chunks.size(); ++i)
                if (changes.empty() || changes.back().second != chunks[i].second) changes.emplace_back(Dword(i + 1), chunks[i].second);
            w.u32(Dword(changes.size()));
            for (const auto& [first, count] : changes) w.u32(first).u32(count).u32(1);
        });
        const bool wide = !chunks.empty() && chunks.back().first >> 32;
        const auto places = [&] {
            w.u32(Dword(chunks.size()));
            for (const auto& [at, count] : chunks) wide ? w.u64(at) : w.u32(Dword(at));
        };
        wide ? w.full_box("co64", 0, 0, places) : w.full_box("stco", 0, 0, places);
    }
    static void matrix(Writer& w, Dword turn) {
        constexpr Dword one = 0x10000, minus = 0xffff0000;
        const std::array<Dword, 4> m = turn == 90 ? std::array<Dword, 4>{0, one, minus, 0} : turn == 180 ? std::array<Dword, 4>{minus, 0, 0, minus}
                                     : turn == 270 ? std::array<Dword, 4>{0, minus, one, 0} : std::array<Dword, 4>{one, 0, 0, one};
        w.u32(m[0]).u32(m[1]).u32(0).u32(m[2]).u32(m[3]).u32(0).u32(0).u32(0).u32(0x40000000);
    }

    std::vector<Byte> movie() const {
        Writer w;
        const auto now = seconds();
        const auto movie_time = [](Time t) { return Va(std::max<Time>(0, t) / (10'000'000 / movie_scale)); };
        Time whole{};
        for (const auto& t : tracks_) if (t.started) whole = std::max(whole, t.end - base_);
        const auto length = fragments() ? Va{} : movie_time(whole);
        w.box("moov", [&] {
            w.full_box("mvhd", 1, 0, [&] {
                w.u64(now).u64(now).u32(movie_scale).u64(length).u32(0x10000).u16(0x100).zeros(10);
                matrix(w, 0);
                w.zeros(24).u32(Dword(tracks_.size() + 1));
            });
            for (const auto& t : tracks_) {
                if (!t.started) continue;
                const auto own = fragments() ? Va{} : movie_time(t.end - base_);
                w.box("trak", [&] {
                    w.full_box("tkhd", 1, 3, [&] {
                        w.u64(now).u64(now).u32(t.id).u32(0).u64(own).zeros(8).u16(0).u16(0).u16(t.video ? 0 : 0x100).u16(0);
                        matrix(w, t.type.u32(mt_rotation, 0));
                        const auto [width, height] = halves(t.video ? *t.type.u64(mt_frame_size) : 0);
                        auto [x, y] = halves(t.type.u64(mt_aspect).value_or(ratio(1, 1)));
                        if (!x || !y) x = y = 1;
                        w.u32(Dword((Va(width) << 16) * x / y)).u32(height << 16);
                    });
                    const auto delay = t.start - base_;
                    if (delay) w.box("edts", [&] {
                        w.full_box("elst", 1, 0, [&] {
                            w.u32(delay > 0 ? 2 : 1);
                            if (delay > 0) w.u64(movie_time(delay)).u64(~Va{}).u32(0x10000); // nothing, at first
                            w.u64(fragments() ? 0 : movie_time(t.end - std::max(t.start, base_))).u64(delay > 0 ? 0 : Va(t.units(-delay))).u32(0x10000);
                        });
                    });
                    w.box("mdia", [&] {
                        w.full_box("mdhd", 1, 0, [&] { w.u64(now).u64(now).u32(t.scale).u64(fragments() ? 0 : Va(t.units(t.end - t.start))).u16(0x55c4).u16(0); });
                        w.full_box("hdlr", 0, 0, [&] { (t.video ? w.u32(0).tag("vide") : w.u32(0).tag("soun")).zeros(13); });
                        w.box("minf", [&] {
                            if (t.video) w.full_box("vmhd", 0, 1, [&] { w.zeros(8); });
                            else w.full_box("smhd", 0, 0, [&] { w.zeros(4); });
                            w.box("dinf", [&] { w.full_box("dref", 0, 0, [&] { w.u32(1).full_box("url ", 0, 1, [] {}); }); });
                            w.box("stbl", [&] {
                                describe(w, t);
                                if (!fragments()) return list(w, t);
                                // The samples are in the fragments.
                                w.full_box("stts", 0, 0, [&] { w.u32(0); }).full_box("stsc", 0, 0, [&] { w.u32(0); }).full_box("stco", 0, 0, [&] { w.u32(0); });
                                w.full_box("stsz", 0, 0, [&] { w.zeros(8); });
                            });
                        });
                    });
                });
            }
            if (fragments()) w.box("mvex", [&] {
                for (const auto& t : tracks_) if (t.started) w.full_box("trex", 0, 0, [&] { w.u32(t.id).u32(1).zeros(12); });
            });
        });
        return std::move(w.bytes);
    }

    bool append(const WriteAt& out, std::span<const Byte> bytes) {
        const auto at = at_;
        at_ += bytes.size();
        return out(at, bytes);
    }
    bool begin(const WriteAt& out) {
        begun_ = true;
        Writer w;
        w.box("ftyp", [&] {
            if (kind_ == FileKind::mp4_mobile) w.tag("3gp6").u32(0x100).tag("3gp6").tag("isom");
            else if (fragments()) w.tag("iso5").u32(1).tag("iso5").tag("isom").tag("avc1").tag("mp41");
            else w.tag("mp42").u32(0).tag("mp41").tag("isom").tag("mp42");
        });
        if (!fragments()) {
            data_start_ = w.bytes.size();
            w.u32(1).tag("mdat").u64(0); // the size comes at the end
        }
        return append(out, w.bytes);
    }
    void find_base() {
        base_ = std::numeric_limits<Time>::max();
        for (const auto& t : tracks_)
            for (const auto& s : t.samples) base_ = std::min(base_, s.present);
        if (base_ == std::numeric_limits<Time>::max()) base_ = 0;
    }

    bool write_fragment(const WriteAt& out) {
        if (std::ranges::all_of(tracks_, [](const Track& t) { return t.samples.empty(); })) return true;
        if (!sequence_) {
            find_base();
            if (!append(out, movie())) return false;
        }
        ++sequence_;
        Writer w;
        std::vector<std::pair<std::size_t, Dword>> offsets; // where they are written, and into the data
        Dword size = 0;
        w.box("moof", [&] {
            w.full_box("mfhd", 0, 0, [&] { w.u32(sequence_); });
            for (const auto& t : tracks_) {
                if (t.samples.empty()) continue;
                w.box("traf", [&] {
                    w.full_box("tfhd", 0, 0x20000, [&] { w.u32(t.id); });
                    w.full_box("tfdt", 1, 0, [&] { w.u64(Va(std::max<std::int64_t>(0, t.decode(t.samples[0])))); });
                    w.full_box("trun", 1, 0xf01, [&] {
                        w.u32(Dword(t.samples.size()));
                        offsets.emplace_back(w.bytes.size(), size);
                        w.u32(0);
                        for (std::size_t i = 0; i < t.samples.size(); ++i) {
                            const auto& s = t.samples[i];
                            w.u32(t.duration(i)).u32(s.size).u32(s.key ? 0x02000000 : 0x01010000).u32(Dword(t.units(s.present - t.start) - t.decode(s)));
                            size += s.size;
                        }
                    });
                });
            }
        });
        for (const auto& [at, into] : offsets) {
            const auto v = Dword(w.bytes.size() + 8 + into);
            for (unsigned i = 0; i < 4; ++i) w.bytes[at + i] = Byte(v >> (24 - 8 * i));
        }
        w.u32(size + 8).tag("mdat");
        for (auto& t : tracks_) {
            for (const auto& d : t.data) w.raw(d);
            t.data.clear();
            t.samples.clear();
        }
        return append(out, w.bytes);
    }

public:
    explicit Mp4Muxer(FileKind kind) : kind_(kind) {}

    void open(std::vector<Items> types) override {
        for (auto& type : types) {
            Track t;
            t.id = Dword(tracks_.size() + 1);
            t.video = type.id(mt_major_type) == major_video;
            t.strips_adts = type.id(mt_subtype) == audio_aac && type.u32(mt_aac_payload, 0) == 1;
            if (t.video) {
                t.scale = halves(type.u64(mt_frame_rate).value_or(0)).first;
                if (!t.scale) t.scale = 90000;
                while (t.scale < 1000) t.scale *= 10;
                if (const auto* header = type.blob(mt_sequence_header)) {
                    auto copy = *header;
                    repack(t, copy);
                }
            } else t.scale = type.u32(mt_rate, 48000);
            t.type = std::move(type);
            tracks_.push_back(std::move(t));
        }
    }
    bool add(const WriteAt& out, std::size_t track, Packet p) override {
        if (!begun_ && !begin(out)) return false;
        auto& t = tracks_[track];
        if (t.video) repack(t, p.data);
        else if (t.strips_adts && p.data.size() > 7) p.data.erase(p.data.begin(), p.data.begin() + (p.data[1] & 1 ? 7 : 9));
        if (p.data.empty()) return true;
        Sample s{at_, Dword(p.data.size()), p.decode_time.value_or(p.time), p.time, p.duration, p.key || !t.video};
        if (fragments()) {
            const bool video = std::ranges::any_of(tracks_, &Track::video);
            const bool cut = video ? t.video && s.key : s.decode - fragment_start_ >= 10'000'000;
            const bool any = std::ranges::any_of(tracks_, [](const Track& o) { return !o.samples.empty(); });
            // Every stream is in the header, so the first fragment waits for them all.
            const bool all = sequence_ || std::ranges::all_of(tracks_, &Track::started);
            if (any && cut && all) {
                if (!write_fragment(out)) return false;
                fragment_start_ = s.decode;
            }
        }
        if (!std::exchange(t.started, true)) t.start = s.decode;
        t.end = std::max(t.end, s.present + s.duration);
        t.samples.push_back(s);
        if (!fragments()) return append(out, p.data);
        t.data.push_back(std::move(p.data));
        return true;
    }
    bool finish(const WriteAt& out) override {
        if (!begun_ && !begin(out)) return false;
        if (fragments()) return write_fragment(out);
        Writer size;
        size.u64(at_ - data_start_);
        if (!out(data_start_ + 8, size.bytes)) return false;
        find_base();
        return append(out, movie());
    }
};

} // namespace

std::unique_ptr<Muxer> make_mp4_muxer(FileKind kind) { return std::make_unique<Mp4Muxer>(kind); }

} // namespace transmute::win64::media
