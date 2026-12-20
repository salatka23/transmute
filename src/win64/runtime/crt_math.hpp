#pragma once

#include "win64/abi/call.hpp"

#include <optional>

namespace transmute::win64 {
class Streams;
namespace crt {

bool math_export(std::string_view name);
std::optional<Va> math(std::string_view name, Call& call, GuestThread& thread, Streams& streams);

} // namespace crt
} // namespace transmute::win64
