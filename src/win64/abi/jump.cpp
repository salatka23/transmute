#include "win64/abi/jump.hpp"

#include <cstring>

namespace transmute::win64 {
namespace {
constexpr Register saved[]{Rbx,Rsp,Rbp,Rsi,Rdi,R12,R13,R14,R15};
} // namespace

JumpBuffer JumpBuffer::capture(const Cpu& cpu,const Memory& memory,Va frame) {
    JumpBuffer result{};
    result.frame=frame;
    for (unsigned i=0;i<9;++i) result.gpr[i]=cpu.gpr[saved[i]];
    result.gpr[1]+=8; // RSP after the setjmp call returns
    result.rip=memory.read<Va>(cpu.gpr[Rsp]);
    result.mxcsr=cpu.mxcsr;
    result.control=cpu.x87.control;
    std::memcpy(result.xmm,cpu.xmm+6,sizeof(result.xmm));
    return result;
}

void JumpBuffer::validate(const Cpu& cpu,const Memory& memory) const {
    const auto sp=gpr[1];
    const auto low=memory.read<Va>(cpu.gs_base+16);
    const auto high=memory.read<Va>(cpu.gs_base+8);
    if ((sp&7) || sp<low || sp>=high || (frame && ((frame&7) || frame<sp || frame>=high)) ||
        (mxcsr & ~0xffffu) || !(memory.rights(rip)&Execute))
        throw std::runtime_error("invalid AMD64 jump buffer");
}

void JumpBuffer::restore(Cpu& out) const {
    for (unsigned i=0;i<9;++i) out.gpr[saved[i]]=gpr[i];
    out.rip=rip;
    out.mxcsr=mxcsr;
    out.x87.control=control;
    std::memcpy(out.xmm+6,xmm,sizeof(xmm));
}

} // namespace transmute::win64
