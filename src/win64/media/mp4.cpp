#include "win64/media/container.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>

// The MPEG-4 file format (ISO/IEC 14496-12, -14 and -15) and QuickTime
// movies, whole or in fragments.
namespace transmute::win64::media {
namespace {
using namespace mf;

constexpr Dword box(const char (&name)[5]) { return Dword(Byte(name[0])) << 24 | Dword(Byte(name[1])) << 16 | Dword(Byte(name[2])) << 8 | Byte(name[3]); }

using Bytes = std::span<const Byte>;
struct Box { Dword type{}; Bytes body; };

// The boxes in a piece of memory, as far as they are whole.
std::vector<Box> boxes(Bytes in) {
    std::vector<Box> out;
    while (in.size() >= 8) {
        Va size = be32(in.data());
        std::size_t head = 8;
        if (size == 1 && in.size() >= 16) { size = be64(in.data() + 8); head = 16; }
        else if (!size) size = in.size();
        if (size < head || size > in.size()) break;
        out.push_back({be32(in.data() + 4), in.subspan(head, std::size_t(size) - head)});
        in = in.subspan(std::size_t(size));
    }
    return out;
}
Bytes find(Bytes in, Dword type) {
    for (const auto& b : boxes(in)) if (b.type == type) return b.body;
    return {};
}
template<class... T> Bytes find(Bytes in, Dword type, T... more) { return find(find(in, type), more...); }

// Reads fields in order. What is missing reads as zero.
class Fields {
    Bytes in_;
public:
    explicit Fields(Bytes in) : in_(in) {}
    Va get(unsigned bytes) {
        Va v{};
        for (unsigned i = 0; i < bytes; ++i) v = v << 8 | (i < in_.size() ? in_[i] : 0);
        in_ = in_.subspan(std::min<std::size_t>(bytes, in_.size()));
        return v;
    }
    Dword u32() { return Dword(get(4)); }
    Dword u16() { return Dword(get(2)); }
    Dword u8() { return Dword(get(1)); }
    void skip(std::size_t bytes) { in_ = in_.subspan(std::min(bytes, in_.size())); }
    Bytes rest() const { return in_; }
    // A count of records, cut to what is there.
    std::size_t count(std::size_t record) { const auto n = u32(); return std::min<std::size_t>(n, in_.size() / record); }
};

struct Unit { // an access unit
    Va at{};
    Dword size{};
    std::int64_t decode{}, present{};
    Dword duration{};
    bool key{};
};

struct Stream {
    Dword id{}, scale{1}, kind{};
    std::int64_t shift{}; // media time where the presentation starts
    std::vector<Unit> units;
    std::size_t next{};
    // Codecs that store pictures as sized pieces give them with start codes.
    unsigned length_bytes{};
    std::vector<Byte> header; // those that go before every picture that starts anew
    Items type;
    std::u16string language, name;
    // Defaults of fragments.
    Dword default_duration{}, default_size{}, default_flags{};
};

// ---- Descriptions of the samples ---------------------------------------

// The contents of an MPEG-4 descriptor with a tag, within a list of them.
Bytes descriptor(Bytes in, Byte tag) {
    while (in.size() >= 2) {
        const auto type = in[0];
        std::size_t size{}, at = 1;
        for (unsigned i = 0; i < 4 && at < in.size(); ++i) {
            const auto b = in[at++];
            size = size << 7 | (b & 0x7f);
            if (!(b & 0x80)) break;
        }
        size = std::min(size, in.size() - at);
        if (type == tag) return in.subspan(at, size);
        in = in.subspan(at + size);
    }
    return {};
}
struct Esds { Dword object{}, bitrate{}; Bytes config; };
Esds read_esds(Bytes b) {
    if (b.size() < 4) return {};
    auto es = descriptor(b.subspan(4), 3);
    if (es.size() < 3) return {};
    const auto flags = es[2];
    std::size_t at = 3;
    if (flags & 0x80) at += 2;
    if (flags & 0x40 && at < es.size()) at += 1 + es[at];
    if (flags & 0x20) at += 2;
    if (at > es.size()) return {};
    const auto decoder = descriptor(es.subspan(at), 4);
    if (decoder.size() < 13) return {};
    return {decoder[0], be32(&decoder[9]) ? be32(&decoder[9]) : be32(&decoder[5]), descriptor(decoder.subspan(13), 5)};
}

void put_unit(std::vector<Byte>& out, Bytes unit) {
    out.insert(out.end(), {0, 0, 0, 1});
    out.insert(out.end(), unit.begin(), unit.end());
}

void video_entry(Stream& s, Dword format, Bytes entry) {
    Fields f(entry);
    f.skip(24);
    const auto width = f.u16(), height = f.u16();
    auto& t = s.type;
    t.set(mt_major_type, Value::id(major_video));
    const auto extra = entry.size() > 78 ? entry.subspan(78) : Bytes{};
    Guid subtype = media_guid(__builtin_bswap32(format));
    if (const auto avcc = find(extra, box("avcC")); avcc.size() > 6) {
        subtype = video_h264;
        s.length_bytes = (avcc[4] & 3) + 1;
        std::size_t at = 6;
        const auto units = [&](unsigned count) {
            for (; count-- && at + 2 <= avcc.size();) {
                const auto size = std::min<std::size_t>(be16(&avcc[at]), avcc.size() - at - 2);
                put_unit(s.header, avcc.subspan(at + 2, size));
                at += 2 + size;
            }
        };
        units(avcc[5] & 31);
        if (at < avcc.size()) { const auto count = avcc[at++]; units(count); }
        t.set(mt_mpeg2_profile, avcc[1]);
        t.set(mt_mpeg2_level, avcc[3]);
    } else if (const auto hvcc = find(extra, box("hvcC")); hvcc.size() > 22) {
        subtype = video_hevc;
        s.length_bytes = (hvcc[21] & 3) + 1;
        std::size_t at = 23;
        for (unsigned arrays = hvcc[22]; arrays-- && at + 3 <= hvcc.size();) {
            auto count = be16(&hvcc[at + 1]);
            at += 3;
            for (; count-- && at + 2 <= hvcc.size();) {
                const auto size = std::min<std::size_t>(be16(&hvcc[at]), hvcc.size() - at - 2);
                put_unit(s.header, hvcc.subspan(at + 2, size));
                at += 2 + size;
            }
        }
        t.set(mt_mpeg2_profile, hvcc[1] & 31);
        t.set(mt_mpeg2_level, hvcc[12]);
    } else if (const auto es = read_esds(find(extra, box("esds"))); es.object) {
        switch (es.object) {
        case 0x20: subtype = media_guid(fourcc('M', '4', 'S', '2')); break;
        case 0x6a: subtype = video_mpeg1; break;
        case 0x6c: subtype = video_mjpg; break;
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: subtype = video_mpeg2; break;
        default: break;
        }
        s.header.assign(es.config.begin(), es.config.end());
        if (es.bitrate) t.set(mt_bitrate, es.bitrate);
    } else if (format == box("jpeg") || format == box("mjpa")) subtype = video_mjpg;
    t.set(mt_subtype, Value::id(subtype));
    const bool mpeg = !s.header.empty();
    t.set(mt_am_format, Value::id(mpeg ? format_mpeg2 : format_video));
    if (mpeg) t.set(mt_sequence_header, Value::bytes(s.header));
    // Only streams with start codes repeat their header.
    if (!s.length_bytes) s.header.clear();
    if (width && height) t.set(mt_frame_size, Value::u64(ratio(width, height)));
    Fields pasp(find(extra, box("pasp")));
    const auto across = pasp.u32(), down = pasp.u32();
    t.set(mt_aspect, Value::u64(across && down ? ratio(across, down) : ratio(1, 1)));
    t.set(mt_interlace, 2);
}

bool audio_entry(Stream& s, Dword format, Bytes entry) {
    Fields f(entry);
    f.skip(8);
    const auto version = f.u16();
    f.skip(6);
    auto channels = f.u16(), bits = f.u16();
    f.skip(4);
    auto rate = f.u32() >> 16;
    bool real{}, big = true;
    if (version == 1) f.skip(16);
    else if (version == 2) {
        f.skip(4);
        const auto wide = std::bit_cast<double>(f.get(8));
        rate = wide > 0 && wide < 1e6 ? Dword(wide) : 0;
        channels = f.u32();
        f.skip(4);
        bits = f.u32();
        const auto flags = f.u32();
        real = flags & 1;
        big = flags & 2;
        f.skip(8);
    }
    // QuickTime puts them one level lower.
    auto extra = f.rest();
    if (const auto wave = find(extra, box("wave")); !wave.empty()) extra = wave;
    const auto es = read_esds(find(extra, box("esds")));
    if (format == box("mp4a") && (es.object == 0x40 || (es.object >= 0x66 && es.object <= 0x68))) {
        const auto parsed = AacConfig::parse(es.config);
        if (!parsed) return false;
        s.type = aac_type(es.config, *parsed, es.bitrate);
        s.type.set(mt_channels, parsed->channels ? parsed->channels : channels);
        return true;
    }
    Dword tag{};
    if (format == box(".mp3") || es.object == 0x69 || es.object == 0x6b) tag = 0x55;
    else if (format == box("sowt") || format == box("lpcm") || format == box("twos") || format == box("raw ") || format == box("in24") ||
             format == box("in32") || format == box("fl32") || format == box("fl64")) {
        if (format == box("sowt")) big = false;
        if (format == box("in24")) bits = 24;
        if (format == box("in32") || format == box("fl32")) bits = 32;
        if (format == box("fl64")) bits = 64;
        real |= format == box("fl32") || format == box("fl64");
        if (big && bits > 8) return false; // no media type says so
        tag = real ? 3 : 1;
    } else if (format == box("alac")) tag = 0x6c61;
    else return false;
    auto& t = s.type;
    t.set(mt_major_type, Value::id(major_audio));
    t.set(mt_subtype, Value::id(media_guid(tag)));
    t.set(mt_am_format, Value::id(format_wave));
    t.set(mt_channels, channels);
    t.set(mt_rate, rate);
    if (tag == 1 || tag == 3) {
        t.set(mt_bits, bits);
        t.set(mt_block_align, channels * bits / 8);
        t.set(mt_average_bytes, rate * channels * bits / 8);
    } else {
        t.set(mt_block_align, 1);
        if (es.bitrate) t.set(mt_average_bytes, es.bitrate / 8);
    }
    if (tag == 0x6c61) {
        t.set(mt_bits, bits);
        if (const auto cookie = find(extra, box("alac")); cookie.size() > 4) t.set(mt_user_data, Value::bytes({cookie.begin() + 4, cookie.end()}));
    }
    t.set(mt_prefer_wfx, 1);
    t.set(mt_fixed_size, 1);
    t.set(mt_independent, 1);
    return true;
}

// ---- The tables --------------------------------------------------------

void read_tables(Stream& s, Bytes table, bool sound) {
    Fields sizes(find(table, box("stsz")));
    sizes.skip(4);
    std::vector<Dword> size;
    if (const auto same = sizes.u32()) size.assign(std::min<Dword>(sizes.u32(), 1 << 26), same);
    else for (auto n = sizes.count(4); n--;) size.push_back(sizes.u32());
    if (size.empty()) {
        Fields small(find(table, box("stz2")));
        small.skip(7);
        const auto bits = small.u8();
        if (bits == 8 || bits == 16) for (auto n = small.count(bits / 8); n--;) size.push_back(Dword(small.get(bits / 8)));
    }
    std::vector<Va> chunk;
    Fields offsets(find(table, box("stco")));
    offsets.skip(4);
    for (auto n = offsets.count(4); n--;) chunk.push_back(offsets.u32());
    if (chunk.empty()) {
        Fields wide(find(table, box("co64")));
        wide.skip(4);
        for (auto n = wide.count(8); n--;) chunk.push_back(wide.get(8));
    }
    // Which chunks hold how many samples.
    std::vector<std::pair<Dword, Dword>> runs;
    Fields map(find(table, box("stsc")));
    map.skip(4);
    for (auto n = map.count(12); n--; map.skip(4)) { const auto first = map.u32(); runs.emplace_back(first, map.u32()); }
    s.units.resize(size.size());
    std::size_t sample{};
    for (std::size_t c = 0, run = 0; c < chunk.size() && run < runs.size() && sample < size.size(); ++c) {
        while (run + 1 < runs.size() && runs[run + 1].first <= c + 1) ++run;
        auto at = chunk[c];
        for (Dword i = 0; i < runs[run].second && sample < size.size(); ++i, ++sample) {
            s.units[sample].at = at;
            s.units[sample].size = size[sample];
            at += size[sample];
        }
    }
    s.units.resize(sample);
    Fields times(find(table, box("stts")));
    times.skip(4);
    std::int64_t now{};
    sample = 0;
    for (auto n = times.count(8); n--;) {
        const auto count = times.u32(), delta = times.u32();
        for (Dword i = 0; i < count && sample < s.units.size(); ++i, ++sample, now += delta) {
            s.units[sample].decode = s.units[sample].present = now;
            s.units[sample].duration = delta;
        }
    }
    Fields shifts(find(table, box("ctts")));
    shifts.skip(4);
    sample = 0;
    for (auto n = shifts.count(8); n--;) {
        const auto count = shifts.u32();
        const auto shift = std::int32_t(shifts.u32());
        for (Dword i = 0; i < count && sample < s.units.size(); ++i, ++sample) s.units[sample].present += shift;
    }
    const auto keys = find(table, box("stss"));
    if (keys.empty()) for (auto& u : s.units) u.key = true;
    else {
        Fields f(keys);
        f.skip(4);
        for (auto n = f.count(4); n--;)
            if (const auto k = f.u32(); k && k <= s.units.size()) s.units[k - 1].key = true;
    }
    // Samples of plain sound are tiny: join those that follow each other.
    if (sound && s.units.size() > 64 && s.units[0].size < 64 && std::ranges::all_of(s.units, [&](const Unit& u) { return u.size == s.units[0].size; })) {
        std::vector<Unit> joined;
        for (const auto& u : s.units) {
            if (!joined.empty() && joined.back().at + joined.back().size == u.at && joined.back().size < 0x2000) {
                joined.back().size += u.size;
                joined.back().duration += u.duration;
            } else joined.push_back(u);
        }
        s.units = std::move(joined);
    }
}

void read_fragment(std::vector<Stream>& streams, Bytes moof, Va start) {
    for (const auto& traf : boxes(moof)) {
        if (traf.type != box("traf")) continue;
        Fields head(find(traf.body, box("tfhd")));
        const auto flags = head.u32() & 0xffffff;
        const auto id = head.u32();
        const auto it = std::ranges::find(streams, id, &Stream::id);
        if (it == streams.end()) continue;
        auto& s = *it;
        const auto base = flags & 1 ? head.get(8) : start;
        if (flags & 2) head.u32();
        const auto usual_duration = flags & 8 ? head.u32() : s.default_duration;
        const auto usual_size = flags & 0x10 ? head.u32() : s.default_size;
        const auto usual_flags = flags & 0x20 ? head.u32() : s.default_flags;
        std::int64_t now = s.units.empty() ? 0 : s.units.back().decode + s.units.back().duration;
        if (const auto time = find(traf.body, box("tfdt")); time.size() >= 8) {
            Fields f(time);
            const bool wide = f.u32() >> 24;
            now = std::int64_t(f.get(wide ? 8 : 4));
        }
        auto at = base;
        for (const auto& trun : boxes(traf.body)) {
            if (trun.type != box("trun")) continue;
            Fields f(trun.body);
            const auto has = f.u32();
            const auto count = f.u32();
            if (has & 1) at = base + Va(std::int64_t(std::int32_t(f.u32())));
            const auto first_flags = has & 4 ? f.u32() : usual_flags;
            for (Dword i = 0; i < count && (!(has & 0xf00) || !f.rest().empty()); ++i) {
                Unit u;
                u.at = at;
                u.decode = now;
                u.duration = has & 0x100 ? f.u32() : usual_duration;
                u.size = has & 0x200 ? f.u32() : usual_size;
                const auto about = has & 0x400 ? f.u32() : i ? usual_flags : first_flags;
                u.key = !(about & 0x10000); // sample_is_non_sync_sample
                u.present = now + (has & 0x800 ? std::int32_t(f.u32()) : 0);
                now += u.duration;
                at += u.size;
                s.units.push_back(u);
            }
        }
    }
}

std::optional<Stream> read_track(Bytes trak) {
    Stream s;
    Fields tkhd(find(trak, box("tkhd")));
    const bool wide = tkhd.u32() >> 24;
    tkhd.skip(wide ? 16 : 8);
    s.id = tkhd.u32();
    tkhd.skip((wide ? 12 : 8) + 16);
    const auto a = std::int32_t(tkhd.u32()), b = std::int32_t(tkhd.u32());
    const auto media = find(trak, box("mdia"));
    Fields mdhd(find(media, box("mdhd")));
    const bool wide_media = mdhd.u32() >> 24;
    mdhd.skip(wide_media ? 16 : 8);
    s.scale = std::max(1u, mdhd.u32());
    mdhd.skip(wide_media ? 8 : 4);
    if (const auto packed = mdhd.u16(); packed >= 0x400 && packed != 0x7fff)
        s.language = {char16_t((packed >> 10 & 31) + 0x60), char16_t((packed >> 5 & 31) + 0x60), char16_t((packed & 31) + 0x60)};
    const auto name = find(trak, box("udta"), box("name"));
    s.name = widen({reinterpret_cast<const char*>(name.data()), name.size()});
    Fields hdlr(find(media, box("hdlr")));
    hdlr.skip(8);
    s.kind = hdlr.u32();
    const bool video = s.kind == box("vide"), sound = s.kind == box("soun");
    if (!video && !sound) return {};
    const auto table = find(media, box("minf"), box("stbl"));
    const auto stsd = find(table, box("stsd"));
    if (stsd.size() < 8) return {};
    const auto entries = boxes(stsd.subspan(8));
    if (entries.empty()) return {};
    if (video) video_entry(s, entries[0].type, entries[0].body);
    else if (!audio_entry(s, entries[0].type, entries[0].body)) return {};
    if (video) {
        // The matrix turns the picture clockwise.
        const auto turn = a > 0 ? 0 : b > 0 ? 90 : a < 0 ? 180 : b < 0 ? 270 : 0;
        s.type.set(mt_rotation, Dword(turn));
    }
    read_tables(s, table, sound);
    Fields edits(find(trak, box("edts"), box("elst")));
    const bool wide_edits = edits.u32() >> 24;
    for (auto n = edits.count(wide_edits ? 20 : 12); n--; edits.skip(4)) {
        edits.skip(wide_edits ? 8 : 4);
        const auto start = wide_edits ? std::int64_t(edits.get(8)) : std::int64_t(std::int32_t(edits.u32()));
        if (start >= 0) { s.shift = start; break; }
    }
    return s;
}

// ISO 639-2 codes, each followed by the ISO 639-1 code for the language.
constexpr std::string_view languages =
    "aaraaabkabafrafakaakalbsqamhamaraararganarmhyasmasavaavaveaeaymayazeazbakbabambmbaqeubelbebenbnbihbhbisbibodbobosbsbrebr"
    "bulbgburmycatcacescschachchecechizhchucuchvcvcorkwcoscocrecrcymcyczecsdandadeudedivdvdutnldzodzellelengenepoeoesteteuseu"
    "eweeefaofofasfafijfjfinfifrafrfrefrfryfyfulffgeokagerdeglagdglegaglgglglvgvgreelgrngngujguhaththauhahebheherhzhinhihmoho"
    "hrvhrhunhuhyehyiboigiceisidoioiiiiiikuiuileieinaiaindidipkikislisitaitjavjvjpnjakalklkanknkaskskatkakaukrkazkkkhmkmkikki"
    "kinrwkirkykomkvkonkgkorkokuakjkurkulaololatlalavlvlimlilinlnlitltltzlblubluluglgmacmkmahmhmalmlmaomimarmrmaymsmkdmkmlgmg"
    "mltmtmonmnmrimimsamsmyamynaunanavnvnblnrndendndongnepnenldnlnnonnnobnbnornonyanyociocojiojoriorormomossospanpaperfaplipi"
    "polplporptpuspsquequrohrmronrorumrorunrnrusrusagsgsansasinsislksksloskslvslsmesesmosmsnasnsndsdsomsosotstspaessqisqsrdsc"
    "srpsrsswsssunsuswaswswesvtahtytamtatatttteltetgktgtgltlthathtibbotirtitontotsntntsotstuktkturtrtwitwuigugukrukurduruzbuz"
    "venvevievivolvowelcywlnwawolwoxhoxhyidyiyoryozhazazhozhzulzu";

// The system knows a language by its short code, and leaves out others.
std::u16string short_language(const std::u16string& code) {
    for (std::size_t i = 0; i < languages.size(); i += 5)
        if (std::ranges::equal(code, languages.substr(i, 3))) return {char16_t(languages[i + 3]), char16_t(languages[i + 4])};
    return {};
}

// ---- The file ----------------------------------------------------------

class Mp4File : public Container {
    StreamReader in_;
    std::vector<Stream> streams_;

    static Time time(const Stream& s, std::int64_t units) { return Time(static_cast<__int128>(units) * 10'000'000 / s.scale); }
public:
    Mp4File(StreamReader in, std::vector<Stream> streams) : in_(std::move(in)), streams_(std::move(streams)) {
        bool video{};
        // The system presents sound before pictures, whatever the file does.
        std::ranges::stable_partition(streams_, [](const Stream& s) { return s.kind != box("vide"); });
        for (auto& s : streams_) {
            std::int64_t end{};
            for (const auto& u : s.units) end = std::max(end, u.present + u.duration);
            Track t{s.id, {}, {}, time(s, std::max<std::int64_t>(0, end - s.shift))};
            if (s.kind == box("vide")) {
                video = true;
                // Even steps are the rule. Others get the average.
                const auto step = s.units.empty() ? 0 : s.units[0].duration;
                const bool even = step && std::ranges::all_of(s.units, [&](const Unit& u) { return &u == &s.units.back() || u.duration == step; });
                Va units{};
                for (const auto& u : s.units) units += u.duration;
                Va top = even ? s.scale : Va(s.scale) * s.units.size(), bottom = even ? step : units;
                if (bottom) {
                    const auto common = std::gcd(top, bottom);
                    for (top /= common, bottom /= common; (top | bottom) >> 32; top >>= 1, bottom >>= 1) {}
                    if (bottom) s.type.set(mt_frame_rate, Value::u64(ratio(Dword(top), Dword(bottom))));
                }
                if (std::ranges::all_of(s.units, &Unit::key)) s.type.set(mt_independent, 1);
            }
            if (auto language = short_language(s.language); !language.empty()) t.about.set(sd_language, Value::string(std::move(language)));
            if (!s.name.empty()) t.about.set(sd_stream_name, Value::string(s.name));
            t.type = std::move(s.type);
            duration = std::max(duration, t.duration);
            tracks.push_back(std::move(t));
        }
        mime = video ? u"video/mp4" : u"audio/mp4";
    }

    bool read(Context& x, std::size_t track, Packet& out) override {
        auto& s = streams_[track];
        if (s.next >= s.units.size()) return false;
        const auto& u = s.units[s.next++];
        out.data = in_.bytes(x, u.at, u.size);
        if (out.data.size() < u.size) return false;
        out.key = u.key;
        out.time = time(s, u.present - s.shift);
        out.decode_time = time(s, u.decode - s.shift);
        out.duration = time(s, u.present - s.shift + u.duration) - out.time;
        if (s.length_bytes) {
            std::vector<Byte> units;
            if (u.key) units = s.header;
            Bytes left = out.data;
            while (left.size() > s.length_bytes) {
                const auto size = std::min<Va>(Fields(left).get(s.length_bytes), left.size() - s.length_bytes);
                put_unit(units, left.subspan(s.length_bytes, std::size_t(size)));
                left = left.subspan(s.length_bytes + std::size_t(size));
            }
            out.data = std::move(units);
        }
        return true;
    }
    void seek(Context&, Time to) override {
        // Sound starts with the picture that is decoded first.
        auto from = to;
        for (const bool video : {true, false})
            for (auto& s : streams_) {
                if ((s.kind == box("vide")) != video) continue;
                s.next = 0;
                for (std::size_t i = 0; i < s.units.size() && time(s, s.units[i].decode - s.shift) <= from; ++i)
                    if (s.units[i].key && time(s, s.units[i].present - s.shift) <= from) s.next = i;
                if (video && s.next < s.units.size()) from = std::min(from, time(s, s.units[s.next].present - s.shift));
            }
    }
};

} // namespace

std::unique_ptr<Container> open_mp4(Context& x, StreamReader in) {
    std::vector<Stream> streams;
    for (Va at{}; at + 8 <= in.size();) {
        const auto head = in.bytes(x, at, 16);
        if (head.size() < 8) break;
        Va size = be32(head.data());
        const auto type = be32(head.data() + 4);
        std::size_t skip = 8;
        if (size == 1 && head.size() == 16) { size = be64(head.data() + 8); skip = 16; }
        else if (!size) size = in.size() - at;
        if (size < skip) break;
        bool whole = false;
        if (type == box("moov") || type == box("moof")) {
            if (size > 1 << 28) break;
            const auto body = in.bytes(x, at + skip, std::size_t(size) - skip);
            if (type == box("moof")) read_fragment(streams, body, at);
            else {
                for (const auto& b : boxes(body))
                    if (b.type == box("trak"))
                        if (auto s = read_track(b.body)) streams.push_back(std::move(*s));
                const auto fragments = find(body, box("mvex"));
                whole = fragments.empty() && !streams.empty();
                for (const auto& b : boxes(fragments)) {
                    if (b.type != box("trex")) continue;
                    Fields f(b.body);
                    f.skip(4);
                    const auto it = std::ranges::find(streams, f.u32(), &Stream::id);
                    if (it == streams.end()) continue;
                    f.skip(4);
                    it->default_duration = f.u32();
                    it->default_size = f.u32();
                    it->default_flags = f.u32();
                }
            }
        }
        if (whole) break; // the rest is what this describes
        at += size;
    }
    std::erase_if(streams, [](const Stream& s) { return s.units.empty(); });
    if (streams.empty()) return {};
    return std::make_unique<Mp4File>(std::move(in), std::move(streams));
}

} // namespace transmute::win64::media
