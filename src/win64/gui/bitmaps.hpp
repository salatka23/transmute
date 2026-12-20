#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/gdi_drawing.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/gui/shell_images.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {
class ResourceApi;

namespace gdi {

// A view into an existing guest DC, valid only during the synchronous draw.
// The process owns the backing bitmap and the DC owns its clipping region.
struct Target {
    offscreen::Surface* surface{};
    std::span<const offscreen::Rect> clip;
    Va bitmap{};
    offscreen::Color brush{}, ink{}, background{};
    Mapping mapping{};
    bool hollow{};
};

class Bitmaps {
public:
    using Handles = std::function<Va()>;
    using Lookup = std::function<Target(Va)>;
    using Selected = std::function<bool(Va)>;
    Bitmaps(ResourceApi* resources, Handles handles, Selected selected);
    ~Bitmaps();

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& c, const Lookup& dc);
    // On success return the attempted bounds, including on a locked DC.
    std::optional<offscreen::Rect> shape(std::string_view name, Call& c, Target dst,
                                         DrawingState& state, Pen pen);
    Va create_default();
    Va toolbar_images(unsigned resource);
    shell_images::Handles shell_icon(shell_images::Glyph glyph, unsigned flags);
    bool destroy(Va id, bool release_default = false);
    offscreen::Surface* surface(Va id);
    Va get_object(Call& c);
    std::optional<offscreen::Size> item_size(Va list, int index) const;
    void draw_item(Va list, int index, offscreen::Surface& target, int x, int y);

    // DIB sections have guest-visible BGR storage. Import before reading a
    // rectangle, and publish only touched pixels before returning to x64.
    void prepare(Va id, offscreen::Rect area);
    void publish(Va id, offscreen::Rect area);
    // Transfer a single clipped row, retaining alpha for a 32-bit bitmap.
    void blend_row(Va id, offscreen::Rect line, std::span<offscreen::Color> row, bool store);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gdi
} // namespace transmute::win64
