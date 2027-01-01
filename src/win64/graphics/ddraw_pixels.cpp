#include "win64/graphics/ddraw_pixels.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace transmute::win64::ddraw {
namespace {

// Moves one channel between its mask and eight bits.
struct Channel {
    unsigned shift{}, width{};
    explicit Channel(Dword mask = 0) : shift(mask ? unsigned(std::countr_zero(mask)) : 0), width(unsigned(std::popcount(mask))) {}
    Dword widen(Dword pixel) const {
        if (!width) return 0;
        Dword v = pixel >> shift;
        if (width >= 8) return (v >> (width - 8)) & 255;
        v &= (1u << width) - 1;
        // Repeating the bits maps full intensity to 255.
        Dword out = 0;
        for (int at = 8 - int(width); at > -int(width); at -= int(width)) out |= at >= 0 ? v << at : v >> -at;
        return out & 255;
    }
    Dword narrow(Dword value) const {
        if (!width) return 0;
        return (width >= 8 ? value << (width - 8) : value >> (8 - width)) << shift;
    }
};

Dword load(const std::byte* row, unsigned bits, unsigned x) {
    switch (bits) {
    case 1: return (std::to_integer<Dword>(row[x / 8]) >> (7 - x % 8)) & 1;
    case 2: return (std::to_integer<Dword>(row[x / 4]) >> (6 - x % 4 * 2)) & 3;
    case 4: return (std::to_integer<Dword>(row[x / 2]) >> (x & 1 ? 0 : 4)) & 15;
    case 8: return std::to_integer<Dword>(row[x]);
    case 16: { std::uint16_t v; std::memcpy(&v, row + x * 2, 2); return v; }
    case 24: { Dword v = 0; std::memcpy(&v, row + x * 3, 3); return v; }
    default: { Dword v; std::memcpy(&v, row + x * 4, 4); return v; }
    }
}

void store(std::byte* row, unsigned bits, unsigned x, Dword value) {
    auto part = [&](unsigned per_byte) {
        const unsigned shift = (per_byte - 1 - x % per_byte) * bits, mask = ((1u << bits) - 1) << shift;
        auto& b = row[x / per_byte];
        b = std::byte((std::to_integer<unsigned>(b) & ~mask) | ((value << shift) & mask));
    };
    switch (bits) {
    case 1: part(8); break;
    case 2: part(4); break;
    case 4: part(2); break;
    case 8: row[x] = std::byte(value); break;
    case 16: { const auto v = std::uint16_t(value); std::memcpy(row + x * 2, &v, 2); break; }
    case 24: std::memcpy(row + x * 3, &value, 3); break;
    default: std::memcpy(row + x * 4, &value, 4); break;
    }
}

// Color keys compare the color bits only.
bool within(const KeyRange& key, Dword pixel, const PixelFormat& f) {
    const Dword mask = f.flags & indexed ? ~0u : f.red | f.green | f.blue;
    pixel &= mask;
    return pixel >= (key.low & mask) && pixel <= (key.high & mask);
}

// Studio-range BT.601, the usual meaning of these FOURCCs.
Dword yuv(int y, int u, int v) {
    const int c = 298 * (y - 16) + 128, d = u - 128, e = v - 128;
    auto clamp = [](int x) { return Dword(std::clamp(x >> 8, 0, 255)); };
    return 0xff000000 | clamp(c + 409 * e) << 16 | clamp(c - 100 * d - 208 * e) << 8 | clamp(c + 516 * d);
}

// Reads single pixels as 0xaarrggbb.
class Reader {
    const Image& image_;
    Channel red_, green_, blue_, alpha_;
public:
    explicit Reader(const Image& i)
        : image_(i), red_(i.format.red), green_(i.format.green), blue_(i.format.blue), alpha_(i.format.alpha) {}
    bool valid() const {
        const auto& f = image_.format;
        if (f.flags & FourCC) return f.fourcc == yuy2 || f.fourcc == uyvy || f.fourcc == yv12;
        if (f.flags & indexed) return image_.colors;
        return f.flags & (Rgb | Luminance);
    }
    Dword raw(unsigned x, unsigned y) const {
        return load(image_.bytes.data() + y * image_.pitch, image_.format.bits, x);
    }
    Dword color(unsigned x, unsigned y) const {
        const auto& f = image_.format;
        const auto* row = image_.bytes.data() + y * image_.pitch;
        auto at = [](const std::byte* p, std::size_t i) { return std::to_integer<int>(p[i]); };
        if (f.flags & FourCC) {
            if (f.fourcc == yv12) {
                // A full plane of Y, then quarter planes of V and U with half the pitch.
                const auto* planes = image_.bytes.data() + image_.pitch * image_.height;
                const auto half = image_.pitch / 2;
                const auto* v = planes + y / 2 * half;
                const auto* u = v + image_.height / 2 * half;
                return yuv(at(row, x), at(u, x / 2), at(v, x / 2));
            }
            const auto* pair = row + x / 2 * 4;
            const bool y_first = f.fourcc == yuy2;
            return yuv(at(pair, (x & 1) * 2 + (y_first ? 0 : 1)), at(pair, y_first ? 1 : 0), at(pair, y_first ? 3 : 2));
        }
        const auto v = load(row, f.bits, x);
        if (f.flags & indexed) return 0xff000000 | (*image_.colors)[v];
        const auto a = f.flags & AlphaPixels ? alpha_.widen(v) : 255;
        if (f.flags & Luminance) return a << 24 | red_.widen(v) * 0x10101;
        return a << 24 | red_.widen(v) << 16 | green_.widen(v) << 8 | blue_.widen(v);
    }
};

// The 4x4 texels of a DXT block as 0xaarrggbb.
using Block = std::array<Dword,16>;

Dword widen565(Dword c) {
    return Channel(0xf800).widen(c) << 16 | Channel(0x7e0).widen(c) << 8 | Channel(0x1f).widen(c);
}

bool rgb565(const PixelFormat& f) {
    return !(f.flags & (FourCC | indexed | Luminance | AlphaPixels)) && f.bits == 16 &&
           f.red == 0xf800 && f.green == 0x7e0 && f.blue == 0x1f;
}

bool bgra32(const PixelFormat& f) {
    return !(f.flags & (FourCC | indexed)) && f.bits == 32 &&
           f.red == 0xff0000 && f.green == 0xff00 && f.blue == 0xff;
}

// Keep pitch and alignment independent of the host word size. The fixed
// pixel widths let the compiler vectorize the entire row.
template<unsigned Bits>
void expand_row(const std::byte* in, std::byte* out, unsigned count, Dword alpha) {
    for (unsigned i = 0; i < count; ++i) {
        const auto v = load(in, Bits, i);
        store(out, 32, i, (Bits == 16 ? widen565(v) : v) | alpha);
    }
}

// The two stored colors and those between them. Only DXT1 has a mode with a
// transparent entry, chosen by the order of the colors.
std::array<Dword,4> block_colors(Dword first, Dword second, bool dxt1) {
    const Dword a = widen565(first), b = widen565(second);
    auto mix = [&](Dword wa, Dword wb) {
        Dword out = 0xff000000;
        for (const int shift : {0, 8, 16}) out |= ((a >> shift & 255) * wa + (b >> shift & 255) * wb) / (wa + wb) << shift;
        return out;
    };
    if (dxt1 && first <= second) return {mix(1, 0), mix(0, 1), mix(1, 1), 0};
    return {mix(1, 0), mix(0, 1), mix(2, 1), mix(1, 2)};
}

std::array<Dword,8> block_alphas(Dword a, Dword b) {
    std::array<Dword,8> out{a, b};
    const Dword steps = a > b ? 7 : 5;
    for (Dword i = 1; i < steps; ++i) out[i + 1] = (a * (steps - i) + b * i) / steps;
    if (steps == 5) out[7] = 255;
    return out;
}

Block decode(const std::byte* data, Dword code) {
    const bool dxt1 = code == fourcc("DXT1");
    std::uint64_t alpha{}, color;
    if (!dxt1) std::memcpy(&alpha, data, 8);
    std::memcpy(&color, data + (dxt1 ? 0 : 8), 8);
    const auto colors = block_colors(color & 0xffff, color >> 16 & 0xffff, dxt1);
    const auto alphas = block_alphas(alpha & 255, alpha >> 8 & 255);
    Block out;
    for (unsigned i = 0; i < 16; ++i) {
        out[i] = colors[color >> (32 + i * 2) & 3];
        if (dxt1) continue;
        const auto a = code <= fourcc("DXT3") ? Dword(alpha >> i * 4 & 15) * 17 : alphas[alpha >> (16 + i * 3) & 7];
        out[i] = (out[i] & 0xffffff) | a << 24;
    }
    return out;
}

// Takes the two colors farthest apart as the ends, which keeps blocks of one
// or two colors exact.
void encode(const Block& block, std::byte* data, Dword code) {
    const bool dxt1 = code == fourcc("DXT1");
    auto distance = [](Dword a, Dword b) {
        int sum = 0;
        for (const int shift : {0, 8, 16}) {
            const int d = int(a >> shift & 255) - int(b >> shift & 255);
            sum += d * d;
        }
        return sum;
    };
    auto narrow = [](Dword c) { return (c >> 8 & 0xf800) | (c >> 5 & 0x7e0) | (c >> 3 & 0x1f); };
    Dword first = narrow(block[0]), second = first;
    int widest = -1;
    bool holes = false;
    for (unsigned i = 0; i < 16; ++i) {
        holes |= dxt1 && block[i] >> 24 < 128;
        for (unsigned j = 0; j < i; ++j)
            if (const int d = distance(block[i], block[j]); d > widest) {
                widest = d;
                first = narrow(block[i]);
                second = narrow(block[j]);
            }
    }
    if (holes ? first > second : first < second) std::swap(first, second);
    const auto colors = block_colors(first, second, dxt1);
    std::uint64_t color = first | second << 16, alpha{};
    const unsigned usable = dxt1 && first <= second ? 3 : 4;
    for (unsigned i = 0; i < 16; ++i) {
        std::uint64_t best = 0;
        for (unsigned k = 1; k < usable; ++k) if (distance(block[i], colors[k]) < distance(block[i], colors[best])) best = k;
        if (holes && block[i] >> 24 < 128) best = 3;
        color |= best << (32 + i * 2);
    }
    if (!dxt1) {
        Dword low = 255, high = 0;
        for (const auto c : block) low = std::min(low, c >> 24), high = std::max(high, c >> 24);
        const auto alphas = block_alphas(high, low);
        if (code > fourcc("DXT3")) alpha = high | low << 8;
        for (unsigned i = 0; i < 16; ++i) {
            const int a = int(block[i] >> 24);
            if (code <= fourcc("DXT3")) { alpha |= std::uint64_t(a >> 4) << i * 4; continue; }
            std::uint64_t best = 0;
            for (unsigned k = 1; k < 8; ++k) if (std::abs(a - int(alphas[k])) < std::abs(a - int(alphas[best]))) best = k;
            alpha |= best << (16 + i * 3);
        }
        std::memcpy(data, &alpha, 8);
    }
    std::memcpy(data + (dxt1 ? 0 : 8), &color, 8);
}

class Writer {
    PixelFormat format_;
    Channel red_, green_, blue_, alpha_;
public:
    explicit Writer(const PixelFormat& f) : format_(f), red_(f.red), green_(f.green), blue_(f.blue), alpha_(f.alpha) {}
    bool valid() const { return (format_.flags & Rgb) && !(format_.flags & indexed); }
    Dword pixel(Dword color) const {
        return red_.narrow(color >> 16 & 255) | green_.narrow(color >> 8 & 255) | blue_.narrow(color & 255) |
               (format_.flags & AlphaPixels ? alpha_.narrow(color >> 24) : 0);
    }
};

} // namespace

Rect intersect(const Rect& a, const Rect& b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

PixelFormat rgb_format(unsigned bits) {
    if (bits == 8) return {32, Rgb | Indexed8, 0, 8, 0, 0, 0, 0};
    if (bits == 16) return {32, Rgb, 0, 16, 0xf800, 0x07e0, 0x001f, 0};
    return {32, Rgb, 0, bits, 0xff0000, 0x00ff00, 0x0000ff, 0};
}

bool block_format(const PixelFormat& f) {
    return (f.flags & FourCC) && (f.fourcc & 0xffffff) == (fourcc("DXT1") & 0xffffff) &&
           (f.fourcc >> 24) >= '1' && (f.fourcc >> 24) <= '5';
}

bool same_layout(const PixelFormat& a, const PixelFormat& b) {
    if ((a.flags | b.flags) & FourCC) return (a.flags & b.flags & FourCC) && a.fourcc == b.fourcc;
    constexpr Dword kind = indexed | Rgb | Luminance | ZBuffer | BumpDuDv;
    return (a.flags & kind) == (b.flags & kind) && a.bits == b.bits && a.red == b.red && a.green == b.green &&
           a.blue == b.blue;
}

std::size_t row_bytes(const PixelFormat& f, unsigned width) {
    if (block_format(f)) return std::size_t((width + 3) / 4) * (f.fourcc == fourcc("DXT1") ? 8 : 16);
    if (f.flags & FourCC) return f.fourcc == yv12 ? width : std::size_t((width + 1) / 2) * 4;
    return (std::size_t(width) * f.bits + 7) / 8;
}

std::size_t rows(const PixelFormat& f, unsigned height) {
    if (block_format(f)) return (height + 3) / 4;
    if ((f.flags & FourCC) && f.fourcc == yv12) return height + height / 2;
    return height;
}

bool transfer(const Image& target, const Rect& to, const Image& source, const Rect& from, const Rect& clip,
              const Transfer& options) {
    const auto area = intersect(intersect(to, clip), {0, 0, int(target.width), int(target.height)});
    const bool copy = same_layout(target.format, source.format), plain = !options.source_key && !options.target_key &&
                                                                         !options.mirror_x && !options.mirror_y;
    const bool blocky = block_format(source.format) || block_format(target.format);
    const bool whole_blocks = !((from.left | from.top | area.left | area.top) & 3);
    const bool moves = copy && plain && to.width() == from.width() && to.height() == from.height();
    if (blocky && !(moves && whole_blocks)) {
        if (area.empty()) return true;
        // DXT to a native 32-bit surface needs only one decoded 4x4
        // block at a time. Preserve the same alpha bits as the generic
        // same-layout copy, including clipped blocks and padded pitches.
        if (block_format(source.format) && bgra32(target.format) && (target.format.flags & Rgb) &&
            !(target.format.flags & (Luminance | ZBuffer | BumpDuDv)) && plain &&
            to.width() == from.width() && to.height() == from.height()) {
            const unsigned left = unsigned(from.left + area.left - to.left);
            const unsigned top = unsigned(from.top + area.top - to.top);
            const unsigned right = left + unsigned(area.width()), bottom = top + unsigned(area.height());
            for (unsigned y = top & ~3u; y < bottom; y += 4)
                for (unsigned x = left & ~3u; x < right; x += 4) {
                    const auto block = decode(source.bytes.data() + y / 4 * source.pitch + row_bytes(source.format, x),
                                              source.format.fourcc);
                    const auto start = std::max(x, left), count = std::min(x + 4, right) - start;
                    for (auto row = std::max(y, top); row < std::min(y + 4, bottom); ++row) {
                        auto* dst = target.bytes.data() + (unsigned(area.top) + row - top) * target.pitch;
                        std::memcpy(dst + (unsigned(area.left) + start - left) * 4,
                                    block.data() + (row - y) * 4 + (start - x), count * 4);
                    }
                }
            return true;
        }
        std::vector<std::byte> in, out;
        auto decoded = [](const Image& i, std::vector<std::byte>& bytes) {
            if (!block_format(i.format)) return i;
            const std::size_t pitch = std::size_t((i.width + 3) & ~3u) * 4;
            bytes.resize(pitch * ((i.height + 3) & ~3u));
            for (unsigned y = 0; y < i.height; y += 4)
                for (unsigned x = 0; x < i.width; x += 4) {
                    const auto block = decode(i.bytes.data() + y / 4 * i.pitch + row_bytes(i.format, x), i.format.fourcc);
                    for (unsigned r = 0; r < 4; ++r) std::memcpy(bytes.data() + (y + r) * pitch + x * 4, &block[r * 4], 16);
                }
            return Image{bytes, pitch, {32, Rgb | AlphaPixels, 0, 32, 0xff0000, 0xff00, 0xff, 0xff000000}, i.width, i.height, nullptr};
        };
        const auto pixels = decoded(target, out);
        if (!transfer(pixels, to, decoded(source, in), from, clip, options)) return false;
        if (!block_format(target.format)) return true;
        for (unsigned y = unsigned(area.top) & ~3u; y < unsigned(area.bottom); y += 4)
            for (unsigned x = unsigned(area.left) & ~3u; x < unsigned(area.right); x += 4) {
                Block block;
                for (unsigned r = 0; r < 4; ++r) std::memcpy(&block[r * 4], out.data() + (y + r) * pixels.pitch + x * 4, 16);
                encode(block, target.bytes.data() + y / 4 * target.pitch + row_bytes(target.format, x), target.format.fourcc);
            }
        return true;
    }
    if (blocky || (copy && (source.format.flags & FourCC))) {
        // Encoded pixels only move as they are, in whole groups.
        if (!moves) return false;
        if (area.empty()) return true;
        const auto x = unsigned(from.left + area.left - to.left), y = unsigned(from.top + area.top - to.top);
        const bool blocks = block_format(source.format), planar = !blocks && source.format.fourcc == yv12;
        if (planar && area != Rect{0, 0, int(target.width), int(target.height)}) return false;
        const unsigned step = blocks ? 4 : 1;
        const auto n = row_bytes(source.format, unsigned(area.width()));
        for (std::size_t row = 0; row < rows(source.format, unsigned(area.height())); ++row)
            std::memcpy(target.bytes.data() + (unsigned(area.top) / step + row) * target.pitch + row_bytes(target.format, unsigned(area.left)),
                        source.bytes.data() + (y / step + row) * source.pitch + row_bytes(source.format, x), n);
        return true;
    }
    const auto bits = target.format.bits;
    // Alpha that only the target stores is opaque.
    const Dword opaque = copy && bits == 32 && (target.format.flags & AlphaPixels) && !(source.format.flags & AlphaPixels) ? target.format.alpha : 0;
    const bool linear = !options.mirror_x && to.width() == from.width();
    const bool contiguous = linear && !options.source_key && !options.target_key;
    const bool expand = contiguous && rgb565(source.format) && (source.format.flags & Rgb) &&
                        bgra32(target.format) && (target.format.flags & Rgb) &&
                        (!(target.format.flags & AlphaPixels) || target.format.alpha == 0xff000000);
    if (contiguous && ((copy && !(bits & 7)) || expand)) {
        if (area.empty() || from.empty()) return true;
        const auto dx = std::size_t(area.left) * bits / 8;
        const auto sx = std::size_t(from.left + (area.left - to.left)) * source.format.bits / 8;
        const auto bytes = std::size_t(area.width()) * bits / 8;
        auto* out = target.bytes.data() + std::size_t(area.top) * target.pitch + dx;
        if (moves && !opaque && bytes == target.pitch && bytes == source.pitch) {
            const auto sy = from.top + (area.top - to.top);
            std::memcpy(out, source.bytes.data() + std::size_t(sy) * source.pitch + sx, bytes * area.height());
            return true;
        }
        for (int y = area.top; y < area.bottom; ++y) {
            auto offset = y - to.top;
            if (from.height() != to.height()) offset = int(std::int64_t(offset) * from.height() / to.height());
            if (options.mirror_y) offset = from.height() - 1 - offset;
            const auto* in = source.bytes.data() + std::size_t(from.top + offset) * source.pitch + sx;
            auto* row = out + std::size_t(y - area.top) * target.pitch;
            if (expand) expand_row<16>(in, row, unsigned(area.width()), target.format.flags & AlphaPixels ? 0xff000000 : 0);
            else if (opaque) expand_row<32>(in, row, unsigned(area.width()), opaque);
            else std::memcpy(row, in, bytes);
        }
        return true;
    }
    const Reader reader(source);
    const Writer writer(target.format);
    if (!copy && (!reader.valid() || !writer.valid())) return false;
    if (area.empty() || from.empty()) return true;

    std::vector<unsigned> columns;
    if (!linear) {
        columns.resize(std::size_t(area.width()));
        for (int x = area.left; x < area.right; ++x) {
            auto offset = int(std::int64_t(x - to.left) * from.width() / to.width());
            if (options.mirror_x) offset = from.width() - 1 - offset;
            columns[std::size_t(x - area.left)] = unsigned(from.left + offset);
        }
    }
    Colors table;
    const bool palette = !copy && (source.format.flags & indexed);
    if (palette) {
        for (Dword i = 0; i < 256; ++i) table[i] = writer.pixel(0xff000000 | (*source.colors)[i]);
    }
    for (int y = area.top; y < area.bottom; ++y) {
        auto offset = int(std::int64_t(y - to.top) * from.height() / to.height());
        if (options.mirror_y) offset = from.height() - 1 - offset;
        const auto sy = unsigned(from.top + offset);
        auto* out = target.bytes.data() + std::size_t(y) * target.pitch;
        const auto* in = source.bytes.data() + sy * source.pitch;
        for (int x = area.left; x < area.right; ++x) {
            const auto sx = linear ? unsigned(from.left + (x - to.left)) : columns[std::size_t(x - area.left)];
            const Dword raw = (copy || palette || options.source_key) && !(source.format.flags & FourCC) ? load(in, source.format.bits, sx) : 0;
            if (options.source_key && within(*options.source_key, raw, source.format)) continue;
            if (options.target_key && !within(*options.target_key, load(out, bits, unsigned(x)), target.format)) continue;
            store(out, bits, unsigned(x), copy ? raw | opaque : palette ? table[raw & 255] : writer.pixel(reader.color(sx, sy)));
        }
    }
    return true;
}

void fill(const Image& target, const Rect& area, Dword value) {
    if (area.empty()) return;
    const auto& f = target.format;
    if (f.flags & FourCC) {
        for (int y = area.top; y < area.bottom; ++y)
            for (int x = area.left / 2; x < (area.right + 1) / 2; ++x)
                std::memcpy(target.bytes.data() + std::size_t(y) * target.pitch + std::size_t(x) * 4, &value, 4);
        return;
    }
    auto* first = target.bytes.data() + std::size_t(area.top) * target.pitch;
    for (int x = area.left; x < area.right; ++x) store(first, f.bits, unsigned(x), value);
    if (f.bits & 7) {
        for (int y = area.top + 1; y < area.bottom; ++y)
            for (int x = area.left; x < area.right; ++x)
                store(target.bytes.data() + std::size_t(y) * target.pitch, f.bits, unsigned(x), value);
        return;
    }
    const auto start = std::size_t(area.left) * f.bits / 8, size = std::size_t(area.width()) * f.bits / 8;
    for (int y = area.top + 1; y < area.bottom; ++y)
        std::memcpy(target.bytes.data() + std::size_t(y) * target.pitch + start, first + start, size);
}

void to_bgra(const Image& source, const Rect& area, Dword* out) {
    if (area.empty()) return;
    const Reader reader(source);
    const auto& f = source.format;
    const bool direct = bgra32(f), expand = rgb565(f);
    for (int y = area.top; y < area.bottom; ++y) {
        const auto* row = source.bytes.data() + std::size_t(y) * source.pitch;
        if (direct || expand) {
            auto* dst = reinterpret_cast<std::byte*>(out);
            if (direct) expand_row<32>(row + std::size_t(area.left) * 4, dst, unsigned(area.width()), 0xff000000);
            else expand_row<16>(row + std::size_t(area.left) * 2, dst, unsigned(area.width()), 0xff000000);
            out += area.width();
        } else if (f.bits == 8 && (f.flags & indexed) && !(f.flags & FourCC)) {
            for (int x = area.left; x < area.right; ++x) *out++ = 0xff000000 | (*source.colors)[load(row, 8, unsigned(x))];
        } else for (int x = area.left; x < area.right; ++x) *out++ = 0xff000000 | reader.color(unsigned(x), unsigned(y));
    }
}

} // namespace transmute::win64::ddraw
