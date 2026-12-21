#pragma once

#include "win64/abi/call.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64::dde {

// The Dynamic Data Exchange Management Library within one process. String
// and data handles, service registration and conversations are real; a
// conversation reaches only servers registered by this process, whose
// callbacks run synchronously on the calling thread. Other processes are
// never visible, so connecting to them fails with DMLERR_NO_CONV_ESTABLISHED.
// The DDE lParam packing helpers are included.
bool supports(std::string_view name);
std::optional<Va> dispatch(std::string_view name, Call& c);

} // namespace transmute::win64::dde
