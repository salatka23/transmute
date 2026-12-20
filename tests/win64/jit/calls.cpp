#include "win64/engine.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

using namespace transmute::win64;

namespace {
using Byte = std::uint8_t;
constexpr Va code = 0x141001000, stack = 0x510000;
constexpr Va sp = stack + page_size - 16;
void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}
Cpu seed(Va initial, unsigned count) {
    Cpu c;
    c.rflags = 0xad7;
    c.rip = code;
    c.gpr[Rsp] = sp;
    c.gpr[Rax] = initial;
    c.gpr[Rdx] = count;
    c.gpr[R15] = 0x12344321fedcba98;
    return c;
}
void equal(const Cpu& a, const Cpu& b) {
    check(a.rip == b.rip && a.rflags == b.rflags &&
          std::equal(std::begin(a.gpr),std::end(a.gpr),std::begin(b.gpr)), "linked call register state");
}
}

int main() try {
    Memory m;
    m.map(code,page_size,Read|Write|Execute);
    m.map(stack,2*page_size,Read|Write);
    // test eax,1 / jz even / call add / jmp join / even: call xor
    // join: inc ecx / cmp ecx,edx / jne head
    constexpr Byte head[]{
        0xf7,0xc0,1,0,0,0, 0x74,7, 0xe8,51,0,0,0, 0xeb,5, 0xe8,60,0,0,0,
        0xff,0xc1, 0x39,0xd1, 0x75,0xe6
    };
    constexpr Byte odd[]{0x83,0xc0,3,0xc3}, even[]{0x83,0xf0,7,0xc3};
    auto install = [&] {
        m.write(code,head);
        m.write(code+64,odd);
        m.write(code+80,even);
    };
    install();
    Engine jit(m,Mode::Jit), oracle(m,Mode::Interpreter);
    unsigned delta=3;
    auto run = [&](Va value, unsigned rounds, Va budget) {
        auto a=seed(value,rounds), b=a;
        unsigned n=std::min<Va>({rounds,4096,budget/9});
        unsigned expected=value;
        Va cost=0, slot=0;
        for (unsigned i=0; i<n; ++i) {
            const bool add=expected&1;
            expected = add ? expected + delta : expected ^ 7;
            cost += add ? 9 : 8;
            slot = code + (add ? 13 : 20);
        }
        m.write<Va>(sp-8,0);
        const auto start=jit.counters().instructions();
        jit.step(b,budget);
        check(jit.counters().instructions()-start == cost, "branch/call loop not linked or wrong cost");
        check(b.gpr[Rax] == expected && b.gpr[Rcx] == n && b.gpr[Rsp] == sp &&
              b.rip == code+(n == rounds ? 26 : 0), "independent call-loop result");
        if (n == rounds) check(b.rflags == 0x246, "CMP equality flags");
        check(m.read<Va>(sp-8)==slot, "incorrect last pushed return address");
        m.write<Va>(sp-8,0);
        for (Va i=0; i<cost; ++i) oracle.step(a,1);
        equal(a,b);
        check(m.read<Va>(sp-8)==slot, "oracle return address");
    };
    for (unsigned i=0; i<40; ++i) run(~Va{}-i,1+i,1000);
    run(0,8001,100000);
    run(0,37,9);
    run(1,37,287);
    // A small budget must stop at the conditional without pushing.
    auto c=seed(0,4);
    m.write<Va>(sp-8,0);
    jit.step(c,8);
    check(c.rip==code+15 && !m.read<Va>(sp-8), "partial budget crossed branch");
    delta=7;
    m.write<Byte>(code+66,delta);
    run(1,23,1000);
    m.unmap(code,page_size);
    m.map(code,page_size,Read|Write|Execute);
    install();
    delta=3;
    run(1,23,1000);

    // Probe failure is side-effect free. The first fault belongs to CALL.
    m.protect(stack,page_size,Read|Write|Guard);
    c=seed(1,9);
    jit.step(c,1000);
    check(c.rip==code+8 && (m.rights(stack)&Guard), "speculative stack access");
    bool caught=false;
    try { jit.step(c,1000); } catch (const MemoryFault& fault) {
        caught=fault.guard && fault.address==sp-8 && fault.access==Write;
    }
    check(caught && c.rip==code+8 && c.gpr[Rsp]==sp, "faulting CALL changed CPU");
    m.protect(stack,page_size,Read);
    c=seed(0,9);
    jit.step(c,1000);
    check(c.rip==code+15, "linked into a read-only stack");
    m.protect(stack,page_size,Read|Write);
    c=seed(1,9);
    c.gpr[Rsp]=stack+page_size+4;
    jit.step(c,1000);
    check(c.rip==code+8, "page-crossing call slot linked");
    // A leaf observing RSP cannot use the register-only fast path.
    const Byte leaf[]{0x48,0x89,0xe0,0xc3};
    m.write(code+80,leaf);
    c=seed(0,1);
    jit.step(c,1000);
    check(c.rip==code+15,"stack-reading leaf linked");
    for (unsigned i=0; i<10 && c.rip!=code+26; ++i) jit.step(c,100);
    check(c.rip==code+26,"leaf did not return");
    check(c.gpr[Rax]==sp-8,"guest leaf RSP");
    // A 64-bit path can skip the call entirely. The back edge here is
    // fall-through, the limited loop's return address exceeds UINT32_MAX.
    constexpr Byte split[]{
        0x48,0xff,0xc2, 0x48,0x39,0xf2, 0x74,40,
        0x48,0xf7,0xc0,1,0,0,0, 0x75,0xef, 0xe8,58,0,0,0, 0xeb,0xe8
    };
    constexpr Byte add64[]{0x48,0x83,0xc0,1,0xc3};
    m.write(code+16,split);
    m.write(code+96,add64);
    for (unsigned i=0; i<128; ++i) {
        auto a=seed(0x100000000ull+i,0);
        const auto n=1+i%41;
        a.gpr[Rsi]=n;
        a.rip=code+24;
        auto b=a;
        const auto before=jit.counters().instructions();
        const auto expected=5*n+(i&1 ? 0 : 4);
        m.write<Va>(sp-8,0xabad1dea);
        jit.step(b,4096);
        check(jit.counters().instructions()-before==expected && b.rip==code+64 &&
              b.gpr[Rax]==(a.gpr[Rax]|1) && b.gpr[Rdx]==n && b.rflags==0x246,
              "conditional call or fall-through loop edge");
        check(m.read<Va>(sp-8)==(i&1 ? 0xabad1dea : code+38),"skipped call modified stack");
        for (unsigned step=0; step<expected; ++step) oracle.step(a,1);
        equal(a,b);
    }

    // Reject RET with a stack adjustment, a nonlocal callee and an
    // executable return slot, without touching unchosen guest memory.
    m.write<Byte>(code+100,0xc2);
    m.write<std::uint16_t>(code+101,16);
    c=seed(0,0); c.rip=code+24;
    jit.step(c,800);
    check(c.rip==code+33,"linked adjusted RET");
    m.map(code+page_size,page_size,Read|Execute|Guard);
    m.write<unsigned>(code+34,page_size-38);
    c=seed(1,0); c.rip=code+24;
    jit.step(c,800);
    check(c.rip==code+16 && (m.rights(code+page_size)&Guard),"speculative code guard consumption");
    m.write(code+16,split);
    m.write(code+96,add64);
    m.protect(stack,page_size,Read|Write|Execute);
    c=seed(0,0); c.rip=code+24;
    jit.step(c,800);
    check(c.rip==code+33,"executable call slot linked");
    const auto& stats=jit.counters();
    check(stats.call_regions>=45 && stats.call_misses>=3,"unexercised guard or linked entry");
    check(!stats.interpreted && !stats.fallback && stats.invalidations>=3,"call accounting");
    std::printf("call loop jit=%llu links=%llu misses=%llu invalidations=%llu fallback=%llu\n",
                stats.jit_instructions,stats.call_regions,stats.call_misses,
                stats.invalidations,stats.fallback);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"calls: %s\n",e.what());
    return 1;
}
