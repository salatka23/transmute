#pragma once

#include "win64/abi/call.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64::stations {

// Window stations and desktops. The process runs on the interactive
// station WinSta0 with its Default desktop. Stations and desktops created
// by the guest are named objects that hold no windows.
bool supports(std::string_view name);
std::optional<Va> dispatch(std::string_view name, Call& c);

} // namespace transmute::win64::stations
