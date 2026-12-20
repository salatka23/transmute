#pragma once

#include "win64/abi/call.hpp"

#include <optional>

namespace transmute::win64 {
class VirtualMemory;
namespace crt {
bool string_export(std::string_view name);
std::optional<Va> strings(std::string_view name,Call& call,VirtualMemory& heap);
} // namespace crt
} // namespace transmute::win64
