#pragma once
#include "win64/jit/block.hpp"
namespace transmute::win64::jit {
// Empty output chooses the general block compiler.
std::vector<std::uint32_t> lower_loop(std::span<const Decoded> block);

// For a nonempty range the secondary entry requires a pinned readable
// window. A floating-point entry may also return zero to request precise
// re-execution. The translation cache never contains backing pointers.
struct LoopRead {
    unsigned base{}, bytes{};
    std::int64_t displacement{};
    bool floating{};
};
std::vector<std::uint32_t> lower_call_loop(const Memory& memory,
    std::span<const Decoded> head, unsigned& maximum_cost);
std::vector<std::uint32_t> lower_indexed_loop(std::span<const Decoded> block, LoopRead& read);
}
