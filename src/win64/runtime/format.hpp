#pragma once

#include "win64/memory.hpp"
#include <string>

namespace transmute::win64 {

class Call;

// Win64 varargs are guest integer register / stack slots, including the
// integer-register copies of variadic floating-point arguments.
std::string format_guest(Call& call, Va format, unsigned first);

// USER32 wsprintf and wvsprintf use the same integer conversion rules but
// count destination code units. Indirect arguments are a guest Win64 va_list.
Va format_user(Call& call, bool wide, bool indirect);

} // namespace transmute::win64
