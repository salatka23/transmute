#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/bitmaps.hpp"
#include "win64/gui/font.hpp"
#include "win64/gui/fonts.hpp"
#include "win64/gui/gdi_drawing.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::gdi {

// A font as one DC realizes it. Text is laid out on whole device pixels in
// text space, where the baseline runs to the right and y points down; `turn`
// takes text space to the device. The scales convert advances and heights
// between device pixels and logical units.
struct Frame {
    offscreen::Style style;
    std::shared_ptr<const offscreen::fonts::Realized> face;
    double sx{1}, sy{1};
    offscreen::Turn turn{};

    int across(double pixels) const { return sx == 1 ? int(std::lround(pixels)) : int(std::lround(pixels / sx)); }
    int along(double pixels) const { return sy == 1 ? int(std::lround(pixels)) : int(std::lround(pixels / sy)); }
    bool upright() const { return turn == offscreen::Turn{}; }
};
Frame frame(const Font& font, const Mapping& mapping);

// The character set GDI reports for the realized font, and its code page.
unsigned charset(const Font& font);
unsigned codepage(const Font& font);
// The code page of a Windows character set.
unsigned page_of(unsigned charset);

// Everything a text call needs from its device context.
struct TextTarget {
    const Font& font;
    DrawingState& state;
    unsigned align{};
    bool opaque{};
    Target dst{};               // empty when nothing is drawn
    Bitmaps* bitmaps{};
};

// TextOut, ExtTextOut and DrawText.
Va text_out(Call& c, TextTarget& t, bool wide, bool extended);
Va draw_text(Call& c, TextTarget& t, bool wide, bool extended);

// Metrics, widths, extents, outlines and font data of the selected font,
// and the text attributes of a device context.
bool text_query(std::string_view name);
Va query_text(std::string_view name, Call& c, TextTarget& t);

TextMetric<char16_t> metrics(const Font& font, const Frame& frame);

} // namespace transmute::win64::gdi
