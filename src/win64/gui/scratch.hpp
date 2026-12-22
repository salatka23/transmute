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

// Large temporary guest buffers, such as whole metafiles handed to callbacks.
struct Staging {
    Memory& memory;
    Va address = 0x62100000000, length;
    explicit Staging(Memory& m, Va bytes)
        : memory(m), length((std::max<Va>(bytes, 1) + page_size - 1) & ~(page_size - 1)) {
        while (address <= 0x62200000000 - length) {
            const auto part = memory.region(address);
            if (!part.allocation_base && part.end - address >= length) {
                memory.map(address, length, Read | Write);
                return;
            }
            address = part.end;
        }
        throw std::runtime_error("GUI staging exhausted");
    }
    ~Staging() { memory.unmap(address, length); }
};

} // namespace transmute::win64
