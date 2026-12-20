#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;

// The guest prefix has a deterministic English (US), UTF-8, UTC profile.
// Never use Darwin's process locale, time zone or the user's local settings.
class Locale {
public:
    static bool supports(std::string_view name);
    static std::optional<Va> dispatch(std::string_view name, Call& call);
};

} // namespace transmute::win64
