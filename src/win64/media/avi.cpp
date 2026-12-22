#include "win64/media/avi.hpp"

#include <algorithm>

namespace transmute::win64::media::avi {
namespace {

constexpr Dword riff = fourcc('R', 'I', 'F', 'F'), list = fourcc('L', 'I', 'S', 'T'), junk = fourcc('J', 'U', 'N', 'K');

template<class T> T take(std::span<const Byte> data, std::size_t at = 0) {
    T v{};
    if (at < data.size()) std::memcpy(&v, data.data() + at, std::min(sizeof(T), data.size() - at));
    return v;
}
template<class T> void put(std::vector<Byte>& out, const T& v) {
    const auto* p = reinterpret_cast<const Byte*>(&v);
    out.insert(out.end(), p, p + sizeof(v));
}

struct Part { // a chunk header
    Dword id{}, type{};
    std::uint64_t data{}, size{};
    std::uint64_t next() const { return data + size + (size & 1); }
    bool is_list() const { return id == list || id == riff; }
};

struct Walker {
    const ReadAt& in;
    std::uint64_t end; // of the file

    std::optional<Part> part(std::uint64_t at) const {
        std::array<Byte, 12> head{};
        if (at + 8 > end) return {};
        const auto got = in(at, head);
        if (got < 8) return {};
        Part p{take<Dword>(head), got >= 12 ? take<Dword>(head, 8) : 0, at + 8, take<Dword>(head, 4)};
        return p;
    }
    std::vector<Byte> bytes(const Part& p, std::size_t limit = 1 << 24) const {
        std::vector<Byte> out(std::min<std::uint64_t>({p.size, limit, end > p.data ? end - p.data : 0}));
        out.resize(in(p.data, out));
        return out;
    }
};

// The stream number in a chunk id like "01wb".
std::optional<unsigned> stream_of(Dword id) {
    const int a = int(id & 255) - '0', b = int(id >> 8 & 255) - '0';
    if (a < 0 || a > 9 || b < 0 || b > 9) return {};
    return unsigned(10 * a + b);
}

void read_header(const Walker& w, const Part& headers, File& f) {
    const auto end = std::min(headers.data + headers.size, w.end);
    for (auto at = headers.data + 4; const auto p = w.part(at); at = p->next()) {
        if (at >= end) break;
        if (p->id == fourcc('a', 'v', 'i', 'h')) {
            f.header = take<MainHeader>(w.bytes(*p));
        } else if (p->id == list && p->type == fourcc('s', 't', 'r', 'l')) {
            Stream s;
            const auto stop = std::min(p->data + p->size, end);
            for (auto inner = p->data + 4; inner < stop;) {
                const auto q = w.part(inner);
                if (!q) break;
                switch (q->id) {
                case fourcc('s', 't', 'r', 'h'): s.header = take<StreamHeader>(w.bytes(*q)); break;
                case fourcc('s', 't', 'r', 'f'): s.format = w.bytes(*q); break;
                case fourcc('s', 't', 'r', 'd'): s.extra = w.bytes(*q); break;
                case fourcc('s', 't', 'r', 'n'): {
                    const auto text = w.bytes(*q);
                    s.name.assign(text.begin(), std::find(text.begin(), text.end(), Byte(0)));
                    break;
                }
                }
                inner = q->next();
            }
            f.streams.push_back(std::move(s));
        } else if (p->id != list && p->id != junk) {
            f.data[p->id] = w.bytes(*p);
        }
    }
}

// Without an index, every chunk in the movie list.
void scan(const Walker& w, const Part& movie, File& f) {
    const auto end = movie.size ? std::min(movie.data + movie.size, w.end) : w.end;
    for (auto at = movie.data + 4; at < end;) {
        const auto p = w.part(at);
        if (!p) break;
        if (p->id == list) { at = p->data + 4; continue; } // 'rec '
        const auto n = stream_of(p->id);
        if (n && *n < f.streams.size() && p->data + p->size <= w.end) {
            const auto kind = p->id >> 16;
            if (kind != fourcc('p', 'c', 0, 0)) {
                auto& s = f.streams[*n];
                // Nothing tells key frames apart except the first.
                s.add({p->data, Dword(p->size), s.header.type != type_video || s.chunks.empty()});
            }
        } else if (!p->id || (!n && p->id != junk && (p->id & 0xffff) != fourcc('i', 'x', 0, 0))) {
            break;
        }
        at = p->next();
    }
}

bool simple_index(const Walker& w, const Part& index, const Part& movie, File& f) {
    const auto data = w.bytes(index, std::size_t(1) << 28);
    std::uint64_t base = 0;
    bool based = false;
    for (std::size_t at = 0; at + 16 <= data.size(); at += 16) {
        const auto id = take<Dword>(data, at), flags = take<Dword>(data, at + 4), offset = take<Dword>(data, at + 8), size = take<Dword>(data, at + 12);
        const auto n = stream_of(id);
        if (!n || *n >= f.streams.size() || id >> 16 == fourcc('p', 'c', 0, 0)) continue;
        if (!based) { // offsets count from the list's type or from the file
            based = true;
            for (const auto candidate : {movie.data, std::uint64_t(0)}) {
                const auto p = w.part(candidate + offset);
                if (p && p->id == id) { base = candidate; break; }
                if (!candidate) return false;
            }
        }
        const auto start = base + offset + 8;
        if (start + size > w.end) break; // a file that was cut off
        f.streams[*n].add({start, size, bool(flags & 0x10)});
    }
    return based;
}

// OpenDML: 'indx' chunks with either the entries or more index chunks.
void standard_index(const Walker& w, std::span<const Byte> data, Stream& s, unsigned depth) {
    if (data.size() < 24) return;
    const auto words = take<Word>(data);
    const auto type = data[3];
    const auto count = take<Dword>(data, 4);
    if (type == 0 && depth < 2) { // AVI_INDEX_OF_INDEXES
        for (std::size_t i = 0; i < count && 24 + 16 * (i + 1) <= data.size(); ++i) {
            const auto offset = take<std::uint64_t>(data, 24 + 16 * i);
            if (const auto p = w.part(offset)) standard_index(w, w.bytes(*p), s, depth + 1);
        }
    } else if (type == 1) { // AVI_INDEX_OF_CHUNKS
        const auto base = take<std::uint64_t>(data, 12);
        for (std::size_t i = 0; i < count && 24 + std::size_t(words) * 4 * (i + 1) <= data.size(); ++i) {
            const auto at = 24 + std::size_t(words) * 4 * i;
            const auto offset = take<Dword>(data, at), size = take<Dword>(data, at + 4);
            const Chunk c{base + offset, size & 0x7fffffff, !(size & 0x80000000)};
            if (c.offset + c.size > w.end) return;
            s.add(c);
        }
    }
}

} // namespace

std::uint64_t Stream::samples() const {
    if (!header.sample_size) return chunks.size();
    return chunks.empty() ? 0 : starts.back() + chunks.back().size / header.sample_size;
}
void Stream::add(const Chunk& c) {
    starts.push_back(samples());
    chunks.push_back(c);
}
std::size_t Stream::chunk_of(std::uint64_t sample) const {
    if (!header.sample_size) return std::size_t(sample);
    const auto it = std::upper_bound(starts.begin(), starts.end(), sample);
    auto i = std::size_t(it - starts.begin());
    if (i) --i;
    return i;
}

bool File::read(const ReadAt& in, std::uint64_t size) {
    const Walker w{in, size};
    const auto top = w.part(0);
    if (!top || top->id != riff || top->type != fourcc('A', 'V', 'I', ' ')) return false;
    std::optional<Part> movie, index;
    for (auto at = top->data + 4; const auto p = w.part(at); at = p->next()) {
        if (p->id == list && p->type == fourcc('h', 'd', 'r', 'l')) {
            read_header(w, *p, *this);
            // Super indexes sit in the stream lists.
        } else if (p->id == list && p->type == fourcc('m', 'o', 'v', 'i') && !movie) {
            movie = p;
        } else if (p->id == fourcc('i', 'd', 'x', '1')) {
            index = p;
        }
        if (movie && index) break;
    }
    if (streams.empty() && !header.streams) return false;
    for (auto& s : streams)
        if (s.header.type == type_audio && s.header.sample_size && s.format.size() >= 14)
            s.header.sample_size = take<Word>(s.format, 12); // nBlockAlign is what counts
    bool complete = false;
    // Walk the header again for 'indx', which replaces the simple index.
    for (auto at = top->data + 4; const auto p = w.part(at); at = p->next()) {
        if (!(p->id == list && p->type == fourcc('h', 'd', 'r', 'l'))) { if (p->type == fourcc('m', 'o', 'v', 'i')) break; continue; }
        unsigned n = 0;
        for (auto inner = p->data + 4; inner < p->data + p->size;) {
            const auto q = w.part(inner);
            if (!q) break;
            if (q->id == list && q->type == fourcc('s', 't', 'r', 'l') && n < streams.size()) {
                for (auto leaf = q->data + 4; leaf < q->data + q->size;) {
                    const auto r = w.part(leaf);
                    if (!r) break;
                    if (r->id == fourcc('i', 'n', 'd', 'x')) {
                        standard_index(w, w.bytes(*r), streams[n], 0);
                        complete |= !streams[n].chunks.empty();
                    }
                    leaf = r->next();
                }
                ++n;
            }
            inner = q->next();
        }
    }
    if (!complete && movie && !(index && simple_index(w, *index, *movie, *this))) scan(w, *movie, *this);
    return true;
}

bool read_wave(const ReadAt& in, std::uint64_t size, Stream& s) {
    const Walker w{in, size};
    const auto top = w.part(0);
    if (!top || top->id != riff || top->type != fourcc('W', 'A', 'V', 'E')) return false;
    bool data = false;
    for (auto at = top->data + 4; const auto p = w.part(at); at = p->next()) {
        if (p->id == fourcc('f', 'm', 't', ' ')) s.format = w.bytes(*p);
        if (p->id == fourcc('d', 'a', 't', 'a')) {
            if (s.format.size() < 16) return false;
            auto& h = s.header;
            h.type = type_audio;
            h.sample_size = h.scale = std::max<Word>(1, take<Word>(s.format, 12));
            h.rate = take<Dword>(s.format, 8);
            h.quality = 0xffffffff;
            s.chunks.clear();
            s.starts.clear();
            s.add({p->data, Dword(std::min(p->size, w.end - p->data)), true});
            h.length = Dword(s.samples());
            data = true;
            break;
        }
    }
    return data;
}

bool Writer::add(const WriteAt& out, unsigned stream, Stream& s, std::span<const Byte> data, bool key, Dword id) {
    if (!at_) at_ = movie + 12;
    if (at_ + data.size() + 9 + 16 * index_.size() > 0xfffffff0) return false;
    if (!id) {
        const bool raw = s.header.type == type_video && s.format.size() >= 20 && !take<Dword>(s.format, 16);
        const Dword kind = s.header.type == type_audio ? fourcc(0, 0, 'w', 'b') : s.header.type != type_video ? fourcc(0, 0, 't', 'x')
                         : raw ? fourcc(0, 0, 'd', 'b') : fourcc(0, 0, 'd', 'c');
        id = kind | Dword('0' + stream / 10) | Dword('0' + stream % 10) << 8;
    }
    std::vector<Byte> head;
    put(head, id);
    put(head, Dword(data.size()));
    if (!out(at_, head) || !out(at_ + 8, data)) return false;
    if (data.size() & 1 && !out(at_ + 8 + data.size(), std::array<Byte, 1>{})) return false;
    index_.push_back({id, key ? 0x10u : 0u, Dword(at_ - movie - 8), Dword(data.size())});
    if (id >> 16 != fourcc('p', 'c', 0, 0)) s.add({at_ + 8, Dword(data.size()), key});
    at_ += 8 + (data.size() + 1) / 2 * 2;
    return true;
}

bool Writer::finish(const WriteAt& out, File& f) {
    if (!at_) at_ = movie + 12;
    const auto chunk = [](std::vector<Byte>& to, Dword id, std::span<const Byte> data) {
        put(to, id);
        put(to, Dword(data.size()));
        to.insert(to.end(), data.begin(), data.end());
        if (data.size() & 1) to.push_back(0);
    };
    std::vector<Byte> headers;
    put(headers, fourcc('h', 'd', 'r', 'l'));
    std::vector<Byte> main;
    f.header.streams = Dword(f.streams.size());
    put(main, f.header);
    chunk(headers, fourcc('a', 'v', 'i', 'h'), main);
    for (const auto& s : f.streams) {
        std::vector<Byte> strl;
        put(strl, fourcc('s', 't', 'r', 'l'));
        std::vector<Byte> header;
        put(header, s.header);
        chunk(strl, fourcc('s', 't', 'r', 'h'), header);
        chunk(strl, fourcc('s', 't', 'r', 'f'), s.format);
        if (!s.extra.empty()) chunk(strl, fourcc('s', 't', 'r', 'd'), s.extra);
        if (!s.name.empty()) chunk(strl, fourcc('s', 't', 'r', 'n'), {reinterpret_cast<const Byte*>(s.name.c_str()), s.name.size() + 1});
        chunk(headers, list, strl);
    }
    for (const auto& [id, data] : f.data) chunk(headers, id, data);
    std::vector<Byte> start;
    put(start, riff);
    put(start, Dword(at_ + 8 + 16 * index_.size() - 8));
    put(start, fourcc('A', 'V', 'I', ' '));
    chunk(start, list, headers);
    if (start.size() + 8 > movie) return false; // more headers than there is room for
    put(start, junk);
    put(start, Dword(movie - start.size() - 4));
    start.resize(movie);
    put(start, list);
    put(start, Dword(at_ - movie - 8));
    put(start, fourcc('m', 'o', 'v', 'i'));
    std::vector<Byte> index;
    put(index, fourcc('i', 'd', 'x', '1'));
    put(index, Dword(16 * index_.size()));
    for (const auto& e : index_) put(index, e);
    return out(0, start) && out(at_, index);
}

bool write_wave(const WriteAt& out, const Stream& s, std::uint64_t bytes) {
    std::vector<Byte> head;
    const auto format = (s.format.size() + 1) / 2 * 2;
    put(head, riff);
    put(head, Dword(20 + format + (bytes + 1) / 2 * 2));
    put(head, fourcc('W', 'A', 'V', 'E'));
    put(head, fourcc('f', 'm', 't', ' '));
    put(head, Dword(s.format.size()));
    head.insert(head.end(), s.format.begin(), s.format.end());
    head.resize(20 + format);
    put(head, fourcc('d', 'a', 't', 'a'));
    put(head, Dword(bytes));
    if (!out(0, head)) return false;
    return !(bytes & 1) || out(head.size() + bytes, std::array<Byte, 1>{});
}

} // namespace transmute::win64::media::avi
