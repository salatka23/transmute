#pragma once

#include "win64/x64/x64.hpp"

namespace transmute::win64 {

void interpret_simd(Cpu& cpu, Memory& memory, const Decoded& instruction);

} // namespace transmute::win64
