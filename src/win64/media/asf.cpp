#include "win64/media/container.hpp"

#include <algorithm>
#include <cstring>

// Advanced Systems Format, from Microsoft's published specification. There
// are no decoders for Windows Media here, but programs can look at the files
// and other codecs may be inside.
namespace transmute::win64::media {
namespace {
using namespace mf;
using Bytes = std::span<const Byte>;

constexpr Guid header_object = guid(0x75b22630, 0x668e, 0x11cf, {0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c});
constexpr Guid data_object = guid(0x75b22636, 0x668e, 0x11cf, {0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c});
constexpr Guid file_properties = guid(0x8cabdca1, 0xa947, 0x11cf, {0x8e, 0xe4, 0x00, 0xc0, 0x0c, 0x20, 0x53, 0x65});
constexpr Guid stream_properties = guid(0xb7dc0791, 0xa9b7, 0x11cf, {0x8e, 0xe6, 0x00, 0xc0, 0x0c, 0x20, 0x53, 0x65});
constexpr Guid header_extension = guid(0x5fbf03b5, 0xa92e, 0x11cf, {0x8e, 0xe3, 0x00, 0xc0, 0x0c, 0x20, 0x53, 0x65});
constexpr Guid language_list = guid(0x7c4346a9, 0xefe0, 0x4bfc, {0xb2, 0x29, 0x39, 0x3e, 0xde, 0x41, 0x5c, 0x85});
constexpr Guid more_stream_properties = guid(0x14e6a5cb, 0xc672, 0x4332, {0x83, 0x99, 0xa9, 0x69, 0x52, 0x06, 0x5b, 0x5a});
constexpr Guid audio_stream = guid(0xf8699e40, 0x5b4d, 0x11cf, {0xa8, 0xfd, 0x00, 0x80, 0x5f, 0x5c, 0x44, 0x2b});
constexpr Guid video_stream = guid(0xbc19efc0, 0x5b4d, 0x11cf, {0xa8, 0xfd, 0x00, 0x80, 0x5f, 0x5c, 0x44, 0x2b});

template<class T> T load(Bytes in, std::size_t at) {
    T v{};
    if (at + sizeof v <= in.size()) std::memcpy(&v, in.data() + at, sizeof v);
    return v;
}

struct Piece { Va at; Dword size; };
struct MediaObject {
    Dword number{};
    Time time{};
    bool key{};
    std::vector<Piece> pieces;
};
struct Stream {
    unsigned number{};
    bool video{};
    Items type;
    std::u16string language;
    std::vector<MediaObject> objects;
    std::size_t next{};
};

class AsfFile : public Container {
    StreamReader in_;
    std::vector<Stream> streams_;
public:
    AsfFile(StreamReader in, std::vector<Stream> streams, Time length) : in_(std::move(in)), streams_(std::move(streams)) {
        duration = length;
        for (auto& s : streams_) {
            Items about;
            if (!s.language.empty()) about.set(sd_language, Value::string(s.language));
            tracks.push_back({s.number, std::move(s.type), std::move(about), length});
        }
        mime = std::ranges::any_of(streams_, &Stream::video) ? u"video/x-ms-wmv" : u"audio/x-ms-wma";
    }
    bool read(Context& x, std::size_t track, Packet& out) override {
        auto& s = streams_[track];
        if (s.next >= s.objects.size()) return false;
        const auto& o = s.objects[s.next++];
        out.data.clear();
        for (const auto& p : o.pieces) {
            const auto part = in_.bytes(x, p.at, p.size);
            out.data.insert(out.data.end(), part.begin(), part.end());
        }
        out.time = o.time;
        out.duration = std::max<Time>(0, (s.next < s.objects.size() ? s.objects[s.next].time : duration) - o.time);
        out.key = o.key;
        return true;
    }
    void seek(Context&, Time to) override {
        for (auto& s : streams_) {
            s.next = 0;
            for (std::size_t i = 0; i < s.objects.size() && s.objects[i].time <= to; ++i)
                if (s.objects[i].key || !s.video) s.next = i;
        }
    }
};

// Notes the payloads of one packet.
void read_packet(Bytes packet, Va start, Time preroll, std::vector<Stream>& streams) {
    std::size_t at{};
    const auto byte = [&] { return at < packet.size() ? packet[at++] : Byte{}; };
    const auto field = [&](unsigned type) -> Dword { // lengths of 0, 1, 2 or 4 bytes
        Dword v{};
        const auto size = type == 3 ? 4u : type;
        for (unsigned i = 0; i < size; ++i) v |= Dword(byte()) << 8 * i;
        return v;
    };
    if (!packet.empty() && packet[0] & 0x80) at = 1 + (packet[0] & 15);
    const auto lengths = byte(), properties = byte();
    const auto stated = field(lengths >> 5 & 3);
    field(lengths >> 1 & 3);
    const auto padding = field(lengths >> 3 & 3);
    at += 6;
    const auto size = lengths >> 5 & 3 ? std::min<std::size_t>(stated, packet.size()) : packet.size();
    const auto end = size - std::min<std::size_t>(size, padding);
    unsigned count = 1, length_type{};
    const bool several = lengths & 1;
    if (several) { const auto b = byte(); count = b & 63; length_type = b >> 6; }
    while (count-- && at < end) {
        const auto who = byte();
        const auto number = field(properties >> 4 & 3), offset = field(properties >> 2 & 3), replicated = field(properties & 3);
        const auto time = replicated >= 8 ? load<Dword>(packet, at + 4) : offset;
        const bool joined = replicated == 1; // many small objects in one payload
        at += replicated;
        const auto length = several ? field(length_type) : at < end ? Dword(end - at) : 0;
        if (at + length > packet.size()) return;
        const auto s = std::ranges::find(streams, who & 127u, &Stream::number);
        if (s != streams.end()) {
            const auto when = [&](Dword ms) { return std::max<Time>(0, Time(ms) * 10'000 - preroll); };
            if (joined) {
                const auto step = packet[at - 1];
                Dword ms = time, n = number;
                for (std::size_t p = at; p < at + length; ms += step, ++n) {
                    const auto part = packet[p++];
                    s->objects.push_back({n, when(ms), bool(who & 128), {{start + p, part}}});
                    p += part;
                }
            } else {
                if (!offset || s->objects.empty() || s->objects.back().number != number) {
                    if (offset) { at += length; continue; } // its start is missing
                    s->objects.push_back({number, when(time), bool(who & 128), {}});
                }
                s->objects.back().pieces.push_back({start + at, length});
            }
        }
        at += length;
    }
}

} // namespace

std::unique_ptr<Container> open_asf(Context& x, StreamReader in) {
    const auto head = in.bytes(x, 0, 30);
    if (head.size() < 30 || load<Guid>(head, 0) != header_object) return {};
    const auto header_size = load<Va>(head, 16);
    if (header_size > 1 << 24) return {};
    const auto header = in.bytes(x, 30, std::size_t(header_size) - 30);
    std::vector<Stream> streams;
    Time duration{}, preroll{};
    Dword packet_size{};
    std::vector<std::u16string> languages;
    std::map<unsigned, unsigned> spoken; // the language of a stream
    for (std::size_t at = 0; at + 24 <= header.size();) {
        auto size = load<Va>(header, at + 16);
        if (size < 24 || size > header.size() - at) break;
        const auto id = load<Guid>(header, at);
        const auto body = Bytes(header).subspan(at + 24, std::size_t(size) - 24);
        if (id == file_properties) {
            preroll = Time(load<Va>(body, 56)) * 10'000;
            duration = std::max<Time>(0, load<Time>(body, 40) - preroll);
            packet_size = load<Dword>(body, 72);
        } else if (id == header_extension) {
            size = 46; // the objects in it follow
        } else if (id == language_list) {
            for (std::size_t n = load<Word>(body, 0), p = 2; n-- && p < body.size(); p += 1 + body[p]) {
                std::u16string name;
                for (std::size_t c = p + 1; c + 1 < p + 1 + body[p] && load<Word>(body, c); c += 2) name += char16_t(load<Word>(body, c));
                languages.push_back(std::move(name));
            }
        } else if (id == more_stream_properties) {
            spoken[load<Word>(body, 48)] = load<Word>(body, 50);
        } else if (id == stream_properties && body.size() > 54) {
            Stream s;
            s.number = load<Word>(body, 48) & 127;
            s.video = load<Guid>(body, 0) == video_stream;
            const auto format = body.subspan(54, std::min<std::size_t>(load<Dword>(body, 40), body.size() - 54));
            if (load<Guid>(body, 0) == audio_stream && format.size() >= 16) s.type = audio_type(format);
            else if (s.video && format.size() >= 51) {
                std::vector<Byte> info(48);
                info.insert(info.end(), format.begin() + 11, format.end());
                if (failed(video_type(x, std::move(info), s.type))) s.video = false;
                s.type.set(mt_aspect, Value::u64(ratio(1, 1)));
            }
            if (!s.type.list.empty()) streams.push_back(std::move(s));
        }
        at += std::size_t(size);
    }
    for (auto& s : streams)
        if (const auto it = spoken.find(s.number); it != spoken.end() && it->second < languages.size()) s.language = languages[it->second];
    const auto data = in.bytes(x, header_size, 50);
    if (streams.empty() || !packet_size || packet_size > 1 << 20 || data.size() < 50 || load<Guid>(data, 0) != data_object) return {};
    for (Va at = header_size + 50, count = load<Va>(data, 40); count-- && at + packet_size <= in.size(); at += packet_size)
        read_packet(in.bytes(x, at, packet_size), at, preroll, streams);
    return std::make_unique<AsfFile>(std::move(in), std::move(streams), duration);
}

} // namespace transmute::win64::media
