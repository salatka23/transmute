#pragma once

#include "win64/abi/call.hpp"

#include <optional>

namespace transmute::win64 {

class ResourceApi;

// Private menu trees and accelerator tables. No NSMenu, menu bar, desktop
// popup, or platform-wide keyboard handler is installed.
class Menus {
public:
    explicit Menus(ResourceApi* resources);
    ~Menus();

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& c);
    Va load(Call& c, Va module, Va name);
    bool contains(Va menu) const;
    bool destroy(Va menu);
    unsigned command(Va handle, unsigned message, Va key) const;
    bool enabled(Va menu, unsigned id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
