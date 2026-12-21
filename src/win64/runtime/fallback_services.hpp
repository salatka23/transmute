#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;

// Narrow Win32 entry points that the graphics/games corpus needs before it
// reaches a renderer and that no other service implements yet. Dispatch
// consults them last, so a fuller implementation elsewhere takes over.
namespace fallback_services {
bool exported(std::string_view library, std::string_view name);
std::optional<Va> dispatch(std::string_view library, std::string_view name, Call& call);
} // namespace fallback_services

} // namespace transmute::win64
