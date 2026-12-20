#include "win64/abi/call.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace transmute::win64;

namespace {
void require(bool condition,const char* why) {
    if (!condition) throw std::runtime_error(why);
}

void test(Mode mode) {
    Memory memory;
    constexpr Va code=0x10000, stack=0x20000, service=service_base+32;
    memory.map(code,page_size,Read|Write);
    // movsd xmm0,xmm1 ; addsd xmm0,[rsp+40] ; ret
    constexpr std::uint8_t addition[]={0xf2,0x0f,0x10,0xc1,0xf2,0x0f,0x58,0x44,0x24,0x28,0xc3};
    memory.write(code,addition,sizeof(addition));
    memory.protect(code,page_size,Read|Execute);
    memory.map(stack,2*page_size,Read|Write);
    GuestThread t(memory,mode,500);
    for (unsigned i=0;i<16;++i) {
        t.cpu.gpr[i]=0x12340000+i;
        std::memset(t.cpu.xmm[i],0x40+i,16);
        std::memset(t.cpu.ymm_hi[i],0x80+i,16);
    }
    t.cpu.gpr[Rsp]=stack+2*page_size-8;
    t.cpu.rip=0x13572468;
    t.cpu.rflags=0x246;
    t.cpu.gs_base=0x1234000;
    const auto saved=t.cpu;
    Call host(t);
    constexpr Va nan=0x7ff8123456789abc;
    const std::array<Va,7> args{0x80000000,0xabcdef9876,nan,0x40200000,0xc0e00000,42,0x4019000000000000};
    t.service=[&](GuestThread& frame) {
        auto& cpu=frame.cpu;
        Call nested(frame);
        const auto rsp=cpu.gpr[Rsp];
        require(cpu.rip==service && (rsp&15)==8 && memory.read<Va>(rsp)==return_pc,"Win64 frame");
        require(cpu.gpr[Rcx]==saved.gpr[Rcx] && cpu.gpr[Rdx]==args[1] &&
                cpu.gpr[R8]==saved.gpr[R8] && cpu.gpr[R9]==saved.gpr[R9],"no vararg GPR duplication");
        require(std::bit_cast<std::uint32_t>(nested.fp<float>(0))==0x80000000 &&
                std::bit_cast<Va>(nested.fp<double>(2))==nan && nested.fp<float>(3)==2.5f,"XMM argument slots");
        require(nested.fp<float>(4)==-7.0f && nested.arg(5)==42 && nested.fp<double>(6)==6.25,
                "stack slots after home area");
        for (unsigned i=0;i<4;++i) memory.write<Va>(rsp+8*(i+1),0x1111+i);
        const std::array<Va,5> sum{7,std::bit_cast<Va>(2.25),8,9,std::bit_cast<Va>(-1.75)};
        const auto total=nested.callback_fp(code,sum,CallbackFp{{0,8,0,0},8});
        require(total==std::bit_cast<Va>(0.5) && cpu.gpr[Rsp]==rsp && cpu.rip==service,"nested x64 return");
        cpu.gpr[R12]=0;
        cpu.rflags=2;
        cpu.mxcsr^=0x6000;
        std::memset(cpu.xmm[6],0,16);
        std::memset(cpu.ymm_hi[15],0,16);
        nested.return_float(std::bit_cast<double>(nan));
        frame.complete(0xbeef);
    };
    const auto result=host.callback_fp(service,args,CallbackFp{{4,0,8,4},8});
    require(result==nan && t.callbacks==2 && t.service_count==1 && !t.bridge,"full XMM0 result bits");
    require(!std::memcmp(t.cpu.gpr,saved.gpr,sizeof(saved.gpr)) &&
            !std::memcmp(t.cpu.xmm,saved.xmm,sizeof(saved.xmm)) &&
            !std::memcmp(t.cpu.ymm_hi,saved.ymm_hi,sizeof(saved.ymm_hi)) &&
            t.cpu.mxcsr==saved.mxcsr && t.cpu.rip==saved.rip && t.cpu.rflags==saved.rflags &&
            t.cpu.gs_base==saved.gs_base,"caller register state");
    for (const auto layout : {CallbackFp{{2},8},CallbackFp{{0,8},4},CallbackFp{{},16}}) {
        bool rejected=false;
        try { host.callback_fp(service,std::span(args).first(1),layout); }
        catch (const std::invalid_argument&) { rejected=true; }
        require(rejected && t.callbacks==2 && t.cpu.gpr[Rsp]==saved.gpr[Rsp],"reject invalid layout before calling");
    }
    const auto& counters=t.engine.counters();
    require(counters.instructions()==3 && !counters.fallback &&
            (mode==Mode::Interpreter ? counters.interpreted==3 : counters.jit_instructions==3),
            "expected three real guest instructions");
}
}

int main() {
    const auto start=std::chrono::steady_clock::now();
    test(Mode::Interpreter);
    test(Mode::Jit);
    std::printf("mixed Win64 arguments and nested FP returns in %.3f ms\n",
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
}
