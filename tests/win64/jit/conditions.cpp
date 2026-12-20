#include "win64/engine.hpp"
#include "win64/jit/block.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <span>
#include <stdexcept>

using namespace transmute::win64;

namespace {
using Byte = std::uint8_t;
constexpr Va code = 0x20000, data = 0x30000, end = data + page_size;
constexpr Va limit = Va{1} << 47, edge = limit - 32;
constexpr Va sentinel = 0x89abcdef76543210;

// Spell out both members of each pair independently of the interpreter's
// condition() and the JIT's bit positions and inversion logic.
bool predicate(unsigned cc, unsigned state) {
    const bool c = state & 1, p = state & 2, z = state & 4, s = state & 8, o = state & 16;
    const std::array truth{o, !o, c, !c, z, !z, c || z, !c && !z, s, !s, p, !p,
                           s != o, s == o, z || (s != o), !z && (s == o)};
    return truth[cc];
}

Cpu initial(unsigned state, bool extra) {
    Cpu cpu;
    constexpr std::array<unsigned,5> positions{0,2,6,7,11};
    for (unsigned i = 0; i < positions.size(); ++i)
        if (state & (1u << i)) cpu.rflags |= Va{1} << positions[i];
    // Include AF, TF, IF, DF, RF, AC and ID. GuestThread owns #DB delivery.
    // A one-instruction engine step must leave TF and all other bits intact.
    if (extra) cpu.rflags |= 0x250710;
    for (unsigned i = 0; i < 16; ++i) cpu.gpr[i] = 0x123456789abcdef0 + i * 0x0101010101010101;
    cpu.gpr[Rdx] = data;
    cpu.gs_base = 0x12340000;
    cpu.fs_base = 0x56780000;
    cpu.tsc_aux = 42;
    cpu.mxcsr = 0x3f80;
    std::memset(cpu.xmm,0x5a,sizeof(cpu.xmm));
    std::memset(cpu.ymm_hi,0xa5,sizeof(cpu.ymm_hi));
    cpu.x87.ip = 0xcafe;
    return cpu;
}

bool same(const Cpu& a, const Cpu& b) {
    return a.rip == b.rip && a.rflags == b.rflags && a.gs_base == b.gs_base &&
        a.fs_base == b.fs_base && a.tsc_aux == b.tsc_aux && a.mxcsr == b.mxcsr &&
        std::equal(std::begin(a.gpr),std::end(a.gpr),std::begin(b.gpr)) &&
        !std::memcmp(a.xmm,b.xmm,sizeof(a.xmm)) && !std::memcmp(a.ymm_hi,b.ymm_hi,sizeof(a.ymm_hi)) &&
        a.x87 == b.x87;
}

struct Fault {
    unsigned code{};
    Va address{};
    bool operator==(const Fault&) const = default;
};

struct Suite {
    Memory memory;
    Engine interp{memory,Mode::Interpreter}, jit{memory,Mode::Jit};
    unsigned cases{}, faults{};

    Suite() {
        memory.map(code,page_size,Read|Write|Execute);
        memory.map(limit-page_size,page_size,Read|Write|Execute);
        memory.map(data,page_size,Read|Write);
    }

    void install(Va at, std::initializer_list<Byte> bytes) {
        memory.write(at,bytes.begin(),bytes.size());
        // Register-only forms and canonical direct branches need no helper.
        // This also catches a correct but out-of-line condition evaluation.
        const auto d = decode(memory,at);
        if (d.src.kind == Kind::Mem || d.dst.kind == Kind::Mem || at == edge) return;
        const auto words = jit::lower(std::span(&d,1));
        for (auto word : words)
            if ((word & 0xfffffc1f) == 0xd63f0000) throw std::runtime_error("condition called a helper");
    }

    void verify(const Cpu& input, const Cpu& expected, Fault fault = {}, Va word = sentinel) {
        for (auto* engine : {&interp,&jit}) {
            memory.write(data,sentinel);
            auto cpu = input;
            const auto before = engine->counters().instructions();
            Fault actual;
            try { engine->step(cpu,1); }
            catch (const CpuFault& f) { actual = {f.code,f.address}; }
            catch (const MemoryFault& f) { actual = {f.access,f.address}; }
            if (actual != fault || !same(cpu,expected) || memory.read<Va>(data) != word ||
                engine->counters().instructions() != before + (fault.code ? 0 : 1)) {
                std::fprintf(stderr,"%s cc=%u pc=%#llx flags=%#llx RIP=%#llx/%#llx fault=%#x/%#x\n",
                    engine == &jit ? "jit" : "interp",unsigned(decode(memory,input.rip).cc),
                    input.rip,input.rflags,cpu.rip,expected.rip,actual.code,fault.code);
                throw std::runtime_error("condition state, memory, fault or retirement mismatch");
            }
        }
        ++cases;
        if (fault.code) ++faults;
    }

    void run(unsigned cc) {
        const auto branch = static_cast<Byte>(0x70 + cc);
        const auto set = static_cast<Byte>(0x90 + cc);
        const auto move = static_cast<Byte>(0x40 + cc);
        install(code,{branch,0x19});
        install(code+16,{0x0f,static_cast<Byte>(0x80+cc),0xe0,0xff,0xff,0xff});
        install(code+32,{0x0f,set,0xc4});       // SETcc AH
        install(code+48,{0x41,0x0f,set,0xc1});  // SETcc R9B
        install(code+64,{0x66,0x0f,move,0xc1}); // CMOVcc AX,CX
        install(code+80,{0x0f,move,0xc1});      // CMOVcc EAX,ECX
        install(code+96,{0x4d,0x0f,move,0xd3}); // CMOVcc R10,R11
        install(code+112,{0x48,0x0f,move,0x02}); // CMOVcc RAX,[RDX]
        install(code+128,{0x0f,set,0x02});      // SETcc [RDX]
        install(edge,{branch,0x40});            // noncanonical if taken

        for (unsigned state = 0; state < 32; ++state) for (bool extra : {false,true}) {
            auto cpu = initial(state,extra);
            const bool take = predicate(cc,state);
            auto next = [&](Va pc, Va length) {
                cpu.rip = pc;
                auto result = cpu;
                result.rip += length;
                return result;
            };
            auto out = next(code,2);
            if (take) out.rip += 0x19;
            verify(cpu,out);
            out = next(code+16,6);
            if (take) out.rip -= 32;
            verify(cpu,out);
            out = next(code+32,3);
            out.gpr[Rax] = (cpu.gpr[Rax] & ~Va{0xff00}) | (Va{take} << 8);
            verify(cpu,out);
            out = next(code+48,4);
            out.gpr[R9] = (cpu.gpr[R9] & ~Va{0xff}) | take;
            verify(cpu,out);
            out = next(code+64,4);
            if (take) out.gpr[Rax] = (cpu.gpr[Rax] & ~Va{0xffff}) | (cpu.gpr[Rcx] & 0xffff);
            verify(cpu,out);
            out = next(code+80,3);
            // Even a false 32-bit CMOV zeroes the high half.
            out.gpr[Rax] = static_cast<std::uint32_t>(cpu.gpr[take ? Rcx : Rax]);
            verify(cpu,out);
            out = next(code+96,4);
            if (take) out.gpr[R10] = cpu.gpr[R11];
            verify(cpu,out);
            out = next(code+112,4);
            if (take) out.gpr[Rax] = sentinel;
            verify(cpu,out);
            cpu.gpr[Rdx] = end-3; // CMOV reads the entire source even when false.
            verify(cpu,cpu,{Read,end});
            cpu.gpr[Rdx] = data+1;
            out = next(code+128,3);
            verify(cpu,out,{},(sentinel & ~Va{0xff00}) | (Va{take} << 8));
            cpu.gpr[Rdx] = end;
            verify(cpu,cpu,{Write,end});
            out = next(edge,2);
            if (take) verify(cpu,cpu,{0xc0000005,edge});
            else verify(cpu,out);
        }
    }
};
} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    Suite suite;
    for (unsigned cc = 0; cc < 16; ++cc) suite.run(cc);
    const auto& c = suite.jit.counters();
    if (c.fallback || c.interpreted || c.jit_blocks != suite.cases ||
        c.jit_instructions != suite.cases - suite.faults)
        throw std::runtime_error("unexpected condition fallback or progress");
    std::printf("conditions=16 states=32 cases=%u faults=%u jit=%llu fallback=%llu time_ms=%.2f\n",
        suite.cases,suite.faults,c.jit_instructions,c.fallback,
        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"conditions: %s\n",e.what());
    return 1;
}
