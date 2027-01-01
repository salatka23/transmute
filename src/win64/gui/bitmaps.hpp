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
struct Pattern {
    enum Kind {
        colours,     // the bitmap's own, with the fourth bytes of 32-bit pixels
        monochrome,  // 1 takes the DC's background colour and 0 its text colour
        hatch,       // 1 takes the brush colour; 0 is a gap in the background
                     // colour, or nothing when the background is transparent
        palette      // indices into the DC's palette
    };
    int width{}, height{};
    std::vector<offscreen::Color> pixels;
    Kind kind{colours};
};

// A view into an existing guest DC, valid only during the synchronous draw.
// The process owns the backing bitmap and the DC owns its clipping region.
struct Target {
    offscreen::Surface* surface{};
    std::span<const offscreen::Rect> clip;
    Va bitmap{};
    offscreen::Color brush{}, ink{}, background{};
    Mapping mapping{};
    std::span<const offscreen::Color> palette{};
    int stretch{1};         // StretchBlt mode, BLACKONWHITE by default
    bool hollow{};
    const Pattern* pattern{};
    Point origin{};
    bool transparent{};  // background mode TRANSPARENT

    offscreen::Color raw_ink{}, raw_background{};  // as set, before palette lookup
    bool monochrome{};  // a 1-bit device: pattern bits are copied as they are
    offscreen::Rect bounds{};

    bool valid() const { return surface != nullptr || bitmap != 0; }
    offscreen::Rect target_area() const { return surface ? surface->area() : bounds; }

    // The brush colour at a device pixel, or nothing where a hatch gap is
    // transparent and the destination is left unchanged.
    std::optional<offscreen::Color> brush_at(int x, int y) const {
        if (!pattern || pattern->pixels.empty()) return brush;
        int px = (x - origin.x) % pattern->width, py = (y - origin.y) % pattern->height;
        if (px < 0) px += pattern->width;
        if (py < 0) py += pattern->height;
        const auto value = pattern->pixels[std::size_t(py) * std::size_t(pattern->width) + std::size_t(px)];
        switch (pattern->kind) {
        case Pattern::monochrome:
            if (monochrome) return value ? 0xffffff : 0;
            return value ? background : ink;
        case Pattern::hatch:
            if (value) return brush;
            if (transparent) return std::nullopt;
            return background;
        case Pattern::palette:
            return palette.empty() ? 0 : palette[value < palette.size() ? value : 0] & 0xffffff;
        default: return value;
        }
    }
};

class Bitmaps {
public:
    using Lookup = std::function<Target(Va)>;
    using Selected = std::function<bool(Va)>;
    using System = std::function<Va(Call&, std::string_view, std::initializer_list<Va>)>;
    Bitmaps(ResourceApi* resources, handles::Table& handles, Selected selected);
    ~Bitmaps();

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& c, const Lookup& dc);
    // On success return the attempted bounds, including on a locked DC.
    std::optional<offscreen::Rect> shape(std::string_view name, Call& c, Target dst,
                                         DrawingState& state, const Stroke& stroke, const Path* path = nullptr);
    Va create_default();
    Va toolbar_images(unsigned resource);
    shell_images::Handles shell_icon(shell_images::Glyph glyph, unsigned flags);
    // The system image list for icons of one size, whose HIMAGELIST is also
    // an IImageList pointer: `allocate` creates that object once per size.
    Va shell_list(int side);
    void bind_shell_lists(std::function<Va(int side)> allocate);
    // A single icon of any size.
    Va shell_glyph(shell_images::Glyph glyph, int width, int height);
    // Stock bitmaps survive. The call unmaps the view of a file mapping.
    bool destroy(Va id, Call* c = nullptr);
    void collect_retired();
    void bind(System system);
    offscreen::Surface* surface(Va id);
    std::optional<offscreen::Rect> area(Va id) const;
    bool backed(Va id) const;
    bool contains(Va id) const;
    bool section(Va id) const;
    int depth(Va id) const;
    // The colour that a drawing call would leave in a bitmap.
    offscreen::Color representable(Va id, offscreen::Color color);
    std::vector<offscreen::Color> color_table(Va id);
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
