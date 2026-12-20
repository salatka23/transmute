#pragma once

#include "win64/abi/call.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class ResourceApi;

struct GuiStats {
    Va windows{}, paints{}, messages{}, appkit_events{};
};

// One per guest process. Constructing this object opens no application,
// windows or native event sources. A guest window is always offscreen.
class Gui {
public:
    Gui();
    explicit Gui(ResourceApi* resources);
    ~Gui();
    Gui(const Gui&) = delete;
    Gui& operator=(const Gui&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    GuiStats statistics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
