#pragma once

#include "win64/abi/call.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64::spooler {

// winspool.drv for a system without installed printers. The local print
// server can be opened (OpenPrinter with no name) and enumerated; every
// printer name is unknown and no printer handle or default printer exists.
bool supports(std::string_view name);
std::optional<Va> dispatch(std::string_view name, Call& c);

} // namespace transmute::win64::spooler
