#pragma once

#include "win64/abi/call.hpp"

#include <optional>

namespace transmute::win64 {
class Streams;
namespace crt {

bool number_export(std::string_view name);
std::optional<Va> numbers(std::string_view name,Call& call,Streams& streams,Va teb);

} // namespace crt
} // namespace transmute::win64
