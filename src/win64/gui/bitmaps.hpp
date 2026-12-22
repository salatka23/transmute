#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/gdi_drawing.hpp"
#include "win64/gui/handles.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/gui/shell_images.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace transmute::win64 {
class ResourceApi;

namespace gdi {

// A brush tile repeated from the DC's brush origin in device pixels.
// Marked pixels take the DC's colours when drawn: monochrome pattern
// bitmaps use the text colour for 0 bits and the background colour for 1
// bits, and hatch gaps use the background colour unless the background
// mode is TRANSPARENT.
struct Pattern {
    static constexpr offscreen::Color background = 0x01000000, foreground = 0x02000000;
    int width{}, height{};
    std::vector<offscreen::Color> pixels;
    bool hatched{};
};

// A view into an existing guest DC, valid only during the synchronous draw.
// The process owns the backing bitmap and the DC owns its clipping region.
struct Target {
    offscreen::Surface* surface{};
    std::span<const offscreen::Rect> clip;
    Va bitmap{};
    offscreen::Color brush{}, ink{}, background{};
    Mapping mapping{};
    bool hollow{};
    const Pattern* pattern{};
    Point origin{};
    bool transparent{};  // background mode TRANSPARENT

    // The brush colour at a device pixel, or nothing where a hatch gap is
    // transparent and the destination is left unchanged.
    std::optional<offscreen::Color> brush_at(int x, int y) const {
        if (!pattern || pattern->pixels.empty()) return brush;
        int px = (x - origin.x) % pattern->width, py = (y - origin.y) % pattern->height;
        if (px < 0) px += pattern->width;
        if (py < 0) py += pattern->height;
        const auto value = pattern->pixels[std::size_t(py) * pattern->width + px];
        if (value & Pattern::background) {
            if (pattern->hatched && transparent) return std::nullopt;
            return background;
        }
        if (value & Pattern::foreground) return ink;
        return value;
    }
};

class Bitmaps {
public:
    using Lookup = std::function<Target(Va)>;
    using Selected = std::function<bool(Va)>;
    Bitmaps(ResourceApi* resources, handles::Table& handles, Selected selected);
    ~Bitmaps();

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& c, const Lookup& dc);
    // On success return the attempted bounds, including on a locked DC.
    std::optional<offscreen::Rect> shape(std::string_view name, Call& c, Target dst,
                                         DrawingState& state, Pen pen);
    Va create_default();
    Va toolbar_images(unsigned resource);
    shell_images::Handles shell_icon(shell_images::Glyph glyph, unsigned flags);
    // The system image list for icons of one size, whose HIMAGELIST is also
    // an IImageList pointer: `allocate` creates that object once per size.
    Va shell_list(int side);
    void bind_shell_lists(std::function<Va(int side)> allocate);
    // A single icon of any size.
    Va shell_glyph(shell_images::Glyph glyph, int width, int height);
    bool destroy(Va id, bool release_default = false);
    offscreen::Surface* surface(Va id);
    Va get_object(Call& c);
    std::optional<offscreen::Size> item_size(Va list, int index) const;
    void draw_item(Va list, int index, offscreen::Surface& target, int x, int y);

    // DIB sections have guest-visible BGR storage. Import before reading a
    // rectangle, and publish only touched pixels before returning to x64.
    void prepare(Va id, offscreen::Rect area);
    void publish(Va id, offscreen::Rect area);
    // Snapshot a bitmap as a brush tile; monochrome bitmaps become marked.
    std::optional<Pattern> pattern(Va id);
    // Transfer a single clipped row, retaining alpha for a 32-bit bitmap.
    void blend_row(Va id, offscreen::Rect line, std::span<offscreen::Color> row, bool store);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gdi
} // namespace transmute::win64
