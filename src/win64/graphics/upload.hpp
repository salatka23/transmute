#pragma once

#include "win64/memory.hpp"

#include <algorithm>
#include <span>
#include <vector>

namespace transmute::win64::graphics {

// Only for synchronous reads. A checked page (including a guard or
// alias) sends the whole range through Memory::read.
inline std::span<const std::byte> flat_bytes(Memory& memory, Va address, std::size_t size) {
    const auto flat = memory.flat();
    if (flat.base && flat.table && size && address < flat_span && size <= flat_span - address) {
        const auto first = address / page_size, last = (address + size - 1) / page_size;
        if (std::all_of(flat.table + first, flat.table + last + 1, [](auto page) { return page & fast_read; }))
            return {flat.base + address, size};
    }
    return {};
}

inline std::span<const std::byte> upload_bytes(Memory& memory, Va address, std::size_t size,
                                               std::vector<std::byte>& scratch) {
    if (auto bytes = flat_bytes(memory, address, size); !bytes.empty()) return bytes;
    scratch.resize(size);
    memory.read(address, scratch.data(), size);
    return scratch;
}

} // namespace transmute::win64::graphics
