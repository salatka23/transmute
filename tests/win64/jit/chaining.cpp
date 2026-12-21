#include "win64/engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>

using namespace transmute::win64;

namespace {

constexpr Va code=0x20000, other=code+page_size, data=0x40000, boundary=0x700000000000ull;
constexpr unsigned rw=Read|Write, rx=Read|Execute;

void check(bool valid,const char* what) {
    if (!valid) throw std::runtime_error(what);
}

void put(Memory& m, Va at, std::initializer_list<std::uint8_t> bytes) {
    m.write(at,bytes.begin(),bytes.size());
}

Cpu start() {
    Cpu c;
    c.rip=code;
    c.gpr[Rax]=0x7ffffffcu;
    c.gpr[Rcx]=data+1;
    c.gpr[Rdx]=data+10;
    return c;
}

void setup(Memory& m) {
    m.map(code,page_size,rw);
    m.map(data,page_size,rw);
    // mov [rcx],eax / add eax,1 / jmp B
    put(m,code,{0x89,0x01,0x83,0xc0,1,0xeb,9});
    // mov ebx,[rcx] / add [rdx],ebx / jmp A
    put(m,code+16,{0x8b,0x19,0x01,0x1a,0xeb,0xea});
    m.protect(code,page_size,rx);
}

void exercise() {
    Memory m, oracle;
    setup(m);
    setup(oracle);
    Engine jit(m,Mode::Jit), interp(oracle,Mode::Interpreter);
    auto c=start();
    jit.step(c,6);
    check(c.rip==code+16 && m.read<unsigned>(data+1)==0x7ffffffcu,"default step crossed a block");
    jit.step(c,6);
    check(c.rip==code && m.read<unsigned>(data+10)==0x7ffffffcu,"initial arithmetic");
    for (Va limit=1;limit<=110;++limit) {
        c=start();
        auto expected=c;
        for (auto* vm : {&m,&oracle}) {
            vm->write(data+1,0u);
            vm->write(data+10,1u);
        }
        const auto before=jit.counters().jit_instructions;
        jit.step(c,limit,boundary);
        const auto count=jit.counters().jit_instructions-before;
        // A successor that does not fit remains for a later prefix decode.
        // Without flat memory a dispatch follows at most 32 hops under the
        // VM lock. With it, the bound is 1024 hops (see engine.cpp).
        const Va hops=m.flat().base ? 1024 : 32;
        const auto want=limit<3 ? limit : std::min<Va>(limit/3,hops)*3;
        check(count==want,"wrong chain extent or budget");
        for (Va i=0;i<count;++i) interp.step(expected,1);
        check(c.rip==expected.rip && c.rflags==expected.rflags &&
              std::equal(std::begin(c.gpr),std::end(c.gpr),std::begin(expected.gpr)) &&
              m.read<unsigned>(data+1)==oracle.read<unsigned>(data+1) &&
              m.read<unsigned>(data+10)==oracle.read<unsigned>(data+10),"linked state differs from x64 oracle");
    }
    c=start();
    jit.step(c,300,code+16);
    check(c.rip==code+16,"entered a service address");
    c=start();
    c.gpr[Rdx]=data+page_size-1;
    m.write<std::uint8_t>(data+page_size-1,0xab);
    bool faulted=false;
    const auto before=jit.counters().jit_instructions;
    try { jit.step(c,20,boundary); }
    catch (const MemoryFault& fault) {
        faulted=fault.access==Write && fault.address==data+page_size;
    }
    check(faulted && c.rip==code+18 && jit.counters().jit_instructions==before+4 &&
          m.read<std::uint8_t>(data+page_size-1)==0xab,"imprecise linked RMW");
    // A throwing path cannot keep the VM lock past the exception.
    m.map(data+page_size,page_size,rw);
    jit.step(c,1);
    check(m.read<unsigned>(data+page_size-1)==0x800000a7u,"fault retry");
    check(!jit.counters().interpreted && !jit.counters().fallback,"unexpected fallback");
}

void patch() {
    Memory m;
    Engine jit(m,Mode::Jit);
    m.map(code,page_size,rw);
    m.map(other,page_size,rw|Execute);
    // mov byte [rcx],42 / jmp rdx, then mov eax,7 / jmp rbx
    put(m,code,{0xc6,1,42,0xff,0xe2});
    put(m,other,{0xb8,7,0,0,0,0xff,0xe3});
    m.protect(code,page_size,rx);
    Cpu c=start();
    c.rip=other;
    c.gpr[Rbx]=code;
    c.gpr[Rcx]=other+1;
    c.gpr[Rdx]=other;
    jit.step(c,2);
    check(c.gpr[Rax]==7 && c.rip==code,"warm patch target");
    jit.step(c,5,boundary);
    check(c.rip==other && c.gpr[Rax]==7,"chained to stale code");
    jit.step(c,2);
    check(c.rip==code && c.gpr[Rax]==42 && jit.counters().invalidations==1,"did not observe patch");
}

void atomic_and_trace() {
    Memory m;
    m.map(code,page_size,rw);
    m.map(data,page_size,rw);
    // mov [rcx],eax / lock inc dword [rcx] / popfq
    put(m,code,{0x89,1,0xf0,0xff,1,0x9d,0x31,0xc0,0xeb,0});
    m.protect(code,page_size,rx);
    Engine jit(m,Mode::Jit);
    Cpu c=start();
    c.rip=code+6;
    jit.step(c,2);
    c=start();
    c.gpr[Rsp]=data+128;
    m.write(data+128,Va{0x102});
    jit.step(c,10,boundary);
    check(c.rip==code+6 && (c.rflags&0x100) && c.gpr[Rax]==0x7ffffffcu &&
          m.read<unsigned>(data+1)==0x7ffffffdu,"crossed POPF trace boundary or lost locked update");
    check(!jit.counters().fallback,"atomic fallback");
}
}

int main() try {
    const auto begin=std::chrono::steady_clock::now();
    exercise();
    patch();
    atomic_and_trace();
    std::printf("linked budgets=110 plus service, trace, atomic, precise fault and SMC checks %.3f ms\n",
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"chaining: %s\n",e.what());
    return 1;
}
