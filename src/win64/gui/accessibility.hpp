#pragma once

#include "win64/abi/call.hpp"

#include <functional>
#include <optional>
#include <string_view>

namespace transmute::win64::accessibility {

// oleacc.dll object references. A server answers WM_GETOBJECT with the
// LRESULT that LresultFromObject issues for its own object; clients in the
// process turn it back into an interface. There are no system proxies for
// standard windows, so CreateStdAccessibleObject reports E_NOTIMPL.
bool supports(std::string_view name);

struct Host {
    // Runs work with a guest-writable pointer slot.
    std::function<Va(const std::function<Va(Va)>&)> with_slot;
    // Sends WM_GETOBJECT to a window, or nothing if it is not a window.
    std::function<std::optional<Va>(Va hwnd, Va lparam)> get_object;
};

std::optional<Va> dispatch(std::string_view name, Call& c, const Host& host);

} // namespace transmute::win64::accessibility
