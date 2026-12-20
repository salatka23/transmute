#pragma once

#include "win64/x64/x87_state.hpp"

#include <cstdint>

namespace transmute::win64 {

enum Register : unsigned {
    Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15
};

// Architectural state only. The guest GS selector is modeled by its base,
// independent of Darwin TLS and Apple's reserved x18.
struct Cpu {
    std::uint64_t gpr[16]{};
    std::uint64_t rip{};
    std::uint64_t rflags{2};
    std::uint64_t gs_base{};
    alignas(16) std::uint8_t xmm[16][16]{};
    std::uint32_t mxcsr{0x1f80};
    std::uint32_t tsc_aux{}; // guest processor identity shared by RDTSCP, RDPID and Win32
    alignas(16) std::uint8_t ymm_hi[16][16]{};
    X87State x87{};
};

} // namespace transmute::win64
