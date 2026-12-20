#pragma once
#include "win64/jit/block.hpp"
namespace transmute::win64::jit {
// Empty output chooses the general block compiler.
std::vector<std::uint32_t> lower_loop(std::span<const Decoded> block);

// A second entry is usable only with this entire byte range pinned and
// readable. No backing pointer is ever stored in the translation cache.
struct LoopRead {
    unsigned base{}, bytes{};
    std::int64_t displacement{};
};
std::vector<std::uint32_t> lower_call_loop(const Memory& memory,
    std::span<const Decoded> head, unsigned& maximum_cost);
std::vector<std::uint32_t> lower_indexed_loop(std::span<const Decoded> block, LoopRead& read);
}
