#pragma once

#include "win64/memory.hpp"

namespace transmute::win64 {
class Call;
class VirtualMemory;

Va format_message(Call&, VirtualMemory&, bool wide);
unsigned dos_error(unsigned status);

} // namespace transmute::win64
