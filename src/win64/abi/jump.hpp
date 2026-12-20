#pragma once

#include "win64/cpu.hpp"
#include "win64/memory.hpp"

#include <cstddef>
#include <cstdint>

namespace transmute::win64 {

// Fixed-width AMD64 guest representation. No host jmp_buf or saved
// Darwin machine state participates in a guest nonlocal return.
struct JumpBuffer {
    Va frame{};
    Va gpr[9]{};
    Va rip{};
    std::uint32_t mxcsr{};
    std::uint16_t control{},reserved{};
    std::uint8_t xmm[10][16]{};

    static JumpBuffer capture(const Cpu& cpu,const Memory& memory,Va frame);
    void validate(const Cpu& cpu,const Memory& memory) const;
    void restore(Cpu& out) const;
};
static_assert(sizeof(JumpBuffer)==256 && offsetof(JumpBuffer,rip)==80 &&
              offsetof(JumpBuffer,mxcsr)==88 && offsetof(JumpBuffer,xmm)==96);

} // namespace transmute::win64
