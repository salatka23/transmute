#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_core.hpp"

#include <ImageIO/ImageIO.h>
#include <zlib.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <numeric>

#include "win64/gui/image_io.hpp"

// Pixel formats, bitmaps, and the files GDI+ reads and writes.
//
// Formats: PNG (https://www.w3.org/TR/png-3/), GIF89a
// (https://www.w3.org/Graphics/GIF/spec-gif89a.txt), TIFF 6.0 with the Exif
// tags, and Windows bitmaps and icons as Microsoft Learn describes them.
// ImageIO decompresses PNG, JPEG and TIFF from memory.
namespace transmute::win64::gdip {

// -------------------------------------------------------- pixel formats

bool known_format(Word format) {
    switch (format) {
    case format_1bpp: case format_4bpp: case format_8bpp: case format_16gray: case format_16rgb555: case format_16rgb565:
    case format_16argb1555: case format_24rgb: case format_32rgb: case format_32argb: case format_32pargb:
    case format_48rgb: case format_64argb: case format_64pargb: case format_32cmyk: return true;
    default: return false;
    }
}
bool convertible(Word format) { return known_format(format) && format != format_16gray && format != format_32cmyk; }

Palette halftone_palette() {
    Palette p{4, {}}; // PaletteFlagsHalftone
    for (Word i = 0; i < 8; ++i) p.entries.push_back(0xff000000u | (i & 1 ? 0x800000 : 0) | (i & 2 ? 0x8000 : 0) | (i & 4 ? 0x80 : 0));
    p.entries.push_back(0xffc0c0c0u);
    for (Word i = 1; i < 8; ++i) p.entries.push_back(0xff000000u | (i & 1 ? 0xff0000 : 0) | (i & 2 ? 0xff00 : 0) | (i & 4 ? 0xff : 0));
    p.entries.resize(40);
    for (Word i = 0; i < 216; ++i) p.entries.push_back(0xff000000u | i / 36 * 51 << 16 | i / 6 % 6 * 51 << 8 | i % 6 * 51);
    return p;
}

Palette default_palette(Word format) {
    if (format == format_1bpp) return {2, {0xff000000u, 0xffffffffu}}; // PaletteFlagsGrayScale
    auto p = format == format_4bpp || format == format_8bpp ? halftone_palette() : Palette{};
    if (format == format_4bpp) p = {0, {p.entries.begin(), p.entries.begin() + 16}};
    return p;
}

unsigned nearest(const Palette& palette, Word argb) {
    unsigned best = 0, distance = ~0u;
    for (unsigned i = 0; i < palette.entries.size(); ++i) {
        const auto entry = palette.entries[i];
        if (entry == argb) return i;
        unsigned d = 0;
        for (unsigned shift = 0; shift < 32; shift += 8) {
            const int v = int(entry >> shift & 255) - int(argb >> shift & 255);
            d += unsigned(v * v);
        }
        if (d < distance) { distance = d; best = i; }
    }
    return best;
}

namespace {

// <zlib.h> defines deflateInit() as a macro for deflateInit_().
TM_FUNCTION(libz.1, crc32);
TM_FUNCTION(libz.1, deflateInit_);
TM_FUNCTION(libz.1, deflate);
TM_FUNCTION(libz.1, deflateEnd);

template<class T> T load(const Byte* p) { T v; std::memcpy(&v, p, sizeof(T)); return v; }
template<class T> void store(Byte* p, T v) { std::memcpy(p, &v, sizeof(T)); }

// The conversion GDI+ documents by its results: a 16.16 reciprocal, cut off.
Word straight(Word p) {
    static const auto reciprocal = [] {
        std::array<Word, 256> table{};
        for (Word a = 1; a < 256; ++a) table[a] = 0xff0000 / a;
        return table;
    }();
    const Word a = p >> 24;
    if (!a || a == 255) return p;
    const auto ch = [&](unsigned shift) { return std::min<Word>(255, (p >> shift & 255) * reciprocal[a] >> 16) << shift; };
    return a << 24 | ch(16) | ch(8) | ch(0);
}

// Sixteen-bit channels are linear light with 8192 as one.
constexpr double one = 8192;
Short linear(Word v) {
    static const auto table = [] {
        std::array<Short, 256> t{};
        for (int i = 0; i < 256; ++i) {
            const double s = i / 255.;
            t[std::size_t(i)] = Short(std::lround((s <= .04045 ? s / 12.92 : std::pow((s + .055) / 1.055, 2.4)) * one));
        }
        return t;
    }();
    return table[v & 255];
}
Word encoded(std::int16_t v) {
    const double s = std::clamp(v / one, 0., 1.);
    return Word(std::lround((s <= .0031308 ? s * 12.92 : 1.055 * std::pow(s, 1 / 2.4) - .055) * 255));
}
Word expand5(Word v) { return v << 3 | v >> 2; }

} // namespace

void read_pixels(const Byte* row, Word format, const Palette& palette, int x, std::span<Word> out) {
    const int depth = bits(format);
    const Byte* p = row + std::size_t(x) * std::size_t(depth) / 8;
    switch (format) {
    case format_32argb: std::memcpy(out.data(), p, out.size_bytes()); break;
    case format_32rgb: for (auto& v : out) { v = load<Word>(p) | 0xff000000u; p += 4; } break;
    case format_32pargb: for (auto& v : out) { v = straight(load<Word>(p)); p += 4; } break;
    case format_24rgb: for (auto& v : out) { v = 0xff000000u | Word(p[2]) << 16 | Word(p[1]) << 8 | p[0]; p += 3; } break;
    case format_16rgb565:
        for (auto& v : out) {
            const Word s = load<Short>(p), g = s >> 5 & 63;
            v = 0xff000000u | expand5(s >> 11) << 16 | (g << 2 | g >> 4) << 8 | expand5(s & 31);
            p += 2;
        }
        break;
    case format_16rgb555: case format_16argb1555:
        for (auto& v : out) {
            const Word s = load<Short>(p);
            v = (format == format_16rgb555 || s >> 15 ? 0xff000000u : 0) | expand5(s >> 10 & 31) << 16 | expand5(s >> 5 & 31) << 8 | expand5(s & 31);
            p += 2;
        }
        break;
    case format_48rgb: case format_64argb: case format_64pargb: {
        const bool alpha = format != format_48rgb;
        for (auto& v : out) {
            std::int16_t c[4]{0, 0, 0, std::int16_t(one)};
            std::memcpy(c, p, alpha ? 8 : 6);
            if (format == format_64pargb)
                for (int i = 0; i < 3; ++i) c[i] = c[3] > 0 ? std::int16_t(std::min(one, c[i] * one / c[3])) : std::int16_t(0);
            v = Word(std::lround(std::clamp(c[3] / one, 0., 1.) * 255)) << 24 | encoded(c[2]) << 16 | encoded(c[1]) << 8 | encoded(c[0]);
            p += alpha ? 8 : 6;
        }
        break;
    }
    case format_16gray: for (auto& v : out) { v = 0xff000000u | Word(p[1]) * 0x10101u; p += 2; } break;
    case format_32cmyk:
        for (auto& v : out) {
            const auto ink = [&](int i) { return Word(255 - p[i]) * (255u - p[3]) / 255; };
            v = 0xff000000u | ink(0) << 16 | ink(1) << 8 | ink(2);
            p += 4;
        }
        break;
    default:
        for (auto& v : out) {
            const unsigned index = unsigned(row[std::size_t(x) * std::size_t(depth) / 8] >> (8 - depth - x * depth % 8)) & ((1u << depth) - 1);
            v = index < palette.entries.size() ? palette.entries[index] : 0xff000000u;
            ++x;
        }
    }
}

void write_pixels(Byte* row, Word format, const Palette& palette, int x, std::span<const Word> in) {
    const int depth = bits(format);
    Byte* p = row + std::size_t(x) * std::size_t(depth) / 8;
    switch (format) {
    case format_32argb: case format_32rgb: std::memcpy(p, in.data(), in.size_bytes()); break;
    case format_32pargb: for (const auto v : in) { store(p, premultiply(v)); p += 4; } break;
    case format_24rgb: for (const auto v : in) { p[0] = Byte(v); p[1] = Byte(v >> 8); p[2] = Byte(v >> 16); p += 3; } break;
    case format_16rgb565: for (const auto v : in) { store(p, Short((v >> 8 & 0xf800) | (v >> 5 & 0x7e0) | (v >> 3 & 31))); p += 2; } break;
    case format_16rgb555: case format_16argb1555:
        for (const auto v : in) {
            store(p, Short((format == format_16argb1555 && v >> 31 ? 0x8000 : 0) | (v >> 9 & 0x7c00) | (v >> 6 & 0x3e0) | (v >> 3 & 31)));
            p += 2;
        }
        break;
    case format_48rgb: case format_64argb: case format_64pargb: {
        const bool alpha = format != format_48rgb;
        for (const auto v : in) {
            Short c[4]{linear(v), linear(v >> 8), linear(v >> 16), Short(std::lround((v >> 24) * one / 255))};
            if (format == format_64pargb) for (int i = 0; i < 3; ++i) c[i] = Short(c[i] * c[3] / int(one));
            std::memcpy(p, c, alpha ? 8 : 6);
            p += alpha ? 8 : 6;
        }
        break;
    }
    default: {
        if (!indexed(format)) throw Failure{InvalidParameter};
        Word last = 0;
        unsigned index = nearest(palette, last);
        for (const auto v : in) {
            if (v != last) {
                last = v;
                // Two colours split at half brightness, a little below for GDI+.
                index = depth == 1 && palette.entries.size() == 2 && palette.entries[0] == 0xff000000u && palette.entries[1] == 0xffffffffu
                      ? unsigned((v >> 16 & 255) + (v >> 8 & 255) + (v & 255) > 0x17d) : nearest(palette, v);
            }
            const int shift = 8 - depth - x * depth % 8;
            auto& b = row[std::size_t(x) * std::size_t(depth) / 8];
            b = Byte((b & ~(((1u << depth) - 1) << shift)) | index << shift);
            ++x;
        }
    }
    }
}

// --------------------------------------------------------------- images

void check_size(std::int64_t w, std::int64_t h) {
    require(w > 0 && h > 0 && w <= 0x7ffffff && h <= 0x7ffffff);
    require(w * h <= std::int64_t(1) << 29, OutOfMemory);
}

Image::Image(int w, int h, Word f) : width(w), height(h), format(f) {
    check_size(w, h);
    require(known_format(f));
    stride = std::ptrdiff_t(stride_of(w, f));
    pixels.resize(std::size_t(stride) * std::size_t(h));
    palette = default_palette(f);
    if (has_alpha(f) || indexed(f)) flags = 2; // ImageFlagsHasAlpha
}

void Image::read_row(int y, Byte* to, std::size_t from, std::size_t count) const {
    if (external) memory->read(external + Va(std::int64_t(y) * stride) + from, to, count);
    else std::memcpy(to, &pixels[std::size_t(y) * std::size_t(stride) + from], count);
}

void Image::write_row(int y, const Byte* data, std::size_t from, std::size_t count) {
    if (external) memory->write(external + Va(std::int64_t(y) * stride) + from, data, count);
    else std::memcpy(&pixels[std::size_t(y) * std::size_t(stride) + from], data, count);
}

namespace {
// The whole bytes that hold a run of pixels.
struct Run {
    std::size_t from, count;
    int inside;             // pixels before the run in its first byte
    Run(int x, std::size_t n, Word format) {
        const auto depth = std::size_t(bits(format));
        from = std::size_t(x) * depth / 8;
        count = (( std::size_t(x) + n) * depth + 7) / 8 - from;
        inside = depth < 8 ? int(std::size_t(x) % (8 / depth)) : 0;
    }
};
}

void Image::read(int x, int y, std::span<Word> out) const {
    const Run run(x, out.size(), format);
    if (!external) return read_pixels(&pixels[std::size_t(y) * std::size_t(stride) + run.from], format, palette, run.inside, out);
    std::vector<Byte> line(run.count);
    read_row(y, line.data(), run.from, run.count);
    read_pixels(line.data(), format, palette, run.inside, out);
}

void Image::write(int x, int y, std::span<const Word> in) {
    const Run run(x, in.size(), format);
    if (!external) return write_pixels(&pixels[std::size_t(y) * std::size_t(stride) + run.from], format, palette, run.inside, in);
    std::vector<Byte> line(run.count);
    if (bits(format) < 8) read_row(y, line.data(), run.from, run.count);
    write_pixels(line.data(), format, palette, run.inside, in);
    write_row(y, line.data(), run.from, run.count);
}

std::vector<Word> Image::read_all() const {
    std::vector<Word> out(std::size_t(width) * std::size_t(height));
    for (int y = 0; y < height; ++y) read(0, y, {&out[std::size_t(y) * std::size_t(width)], std::size_t(width)});
    return out;
}

std::shared_ptr<Image> Image::copy(RectI area, Word to) const {
    require(area.w > 0 && area.h > 0 && area.x >= 0 && area.y >= 0 && area.w <= width - area.x && area.h <= height - area.y);
    auto out = std::make_shared<Image>(area.w, area.h, to);
    out->dpi_x = dpi_x;
    out->dpi_y = dpi_y;
    if (to == format || (indexed(to) && indexed(format) && bits(to) >= bits(format))) out->palette = palette;
    if (to == format) {
        out->flags = flags;
        out->raw = raw;
        out->properties = properties;
        const auto depth = std::size_t(bits(format));
        if (std::size_t(area.x) * depth % 8 == 0) {
            for (int y = 0; y < area.h; ++y)
                read_row(area.y + y, &out->pixels[std::size_t(y) * std::size_t(out->stride)], std::size_t(area.x) * depth / 8, row_bytes(area.w, format));
            return out;
        }
    }
    require(convertible(to) && (convertible(format) || format == to));
    std::vector<Word> row(std::size_t(area.w));
    for (int y = 0; y < area.h; ++y) {
        read(area.x, area.y + y, row);
        out->write(0, y, row);
    }
    return out;
}

void Image::select(std::size_t index) {
    if (!frames || index == frame) return;
    std::shared_ptr<Image> next;
    {
        std::lock_guard guard(frames->mutex);
        next = frames->make(index);
    }
    width = next->width;
    height = next->height;
    format = next->format;
    stride = next->stride;
    pixels = std::move(next->pixels);
    external = 0;
    hold.reset();
    palette = std::move(next->palette);
    dpi_x = next->dpi_x;
    dpi_y = next->dpi_y;
    if (!frames->timed) properties = std::move(next->properties);
    frame = index;
}

void Image::turn(int kind) {
    const int quarter = kind & 3, w = width, h = height; // clockwise quarters, then a mirror
    const bool across = quarter & 1;
    Image out(across ? h : w, across ? w : h, format);
    out.palette = palette;
    const auto depth = std::size_t(bits(format)), unit = depth / 8;
    std::vector<Byte> row(row_bytes(w, format));
    for (int y = 0; y < h; ++y) {
        read_row(y, row.data(), 0, row.size());
        for (int x = 0; x < w; ++x) {
            int nx = x, ny = y;
            if (quarter == 1) { nx = h - 1 - y; ny = x; }
            else if (quarter == 2) { nx = w - 1 - x; ny = h - 1 - y; }
            else if (quarter == 3) { nx = y; ny = w - 1 - x; }
            if (kind & 4) nx = out.width - 1 - nx;
            auto* line = &out.pixels[std::size_t(ny) * std::size_t(out.stride)];
            if (unit) std::memcpy(line + std::size_t(nx) * unit, &row[std::size_t(x) * unit], unit);
            else {
                const auto bit = std::size_t(x) * depth, at = std::size_t(nx) * depth;
                const unsigned v = unsigned(row[bit / 8] >> (8 - depth - bit % 8)) & ((1u << depth) - 1);
                line[at / 8] = Byte(line[at / 8] | v << (8 - depth - at % 8));
            }
        }
    }
    width = out.width;
    height = out.height;
    stride = out.stride;
    pixels = std::move(out.pixels);
    external = 0;
    hold.reset();
    if (across) std::swap(dpi_x, dpi_y);
    frames.reset();
    frame = 0;
    raw = raw_memory;
}

// Colours by median cut over a histogram of five bits a channel.
Palette optimal_palette(const Image& image, unsigned count) {
    struct Cell { int rgb[3]; std::array<std::uint64_t, 4> sum; };
    std::vector<std::uint16_t> index(32768, 0xffff);
    std::vector<Cell> buckets;
    std::vector<Word> row(std::size_t(image.width));
    for (int y = 0; y < image.height; ++y) {
        image.read(0, y, row);
        for (const auto v : row) {
            if (!(v >> 24)) continue;
            const Word key = (v >> 9 & 0x7c00) | (v >> 6 & 0x3e0) | (v >> 3 & 31);
            auto& slot = index[key];
            if (slot == 0xffff) {
                slot = std::uint16_t(buckets.size());
                buckets.push_back({{int(key >> 10), int(key >> 5 & 31), int(key & 31)}, {}});
            }
            auto& c = buckets[slot].sum;
            c[0] += v >> 16 & 255;
            c[1] += v >> 8 & 255;
            c[2] += v & 255;
            ++c[3];
        }
    }
    std::vector<Cell> all;
    all.reserve(buckets.size());
    for (Word key = 0; key < 32768; ++key)
        if (index[key] != 0xffff) all.push_back(buckets[index[key]]);
    std::vector<std::uint16_t>().swap(index);
    std::vector<Cell>().swap(buckets);
    struct Box { std::size_t first, last; int axis, span; std::uint64_t weight; };
    const auto box = [&](std::size_t first, std::size_t last) {
        Box b{first, last, 0, 0, 0};
        for (int axis = 0; axis < 3; ++axis) {
            const auto [low, high] = std::minmax_element(all.begin() + long(first), all.begin() + long(last), [&](const Cell& a, const Cell& c) { return a.rgb[axis] < c.rgb[axis]; });
            if (high->rgb[axis] - low->rgb[axis] > b.span) { b.span = high->rgb[axis] - low->rgb[axis]; b.axis = axis; }
        }
        for (auto i = first; i < last; ++i) b.weight += all[i].sum[3];
        return b;
    };
    std::vector<Box> boxes;
    if (!all.empty()) boxes.push_back(box(0, all.size()));
    while (boxes.size() < count) {
        const auto widest = std::ranges::max_element(boxes, {}, [](const Box& b) { return double(b.span) * std::sqrt(double(b.weight)); });
        if (widest == boxes.end() || !widest->span) break;
        const auto b = *widest;
        std::sort(all.begin() + long(b.first), all.begin() + long(b.last), [&](const Cell& a, const Cell& c) { return a.rgb[b.axis] < c.rgb[b.axis]; });
        std::uint64_t half = 0;
        auto cut = b.first;
        while (cut + 1 < b.last && (half += all[cut].sum[3]) * 2 < b.weight) ++cut;
        cut = std::clamp(cut, b.first + 1, b.last - 1);
        *widest = box(b.first, cut);
        boxes.push_back(box(cut, b.last));
    }
    Palette out;
    for (const auto& b : boxes) {
        std::uint64_t sum[4]{};
        for (auto i = b.first; i < b.last; ++i) for (int k = 0; k < 4; ++k) sum[k] += all[i].sum[std::size_t(k)];
        out.entries.push_back(0xff000000u | Word(sum[0] / sum[3]) << 16 | Word(sum[1] / sum[3]) << 8 | Word(sum[2] / sum[3]));
    }
    out.entries.resize(std::max<std::size_t>(out.entries.size(), 2), 0xff000000u);
    return out;
}

// ----------------------------------------------------------- adjustments

Word Adjustment::operator()(Word argb) const {
    for (const auto& [from, to] : remap) if (argb == from) { argb = to; break; }
    if (matrix) {
        const Word r = argb >> 16 & 255, g = argb >> 8 & 255, b = argb & 255;
        const bool gray = r == g && g == b;
        if (!(gray && matrix_flags == 1)) { // ColorMatrixFlagsSkipGrays
            const auto& m = gray && matrix_flags == 2 && grays ? *grays : *matrix;
            const float in[4]{float(r), float(g), float(b), float(argb >> 24)};
            Word out = 0;
            constexpr unsigned shifts[4]{16, 8, 0, 24};
            for (std::size_t j = 0; j < 4; ++j) {
                float v = m[20 + j] * 255;
                for (std::size_t i = 0; i < 4; ++i) v += in[i] * m[i * 5 + j];
                out |= Word(std::lround(std::clamp(v, 0.f, 255.f))) << shifts[j];
            }
            argb = out;
        }
    }
    if (gamma || threshold) {
        for (unsigned shift = 0; shift < 24; shift += 8) {
            float v = float(argb >> shift & 255) / 255;
            if (gamma) v = std::pow(v, *gamma);
            if (threshold) v = v > *threshold ? 1.f : 0.f;
            argb = (argb & ~(255u << shift)) | Word(std::lround(v * 255)) << shift;
        }
    }
    if (key) {
        bool inside = true;
        for (unsigned shift = 0; shift < 24; shift += 8)
            inside &= (argb >> shift & 255) >= (key->first >> shift & 255) && (argb >> shift & 255) <= (key->second >> shift & 255);
        if (inside) return 0;
    }
    return argb;
}

// ------------------------------------------------------------- reading

namespace {

using Bytes = std::span<const Byte>;
constexpr Word from_file = 0x10000, real_size = 0x2000, real_dpi = 0x1000, color_rgb = 0x10, color_gray = 0x40, alpha_flag = 2;

Bytes part(Bytes data, std::size_t at, std::size_t n) {
    require(at <= data.size() && n <= data.size() - at, OutOfMemory);
    return data.subspan(at, n);
}

struct Stream { // a cursor that never leaves its data
    Bytes data;
    std::size_t at{};
    bool big{};
    template<class T> T get() {
        auto b = part(data, at, sizeof(T));
        at += sizeof(T);
        T v = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) v = T(std::uint64_t(v) | std::uint64_t(b[i]) << 8 * (big ? sizeof(T) - 1 - i : i));
        return v;
    }
};

Property property(Word id, Short type, std::vector<Byte> value) { return {id, type, std::move(value)}; }
template<class T> std::vector<Byte> bytes_of(T v) {
    std::vector<Byte> out(sizeof(T));
    std::memcpy(out.data(), &v, sizeof(T));
    return out;
}

// Pixels as straight colours. An embedded profile is not applied: GDI+ does
// that only when asked to.
std::vector<Word> raster(CGImageRef image) {
    const auto w = CGImageGetWidth(image), h = CGImageGetHeight(image);
    check_size(std::int64_t(w), std::int64_t(h));
    std::vector<Word> out(w * h);
    const auto space = CGImageGetColorSpace(image);
    const auto model = space ? CGColorSpaceGetModel(space) : kCGColorSpaceModelUnknown;
    const auto depth = CGImageGetBitsPerPixel(image), pitch = CGImageGetBytesPerRow(image);
    const auto alpha = CGImageGetAlphaInfo(image);
    const auto order = CGImageGetBitmapInfo(image) & kCGBitmapByteOrderMask;
    const bool simple = CGImageGetBitsPerComponent(image) == 8 && !CGImageGetDecode(image) &&
        (order == kCGBitmapByteOrderDefault || order == kCGBitmapByteOrder32Big || (depth == 32 && order == kCGBitmapByteOrder32Little)) &&
        ((model == kCGColorSpaceModelRGB && ((depth == 24 && alpha == kCGImageAlphaNone) || (depth == 32 && alpha != kCGImageAlphaPremultipliedLast &&
          alpha != kCGImageAlphaPremultipliedFirst && alpha != kCGImageAlphaNone))) ||
         (model == kCGColorSpaceModelMonochrome && depth == 8 && alpha == kCGImageAlphaNone));
    if (simple) {
        Ref<CFDataRef> data(CGDataProviderCopyData(CGImageGetDataProvider(image)));
        if (data && std::size_t(CFDataGetLength(data.get())) >= pitch * (h - 1) + w * depth / 8) {
            const auto* base = CFDataGetBytePtr(data.get());
            const bool little = order == kCGBitmapByteOrder32Little;
            const bool first = alpha == kCGImageAlphaFirst || alpha == kCGImageAlphaNoneSkipFirst;
            const bool opaque = alpha == kCGImageAlphaNone || alpha == kCGImageAlphaNoneSkipFirst || alpha == kCGImageAlphaNoneSkipLast;
            for (std::size_t y = 0; y < h; ++y)
                for (std::size_t x = 0; x < w; ++x) {
                    const auto* p = base + y * pitch + x * depth / 8;
                    if (depth == 8) { out[y * w + x] = 0xff000000u | p[0] * 0x10101u; continue; }
                    const auto ch = [&](unsigned i) { return Word(p[little ? 3 - i : i]); };
                    const unsigned c = first && depth == 32;
                    out[y * w + x] = (opaque ? 255u : ch(first ? 0 : 3)) << 24 | ch(c) << 16 | ch(c + 1) << 8 | ch(c + 2);
                }
            return out;
        }
    }
    Ref<CGColorSpaceRef> srgb(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
    Ref<CGImageRef> plain(model == kCGColorSpaceModelRGB ? CGImageCreateCopyWithColorSpace(image, srgb.get()) : nullptr);
    Ref<CGContextRef> ctx(CGBitmapContextCreate(out.data(), w, h, 8, w * 4, srgb.get(),
        CGBitmapInfo(kCGImageAlphaPremultipliedFirst) | CGBitmapInfo(kCGBitmapByteOrder32Little)));
    require(bool(ctx), OutOfMemory);
    CGContextSetBlendMode(ctx.get(), kCGBlendModeCopy);
    CGContextDrawImage(ctx.get(), CGRectMake(0, 0, double(w), double(h)), plain ? plain.get() : image);
    CGContextFlush(ctx.get());
    for (auto& v : out) v = unpremultiply(v);
    return out;
}

Ref<CGImageSourceRef> source(Bytes data) {
    Ref<CFDataRef> bytes(CFDataCreate(nullptr, data.data(), CFIndex(data.size())));
    return Ref<CGImageSourceRef>(CGImageSourceCreateWithData(bytes.get(), nullptr));
}

std::pair<int, int> fill(std::shared_ptr<Image>& image, CGImageSourceRef from, std::size_t index, Word format, Palette palette = {}) {
    Ref<CGImageRef> picture(CGImageSourceCreateImageAtIndex(from, index, nullptr));
    require(bool(picture), UnknownImageFormat);
    const auto pixels = raster(picture.get());
    const int w = int(CGImageGetWidth(picture.get())), h = int(CGImageGetHeight(picture.get()));
    image = std::make_shared<Image>(w, h, format);
    if (!palette.entries.empty()) image->palette = std::move(palette);
    for (int y = 0; y < h; ++y) image->write(0, y, {&pixels[std::size_t(y) * std::size_t(w)], std::size_t(w)});
    return {w, h};
}

Palette grays(Word count) {
    Palette p{2, {}}; // PaletteFlagsGrayScale
    for (Word i = 0; i < count; ++i) p.entries.push_back(0xff000000u | i * 255 / (count - 1) * 0x10101u);
    return p;
}

// ---- PNG

Word chunk_sum(Bytes data) { return Word(crc32(0, data.data(), uInt(data.size()))); }

void put_chunk(std::vector<Byte>& out, const char* name, Bytes data) {
    const auto big = [&](Word v) { for (int s = 24; s >= 0; s -= 8) out.push_back(Byte(v >> s)); };
    big(Word(data.size()));
    const auto at = out.size();
    out.insert(out.end(), name, name + 4);
    out.insert(out.end(), data.begin(), data.end());
    big(chunk_sum(Bytes(out).subspan(at)));
}

constexpr Byte png_mark[]{137, 80, 78, 71, 13, 10, 26, 10};

std::shared_ptr<Image> decode_png(Bytes data) {
    Stream in{data, 8, true};
    std::vector<Byte> clean(png_mark, png_mark + 8);
    Bytes header, colors, clear;
    std::vector<Property> found, texts;
    Word unit_x = 0, unit_y = 0;
    bool real = false;
    constexpr std::pair<std::string_view, Word> keywords[]{
        {"Author", 0x13b}, {"Comment", 0x9286}, {"Copyright", 0x8298}, {"Description", 0x10e},
        {"Software", 0x131}, {"Source", 0x110}, {"Title", 0x320}};
    while (in.at < data.size()) {
        const auto size = in.get<Word>();
        if (size > data.size() - in.at) break;
        const std::string name(reinterpret_cast<const char*>(part(data, in.at, 4).data()), 4);
        const auto body = part(data, in.at + 4, size);
        in.at += size + 8;
        if (name == "IHDR") header = body;
        else if (name == "PLTE") colors = body;
        else if (name == "tRNS") clear = body;
        else if (name == "pHYs" && size == 9) {
            Stream s{body, 0, true};
            const auto x = s.get<Word>(), y = s.get<Word>();
            if (body[8] == 1) { unit_x = x; unit_y = y; real = x && y; }
        } else if (name == "tIME" && size == 7) {
            char text[32];
            std::snprintf(text, sizeof text, "%04d:%02d:%02d %02d:%02d:%02d", body[0] << 8 | body[1], body[2], body[3], body[4], body[5], body[6]);
            found.push_back(property(0x132, 2, {text, text + 20}));
        } else if (name == "hIST") {
            std::vector<Byte> v(body.begin(), body.end());
            for (std::size_t i = 0; i + 1 < v.size(); i += 2) std::swap(v[i], v[i + 1]);
            found.push_back(property(0x5113, 3, std::move(v)));
        } else if (name == "gAMA" && size == 4) {
            const Word pair[2]{100000, Stream{body, 0, true}.get<Word>()};
            const auto* b = reinterpret_cast<const Byte*>(pair);
            found.push_back(property(0x301, 5, {b, b + 8}));
        } else if (name == "tEXt") {
            const auto end = std::ranges::find(body, Byte{});
            const std::string_view label(reinterpret_cast<const char*>(body.data()), std::size_t(end - body.begin()));
            const auto key = std::ranges::lower_bound(keywords, label, {}, &std::pair<std::string_view, Word>::first);
            if (key != std::end(keywords) && key->first == label && end != body.end()) {
                std::vector<Byte> v(end + 1, body.end());
                v.push_back(0);
                texts.push_back(property(key->second, 2, std::move(v)));
            }
        }
        // Other chunks do not change the pixels as GDI+ gives them.
        if (name == "IHDR" || name == "PLTE" || name == "tRNS" || name == "IDAT" || name == "IEND") put_chunk(clean, name.c_str(), body);
        if (name == "IEND") break;
    }
    require(header.size() == 13, UnknownImageFormat);
    const int depth = header[8], kind = header[9];
    Word format = format_32argb;
    Palette palette;
    if (kind == 3) {
        require(!colors.empty(), UnknownImageFormat);
        if (clear.empty() && depth != 2) format = depth == 1 ? format_1bpp : depth == 4 ? format_4bpp : format_8bpp;
        for (std::size_t i = 0; i + 2 < colors.size(); i += 3)
            palette.entries.push_back(0xff000000u | Word(colors[i]) << 16 | Word(colors[i + 1]) << 8 | colors[i + 2]);
    } else if (kind == 0 && depth == 1 && clear.empty()) { format = format_1bpp; palette = grays(2); }
    else if (kind == 2 && depth == 8 && clear.empty()) format = format_24rgb;
    const auto from = source(clean);
    require(bool(from), UnknownImageFormat);
    std::shared_ptr<Image> image;
    fill(image, from.get(), 0, format, std::move(palette));
    const bool gray = (kind == 0 || kind == 4) && format != format_1bpp && clear.empty();
    image->raw = raw_png;
    image->flags = from_file | real_size | (real ? real_dpi : 0) | (gray ? color_gray : color_rgb) | (has_alpha(format) ? alpha_flag : 0);
    if (real) { image->dpi_x = unit_x * .0254; image->dpi_y = unit_y * .0254; }
    image->properties = std::move(texts);
    image->properties.insert(image->properties.end(), found.begin(), found.end());
    image->properties.push_back(property(0x5110, 1, {1}));
    image->properties.push_back(property(0x5111, 4, bytes_of(unit_x)));
    image->properties.push_back(property(0x5112, 4, bytes_of(unit_y)));
    return image;
}

// ---- TIFF, and the Exif data of a JPEG file

struct Directory { std::vector<Property> tags; std::size_t next{}; };

Directory read_directory(Bytes data, std::size_t at, bool big, int depth = 0) {
    static constexpr Byte sizes[]{0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8};
    static constexpr Byte swaps[]{0, 1, 1, 2, 4, 4, 1, 1, 2, 4, 4, 4, 8};
    Directory out;
    Stream in{data, at, big};
    const auto count = in.get<Short>();
    for (unsigned i = 0; i < count; ++i) {
        const auto id = in.get<Short>(), type = in.get<Short>();
        const auto n = in.get<Word>();
        const auto value_at = in.at;
        const auto direct = in.get<Word>();
        if (!type || type >= sizeof sizes) continue;
        const std::uint64_t size = std::uint64_t(n) * sizes[type];
        const std::size_t where = size <= 4 ? value_at : direct;
        if (where > data.size() || size > data.size() - where) continue;
        if ((id == 0x8769 || id == 0x8825) && depth < 2) { // the Exif and GPS directories
            try {
                auto inner = read_directory(data, direct, big, depth + 1);
                out.tags.insert(out.tags.end(), std::make_move_iterator(inner.tags.begin()), std::make_move_iterator(inner.tags.end()));
            } catch (const Failure&) {}
            continue;
        }
        std::vector<Byte> value(data.begin() + long(where), data.begin() + long(where + size));
        if (big) for (std::size_t k = 0; k + swaps[type] <= value.size(); k += swaps[type]) std::reverse(value.begin() + long(k), value.begin() + long(k + swaps[type]));
        out.tags.push_back(property(id, type, std::move(value)));
    }
    out.next = in.get<Word>();
    return out;
}

bool tiff_header(Bytes data, bool& big, std::size_t& first) {
    if (data.size() < 8) return false;
    big = data[0] == 'M' && data[1] == 'M';
    if (!big && !(data[0] == 'I' && data[1] == 'I')) return false;
    Stream in{data, 2, big};
    if (in.get<Short>() != 42) return false;
    first = in.get<Word>();
    return true;
}

double number(const std::vector<Property>& tags, Word id, double absent, std::size_t index = 0) {
    for (const auto& t : tags) {
        if (t.id != id) continue;
        const std::size_t unit = t.type == 3 ? 2 : t.type == 4 ? 4 : t.type == 5 ? 8 : 1;
        if (t.value.size() < unit * (index + 1)) return absent;
        const auto* p = &t.value[index * unit];
        if (t.type == 3) return load<Short>(p);
        if (t.type == 4) return load<Word>(p);
        if (t.type == 5) return load<Word>(p + 4) ? double(load<Word>(p)) / load<Word>(p + 4) : absent;
        return *p;
    }
    return absent;
}

void set_resolution(Image& image, const std::vector<Property>& tags) {
    const double scale = number(tags, 0x128, 2) == 3 ? 2.54 : 1;
    const double x = number(tags, 0x11a, 0) * scale, y = number(tags, 0x11b, 0) * scale;
    if (x > 0 && y > 0) { image.dpi_x = x; image.dpi_y = y; image.flags |= real_dpi; }
}

struct TiffPages final : Frames {
    std::vector<Byte> data;
    Ref<CGImageSourceRef> from;
    bool big{};
    std::vector<std::size_t> pages;

    std::shared_ptr<Image> make(std::size_t index) override {
        auto tags = read_directory(data, pages.at(index), big).tags;
        const int samples = int(number(tags, 0x115, 1)), depth = int(number(tags, 0x102, 1)), kind = int(number(tags, 0x106, 1));
        Word format = samples >= 4 && kind == 2 ? format_32argb : format_24rgb;
        Palette palette;
        if (kind == 2 && depth == 16) format = format_48rgb;
        else if (samples == 1 && kind <= 1) {
            format = depth == 1 ? format_1bpp : depth <= 8 ? format_8bpp : format_32argb;
            if (depth <= 8) palette = grays(depth == 1 ? 2 : 256);
        } else if (kind == 3 && depth <= 8) {
            format = depth == 1 ? format_1bpp : depth <= 4 ? format_4bpp : format_8bpp;
            const std::size_t count = std::size_t(1) << depth;
            for (std::size_t i = 0; i < count; ++i) {
                const auto ch = [&](std::size_t plane) { return Word(number(tags, 0x140, 0, plane * count + i)) >> 8; };
                palette.entries.push_back(0xff000000u | ch(0) << 16 | ch(1) << 8 | ch(2));
            }
        }
        require(kind != 5 || depth == 8, UnknownImageFormat); // CMYK
        std::shared_ptr<Image> image;
        fill(image, from.get(), index, format, std::move(palette));
        image->raw = raw_tiff;
        image->flags = from_file | real_size | (kind <= 1 ? color_gray : color_rgb) | (has_alpha(format) ? alpha_flag : 0);
        set_resolution(*image, tags);
        image->properties = std::move(tags);
        return image;
    }
};

std::shared_ptr<Image> decode_tiff(Bytes data, bool big, std::size_t first) {
    auto pages = std::make_shared<TiffPages>();
    pages->data.assign(data.begin(), data.end());
    pages->big = big;
    pages->from = source(data);
    require(bool(pages->from), UnknownImageFormat);
    for (auto at = first; at && pages->pages.size() < 65536 && std::ranges::find(pages->pages, at) == pages->pages.end();) {
        const auto next = read_directory(data, at, big).next;
        pages->pages.push_back(at);
        at = next;
    }
    pages->count = std::min(pages->pages.size(), CGImageSourceGetCount(pages->from.get()));
    require(pages->count, UnknownImageFormat);
    auto image = pages->make(0);
    image->frames = pages;
    return image;
}

// ---- JPEG

std::shared_ptr<Image> decode_jpeg(Bytes data) {
    std::vector<Property> exif, tables;
    int components = 3;
    double x = 0, y = 0;
    Stream in{data, 2, true};
    while (in.at + 4 <= data.size()) {
        if (in.get<Byte>() != 0xff) continue;
        const auto marker = in.get<Byte>();
        if (marker == 0xff) { --in.at; continue; }
        if (marker == 0xda || marker == 0xd9) break;
        if (marker < 0xc0 || (marker >= 0xd0 && marker <= 0xd8)) continue;
        const std::size_t size = in.get<Short>();
        if (size < 2 || size - 2 > data.size() - in.at) break;
        const auto body = part(data, in.at, size - 2);
        in.at += size - 2;
        const auto starts = [&](const char* text, std::size_t n) { return body.size() > n && !std::memcmp(body.data(), text, n); };
        if (marker == 0xe0 && starts("JFIF", 5) && body.size() >= 12) {
            const double scale = body[7] == 1 ? 1 : body[7] == 2 ? 2.54 : 0;
            x = (body[8] << 8 | body[9]) * scale;
            y = (body[10] << 8 | body[11]) * scale;
        } else if (marker == 0xe1 && starts("Exif\0", 6)) {
            bool big;
            std::size_t first;
            try { if (tiff_header(body.subspan(6), big, first)) exif = read_directory(body.subspan(6), first, big).tags; } catch (const Failure&) {}
        } else if (marker == 0xfe) {
            std::vector<Byte> text(body.begin(), body.end());
            text.push_back(0);
            exif.push_back(property(0x9286, 2, std::move(text)));
        } else if (marker == 0xdb) {
            for (std::size_t at = 0; at < body.size();) {
                const bool wide = body[at] >> 4;
                const Word id = body[at] & 15;
                ++at;
                if (body.size() - at < (wide ? 128u : 64u)) break;
                std::vector<Byte> table(128);
                static constexpr Byte zigzag[]{0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
                    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
                for (std::size_t i = 0; i < 64; ++i)
                    store(&table[zigzag[i] * 2u], Short(wide ? body[at + i * 2] << 8 | body[at + i * 2 + 1] : body[at + i]));
                at += wide ? 128 : 64;
                if (id < 2) tables.push_back(property(0x5090 + id, 3, std::move(table)));
            }
        } else if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc && body.size() > 5) components = body[5];
    }
    const auto from = source(data);
    require(bool(from) && CGImageSourceGetCount(from.get()), UnknownImageFormat);
    std::shared_ptr<Image> image;
    fill(image, from.get(), 0, components == 1 ? format_8bpp : format_24rgb, components == 1 ? grays(256) : Palette{});
    image->raw = raw_jpeg;
    image->flags = from_file | real_size | (components == 1 ? color_gray : components == 4 ? 0x20u : 0x80u);
    set_resolution(*image, exif);
    if (x > 0 && y > 0) { image->dpi_x = x; image->dpi_y = y; image->flags |= real_dpi; }
    image->properties = std::move(exif);
    image->properties.insert(image->properties.end(), tables.begin(), tables.end());
    return image;
}

// ---- GIF

struct Gif final : Frames {
    struct Frame { int x, y, w, h; bool interlaced; std::vector<Word> colors; std::size_t data; Word delay{}; int disposal{}, clear{-1}; };
    std::vector<Byte> data;
    int width{}, height{};
    std::vector<Word> colors;
    std::vector<Frame> list;
    std::vector<Property> properties;
    // The picture before `done` frames are drawn, for frames in order.
    std::size_t done{};
    std::vector<Word> canvas;

    explicit Gif(Bytes bytes) : data(bytes.begin(), bytes.end()) {
        timed = true;
        Stream in{data, 6};
        width = in.get<Short>();
        height = in.get<Short>();
        const auto packed = in.get<Byte>(), background = in.get<Byte>();
        in.get<Byte>();
        const auto table = [&](Byte bits) {
            std::vector<Word> out(std::size_t(2) << (bits & 7));
            for (auto& v : out) {
                const auto c = part(data, in.at, 3);
                in.at += 3;
                v = 0xff000000u | Word(c[0]) << 16 | Word(c[1]) << 8 | c[2];
            }
            return out;
        };
        if (packed & 0x80) colors = table(packed);
        Word delay = 0;
        int disposal = 0, clear = -1;
        std::vector<Byte> comment;
        Short loops = 1;
        const auto skip = [&](const auto& each) {
            while (const auto n = in.get<Byte>()) { each(part(data, in.at, n)); in.at += n; }
        };
        try {
            for (;;) {
                const auto mark = in.get<Byte>();
                if (mark == 0x3b) break;
                if (mark == 0x21) {
                    const auto label = in.get<Byte>();
                    bool looping = false;
                    const bool first = label == 0xfe && comment.empty(); // the only comment that counts
                    skip([&](Bytes b) {
                        if (label == 0xf9 && b.size() >= 4) {
                            disposal = b[0] >> 2 & 7;
                            clear = b[0] & 1 ? b[3] : -1;
                            delay = Word(b[1]) | Word(b[2]) << 8;
                        } else if (first) comment.insert(comment.end(), b.begin(), b.end());
                        else if (label == 0xff && b.size() == 11) looping = !std::memcmp(b.data(), "NETSCAPE2.0", 11) || !std::memcmp(b.data(), "ANIMEXTS1.0", 11);
                        else if (looping && b.size() >= 3 && b[0] == 1) loops = Short(b[1] | b[2] << 8);
                    });
                } else if (mark == 0x2c) {
                    Frame f{};
                    f.x = in.get<Short>(); f.y = in.get<Short>(); f.w = in.get<Short>(); f.h = in.get<Short>();
                    const auto bits = in.get<Byte>();
                    f.interlaced = bits & 0x40;
                    if (bits & 0x80) f.colors = table(bits);
                    f.data = in.at;
                    f.delay = delay;
                    f.disposal = disposal;
                    f.clear = clear;
                    disposal = 0;
                    clear = -1;
                    list.push_back(std::move(f));
                    in.get<Byte>();
                    skip([](Bytes) {});
                } else if (mark) break;
            }
        } catch (const Failure&) {}
        require(!list.empty(), UnknownImageFormat);
        if (!width || !height) { width = list[0].w; height = list[0].h; }
        check_size(width, height);
        count = list.size();
        std::vector<Byte> delays;
        for (const auto& f : list) for (int s = 0; s < 32; s += 8) delays.push_back(Byte(f.delay >> s));
        properties.push_back(property(0x5100, 4, std::move(delays)));
        if (!comment.empty()) { comment.push_back(0); properties.push_back(property(0x9286, 2, std::move(comment))); }
        properties.push_back(property(0x5101, 3, bytes_of(loops)));
        if (!colors.empty()) {
            std::vector<Byte> global;
            for (const auto v : colors) for (const auto s : {16, 8, 0}) global.push_back(Byte(v >> s));
            properties.push_back(property(0x5102, 1, std::move(global)));
            properties.push_back(property(0x5103, 1, {background}));
        }
        if (list[0].clear >= 0) properties.push_back(property(0x5104, 1, {Byte(list[0].clear)}));
    }

    std::vector<Byte> indices(const Frame& f) const {
        std::vector<Byte> out(std::size_t(f.w) * std::size_t(f.h), Byte(std::max(f.clear, 0)));
        Stream in{data, f.data};
        const unsigned least = in.get<Byte>();
        if (least < 1 || least > 11) return out;
        struct Entry { Short before; Byte last, first; Short length; };
        std::vector<Entry> table(4096);
        const unsigned clear = 1u << least;
        for (unsigned i = 0; i < clear; ++i) table[i] = {0, Byte(i), Byte(i), 1};
        unsigned next = clear + 2, size = least + 1, held = 0, block = 0;
        int before = -1;
        Word pool = 0;
        std::size_t at = 0;
        try {
            while (at < out.size()) {
                while (held < size) {
                    if (!block && !(block = in.get<Byte>())) return out;
                    pool |= Word(in.get<Byte>()) << held;
                    held += 8;
                    --block;
                }
                const unsigned code = pool & ((1u << size) - 1);
                pool >>= size;
                held -= size;
                if (code == clear) { next = clear + 2; size = least + 1; before = -1; continue; }
                if (code == clear + 1) break;
                if (code > next || (code == next && before < 0)) break;
                if (before >= 0 && next < 4096) {
                    const auto& b = table[std::size_t(before)];
                    table[next] = {Short(before), code == next ? b.first : table[code].first, b.first, Short(b.length + 1)};
                    if (++next == 1u << size && size < 12) ++size;
                }
                const auto n = table[code].length;
                auto c = code;
                for (unsigned i = n; i-- > 0; c = table[c].before) if (at + i < out.size()) out[at + i] = table[c].last;
                at += n;
                before = int(code);
            }
        } catch (const Failure&) {}
        return out;
    }

    // Calls plot(x, y, index) for the pixels of a frame inside the picture.
    template<class Plot> void draw(const Frame& f, const Plot& plot) const {
        const auto pixels = indices(f);
        int row = 0;
        const auto line = [&](int y) {
            for (int x = 0; x < f.w; ++x)
                if (f.x + x < width && f.y + y < height) plot(f.x + x, f.y + y, pixels[std::size_t(row) * std::size_t(f.w) + std::size_t(x)]);
            ++row;
        };
        if (!f.interlaced) for (int y = 0; y < f.h; ++y) line(y);
        else for (const auto [start, step] : {std::pair{0, 8}, {4, 8}, {2, 4}, {1, 2}}) for (int y = start; y < f.h; y += step) line(y);
    }
    const std::vector<Word>& table(const Frame& f) const { return f.colors.empty() ? colors : f.colors; }

    std::shared_ptr<Image> make(std::size_t index) override {
        std::shared_ptr<Image> image;
        if (count == 1) {
            const auto& f = list[0];
            image = std::make_shared<Image>(width, height, format_8bpp);
            const auto& t = table(f);
            image->palette = {0, t.empty() ? std::vector<Word>{0xff000000u, 0xffffffffu} : t};
            if (f.clear >= 0) {
                image->palette.flags = 1; // PaletteFlagsHasAlpha
                if (std::size_t(f.clear) < image->palette.entries.size()) image->palette.entries[std::size_t(f.clear)] = 0;
                std::ranges::fill(image->pixels, Byte(f.clear));
            }
            draw(f, [&](int x, int y, Byte v) { image->pixels[std::size_t(y) * std::size_t(image->stride) + std::size_t(x)] = v; });
        } else {
            if (index < done || canvas.empty()) { canvas.assign(std::size_t(width) * std::size_t(height), 0); done = 0; }
            const auto put = [&](std::vector<Word>& to, const Frame& f) {
                const auto& t = table(f);
                draw(f, [&](int x, int y, Byte v) {
                    if (v != f.clear) to[std::size_t(y) * std::size_t(width) + std::size_t(x)] = v < t.size() ? t[v] : 0xff000000u;
                });
            };
            for (; done < index; ++done) {
                const auto& f = list[done];
                if (f.disposal == 3) continue; // back to what was there before
                if (f.disposal != 2) { put(canvas, f); continue; }
                for (int y = f.y; y < std::min(height, f.y + f.h); ++y)
                    for (int x = f.x; x < std::min(width, f.x + f.w); ++x) canvas[std::size_t(y) * std::size_t(width) + std::size_t(x)] = 0;
            }
            auto now = canvas;
            put(now, list[index]);
            image = std::make_shared<Image>(width, height, format_32argb);
            std::memcpy(image->pixels.data(), now.data(), now.size() * 4);
        }
        image->raw = raw_gif;
        image->flags = from_file | real_size | color_rgb | (list[0].clear >= 0 || count > 1 ? alpha_flag : 0);
        image->properties = properties;
        return image;
    }
};

// ---- Windows bitmaps and icons

struct InfoHeader { Word size; int width, height; Short planes, depth; Word compression, length; int xres, yres; Word used, important; };
static_assert(sizeof(InfoHeader) == 40);

InfoHeader info_header(Bytes info) {
    InfoHeader h{};
    const auto size = Stream{info}.get<Word>();
    if (size == 12) {
        Stream in{info, 4};
        h.size = 12;
        h.width = in.get<Short>();
        h.height = in.get<Short>();
        h.planes = in.get<Short>();
        h.depth = in.get<Short>();
        return h;
    }
    require(size >= 40, InvalidParameter);
    std::memcpy(&h, part(info, 0, 40).data(), 40);
    return h;
}
Word palette_count(const InfoHeader& h) {
    if (h.depth > 8) return h.used > 256 ? 0 : h.used;
    return h.used && h.used < 1u << h.depth ? h.used : 1u << h.depth;
}

} // namespace

std::size_t dib_info_size(Bytes header) {
    const auto h = info_header(header);
    const std::size_t masks = h.size == 40 && h.compression == 3 ? 12 : 0;
    return h.size + masks + palette_count(h) * (h.size == 12 ? 3u : 4u);
}

std::shared_ptr<Image> decode_dib(Bytes info, Bytes data, bool icon) {
    auto h = info_header(info);
    require(h.height != std::numeric_limits<int>::min());
    const bool down = h.height < 0;
    const int height = std::abs(h.height) / (icon ? 2 : 1), depth = h.depth;
    check_size(h.width, height);
    Word mask[3]{0x7c00, 0x3e0, 0x1f};
    if (depth == 32) { mask[0] = 0xff0000; mask[1] = 0xff00; mask[2] = 0xff; }
    if (h.compression == 3 && (depth == 16 || depth == 32)) std::memcpy(mask, part(info, 40, 12).data(), 12);
    Word format;
    switch (depth) {
    case 1: format = format_1bpp; break;
    case 4: format = format_4bpp; break;
    case 8: format = format_8bpp; break;
    case 16: format = mask[1] == 0x7e0 ? format_16rgb565 : format_16rgb555; break;
    case 24: format = format_24rgb; break;
    case 32: format = icon ? format_32argb : format_32rgb; break;
    default: throw Failure{InvalidParameter};
    }
    auto image = std::make_shared<Image>(h.width, height, format);
    if (h.xres > 0 && h.yres > 0) { image->dpi_x = h.xres * .0254; image->dpi_y = h.yres * .0254; }
    if (depth <= 8) {
        const std::size_t step = h.size == 12 ? 3 : 4, count = palette_count(h);
        const auto table = part(info, h.size, std::min(count * step, info.size() - std::min<std::size_t>(info.size(), h.size)));
        image->palette = {0, std::vector<Word>(count, 0xff000000u)};
        for (std::size_t i = 0; i < table.size() / step; ++i)
            image->palette.entries[i] = 0xff000000u | Word(table[i * step + 2]) << 16 | Word(table[i * step + 1]) << 8 | table[i * step];
    }
    const auto line = [&](int y) { return &image->pixels[std::size_t(down ? y : height - 1 - y) * std::size_t(image->stride)]; };
    if (h.compression == 1 || h.compression == 2) { // run lengths of 8 or 4 bits
        require(int(h.compression == 1 ? 8 : 4) == depth);
        int x = 0, y = 0;
        const auto put = [&](unsigned v) {
            if (x < h.width && y < height) {
                auto& b = line(y)[depth == 8 ? x : x / 2];
                b = depth == 8 ? Byte(v) : x & 1 ? Byte((b & 0xf0) | v) : Byte((b & 15) | v << 4);
            }
            ++x;
        };
        Stream in{data};
        try {
            while (y < height) {
                const unsigned n = in.get<Byte>(), v = in.get<Byte>();
                if (n) { for (unsigned i = 0; i < n; ++i) put(depth == 8 ? v : i & 1 ? v & 15 : v >> 4); }
                else if (v == 0) { x = 0; ++y; }
                else if (v == 1) break;
                else if (v == 2) { x += in.get<Byte>(); y += in.get<Byte>(); }
                else {
                    const std::size_t size = depth == 8 ? v : (v + 1) / 2;
                    const auto run = part(data, in.at, size);
                    for (unsigned i = 0; i < v; ++i) put(depth == 8 ? run[i] : i & 1 ? run[i / 2] & 15u : run[i / 2] >> 4);
                    in.at += (size + 1) & ~std::size_t(1);
                }
            }
        } catch (const Failure&) {}
        return image;
    }
    require(h.compression == 0 || h.compression == 3, NotImplemented);
    const auto pitch = std::size_t(image->stride);
    const bool plain = depth != 32 || (mask[0] == 0xff0000 && mask[1] == 0xff00 && mask[2] == 0xff);
    for (int y = 0; y < height; ++y) {
        const auto at = std::size_t(y) * pitch;
        if (at >= data.size()) break; // a short file leaves the rest black
        auto* to = line(y);
        std::memcpy(to, &data[at], std::min(pitch, data.size() - at));
        if (plain) continue;
        for (int x = 0; x < h.width; ++x) {
            const auto v = load<Word>(to + x * 4);
            Word out = 0xff000000u;
            for (int c = 0; c < 3; ++c) {
                const auto m = mask[c];
                if (m) out |= Word(std::uint64_t((v & m) >> std::countr_zero(m)) * 255 / (m >> std::countr_zero(m))) << (16 - 8 * c);
            }
            store(to + x * 4, out);
        }
    }
    if (!icon) return image;
    // The mask of transparent pixels follows the picture.
    auto out = std::make_shared<Image>(h.width, height, format_32argb);
    std::vector<Word> row(std::size_t(h.width));
    bool alpha = false;
    if (depth == 32) for (std::size_t i = 3; i < image->pixels.size(); i += 4) alpha |= image->pixels[i] != 0;
    const std::size_t start = pitch * std::size_t(height), step = (std::size_t(h.width) + 31) / 32 * 4;
    for (int y = 0; y < height; ++y) {
        const int to = down ? y : height - 1 - y;
        image->read(0, to, row);
        for (int x = 0; x < h.width && !alpha; ++x) {
            const auto at = start + std::size_t(y) * step + std::size_t(x) / 8;
            const bool clear = at < data.size() && data[at] >> (7 - x % 8) & 1;
            row[std::size_t(x)] = clear ? 0 : row[std::size_t(x)] | 0xff000000u;
        }
        out->write(0, to, row);
    }
    return out;
}

namespace {

std::shared_ptr<Image> decode_bmp(Bytes data) {
    Stream in{data, 10};
    const auto bits_at = in.get<Word>();
    const auto info = data.subspan(14);
    const auto size = dib_info_size(info);
    auto image = decode_dib(info, bits_at >= 14 && bits_at < data.size() ? data.subspan(bits_at) : data.subspan(std::min(data.size(), 14 + size)));
    image->raw = raw_bmp;
    image->flags = from_file | real_size | color_rgb | (info_header(info).xres > 0 ? real_dpi : 0);
    return image;
}

std::shared_ptr<Image> decode_icon(Bytes data) {
    Stream in{data, 4};
    const auto count = in.get<Short>();
    std::size_t best = 0, length = 0;
    unsigned score = 0;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned w = in.get<Byte>(), h = in.get<Byte>();
        in.at += 4;
        const unsigned depth = in.get<Short>();
        const auto size = in.get<Word>(), at = in.get<Word>();
        const auto value = (w ? w : 256) * (h ? h : 256) * 64 + std::min(depth, 32u) + 1;
        if (value > score) { score = value; best = at; length = size; }
    }
    require(score, UnknownImageFormat);
    const auto entry = part(data, best, length);
    std::shared_ptr<Image> image;
    if (entry.size() > 8 && !std::memcmp(entry.data(), png_mark, 8)) {
        image = decode_png(entry);
        if (image->format != format_32argb) image = image->copy({0, 0, image->width, image->height}, format_32argb);
    } else image = decode_dib(entry, entry.subspan(std::min(entry.size(), dib_info_size(entry))), true);
    image->raw = raw_icon;
    image->properties.clear();
    image->flags = from_file | real_size | color_rgb | alpha_flag;
    return image;
}

} // namespace

std::shared_ptr<Image> decode_image(Bytes data) {
    const auto starts = [&](std::initializer_list<int> mark) {
        return data.size() > mark.size() && std::ranges::equal(mark, data.first(mark.size()), [](int a, Byte b) { return a == b; });
    };
    if (starts({137, 'P', 'N', 'G', 13, 10, 26, 10})) return decode_png(data);
    if (starts({0xff, 0xd8, 0xff})) return decode_jpeg(data);
    if (starts({'G', 'I', 'F', '8'})) {
        auto gif = std::make_shared<Gif>(data);
        auto image = gif->make(0);
        image->frames = gif;
        return image;
    }
    if (starts({'B', 'M'}) && data.size() > 26) return decode_bmp(data);
    if (starts({0, 0, 1, 0}) && data.size() > 22) return decode_icon(data);
    bool big;
    std::size_t first;
    if (tiff_header(data, big, first)) return decode_tiff(data, big, first);
    throw Failure{UnknownImageFormat};
}

// ------------------------------------------------------------- writing

namespace {

template<class T> void put(std::vector<Byte>& out, T v) {
    const auto* p = reinterpret_cast<const Byte*>(&v);
    out.insert(out.end(), p, p + sizeof(T));
}

std::vector<Byte> encode_bmp(const Image& source) {
    std::shared_ptr<Image> changed;
    const Image* image = &source;
    if (bits(source.format) > 32) { changed = source.copy({0, 0, source.width, source.height}, format_24rgb); image = changed.get(); }
    const bool masks = image->format == format_16rgb565;
    const auto colors = indexed(image->format) ? image->palette.entries.size() : 0;
    const std::size_t pitch = stride_of(image->width, image->format), size = pitch * std::size_t(image->height);
    const Word at = Word(14 + 40 + (masks ? 12 : 0) + colors * 4);
    std::vector<Byte> out{'B', 'M'};
    put(out, Word(at + size));
    put(out, Word{});
    put(out, at);
    put(out, InfoHeader{40, image->width, image->height, 1, Short(bits(image->format)), masks ? 3u : 0u, Word(size),
                        int(std::lround(image->dpi_x / .0254)), int(std::lround(image->dpi_y / .0254)), Word(colors), 0});
    if (masks) for (const Word m : {0xf800u, 0x7e0u, 0x1fu}) put(out, m);
    for (std::size_t i = 0; i < colors; ++i) put(out, image->palette.entries[i] & 0xffffff);
    out.resize(at + size);
    for (int y = 0; y < image->height; ++y)
        image->read_row(y, &out[at + std::size_t(image->height - 1 - y) * pitch], 0, row_bytes(image->width, image->format));
    return out;
}

std::vector<Byte> encode_png(const Image& image) {
    const bool table = indexed(image.format);
    const bool alpha = !table && has_alpha(image.format);
    const std::size_t w = std::size_t(image.width), unit = table ? 1 : alpha ? 4 : 3;
    const std::size_t line = table ? row_bytes(image.width, image.format) : w * unit;
    std::vector<Byte> out(png_mark, png_mark + 8), packed(1 << 16), body;
    z_stream z{};
    require(deflateInit(&z, Z_DEFAULT_COMPRESSION) == Z_OK, OutOfMemory);
    struct End { z_stream& z; ~End() { deflateEnd(&z); } } end{z};
    const auto push = [&](Bytes data, int flush) {
        z.next_in = const_cast<Byte*>(data.data());
        z.avail_in = uInt(data.size());
        do {
            z.next_out = packed.data();
            z.avail_out = uInt(packed.size());
            deflate(&z, flush);
            body.insert(body.end(), packed.begin(), packed.end() - z.avail_out);
        } while (!z.avail_out);
    };
    std::vector<Byte> now(line), before(line), best(line + 1), trial(line + 1);
    std::vector<Word> colors(w);
    for (int y = 0; y < image.height; ++y) {
        if (table) image.read_row(y, now.data(), 0, line);
        else {
            image.read(0, y, colors);
            for (std::size_t x = 0; x < w; ++x) {
                const auto v = colors[x];
                auto* p = &now[x * unit];
                p[0] = Byte(v >> 16); p[1] = Byte(v >> 8); p[2] = Byte(v);
                if (alpha) p[3] = Byte(v >> 24);
            }
        }
        // The usual guess at the best filter: the least sum of differences.
        std::uint64_t least = ~std::uint64_t{};
        for (int filter = 0; filter < (table ? 1 : 5); ++filter) {
            trial[0] = Byte(filter);
            std::uint64_t sum = 0;
            for (std::size_t i = 0; i < line; ++i) {
                const int a = i >= unit ? now[i - unit] : 0, b = before[i], c = i >= unit ? before[i - unit] : 0;
                int guess = filter == 1 ? a : filter == 2 ? b : filter == 3 ? (a + b) / 2 : 0;
                if (filter == 4) {
                    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                    guess = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                }
                trial[i + 1] = Byte(now[i] - guess);
                sum += std::uint64_t(std::abs(std::int8_t(trial[i + 1])));
            }
            if (sum < least) { least = sum; std::swap(best, trial); }
        }
        push(best, Z_NO_FLUSH);
        std::swap(now, before);
    }
    push({}, Z_FINISH);
    const auto big = [](std::vector<Byte>& v, Word n) { for (int s = 24; s >= 0; s -= 8) v.push_back(Byte(n >> s)); };
    std::vector<Byte> header;
    big(header, Word(image.width));
    big(header, Word(image.height));
    for (const int v : {table ? bits(image.format) : 8, table ? 3 : alpha ? 6 : 2, 0, 0, 0}) header.push_back(Byte(v));
    put_chunk(out, "IHDR", header);
    if (table) {
        std::vector<Byte> palette, clear;
        for (const auto v : image.palette.entries) {
            for (const int s : {16, 8, 0}) palette.push_back(Byte(v >> s));
            clear.push_back(Byte(v >> 24));
        }
        while (!clear.empty() && clear.back() == 255) clear.pop_back();
        put_chunk(out, "PLTE", palette);
        if (!clear.empty()) put_chunk(out, "tRNS", clear);
    }
    std::vector<Byte> units;
    big(units, Word(std::lround(image.dpi_x / .0254)));
    big(units, Word(std::lround(image.dpi_y / .0254)));
    units.push_back(1);
    put_chunk(out, "pHYs", units);
    put_chunk(out, "IDAT", body);
    put_chunk(out, "IEND", {});
    return out;
}

std::vector<Byte> encode_gif(const Image& source) {
    std::shared_ptr<Image> changed;
    const Image* image = &source;
    int clear = -1;
    if (source.format != format_8bpp) {
        changed = std::make_shared<Image>(source.width, source.height, format_8bpp);
        changed->palette = indexed(source.format) ? source.palette : optimal_palette(source, 255);
        std::vector<Word> row(std::size_t(source.width));
        bool holes = false;
        if (!indexed(source.format) && has_alpha(source.format))
            for (int y = 0; y < source.height; ++y) { source.read(0, y, row); for (const auto v : row) holes |= v >> 24 < 128; }
        if (holes) changed->palette.entries.push_back(0);
        for (int y = 0; y < source.height; ++y) {
            source.read(0, y, row);
            if (!indexed(source.format)) for (auto& v : row) v = v >> 24 < 128 && holes ? 0 : v | 0xff000000u;
            changed->write(0, y, row);
        }
        image = changed.get();
    }
    const auto& colors = image->palette.entries;
    for (std::size_t i = 0; i < colors.size() && clear < 0; ++i) if (!(colors[i] >> 24)) clear = int(i);
    int power = 1;
    while (power < 8 && std::size_t(1) << power < colors.size()) ++power;
    std::vector<Byte> out{'G', 'I', 'F', '8', '9', 'a'};
    put(out, Short(image->width));
    put(out, Short(image->height));
    for (const int v : {0xf0 | (power - 1), 0, 0}) out.push_back(Byte(v));
    for (std::size_t i = 0; i < std::size_t(1) << power; ++i)
        for (const int s : {16, 8, 0}) out.push_back(i < colors.size() ? Byte(colors[i] >> s) : Byte{});
    if (clear >= 0) for (const int v : {0x21, 0xf9, 4, 1, 0, 0, clear, 0}) out.push_back(Byte(v));
    out.push_back(0x2c);
    for (const int v : {0, 0, image->width, image->height}) put(out, Short(v));
    out.push_back(0);
    const unsigned least = unsigned(std::max(2, power)), reset = 1u << least;
    out.push_back(Byte(least));
    std::vector<Byte> block;
    Word pool = 0;
    unsigned held = 0, size = least + 1, next = reset + 2;
    const auto flush = [&] {
        if (block.empty()) return;
        out.push_back(Byte(block.size()));
        out.insert(out.end(), block.begin(), block.end());
        block.clear();
    };
    const auto emit = [&](unsigned code) {
        pool |= code << held;
        for (held += size; held >= 8; held -= 8, pool >>= 8) {
            block.push_back(Byte(pool));
            if (block.size() == 255) flush();
        }
    };
    std::vector<Short> table(4096 * 256);
    emit(reset);
    int run = -1;
    std::vector<Byte> row(std::size_t(image->width));
    for (int y = 0; y < image->height; ++y) {
        image->read_row(y, row.data(), 0, row.size());
        for (const unsigned v : row) {
            if (run < 0) { run = int(v); continue; }
            auto& known = table[std::size_t(run) * 256 + v];
            if (known) { run = known; continue; }
            emit(unsigned(run));
            if (next < 4096) {
                known = Short(next);
                if (next++ == 1u << size) ++size;
            } else {
                emit(reset);
                std::ranges::fill(table, Short{});
                size = least + 1;
                next = reset + 2;
            }
            run = int(v);
        }
    }
    emit(unsigned(run));
    emit(reset + 1);
    if (held) { size = 8 - held; emit(0); }
    flush();
    out.push_back(0);
    out.push_back(0x3b);
    return out;
}

std::vector<Byte> encode_by_host(std::span<const std::shared_ptr<const Image>> pages, CFStringRef type, int quality) {
    Ref<CFMutableDataRef> data(CFDataCreateMutable(nullptr, 0));
    Ref<CGImageDestinationRef> to(CGImageDestinationCreateWithData(data.get(), type, pages.size(), nullptr));
    require(bool(to), GenericError);
    Ref<CGColorSpaceRef> srgb(CGColorSpaceCreateWithName(kCGColorSpaceSRGB)), gray(CGColorSpaceCreateDeviceGray());
    const bool jpeg = CFEqual(type, CFSTR("public.jpeg"));
    for (const auto& page : pages) {
        const auto w = std::size_t(page->width), h = std::size_t(page->height);
        const auto& colors = page->palette.entries;
        const bool shades = page->format == format_8bpp && colors.size() == 256 && page->palette.flags & 2;
        const bool table = !jpeg && indexed(page->format) && std::ranges::all_of(colors, [](Word v) { return v >> 24 == 255; });
        const bool alpha = !jpeg && !table && !shades && (has_alpha(page->format) || indexed(page->format));
        std::vector<Byte> bytes;
        std::size_t pitch, depth = 8, pixel;
        Ref<CGColorSpaceRef> space(shades ? CGColorSpaceRetain(gray.get()) : CGColorSpaceRetain(srgb.get()));
        if (shades || table) {
            depth = std::size_t(bits(page->format));
            pixel = depth;
            pitch = row_bytes(page->width, page->format);
            bytes.resize(pitch * h);
            for (std::size_t y = 0; y < h; ++y) page->read_row(int(y), &bytes[y * pitch], 0, pitch);
            if (!shades) {
                std::vector<Byte> list;
                for (std::size_t i = 0; i < std::size_t(1) << depth; ++i)
                    for (const int s : {16, 8, 0}) list.push_back(i < colors.size() ? Byte(colors[i] >> s) : Byte{});
                space.reset(CGColorSpaceCreateIndexed(srgb.get(), (std::size_t(1) << depth) - 1, list.data()));
            }
        } else {
            pixel = 32;
            pitch = w * 4;
            const auto all = page->read_all();
            bytes.resize(pitch * h);
            std::memcpy(bytes.data(), all.data(), bytes.size());
        }
        Ref<CFDataRef> held(CFDataCreate(nullptr, bytes.data(), CFIndex(bytes.size())));
        Ref<CGDataProviderRef> provider(CGDataProviderCreateWithCFData(held.get()));
        const auto info = pixel < 32 ? CGBitmapInfo(kCGImageAlphaNone)
                                     : CGBitmapInfo(alpha ? kCGImageAlphaFirst : kCGImageAlphaNoneSkipFirst) | CGBitmapInfo(kCGBitmapByteOrder32Little);
        Ref<CGImageRef> picture(CGImageCreate(w, h, depth, pixel, pitch, space.get(), info, provider.get(), nullptr, false, kCGRenderingIntentDefault));
        require(bool(picture), GenericError);
        const double values[]{page->dpi_x, page->dpi_y, quality / 100.};
        Ref<CFNumberRef> numbers[3];
        for (std::size_t i = 0; i < 3; ++i) numbers[i].reset(CFNumberCreate(nullptr, kCFNumberDoubleType, &values[i]));
        const void* keys[]{kCGImagePropertyDPIWidth, kCGImagePropertyDPIHeight, kCGImageDestinationLossyCompressionQuality};
        const void* items[]{numbers[0].get(), numbers[1].get(), numbers[2].get()};
        Ref<CFDictionaryRef> options(CFDictionaryCreate(nullptr, keys, items, jpeg ? 3 : 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        CGImageDestinationAddImage(to.get(), picture.get(), options.get());
    }
    require(CGImageDestinationFinalize(to.get()), GenericError);
    const auto* p = CFDataGetBytePtr(data.get());
    return {p, p + CFDataGetLength(data.get())};
}

} // namespace

std::vector<Byte> encode_image(std::span<const std::shared_ptr<const Image>> pages, const Guid& id, int quality) {
    require(convertible(pages.back()->format), GenericError);
    if (id == codec(0)) return encode_bmp(*pages[0]);
    if (id == codec(1)) return encode_by_host(pages.first(1), CFSTR("public.jpeg"), quality);
    if (id == codec(2)) return encode_gif(*pages[0]);
    if (id == codec(5)) return encode_by_host(pages, CFSTR("public.tiff"), quality);
    if (id == codec(6)) return encode_png(*pages[0]);
    throw Failure{UnknownImageFormat};
}

std::span<const Codec> codecs() {
    using V = std::vector<Byte>;
    static const std::vector<Codec> list = [] {
        return std::vector<Codec>{
            {codec(0), raw_bmp, u"Built-in BMP Codec", u"BMP", u"*.BMP;*.DIB;*.RLE", u"image/bmp", true, {255, 255}, {'B', 'M'}, 1, 2},
            {codec(1), raw_jpeg, u"Built-in JPEG Codec", u"JPEG", u"*.JPG;*.JPEG;*.JPE;*.JFIF", u"image/jpeg", true, {255, 255}, {0xff, 0xd8}, 1, 2},
            {codec(2), raw_gif, u"Built-in GIF Codec", u"GIF", u"*.GIF", u"image/gif", true, V(12, 255),
             {'G', 'I', 'F', '8', '9', 'a', 'G', 'I', 'F', '8', '7', 'a'}, 2, 6},
            {codec(5), raw_tiff, u"Built-in TIFF Codec", u"TIFF", u"*.TIF;*.TIFF", u"image/tiff", true, V(4, 255), {'I', 'I', 'M', 'M'}, 2, 2},
            {codec(6), raw_png, u"Built-in PNG Codec", u"PNG", u"*.PNG", u"image/png", true, V(8, 255), V(png_mark, png_mark + 8), 1, 8},
            {codec(7), raw_icon, u"Built-in ICO Codec", u"ICO", u"*.ICO", u"image/x-icon", false, V(4, 255), {0, 0, 1, 0}, 1, 4},
        };
    }();
    return list;
}

} // namespace transmute::win64::gdip
