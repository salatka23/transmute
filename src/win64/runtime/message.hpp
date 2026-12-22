#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <optional>
#include <string>

namespace transmute::win64 {
class Call;
class VirtualMemory;

// The text a module's message table has for an ID; null with the error otherwise.
using ModuleMessages = std::function<std::optional<std::u16string>(Va module, unsigned id, unsigned language,
                                                                   unsigned& error)>;
Va format_message(Call&, VirtualMemory&, bool wide, const ModuleMessages& modules);
// Our description of a Win32 error or HRESULT, with a line end.
std::optional<std::u16string> system_message(unsigned code);
unsigned dos_error(unsigned status);

} // namespace transmute::win64
