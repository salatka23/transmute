#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {
class Call;

class Text {
public:
    static bool supports(std::string_view name);
    static std::optional<Va> dispatch(std::string_view name, Call& call);
};
} // namespace transmute::win64
