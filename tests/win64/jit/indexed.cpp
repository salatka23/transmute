#include "win64/engine.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

using namespace transmute::win64;

namespace {
constexpr Va code = 0x401000, data = 0x490000;
void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}
void equal(const Cpu& a, const Cpu& b) {
    check(a.rip == b.rip && a.rflags == b.rflags &&
          std::equal(std::begin(a.gpr),std::end(a.gpr),std::begin(b.gpr)), "indexed loop state");
}
}

int main() try {
    Memory memory;
    memory.map(code,page_size,Read|Write|Execute);
    memory.map(data,2*page_size,Read|Write);
    std::array<unsigned,1024> table;
    for (unsigned i=0; i<table.size(); ++i) table[i]=(i+19)*0x45d9f3bu;
    memory.write(data,table);
    memory.protect(data,page_size,Read);
    // mov ecx,eax; and ecx,1023; xor eax,[rbx+rcx*4]; rol eax,1
    // lea eax,[rax+rdx]; dec edx; jne loop
    const std::uint8_t body[]{
        0x89,0xc1, 0x81,0xe1,0xff,3,0,0, 0x33,4,0x8b, 0xd1,0xc0, 0x8d,4,0x10,
        0xff,0xca, 0x75,0xec
    };
    memory.write(code,body);
    Engine jit(memory,Mode::Jit), oracle(memory,Mode::Interpreter);
    auto seed = [](Va base, Va value, Va count) {
        Cpu c;
        c.rip=code;
        c.rflags=0xad7;
        c.gpr[Rax]=value;
        c.gpr[Rbx]=base;
        c.gpr[Rdx]=count;
        return c;
    };
    auto run = [&](Cpu a, Va budget, Va expected) {
        auto b=a;
        const auto start=jit.counters().instructions();
        jit.step(b,budget);
        const auto retired=jit.counters().instructions()-start;
        if (retired != expected)
            std::fprintf(stderr,"base=%llx n=%llu budget=%llu expected=%llu retired=%llu hits=%llu misses=%llu\n",
                         a.gpr[Rbx],a.gpr[Rdx],budget,expected,retired,
                         jit.counters().indexed_blocks,jit.counters().indexed_misses);
        check(retired == expected, "wrong iteration count or indexed loop not linked");
        for (Va i=0; i<retired; ++i) oracle.step(a,1);
        equal(a,b);
    };
    run(seed(data,0xffffffff,255),5000,7*255);
    run(seed(data,0x7ffffff0,8193),100000,7*4096);
    run(seed(data,13,9),16,14);
    run(seed(data,219,3),6,6);
    // The full range would enter a guard. A single valid read must not trip
    // the guard during speculative validation or assume that surrounding memory is valid.
    memory.protect(data+page_size,page_size,Read|Guard);
    run(seed(data+1,0,1),700,7);
    check(memory.rights(data+page_size) & Guard,"speculative guard consumption");
    auto fault = seed(data+1,1023,10);
    bool trapped=false;
    try { jit.step(fault,700); }
    catch (const MemoryFault& e) {
        trapped = e.guard && e.address == data + page_size && e.access == Read;
    }
    check(trapped && fault.rip == code+8 && fault.gpr[Rcx]==1023 &&
          fault.gpr[Rax]==1023 && fault.gpr[Rdx]==10, "cross-page fault precision");
    check(!(memory.rights(data+page_size)&Guard),"guard not consumed by actual read");
    memory.protect(data,page_size,None);
    fault = seed(data,19,10);
    trapped=false;
    try { jit.step(fault,700); }
    catch (const MemoryFault& e) { trapped=!e.guard && e.address==data+19*4; }
    check(trapped && fault.rip==code+8,"stale readable window after protect");
    memory.unmap(data,page_size);
    memory.map(data,page_size,Read|Write);
    run(seed(data,0xffffffff,71),5000,7*71);
    // A 64-bit load from base-16, with a pre-existing budget prefix
    // and a different scale and mask. All 8 bytes must be accessible.
    const std::uint8_t wide[]{
        0x48,0x89,0xc1, 0x48,0x81,0xe1,0xff,1,0,0, 0x48,0x03,0x44,0xcb,0xf0,
        0x48,0x89,0xc7, 0x48,0xc1,0xcf,0x15, 0x48,0x31,0xf8,
        0xff,0xca, 0x75,0xe3
    };
    memory.write(data,table);
    memory.write(code,wide);
    run(seed(data+16,~Va{},77),3,3);
    run(seed(data+16,~Va{},77),2000,8*77);
    check(jit.counters().indexed_blocks >= 5 && jit.counters().indexed_misses >= 3,
          "guard or dynamic-base bounds not tested");
    // A changed base register must disqualify an apparently similar access.
    std::vector<std::uint8_t> mutated{0x48,0x83,0xc3,0x04}; // add rbx,4
    mutated.insert(mutated.end(),std::begin(body),std::end(body));
    mutated.back() -= 4;
    memory.write(code,mutated.data(),mutated.size());
    run(seed(data,0,3),5000,8);
    const auto& c=jit.counters();
    check(!c.fallback && !c.interpreted && c.invalidations,"incorrect indexed loop accounting");
    std::printf("indexed loop checks passed, jit=%llu invalidations=%llu fallback=%llu\n",
                c.jit_instructions,c.invalidations,c.fallback);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"indexed: %s\n",e.what());
    return 1;
}
