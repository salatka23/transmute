#pragma once

#include <cstdint>

namespace transmute::win64 {

// Fixed-width private status channel shared by native runner processes.
// A guest DWORD exit can be nonzero even when the host ran without error.
struct ChildReport {
    std::uint64_t count{}, missing{}, nonzero{}, first_nonzero{};
    std::uint64_t jit_instructions{}, interpreted{}, fallback{}, exceptions{};

    void append(const ChildReport& other) {
        count += other.count;
        missing += other.missing;
        nonzero += other.nonzero;
        if (!first_nonzero) first_nonzero = other.first_nonzero;
        jit_instructions += other.jit_instructions;
        interpreted += other.interpreted;
        fallback += other.fallback;
        exceptions += other.exceptions;
    }
};

} // namespace transmute::win64
