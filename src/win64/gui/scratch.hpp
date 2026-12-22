#pragma once

#include "win64/abi/call.hpp"

#include <stdexcept>

namespace transmute::win64 {

// Guest pages for the structures and strings of one callback. Nested
// callbacks can have multiple of them alive.
struct Scratch {
    Memory& memory;
    static constexpr Va scratch = 0x60000000000;
    Va address = scratch, length;
    explicit Scratch(Memory& m, Va bytes = page_size)
        : memory(m), length((bytes + page_size - 1) & ~(page_size - 1)) {
        while (address <= scratch + 0x100000 - length) {
            const auto part = memory.region(address);
            if (!part.allocation_base && part.end - address >= length) {
                memory.map(address, length, Read | Write);
                return;
            }
            address = part.end;
        }
        throw std::runtime_error("GUI callback nesting limit");
    }
    ~Scratch() { memory.unmap(address, length); }
};

} // namespace transmute::win64
