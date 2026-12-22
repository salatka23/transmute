#include "win64/media/video_codec.hpp"

#include <algorithm>

namespace transmute::win64::media {
namespace {

struct Reader {
    std::span<const Byte> data;
    std::size_t at{};
    bool has(std::size_t n) const { return data.size() - at >= n; }
    Byte byte() { return data[at++]; }
    Word le16() { const auto v = Word(data[at] | data[at + 1] << 8); at += 2; return v; }
    Word be16() { const auto v = Word(data[at] << 8 | data[at + 1]); at += 2; return v; }
    Dword be32() { const auto hi = be16(); return Dword(hi) << 16 | be16(); }
};

Byte clamp(int v) { return Byte(std::clamp(v, 0, 255)); }
Dword rgb(int r, int g, int b) { return Dword(clamp(r)) << 16 | Dword(clamp(g)) << 8 | clamp(b); }
Dword rgb555(Word v) {
    const auto wide = [](Dword c) { return c << 3 | c >> 2; };
    return wide(v >> 10 & 31) << 16 | wide(v >> 5 & 31) << 8 | wide(v & 31);
}

void start(Picture& p, const Dib& input) {
    p = Picture{};
    p.width = input.h.width;
    p.height = Long(rows(input.h));
    const auto count = std::size_t(p.width) * p.height;
    if (input.h.bits <= 8) {
        p.indices.resize(count);
        p.palette = input.colors;
    } else {
        p.pixels.resize(count);
    }
}

// ---- Uncompressed ------------------------------------------------------

struct Raw : VideoDecoder {
    Dib input;
    explicit Raw(const Dib& d) : input(d) {}
    bool decode(std::span<const Byte> data) override {
        if (data.size() < image_bytes(input.h)) return false;
        frame = Picture::load(input, data);
        return true;
    }
};

// ---- Microsoft RLE -----------------------------------------------------

struct Rle : VideoDecoder {
    bool nibbles;
    explicit Rle(const Dib& d) : nibbles(d.h.compression == bi_rle4) { start(frame, d); }

    bool decode(std::span<const Byte> data) override {
        Reader in{data};
        Long x = 0, y = frame.height - 1; // rows are stored from the bottom
        const auto put = [&](Byte v) {
            if (x < frame.width && y >= 0) frame.indices[std::size_t(y) * frame.width + x] = v;
            ++x;
        };
        while (in.has(2)) {
            const auto count = in.byte(), value = in.byte();
            if (count) {
                for (unsigned i = 0; i < count; ++i) put(!nibbles ? value : i & 1 ? value & 15 : value >> 4);
            } else if (value == 0) {
                x = 0;
                --y;
            } else if (value == 1) {
                return true;
            } else if (value == 2) {
                if (!in.has(2)) return false;
                x += in.byte();
                y -= in.byte();
            } else {
                const std::size_t bytes = nibbles ? (value + 1) / 2 : value;
                if (!in.has(bytes)) return false;
                Byte v{};
                for (unsigned i = 0; i < value; ++i) {
                    if (!nibbles) put(in.byte());
                    else if (i & 1) put(v & 15);
                    else put((v = in.byte()) >> 4);
                }
                if (bytes & 1 && in.has(1)) in.byte();
            }
        }
        return true;
    }
};

// ---- Microsoft Video 1 -------------------------------------------------

// Blocks of 4x4 pixels, bottom row of blocks first, with one, two or eight
// colors each.
struct Video1 : VideoDecoder {
    explicit Video1(Dib d) {
        d.h.width &= ~3;
        d.h.height = Long(rows(d.h)) & ~3;
        start(frame, d);
    }

    bool decode(std::span<const Byte> data) override {
        Reader in{data};
        const bool paletted = frame.indexed();
        const Long across = frame.width / 4, down = frame.height / 4;
        const auto put = [&](Long column, Long row, unsigned x, unsigned y, Word color) {
            const auto i = std::size_t(frame.height - 1 - (4 * row + y)) * frame.width + 4 * column + x;
            if (paletted) frame.indices[i] = Byte(color);
            else frame.pixels[i] = rgb555(color);
        };
        const auto color = [&] { return paletted ? Word(in.byte()) : in.le16(); };
        const std::size_t color_size = paletted ? 1 : 2;
        unsigned skip = 0;
        for (Long row = 0; row < down; ++row) {
            for (Long column = 0; column < across; ++column) {
                if (skip) { --skip; continue; }
                if (!in.has(2)) return false;
                const Word code = in.le16();
                const Byte high = Byte(code >> 8);
                if ((high & 0xfc) == 0x84) {
                    skip = (code & 0x3ff);
                    if (skip) --skip;
                    continue;
                }
                std::array<Word, 8> colors{};
                bool eight = false, one = false;
                if (high < 0x80) {
                    if (!in.has(2 * color_size)) return false;
                    colors[0] = color();
                    colors[1] = color();
                    eight = !paletted && colors[0] & 0x8000;
                } else if (paletted && high >= 0x90) {
                    if (!in.has(2)) return false;
                    colors[0] = color();
                    colors[1] = color();
                    eight = true;
                } else {
                    colors[0] = paletted ? Word(code & 255) : code;
                    one = true;
                }
                if (eight) {
                    if (!in.has(6 * color_size)) return false;
                    for (unsigned i = 2; i < 8; ++i) colors[i] = color();
                }
                for (unsigned y = 0; y < 4; ++y)
                    for (unsigned x = 0; x < 4; ++x) {
                        const unsigned second = one ? 0 : (code >> (4 * y + x) & 1) ^ 1;
                        put(column, row, x, y, colors[eight ? (y & 2) * 2 + (x & 2) + second : second]);
                    }
            }
        }
        return true;
    }
};

// ---- Cinepak -----------------------------------------------------------

struct Cinepak : VideoDecoder {
    struct Entry { std::array<Dword, 4> color{}; };
    struct Books { std::array<Entry, 256> v1{}, v4{}; };
    std::vector<Books> strips;

    explicit Cinepak(const Dib& d) {
        frame = Picture(d.h.width, Long(rows(d.h)));
    }

    void codebook(Reader in, unsigned id, std::array<Entry, 256>& book) {
        const bool partial = id & 1, gray = id & 4;
        Dword flags = 0;
        const std::size_t size = gray ? 4 : 6;
        for (unsigned i = 0; i < 256; ++i) {
            if (partial) {
                if (!(i % 32)) {
                    if (!in.has(4)) return;
                    flags = in.be32();
                }
                const bool update = flags >> 31;
                flags <<= 1;
                if (!update) continue;
            }
            if (!in.has(size)) return;
            std::array<int, 4> luma;
            for (auto& y : luma) y = in.byte();
            const int u = gray ? 0 : std::int8_t(in.byte()), v = gray ? 0 : std::int8_t(in.byte());
            for (unsigned n = 0; n < 4; ++n) book[i].color[n] = rgb(luma[n] + 2 * v, luma[n] - u / 2 - v, luma[n] + 2 * u);
        }
    }

    void set(Long x, Long y, Dword color) {
        if (x < frame.width && y < frame.height) frame.pixels[std::size_t(y) * frame.width + x] = color;
    }

    void vectors(Reader in, unsigned id, const Books& books, Area area) {
        Dword bits = 0;
        unsigned left = 0;
        bool ended = false;
        const auto flag = [&] {
            if (!left) {
                if (!in.has(4)) { ended = true; return false; }
                bits = in.be32();
                left = 32;
            }
            return bool(bits >> --left & 1);
        };
        for (Long y = area.y; y < area.y + area.height; y += 4)
            for (Long x = area.x; x < area.x + area.width; x += 4) {
                if (id == 0x31 && !flag()) {
                    if (ended) return;
                    continue;
                }
                const bool detailed = id != 0x32 && flag();
                if (ended || !in.has(detailed ? 4 : 1)) return;
                if (detailed) {
                    for (Long part = 0; part < 4; ++part) {
                        const auto& e = books.v4[in.byte()];
                        for (Long n = 0; n < 4; ++n) set(x + (part & 1) * 2 + (n & 1), y + (part & 2) + (n >> 1), e.color[n]);
                    }
                } else {
                    const auto& e = books.v1[in.byte()];
                    for (Long py = 0; py < 4; ++py)
                        for (Long px = 0; px < 4; ++px) set(x + px, y + py, e.color[(py & 2) + (px >> 1)]);
                }
            }
    }

    bool decode(std::span<const Byte> data) override {
        Reader in{data};
        if (!in.has(10)) return false;
        const auto flags = in.byte();
        in.at += 3; // length of the frame
        in.at += 4; // its size, which the format repeats
        const auto count = in.be16();
        if (strips.size() < count) strips.resize(count);
        Long bottom = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!in.has(12)) return i > 0;
            in.at += 2; // strip id: key or difference
            const std::size_t length = in.be16();
            Area area;
            area.y = in.be16();
            area.x = in.be16();
            area.height = in.be16();
            area.width = in.be16() - area.x;
            // A strip that starts at zero continues below the last one.
            if (!area.y) area.y = bottom;
            else area.height -= area.y;
            bottom = area.y + area.height;
            if (length < 12) return false;
            auto strip = data.subspan(in.at, std::min(length - 12, data.size() - in.at));
            in.at += strip.size();
            if (i && !(flags & 1)) strips[i] = strips[i - 1];
            for (Reader chunk{strip}; chunk.has(4);) {
                const auto id = chunk.be16() >> 8;
                const std::size_t size = chunk.be16();
                if (size < 4) break;
                const Reader body{strip.subspan(chunk.at, std::min(size - 4, strip.size() - chunk.at))};
                chunk.at += body.data.size();
                if ((id & 0xf8) == 0x20) codebook(body, id, id & 2 ? strips[i].v1 : strips[i].v4);
                else if (id >= 0x30 && id <= 0x32) vectors(body, id, strips[i], area);
            }
        }
        return true;
    }
};

// ---- YUV ---------------------------------------------------------------

struct Yuv : VideoDecoder {
    Dword format;
    explicit Yuv(const Dib& d) : format(d.h.compression) { frame = Picture(d.h.width, Long(rows(d.h))); }

    static Dword convert(int y, int u, int v) { // BT.601, video range
        y = 298 * (y - 16) + 128;
        u -= 128;
        v -= 128;
        return rgb((y + 409 * v) >> 8, (y - 100 * u - 208 * v) >> 8, (y + 516 * u) >> 8);
    }
    static std::size_t bytes(const Dib& d) {
        const std::size_t w = d.h.width, h = rows(d.h);
        return d.h.bits == 12 ? w * h + 2 * ((w + 1) / 2) * ((h + 1) / 2) : (w * 2 + 3) / 4 * 4 * h;
    }
    bool decode(std::span<const Byte> data) override {
        const std::size_t w = frame.width, h = frame.height;
        if (format == fourcc('I', '4', '2', '0') || format == fourcc('I', 'Y', 'U', 'V') || format == fourcc('Y', 'V', '1', '2')) {
            const auto cw = (w + 1) / 2, ch = (h + 1) / 2;
            if (data.size() < w * h + 2 * cw * ch) return false;
            const auto* first = data.data() + w * h;
            const auto* second = first + cw * ch;
            if (format == fourcc('Y', 'V', '1', '2')) std::swap(first, second);
            for (std::size_t y = 0; y < h; ++y)
                for (std::size_t x = 0; x < w; ++x)
                    frame.pixels[y * w + x] = convert(data[y * w + x], first[y / 2 * cw + x / 2], second[y / 2 * cw + x / 2]);
            return true;
        }
        const auto stride = (w * 2 + 3) / 4 * 4;
        if (data.size() < stride * h) return false;
        const bool uyvy = format == fourcc('U', 'Y', 'V', 'Y'), yvyu = format == fourcc('Y', 'V', 'Y', 'U');
        for (std::size_t y = 0; y < h; ++y)
            for (std::size_t x = 0; x < w; ++x) {
                const auto* pair = data.data() + y * stride + x / 2 * 4;
                const auto luma = pair[(x & 1) * 2 + (uyvy ? 1 : 0)];
                auto u = pair[uyvy ? 0 : 1], v = pair[uyvy ? 2 : 3];
                if (yvyu) std::swap(u, v);
                frame.pixels[y * w + x] = convert(luma, u, v);
            }
        return true;
    }
};

bool reads_rle(const Dib& d) {
    if (d.h.compression == bi_rle8) return d.h.bits == 8 && d.h.height > 0;
    if (d.h.compression == bi_rle4) return d.h.bits == 4 && d.h.height > 0;
    return d.plain() && d.h.compression == bi_rgb;
}
unsigned rle_bits(const Dib& d) { return d.h.compression == bi_rgb ? d.h.bits : 8; }
std::unique_ptr<VideoDecoder> open_rle(const Dib& d) {
    if (d.h.compression == bi_rgb) return std::make_unique<Raw>(d);
    return std::make_unique<Rle>(d);
}
bool reads_video1(const Dib& d) {
    return (d.h.compression == fourcc('M', 'S', 'V', 'C') || d.h.compression == fourcc('C', 'R', 'A', 'M') ||
            d.h.compression == fourcc('W', 'H', 'A', 'M')) && (d.h.bits == 8 || d.h.bits == 16);
}
unsigned own_bits(const Dib& d) { return d.h.bits; }
bool reads_cinepak(const Dib& d) { return d.h.compression == fourcc('c', 'v', 'i', 'd'); }
unsigned true_color(const Dib&) { return 24; }
bool reads_packed(const Dib& d) {
    return d.h.bits == 16 && (d.h.compression == fourcc('U', 'Y', 'V', 'Y') || d.h.compression == fourcc('Y', 'U', 'Y', '2') ||
                              d.h.compression == fourcc('Y', 'V', 'Y', 'U'));
}
bool reads_planar(const Dib& d) {
    return d.h.bits == 12 && (d.h.compression == fourcc('I', '4', '2', '0') || d.h.compression == fourcc('I', 'Y', 'U', 'V') ||
                              d.h.compression == fourcc('Y', 'V', '1', '2'));
}
template<class T> std::unique_ptr<VideoDecoder> open(const Dib& d) { return std::make_unique<T>(d); }

// ---- Encoders ----------------------------------------------------------

bool rle_takes(const Dib& d) { return d.h.compression == bi_rgb && d.h.bits == 8 && d.h.height > 0 && sane(d.h); }
Dword rle_limit(const BitmapHeader& h) { return Dword((2 * std::size_t(h.width) + 2) * h.height + 2); }

// Nothing is lost, so quality and size do not matter.
std::vector<Byte> encode_rle8(const Dib& input, std::span<const Byte> next, std::span<const Byte> previous, Dword, Dword) {
    const auto width = input.h.width, height = input.h.height;
    std::vector<Byte> out;
    const auto stride = row_bytes(width, 8);
    const auto emit = [&](std::initializer_list<int> bytes) { for (int b : bytes) out.push_back(Byte(b)); };
    for (Long y = 0; y < height; ++y) {
        const auto line = next.subspan(y * stride, width);
        const auto old = previous.empty() ? previous : previous.subspan(y * stride, width);
        // Pixels from x on that need not be stored.
        const auto same = [&](Long x) {
            Long n = 0;
            while (!old.empty() && x + n < width && line[x + n] == old[x + n]) ++n;
            return n;
        };
        const auto run = [&](Long x) {
            Long n = 1;
            while (n < 255 && x + n < width && line[x + n] == line[x]) ++n;
            return n;
        };
        for (Long x = 0; x < width;) {
            if (const auto skip = same(x); x + skip == width) break;
            else if (skip >= 4) {
                for (auto left = skip; left; left -= std::min<Long>(left, 255)) emit({0, 2, std::min<Long>(left, 255), 0});
                x += skip;
                continue;
            }
            if (const auto n = run(x); n > 2) {
                emit({n, line[x]});
                x += n;
                continue;
            }
            // Literal pixels up to the next run or unchanged stretch. The
            // format stores three or more of them together.
            const auto first = x;
            while (x < width && x - first < 254 && run(x) <= 2 && same(x) < 4) ++x;
            if (x - first < 3) {
                for (auto i = first; i < x; ++i) emit({1, line[i]});
            } else {
                emit({0, x - first});
                out.insert(out.end(), line.begin() + first, line.begin() + x);
                if ((x - first) & 1) out.push_back(0);
            }
        }
        emit({0, 0});
    }
    emit({0, 1});
    return out;
}

bool video1_takes(const Dib& d) {
    return d.plain() && d.h.bits >= 16 && sane(d.h) && !(d.h.width & 3) && !(rows(d.h) & 3);
}
Dword video1_limit(const BitmapHeader& h) { return Dword(std::size_t(h.width / 4) * (rows(h) / 4) * 18 + 2); }

using Block = std::array<Dword, 16>; // bottom row first
int channel(Dword c, int shift) { return int(c >> shift & 255); }
// Squared difference of two colors.
Dword apart(Dword a, Dword b) {
    Dword sum = 0;
    for (int s = 0; s < 24; s += 8) {
        const int d = channel(a, s) - channel(b, s);
        sum += Dword(d * d);
    }
    return sum;
}
Word to555(Dword c) {
    const auto part = [&](int s) { return Word((channel(c, s) * 31 + 127) / 255); };
    return Word(part(16) << 10 | part(8) << 5 | part(0));
}

// The two colors that stand for the pixels chosen by `members`, which are
// divided at their mean brightness.
struct Pair {
    std::array<Word, 2> color{};
    Word first{}; // pixels that take color[0]
    Dword error{};
};
Pair divide(const Block& block, Word members) {
    const auto brightness = [](Dword c) { return 2 * channel(c, 16) + 5 * channel(c, 8) + channel(c, 0); };
    int sum = 0, count = 0;
    for (unsigned i = 0; i < 16; ++i)
        if (members >> i & 1) { sum += brightness(block[i]); ++count; }
    Pair p;
    for (unsigned i = 0; i < 16; ++i)
        if (members >> i & 1 && brightness(block[i]) * count > sum) p.first |= Word(1u << i);
    for (unsigned side = 0; side < 2; ++side) {
        const Word part = side ? members & ~p.first : p.first;
        std::array<int, 3> total{};
        int n = 0;
        for (unsigned i = 0; i < 16; ++i)
            if (part >> i & 1) {
                for (int c = 0; c < 3; ++c) total[c] += channel(block[i], 8 * c);
                ++n;
            }
        if (n) p.color[side] = to555(rgb(total[2] / n, total[1] / n, total[0] / n));
    }
    if (!p.first) p.color[0] = p.color[1];
    for (unsigned i = 0; i < 16; ++i)
        if (members >> i & 1) p.error += apart(block[i], rgb555(p.color[p.first >> i & 1 ? 0 : 1]));
    return p;
}

std::vector<Byte> encode_video1(const Picture& next, const Picture* previous, Dword allowed) {
    std::vector<Byte> out;
    const auto word = [&](unsigned v) { out.push_back(Byte(v)); out.push_back(Byte(v >> 8)); };
    unsigned skipped = 0;
    const auto flush = [&] {
        if (skipped) word(0x8400 | std::exchange(skipped, 0));
    };
    for (Long row = next.height / 4; row-- > 0;)
        for (Long column = 0; column < next.width / 4; ++column) {
            const auto load = [&](const Picture& p) {
                Block b;
                for (Long i = 0; i < 16; ++i) b[i] = p.at(4 * column + i % 4, 4 * row + 3 - i / 4) & 0xffffff;
                return b;
            };
            const auto block = load(next);
            if (previous) {
                const auto old = load(*previous);
                Dword error = 0;
                for (unsigned i = 0; i < 16; ++i) error += apart(block[i], old[i]);
                if (error <= allowed) {
                    if (++skipped == 1023) flush();
                    continue;
                }
            }
            flush();
            std::array<int, 3> total{};
            for (const auto c : block)
                for (int s = 0; s < 3; ++s) total[s] += channel(c, 8 * s);
            const auto single = to555(rgb(total[2] / 16, total[1] / 16, total[0] / 16));
            Dword error = 0;
            for (const auto c : block) error += apart(c, rgb555(single));
            const auto two = divide(block, 0xffff);
            // A single color with this much red would read as a skip.
            const bool expressible = (single >> 10) != 1;
            if (expressible && (error <= allowed || error <= two.error)) {
                word(0x8000 | single);
                continue;
            }
            // Every pair is stored so that the last pixel, whose bit marks
            // the kind of block, has the second color.
            const auto swapped = [](Pair p, Word members, unsigned last) {
                if (p.first >> last & 1) {
                    p.first = Word(members & ~p.first);
                    std::swap(p.color[0], p.color[1]);
                }
                return p;
            };
            if (two.error > allowed) {
                std::array<Pair, 4> quarter;
                Dword sum = 0;
                Word first = 0;
                for (unsigned q = 0; q < 4; ++q) {
                    const Word members = Word(0x0033u << (q & 1) * 2 << (q & 2) * 4);
                    quarter[q] = divide(block, members);
                    if (q == 3) quarter[q] = swapped(quarter[q], members, 15);
                    sum += quarter[q].error;
                    first |= quarter[q].first;
                }
                if (sum < two.error) {
                    word(first);
                    for (unsigned q = 0; q < 4; ++q) {
                        word(quarter[q].color[0] | (q ? 0 : 0x8000));
                        word(quarter[q].color[1]);
                    }
                    continue;
                }
            }
            const auto p = swapped(two, 0xffff, 15);
            word(p.first);
            word(p.color[0]);
            word(p.color[1]);
        }
    flush();
    return out;
}
std::vector<Byte> encode_video1(const Dib& input, std::span<const Byte> next, std::span<const Byte> previous, Dword quality,
                                Dword size) {
    const auto picture = Picture::load(input, next);
    std::optional<Picture> old;
    if (!previous.empty()) old = Picture::load(input, previous);
    // The error a pixel may have, which grows as the square of the loss of
    // quality; RGB555 alone accounts for about 16.
    const auto loss = (10000 - std::min<Dword>(quality, 10000)) / 100;
    Dword allowed = 16 * (16 + loss * loss / 2);
    for (;; allowed *= 2) {
        auto out = encode_video1(picture, old ? &*old : nullptr, allowed);
        if (!size || out.size() <= size || allowed > 16 * 3 * 255 * 255) return out;
    }
}

constexpr VideoEncoder rle_encoder{bi_rle8, 8, rle_takes, rle_limit, encode_rle8};
constexpr VideoEncoder video1_encoder{fourcc('C', 'R', 'A', 'M'), 16, video1_takes, video1_limit, encode_video1};

constexpr VideoCodec codecs[] = {
    {fourcc('m', 'r', 'l', 'e'), fourcc('M', 'R', 'L', 'E'), u"MS-RLE", u"Microsoft RLE", u"msrle32.dll",
     1 | 2 | 4, reads_rle, rle_bits, open_rle, 1, false, &rle_encoder}, // QUALITY, CRUNCH, TEMPORAL
    {fourcc('m', 's', 'v', 'c'), fourcc('M', 'S', 'V', 'C'), u"MS-CRAM", u"Microsoft Video 1", u"msvidc32.dll",
     1 | 2 | 4, reads_video1, own_bits, open<Video1>, 4, true, &video1_encoder},
    {fourcc('c', 'v', 'i', 'd'), fourcc('c', 'v', 'i', 'd'), u"Cinepak", u"Cinepak Video Decoder", u"iccvid.dll",
     0, reads_cinepak, true_color, open<Cinepak>, 1, true},
    {fourcc('u', 'y', 'v', 'y'), fourcc('U', 'Y', 'V', 'Y'), u"MS-YUV", u"Microsoft YUV", u"msyuv.dll",
     0, reads_packed, true_color, open<Yuv>, 1, true},
    {fourcc('y', 'u', 'y', '2'), fourcc('Y', 'U', 'Y', '2'), u"MS-YUV", u"Microsoft YUV", u"msyuv.dll",
     0, reads_packed, true_color, open<Yuv>, 1, true},
    {fourcc('y', 'v', 'y', 'u'), fourcc('Y', 'V', 'Y', 'U'), u"MS-YUV", u"Microsoft YUV", u"msyuv.dll",
     0, reads_packed, true_color, open<Yuv>, 1, true},
    {fourcc('i', '4', '2', '0'), fourcc('I', '4', '2', '0'), u"I420", u"Planar YUV", u"iyuv_32.dll",
     0, reads_planar, true_color, open<Yuv>, 1, true},
    {fourcc('i', 'y', 'u', 'v'), fourcc('I', 'Y', 'U', 'V'), u"IYUV", u"Planar YUV", u"iyuv_32.dll",
     0, reads_planar, true_color, open<Yuv>, 1, true},
};

} // namespace

std::span<const VideoCodec> video_codecs() { return codecs; }

const VideoCodec* find_codec(Dword handler) {
    for (int i = 0; i < 32; i += 8)
        if (const auto c = handler >> i & 255; c >= 'A' && c <= 'Z') handler |= 0x20u << i;
    if (handler == fourcc('c', 'r', 'a', 'm') || handler == fourcc('w', 'h', 'a', 'm')) handler = fourcc('m', 's', 'v', 'c');
    for (const auto& c : codecs)
        if (c.handler == handler) return &c;
    return nullptr;
}

std::unique_ptr<VideoDecoder> open_decoder(const Dib& input) {
    if (!sane(input.h)) return nullptr;
    if (input.plain()) return std::make_unique<Raw>(input);
    for (const auto& c : codecs)
        if (c.reads(input)) return c.open(input);
    return nullptr;
}

} // namespace transmute::win64::media
