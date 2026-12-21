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
    std::size_t count() const;
    bool destroy(Va menu);
    std::optional<unsigned> command(Va handle, unsigned message, Va key, unsigned modifiers) const;
    struct Action { Va popup; unsigned position; bool enabled; };
    std::optional<Action> action(Va menu, unsigned id) const;
    Va system_menu(Call& c,unsigned style);
    // A command item anywhere in the tree, for a scripted popup selection.
    struct Selection { Va menu; unsigned position; bool enabled; unsigned style; };
    std::optional<Selection> select(Va menu, unsigned id) const;
    unsigned style(Va menu) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
