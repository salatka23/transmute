#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// Pixels in the layouts DirectDraw surfaces use: channel masks of 8 to 32
// bits, palette indices, depth values and packed or planar YUV. Everything
// here works on host copies and knows nothing about guest objects.
namespace transmute::win64::ddraw {

using Dword = std::uint32_t;

struct PixelFormat {                  // DDPIXELFORMAT
    Dword size, flags, fourcc, bits, red, green, blue, alpha;
    bool operator==(const PixelFormat&) const = default;
};
static_assert(sizeof(PixelFormat) == 32);

enum PixelFlags : Dword {
    AlphaPixels = 1, AlphaOnly = 2, FourCC = 4, Indexed4 = 8, IndexedTo8 = 0x10, Indexed8 = 0x20, Rgb = 0x40,
    Compressed = 0x80, RgbToYuv = 0x100, Yuv = 0x200, ZBuffer = 0x400, Indexed1 = 0x800, Indexed2 = 0x1000,
    ZPixels = 0x2000, StencilBuffer = 0x4000, AlphaPremultiplied = 0x8000, Luminance = 0x20000,
    BumpLuminance = 0x40000, BumpDuDv = 0x80000
};
constexpr Dword indexed = Indexed1 | Indexed2 | Indexed4 | Indexed8;

constexpr Dword fourcc(const char (&s)[5]) {
    return Dword(std::uint8_t(s[0])) | Dword(std::uint8_t(s[1])) << 8 | Dword(std::uint8_t(s[2])) << 16 |
           Dword(std::uint8_t(s[3])) << 24;
}
constexpr Dword yuy2 = fourcc("YUY2"), uyvy = fourcc("UYVY"), yv12 = fourcc("YV12");

struct Rect {
    std::int32_t left, top, right, bottom;
    int width() const { return right - left; }
    int height() const { return bottom - top; }
    bool empty() const { return left >= right || top >= bottom; }
    bool operator==(const Rect&) const = default;
};
Rect intersect(const Rect& a, const Rect& b);

PixelFormat rgb_format(unsigned bits);        // the display format of a color depth
bool block_format(const PixelFormat& f);      // DXT1 to DXT5
bool same_layout(const PixelFormat& a, const PixelFormat& b);
// Bytes in one row of pixels (or of 4x4 blocks), and the rows stored.
std::size_t row_bytes(const PixelFormat& f, unsigned width);
std::size_t rows(const PixelFormat& f, unsigned height);

// 256 colors as 0x00rrggbb.
using Colors = std::array<Dword,256>;

// One surface's pixels in host memory.
struct Image {
    std::span<std::byte> bytes;
    std::size_t pitch{};
    PixelFormat format{};
    unsigned width{}, height{};
    const Colors* colors{};           // of an indexed format
};

struct KeyRange { Dword low, high; };

struct Transfer {
    std::optional<KeyRange> source_key, target_key;
    bool mirror_x{}, mirror_y{};
};

// Copies `from` of `source` onto `to` of `target`, stretching to the nearest
// pixel, limited to `clip`. False if no conversion between the formats exists.
bool transfer(const Image& target, const Rect& to, const Image& source, const Rect& from, const Rect& clip,
              const Transfer& options);
void fill(const Image& target, const Rect& area, Dword value);
// Packed 0xffrrggbb pixels of `area`, without padding.
void to_bgra(const Image& source, const Rect& area, Dword* out);

} // namespace transmute::win64::ddraw
