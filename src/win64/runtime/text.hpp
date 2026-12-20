#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {
class Call;

class Text {
public:
    static std::uint16_t character_flags(char16_t ch);
    static char16_t change_case(char16_t ch, bool upper);
    static bool supports(std::string_view name);
    static std::optional<Va> dispatch(std::string_view name, Call& call);
};
} // namespace transmute::win64
