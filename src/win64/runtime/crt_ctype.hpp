#pragma once

#include "win64/abi/call.hpp"

#include <optional>

namespace transmute::win64::crt {

bool ctype_export(std::string_view name);
std::optional<Va> ctype(std::string_view name, Call& call, bool c_locale = false);

} // namespace transmute::win64::crt
