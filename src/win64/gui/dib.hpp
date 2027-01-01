#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

// Device-independent bitmap formats: BITMAPCOREHEADER and every
// BITMAPINFOHEADER version, 1 to 32 bits per pixel, bit fields, colour
// tables given as colours or palette indices, and run-length encoding.
namespace transmute::win64::gdi::dib {

using Word = std::uint32_t;
using Byte = std::uint8_t;
using offscreen::Color;

enum Compression : Word { rgb = 0, rle8 = 1, rle4 = 2, bitfields = 3 };
constexpr Color white = 0xffffff;
constexpr std::int64_t max_bytes = std::int64_t(1) << 30;

struct Header {
    Word size{40};
    int width{}, height{};
    std::uint16_t planes{1}, depth{};
    Word compression{}, length{};
    int xres{}, yres{};
    Word colors{}, important{};
};
static_assert(sizeof(Header) == 40);

// COLORREF to RGBQUAD and back; the fourth byte is untouched.
constexpr Color swapped(Color c) { return (c & 0xff00ff00u) | (c & 255) << 16 | ((c >> 16) & 255); }

struct Layout {
    int width{}, height{};  // positive
    bool top_down{};
    int depth{};
    Word compression{}, length{};
    std::array<Word, 3> masks{};
    std::vector<Color> table;  // depth <= 8

    std::int64_t stride(int alignment = 32) const {
        return (std::int64_t(width) * depth + alignment - 1) / alignment * (alignment / 8);
    }
    std::int64_t size() const { return stride() * height; }
    bool encoded() const { return compression == rle8 || compression == rle4; }
    // 32-bit BGRA order, the layout of nearly every program's bitmaps.
    bool native() const { return depth == 32 && masks == std::array<Word, 3>{0xff0000, 0xff00, 0xff}; }
};

std::array<Word, 3> default_masks(int depth);
// The colours a device-dependent bitmap of a depth gets as a DIB.
std::vector<Color> default_table(int depth);
extern const std::array<Color, 20> system_colors;

// The first 40 bytes of any header version, a core header widened.
Header read_header(Memory& memory, Va info);
// Where the colour table starts, after the masks of a plain header.
Va table_address(const Header& header, Va info);
// Entries that a BITMAPINFO of a depth up to 8 carries.
Word table_entries(const Header& header);

struct Use {
    Word usage{};                        // DIB_RGB_COLORS, DIB_PAL_COLORS or 2
    std::span<const Color> palette;      // of the DC
    bool indices{};                      // usage 2 is accepted at 1 bpp
    bool encoded{};                      // run-length encoding is accepted
    bool lax{};                          // masks and planes go unchecked
};
// Nothing when the description is not a bitmap these calls accept.
std::optional<Layout> parse(Memory& memory, Va info, const Use& use);

// Convert row pixels [first, first + row.size()). Colours carry the fourth
// byte of a native 32-bit pixel.
void decode(const Layout& layout, const Byte* bytes, std::span<Color> row, int first = 0);
// The closest entry of a colour table, remembering earlier answers.
class Nearest {
public:
    Byte operator()(std::span<const Color> table, Color color);
    void clear() {
        table_.clear();
        table_.shrink_to_fit();
        count_ = 0;
        has_zero_ = false;
    }
private:
    // Flat open-addressing table: 0 = empty; non-zero entry = (color << 8) | index.
    // Grows from 2 KB up to 512 KB (at 65536 entries); 0 bytes for >8bpp bitmaps.
    std::vector<Word> table_;
    std::uint32_t count_{};
    Byte zero_value_{};
    bool has_zero_{};
};
void encode(const Layout& layout, Byte* bytes, std::span<const Color> row, Nearest& nearest, int first = 0);
Color representable(const Layout& layout, Color color, Nearest& nearest);

// Run-length encoded bits, visiting (x, scan from the bottom, index).
void expand(const Layout& layout, std::span<const Byte> bytes,
            const std::function<void(int, int, Byte)>& pixel);

} // namespace transmute::win64::gdi::dib
