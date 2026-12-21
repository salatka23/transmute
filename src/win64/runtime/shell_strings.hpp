#pragma once

#include "win64/abi/call.hpp"

#include <functional>
#include <optional>
#include <string_view>

namespace transmute::win64::shell_strings {

// shlwapi string and path helpers that only rewrite caller buffers
// (StrChrW, StrTrimW, PathQuoteSpacesW, PathRelativePathToW, ...).
// The behaviour follows the shlwapi reference on learn.microsoft.com.
bool supports(std::string_view name);

// free_task releases a CoTaskMemAlloc block (StrRetToBuf's STRRET_WSTR).
std::optional<Va> dispatch(std::string_view name, Call& c, const std::function<void(Va)>& free_task);

} // namespace transmute::win64::shell_strings
