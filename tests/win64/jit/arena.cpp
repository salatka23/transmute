#include "win64/engine.hpp"
#include "win64/host/darwin/jit_arena.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace transmute::win64;

namespace {

constexpr Va code=0x200000;
constexpr unsigned stride=128; // Keep final decodes outside the last 15 bytes of a page.
constexpr unsigned operations=20; // MOV, 18 integer additions, JMP
constexpr unsigned count=400000; // enough to fill every slab of an engine

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void fill(Memory& memory) {
    constexpr auto size=((stride*count+page_size-1)/page_size)*page_size;
    memory.map(code,size,Read|Write);
    std::array<std::uint8_t,stride> cell{};
    for (unsigned i=0;i<count;++i) {
        unsigned n=0;
        cell[n++]=0xb8; // mov eax,i
        for (unsigned j=0;j<4;++j) cell[n++]=static_cast<std::uint8_t>(i>>(8*j));
        for (unsigned j=0;j<18;++j) {
            cell[n++]=0x83; // add eax,1
            cell[n++]=0xc0;
            cell[n++]=1;
        }
        cell[n++]=0xff; // jmp rcx
        cell[n++]=0xe1;
        memory.write(code+i*stride,cell.data(),cell.size());
    }
    memory.protect(code,size,Read|Execute);
}

void run(Engine& engine, unsigned i) {
    Cpu cpu;
    cpu.rip=code+i*stride;
    cpu.gpr[Rcx]=0xada;
    engine.step(cpu,operations);
    check(cpu.gpr[Rax]==i+18 && cpu.rip==0xada,"recycled code returned another block's value");
}

// Idle threads keep very little code. Allocating one full-sized arena per
// engine used up the process-wide 1 GiB MAP_JIT reservation at thread 65.
void idle(Memory& memory) {
    std::array<std::unique_ptr<Engine>,96> engines;
    for (unsigned i=0;i<engines.size();++i) {
        engines[i]=std::make_unique<Engine>(memory,Mode::Jit);
        run(*engines[i],i);
    }
    for (unsigned i=0;i<engines.size();++i) {
        run(*engines[i],i);
        const auto& c=engines[i]->counters();
        check(c.cache_hits==1 && c.jit_instructions==operations*2 && !c.interpreted && !c.fallback,
              "small engine lost its cache entry");
    }
}

// Threads that come and go, one after the other, next to the main one. Each
// continues with the code of the one before, unless it has changed since, and
// ends without tearing anything down.
void handover(Memory& memory) {
    constexpr unsigned each=page_size/stride, blocks=4000, changed=2*each, rounds=8; // changed has a page for itself
    const auto patch=[&](std::uint8_t value) {
        const auto at=code+changed*stride+1, page=at&~(page_size-1);
        memory.protect(page,page_size,Read|Write);
        memory.write(at,value);
        memory.protect(page,page_size,Read|Execute);
    };
    auto first=std::make_unique<Engine>(memory,Mode::Jit);
    run(*first,0);
    auto fastest=1e9;
    for (unsigned round=0;round<rounds;++round) {
        std::exception_ptr error;
        std::thread([&] {
            try {
                auto engine=std::make_unique<Engine>(memory,Mode::Jit);
                const auto& c=engine->counters();
                check(!c.instructions() && !c.code_bytes && !c.cache_hits,"new thread with the counters of another");
                for (unsigned i=0;i<blocks;++i) if (i/each!=changed/each) run(*engine,i);
                const unsigned expected=round ? 0 : blocks-each;
                check(c.translations==expected && c.jit_instructions==Va{operations}*(blocks-each) &&
                      (c.code_bytes!=0)==(round==0),"thread did not continue with known code");
                Cpu cpu;
                cpu.rip=code+changed*stride;
                cpu.gpr[Rcx]=0xada;
                engine->step(cpu,operations);
                check(cpu.gpr[Rax]==(round ? round+100 : changed)+18 && c.translations==expected+1,
                      "thread ran code from before a change");
                const auto start=std::chrono::steady_clock::now();
                engine.reset();
                fastest=std::min(fastest,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
            } catch (...) { error=std::current_exception(); }
        }).join();
        if (error) std::rethrow_exception(error);
        patch(static_cast<std::uint8_t>(round+101));
    }
    check(fastest<0.5,"the end of a thread waits for its code to be torn down");
    // All of that goes with the last engine.
    patch(changed);
    first.reset();
    Engine next(memory,Mode::Jit);
    run(next,1);
    check(next.counters().translations==1,"code outlived the engines of its memory");
    std::printf("thread_end_ms=%.4f ",fastest);
}

// A thread that runs gets the mapping before the code of one that has ended.
void exhaustion(Memory& memory) {
    Engine running(memory,Mode::Jit);
    {
        Engine ended(memory,Mode::Jit);
        run(ended,1);
    }
    std::vector<std::unique_ptr<JitArena>> rest;
    for (std::size_t size=64u*1024*1024;size>=64u*1024;) {
        try { rest.push_back(std::make_unique<JitArena>(size)); }
        catch (const JitArena::Exhausted&) { size/=2; }
    }
    run(running,2);
    check(running.counters().translations==1,"first block of the running thread");
}

void rotate(Memory& memory) {
    const auto previous=profiler.enabled;
    profiler.enabled=true;
    Engine engine(memory,Mode::Jit);
    profiler.enabled=previous;
    const auto& counters=engine.counters();
    unsigned n=0;
    while (n<count && !counters.slab_recycles) run(engine,n++);
    check(counters.slab_recycles,"did not exercise arena recycling");
    const auto translated=counters.translations;
    run(engine,n-1);
    check(counters.translations==translated,"newest translation was evicted");
    run(engine,0);
    check(counters.translations==translated+1,"old address survived arena recycling");
    for (unsigned i=0;i<n;i+=997) run(engine,i);
    check(!counters.interpreted && !counters.fallback,"arena pressure caused fallback");
    std::printf("blocks=%u JIT=%llu bytes=%llu ",n,counters.jit_instructions,counters.code_bytes);
}

// Blocks published together keep their own guarded accesses, by the address
// that each block got, until the arena is reset or gone.
void batch() {
    constexpr std::array<std::uint32_t,3> words{0xd503201f,0xd503201f,0xd65f03c0}; // NOP, NOP, RET
    const std::array<std::span<const std::uint32_t>,3> blocks{words,std::span(words).last(2),words};
    constexpr std::array<host::GuardFaultSite,2> first{{{0,8},{4,8}}};
    constexpr std::array<host::GuardFaultSite,1> last{{{4,0}}};
    const std::array<std::span<const host::GuardFaultSite>,3> faults{first,{},last};
    std::array<const void*,3> entries{};
    const auto redirect=[&](unsigned block, unsigned offset) {
        const auto start=reinterpret_cast<std::uintptr_t>(entries[block]);
        const auto to=host::lookup_fault_redirect(start+offset);
        return to ? static_cast<int>(to-start) : -1;
    };
    JitArena arena(65536);
    for (unsigned round=0;round<2;++round) {
        arena.publish_batch(blocks,entries,faults);
        check(redirect(0,0)==8 && redirect(0,4)==8 && redirect(0,8)<0 && redirect(1,0)<0 &&
              redirect(1,4)<0 && redirect(2,0)<0 && redirect(2,4)==0,"fault sites of a batch");
        const auto* more=arena.publish(words,last);
        std::swap(entries[1],more);
        check(redirect(1,4)==0 && redirect(0,0)==8,"fault sites after a batch");
        arena.reset();
        check(redirect(0,0)<0 && redirect(1,4)<0 && redirect(2,4)<0,"fault sites after a reset");
    }
    {
        JitArena other(65536);
        entries[0]=other.publish(words,first);
        check(redirect(0,4)==8,"fault sites of another arena");
    }
    check(redirect(0,4)<0,"fault sites after their arena");
}

}

int main() try {
    const auto start=std::chrono::steady_clock::now();
    Memory memory;
    fill(memory);
    idle(memory);
    handover(memory);
    exhaustion(memory);
    rotate(memory);
    batch();
    std::printf("engines=96 elapsed_ms=%.2f\n",
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"arena: %s\n",e.what());
    return 1;
}
