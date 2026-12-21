#pragma once

#include "win64/abi/call.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64::characters {

// USER32 character classification, case mapping, string stepping and
// ANSI/OEM translation. The ANSI and OEM code pages are both UTF-8, so the
// OEM conversions translate between UTF-16 and UTF-8 or copy bytes.
bool supports(std::string_view name);
std::optional<Va> dispatch(std::string_view name, Call& c);

} // namespace transmute::win64::characters
