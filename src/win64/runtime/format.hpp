#pragma once

#include "win64/memory.hpp"
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;

// Win64 varargs are guest integer register / stack slots, including the
// integer-register copies of variadic floating-point arguments.
std::string format_guest(Call& call, Va format, unsigned first, bool indirect = false);
// The same for a UTF-16 format with legacy MSVCRT wide specifiers (%s is wide).
std::u16string format_guest_wide(Call& call, Va format, unsigned first, bool indirect = false);

// CRT string formatting. Legacy counted, C99, secure and positional entry
// points differ in the result and in whether a truncated string ends in NUL.
bool supports_buffer_format(std::string_view name);
std::optional<Va> format_buffer(Call&, std::string_view name);

// UCRT stream calls count wide code units even when the stream encodes
// them as multibyte text. Stream::write still owns buffering and CR/LF.
struct StreamOutput {
    std::string bytes;
    Va count;
};
bool supports_common_stream_format(std::string_view name);
StreamOutput format_common_stream(Call&, std::string_view name, bool text_mode);

// USER32 wsprintf and wvsprintf use the same integer conversion rules but
// count destination code units. Indirect arguments are a guest Win64 va_list.
Va format_user(Call& call, bool wide, bool indirect);
// The same conversions rendered to text, with arguments from slot first on
// (SHLWAPI wnsprintf and wvnsprintf), at most `limit` characters of it. The
// narrow form gives one unit for each byte.
std::u16string format_user_text(Call& call, Va format, unsigned first, bool wide, bool indirect, std::size_t limit);

// Render one indexed FormatMessage insertion without exposing a host va_list.
std::u16string format_insert(Call&, std::u16string_view spec, Va value, bool wide);

} // namespace transmute::win64
