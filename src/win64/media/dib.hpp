#pragma once

#include "win64/media/core.hpp"

// Device independent bitmaps in memory, and frames converted between them.
namespace transmute::win64::media {

constexpr Dword bi_rgb = 0, bi_rle8 = 1, bi_rle4 = 2, bi_bitfields = 3;

struct BitmapHeader {
    Dword size{40};
    Long width{}, height{};
    Word planes{1}, bits{};
    Dword compression{}, image_size{};
    Long x_density{}, y_density{};
    Dword colors_used{}, colors_important{};
};
static_assert(sizeof(BitmapHeader) == 40);

// Bytes per row, rows being aligned to 32 bits, and in the whole image.
constexpr std::size_t row_bytes(Long width, unsigned bits) { return (std::size_t(width < 0 ? 0 : width) * bits + 31) / 32 * 4; }
inline std::size_t rows(const BitmapHeader& h) { return h.height < 0 ? -std::size_t(h.height) & 0xffffffff : std::size_t(h.height); }
inline std::size_t image_bytes(const BitmapHeader& h) { return row_bytes(h.width, h.bits) * rows(h); }
// False for sizes no picture has, so that products of them cannot overflow.
inline bool sane(const BitmapHeader& h) { return h.width > 0 && h.width <= 32768 && h.height && rows(h) <= 32768 && h.bits <= 64; }

// A header with the color table or masks that follow it in guest memory.
struct Dib {
    BitmapHeader h;
    std::vector<Dword> colors; // 0x00RRGGBB
    std::array<Dword, 3> masks{};

    // Without `table`, no more than a query needs: the header and masks.
    static Dib read(const Memory& m, Va header, bool table = true);
    // Colors a palette of this format has.
    std::size_t palette_size() const { return h.bits > 8 ? 0 : h.colors_used && h.colors_used <= 1u << h.bits ? h.colors_used : 1u << h.bits; }
    std::size_t header_bytes() const;
    // An uncompressed RGB format that Picture reads and writes.
    bool plain() const;
};

struct Area { Long x{}, y{}, width{}, height{}; };

// A decoded frame, top row first.
struct Picture {
    Long width{}, height{};
    std::vector<Dword> pixels;       // 0xAARRGGBB
    std::vector<Byte> indices;       // instead of pixels, for paletted video
    std::vector<Dword> palette;

    Picture() = default;
    Picture(Long w, Long h) : width(w), height(h), pixels(std::size_t(w) * h) {}
    bool indexed() const { return !indices.empty(); }
    Dword at(Long x, Long y) const {
        const auto i = std::size_t(y) * width + x;
        if (!indexed()) return pixels[i];
        return indices[i] < palette.size() ? palette[indices[i]] : 0;
    }

    static Picture load(const Dib& format, std::span<const Byte> bits);
    // Writes the `source` part, scaled to the `target` part of the bitmap.
    void store(const Dib& format, std::span<Byte> bits, Area source, Area target) const;
    void store(const Dib& format, std::span<Byte> bits) const {
        store(format, bits, {0, 0, width, height}, {0, 0, format.h.width, Long(rows(format.h))});
    }
};

Byte nearest_color(std::span<const Dword> palette, Dword color);

} // namespace transmute::win64::media
