#pragma once

#include "win64/abi/call.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class ResourceApi;

// Scalar, process-local messages for the offscreen guest queue. Class names
// are matched at delivery so a script can span creation of new controls.
struct GuiCommand {
    enum class Target { Main, Focus, Class };
    Target target;
    std::u16string class_name;
    std::uint32_t message;
    Va wparam;
};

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

    void script(std::vector<GuiCommand> commands);
    std::size_t pending_script() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
