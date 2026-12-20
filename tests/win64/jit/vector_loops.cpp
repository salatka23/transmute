// Guarded vector loops must agree with the single-instruction oracle at
// every exit, including a failed speculative run and a partial budget.
#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

#pragma STDC FENV_ACCESS ON

using namespace transmute::win64;

namespace {
using U=std::uint32_t;
using Lanes=std::array<U,4>;
constexpr Va code=0x410000, data=0x420000;
constexpr U one=0x3f800000, two=0x40000000, tiny=0x00800000;
constexpr Lanes fill(U value) { return {value,value,value,value}; }
constexpr std::uint8_t add[]{0xc5,0xe8,0x58,0xc9,0xff,0xca,0x75,0xf8};
constexpr std::uint8_t fma_code[]{0xc4,0xe2,0x69,0xb8,0xcb,0xff,0xca,0x75,0xf7};
constexpr std::uint8_t integer[]{
    0x0f,0xb6,0xc8,0xc1,0xe1,0x04,0xc4,0xc1,0x79,0xfe,0x04,0x09,
    0xff,0xc0,0x39,0xc2,0x75,0xee
};
constexpr std::uint8_t indexed_add[]{
    0x0f,0xb6,0xc8,0xc1,0xe1,0x04,0xc4,0xc1,0x70,0x58,0x0c,0x09,
    0xff,0xc0,0x39,0xc2,0x75,0xee
};
constexpr std::uint8_t indexed_fma[]{
    0x0f,0xb6,0xc8,0xc1,0xe1,0x04,0xc4,0xc2,0x61,0xb8,0x0c,0x09,
    0xff,0xc0,0x39,0xc2,0x75,0xee
};
void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void set(Cpu& cpu,unsigned reg,const Lanes& lanes) { std::memcpy(cpu.xmm[reg],lanes.data(),16); }
Lanes get(const Cpu& cpu,unsigned reg) {
    Lanes lanes{};
    std::memcpy(lanes.data(),cpu.xmm[reg],16);
    return lanes;
}
Cpu seed(unsigned rounds) {
    Cpu c;
    c.rip=code;
    c.rflags=0x203;
    c.gpr[R9]=data;
    c.gpr[Rdx]=rounds;
    std::memset(c.ymm_hi,0x5a,sizeof(c.ymm_hi));
    set(c,2,fill(one));
    set(c,3,fill(two));
    return c;
}
void equal(const Cpu& x,const Cpu& y) {
    require(x.rip==y.rip && x.rflags==y.rflags && x.mxcsr==y.mxcsr &&
            !std::memcmp(x.gpr,y.gpr,sizeof(x.gpr)) && !std::memcmp(x.xmm,y.xmm,sizeof(x.xmm)) &&
            !std::memcmp(x.ymm_hi,y.ymm_hi,sizeof(x.ymm_hi)),"vector loop architectural mismatch");
}
struct HostEnvironment {
    Va control{}, status{};
    HostEnvironment() {
        asm volatile("mrs %0,fpcr\n mrs %1,fpsr" : "=r"(control),"=r"(status) : : "memory");
    }
    void install() const {
        asm volatile("msr fpcr,%0\n msr fpsr,%1" : : "r"(control),"r"(status) : "memory");
    }
    bool operator==(const HostEnvironment&) const = default;
};
struct Harness {
    Memory memory;
    Engine jit{memory,Mode::Jit}, reference{memory,Mode::Interpreter};
    Harness() {
        memory.map(code,page_size,Read|Write|Execute);
        memory.map(data,2*page_size,Read|Write);
        for (Va i=0;i<256;++i) memory.write(data+i*16,fill(one));
    }
    Cpu run(Cpu c,Va budget,Va expected=0) {
        auto other=c;
        const auto start=jit.counters().instructions();
        jit.step(c,budget);
        const auto retired=jit.counters().instructions()-start;
        require(retired && retired<=budget && jit.counters().fallback==0,"invalid progress");
        if (expected && retired!=expected) {
            std::fprintf(stderr,"expected %llu guest instructions, got %llu\n",expected,retired);
            throw std::runtime_error("loop did not link or exceeded its budget");
        }
        for (Va i=0;i<retired;++i) reference.step(other,1);
        equal(c,other);
        return c;
    }
};
}

int main() try {
    const auto started=std::chrono::steady_clock::now();
    Harness h;
    h.memory.write(code,integer);
    auto c=h.run(seed(257),100000,257*6);
    require(c.gpr[Rax]==257 && c.gpr[Rcx]==0 && c.rflags==0x246 &&
            get(c,0)==fill(one*257u) && c.ymm_hi[0][15]==0 && c.ymm_hi[1][0]==0x5a,
            "known VPADDD result");
    h.run(seed(8192),100000,4096*6);
    h.run(seed(101),31,30);
    h.run(seed(301),5,5);
    c=seed(260); c.gpr[Rax]=254;
    h.run(c,400,36);
    require(h.jit.counters().indexed_blocks>=4,"no guarded vector loads");

    // These nearly identical bodies permit an out-of-range address.
    // Even when the first load is valid they must use the general JIT.
    auto unsafe=std::to_array(integer);
    unsafe[5]=5; // a wider scale
    h.memory.write(code,unsafe);
    h.run(seed(4),100,6);
    unsafe=std::to_array(integer);
    unsafe[2]=0xcc; // AH (the low-byte fold must never read AL instead)
    h.memory.write(code,unsafe);
    c=seed(0x107); c.gpr[Rax]=0x103;
    h.run(c,100,6);
    unsafe=std::to_array(integer);
    unsafe[7]=0xe1; unsafe[11]=0x08; // [rax+rcx], RAX changes after the load
    h.memory.write(code,unsafe);
    c=seed(data+4); c.gpr[Rax]=data;
    h.run(c,100,6);

    h.memory.write(code,indexed_add);
    c=h.run(seed(263),10000,263*6);
    require(get(c,1)==fill(std::bit_cast<U>(263.0f)) && c.mxcsr==0x1f80,"known VADDPS result");
    h.memory.write(code,indexed_fma);
    c=h.run(seed(300),10000,300*6);
    require(get(c,1)==fill(std::bit_cast<U>(600.0f)) && c.mxcsr==0x1f80,"known FMA result");
    // A later exceptional operand forces a precise restart, with no
    // writes to guest state by the earlier speculatively executed lanes.
    h.memory.write(data+73*16,fill(1));
    c=h.run(seed(90),10000,6);
    require(c.mxcsr==0x1f80 && get(c,1)==fill(two),"early speculative state escaped");
    h.memory.write(data+73*16,fill(one));
    h.memory.protect(data+page_size,page_size,Read|Guard);
    c=seed(256);
    c.gpr[R9]+=1;
    h.run(c,10000,6);
    require(h.memory.rights(data+page_size)&Guard,"speculation consumed a guard");
    c.gpr[Rax]=255;
    bool fault=false;
    try { h.jit.step(c,1000); }
    catch (const MemoryFault& e) { fault=e.guard && e.address==data+page_size && e.access==Read; }
    require(fault && c.rip==code+6 && c.gpr[Rcx]==4080 && c.gpr[Rax]==255 &&
            c.ymm_hi[1][0]==0x5a,"split-page SIMD fault precision");

    h.memory.write(code,add);
    c=h.run(seed(8195),100000,4096*3);
    require(get(c,1)==fill(std::bit_cast<U>(4096.0f)) && c.gpr[Rdx]==4099 &&
            c.rip==code && (c.rflags&1),"register accumulation or carry");
    h.run(seed(16),11,9);
    {
        const HostEnvironment saved;
        auto sentinel=saved;
        sentinel.control=(1u<<25)|(1u<<24)|(2u<<22);
        sentinel.status=(1u<<27)|2u;
        sentinel.install();
        auto a=seed(4);
        set(a,1,fill(one)); set(a,2,fill(0x33000000));
        h.jit.step(a,12);
        const auto after_success=HostEnvironment{};
        auto b=seed(4);
        set(b,1,fill(0x7fc00042));
        h.jit.step(b,12);
        const auto after_retry=HostEnvironment{};
        saved.install();
        require(sentinel==after_success && sentinel==after_retry && a.mxcsr==0x1fa0 &&
                a.gpr[Rdx]==0 && b.gpr[Rdx]==3 && get(b,1)==fill(0x7fc00042),
                "host FP control/status or restart leak");
    }
    c=seed(5); set(c,1,fill(one)); set(c,2,fill(0x33000000));
    c=h.run(c,1000,15);
    require(c.mxcsr==0x1fa0 && get(c,1)==fill(one) && c.rflags==0x247,"masked precision");
    for (unsigned rounding=1;rounding<=3;++rounding) {
        c=seed(9); c.mxcsr|=rounding<<13; set(c,1,fill(one)); set(c,2,fill(0x33000000));
        h.run(c,1000,3);
    }
    c=seed(7); c.mxcsr&=~0x1000u; set(c,1,fill(one)); set(c,2,fill(0x33000000));
    bool trap=false;
    try { h.jit.step(c,1000); }
    catch (const CpuFault& e) { trap=e.code==0xc000008f && e.address==code; }
    require(trap && c.rip==code && c.gpr[Rdx]==7 && c.ymm_hi[1][0]==0x5a &&
            get(c,1)==fill(one) && (c.mxcsr&32),"unmasked precision trap");
    c=seed(7); set(c,1,fill(0x7fc00012)); set(c,2,fill(0x7fc00034));
    h.run(c,1000,3);
    c=seed(7); set(c,1,fill(tiny+1)); set(c,2,fill(tiny|0x80000000));
    c=h.run(c,1000,3);
    require(get(c,1)==fill(1),"exact subnormal output");
    // A signaling NaN with invalid-operation unmasked must fault at
    // the original RIP without changing the prior YMM or flags.
    c=seed(7); c.mxcsr&=~0x80u; set(c,2,fill(0x7f800001));
    trap=false;
    try { h.jit.step(c,1000); }
    catch (const CpuFault& e) { trap=e.code==0xc0000090 && e.address==code; }
    require(trap && c.rip==code && c.gpr[Rdx]==7 && c.rflags==0x203 &&
            c.ymm_hi[1][0]==0x5a && get(c,1)==fill(0) && (c.mxcsr&1),"signaling NaN trap");
    h.memory.write(code,fma_code);
    c=h.run(seed(151),1000,151*3);
    require(get(c,1)==fill(std::bit_cast<U>(302.0f)),"register FMA");
    std::mt19937 prng(0x1ab5ee4);
    for (unsigned op=0;op<4;++op) {
        switch (op) {
        case 0: h.memory.write(code,add); break;
        case 1: h.memory.write(code,fma_code); break;
        case 2: h.memory.write(code,indexed_add); break;
        case 3: h.memory.write(code,indexed_fma); break;
        }
        for (unsigned i=0;i<1400;++i) {
            c=seed(2+prng()%31);
            for (unsigned r=1;r<=3;++r) {
                Lanes input;
                for (auto& x:input) x=prng();
                set(c,r,input);
            }
            c.mxcsr|=prng()&0x807f;
            h.run(c,1000);
        }
    }
    const auto& counters=h.jit.counters();
    require(counters.fp_loops>=4 && counters.fp_misses>=8 && counters.indexed_misses>=3,
            "missing speculative success or precise JIT restart");
    require(counters.invalidations>=5 && counters.jit_instructions && !counters.interpreted,
            "code replacement or strict JIT");
    std::printf("vector loops, 5600 random cases, %llu translated, %llu indexed, "
                "%llu FP loops, %llu FP retries, zero fallback, %.2f ms\n",
        counters.jit_instructions,counters.indexed_blocks,counters.fp_loops,counters.fp_misses,
        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"vector loop test: %s\n",e.what());
    return 1;
}
