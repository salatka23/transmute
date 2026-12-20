#pragma once
#include "win64/jit/block.hpp"
namespace transmute::win64::jit {
// Empty output chooses the general block compiler.
std::vector<std::uint32_t> lower_loop(std::span<const Decoded> block);
}
