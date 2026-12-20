#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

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
};

class Bitmaps {
public:
    using Handles = std::function<Va()>;
    using Lookup = std::function<Target(Va)>;
    Bitmaps(ResourceApi* resources, Handles handles);
    ~Bitmaps();

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& c, const Lookup& dc);
    Va create_default();
    bool destroy(Va id, bool release_default = false);
    offscreen::Surface* surface(Va id);
    Va get_object(Call& c);

    // DIB sections have guest-visible BGR storage. Import before reading a
    // rectangle, and publish only touched pixels before returning to x64.
    void prepare(Va id, offscreen::Rect area);
    void publish(Va id, offscreen::Rect area);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gdi
} // namespace transmute::win64
