#pragma once

#include "win64/abi/call.hpp"

#include <optional>

namespace transmute::win64 {
class Streams;
class VirtualMemory;
namespace crt {
bool string_export(std::string_view name);
std::optional<Va> strings(std::string_view name,Call& call,VirtualMemory& heap);

bool checked_string_export(std::string_view name);
std::optional<Va> checked_strings(std::string_view name,Call& call,Streams& streams,Va teb);
} // namespace crt
} // namespace transmute::win64
