#pragma once

#include "win64/gui/offscreen.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace transmute::win64::offscreen {

// Glyph-level access to the CoreText face that GDI selects for a style,
// for character widths, outline text metrics, font tables and outlines.
// Lengths are in pixels; glyph boxes and outlines use y-up coordinates
// relative to the glyph origin on the baseline.

// A retained CTFontRef for `style` (offscreen.mm). The caller releases it.
const void* copy_font(Style style);

struct GlyphBox {
    unsigned glyph{};
    double advance{}, left{}, bottom{}, width{}, height{};
};
// Code points (or glyph indices when `indices`) to glyph boxes. A
// character without a glyph maps to glyph 0, the missing-glyph shape.
std::vector<GlyphBox> glyph_boxes(Style style, std::span<const char32_t> codes, bool indices);

struct FontFacts {
    unsigned units{}, weight{400}, selection{}, embedding{}, lowest_ppem{};
    double size{}, ascent{}, descent{}, leading{}, cap_height{}, x_height{}, slant{};
    double underline_position{}, underline_thickness{}, strikeout_position{}, strikeout_size{};
    double sub_x{}, sub_y{}, sub_dx{}, sub_dy{}, super_x{}, super_y{}, super_dx{}, super_dy{};
    double box_left{}, box_bottom{}, box_right{}, box_top{};
    std::array<std::uint8_t, 10> panose{};
    std::u16string family, style, full;
};
FontFacts font_facts(Style style);

// One sfnt table by its big-endian tag, or the whole font as an sfnt
// file when the tag is zero. Empty when the face has no such table.
std::optional<std::vector<std::uint8_t>> font_table(Style style, std::uint32_t tag);

struct PathElement {
    int kind{};               // 0 move, 1 line, 2 quadratic, 3 cubic, 4 close
    double x[3]{}, y[3]{};    // the control points then the end point
};
std::vector<PathElement> glyph_path(Style style, unsigned glyph);

// Coverage (0-255) of a glyph drawn with its origin at (-left, top) in a
// width x height top-down raster, transformed by the 2x2 matrix.
std::vector<std::uint8_t> glyph_coverage(Style style, unsigned glyph, int left, int top, int width, int height,
                                         const std::array<double, 4>& matrix);

} // namespace transmute::win64::offscreen
