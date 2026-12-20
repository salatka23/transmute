#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {
class Call;

class Text {
public:
    static bool valid_code_page(unsigned cp);
    static std::u16string decode_bytes(unsigned cp, std::string_view text);
    static std::string encode_bytes(unsigned cp, std::u16string_view text);
    static std::uint16_t character_flags(char16_t ch);
    static char16_t change_case(char16_t ch, bool upper);
    static bool supports(std::string_view name);
    static std::optional<Va> dispatch(std::string_view name, Call& call);
};
} // namespace transmute::win64
