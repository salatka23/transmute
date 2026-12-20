#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr Va code = 0x10000, data = 0x20000;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Pair {
    Memory reference, translated;
    Engine interp{reference,Mode::Interpreter}, jit{translated,Mode::Jit};
    Pair() {
        for (auto mem : {&reference,&translated}) {
            mem->map(code,page_size,Read | Write | Execute);
            mem->map(data,page_size,Read | Write);
        }
    }

    template<class T> void put(Va at, T value) {
        reference.write(at,value);
        translated.write(at,value);
    }

    void install(const Bytes& bytes) {
        for (auto mem : {&reference,&translated}) mem->write(code,bytes.data(),bytes.size());
    }

    void run(Cpu& cpu, const Bytes& bytes) {
        install(bytes);
        cpu.rip = code;
        Cpu other = cpu;
        interp.step(cpu,1);
        jit.step(other,1);
        using Page = std::array<std::uint8_t,page_size>;
        if (jit.counters().fallback || cpu.rip != other.rip || cpu.rflags != other.rflags ||
            cpu.x87 != other.x87 || cpu.mxcsr != other.mxcsr || std::memcmp(cpu.gpr,other.gpr,sizeof(cpu.gpr)) ||
            std::memcmp(cpu.xmm,other.xmm,sizeof(cpu.xmm)) ||
            std::memcmp(cpu.ymm_hi,other.ymm_hi,sizeof(cpu.ymm_hi)) ||
            reference.read<Page>(data) != translated.read<Page>(data)) {
            std::fprintf(stderr,"x87 mismatch bytes");
            for (auto b : bytes) std::fprintf(stderr," %02x",b);
            std::fprintf(stderr," fallback=%llu\n",jit.counters().fallback);
            throw std::runtime_error("x87 differential mismatch or fallback");
        }
    }
};

static_assert(offsetof(Cpu,gpr) == 0 && offsetof(Cpu,rip) == 128 && offsetof(Cpu,rflags) == 136 &&
              offsetof(Cpu,gs_base) == 144 && offsetof(Cpu,xmm) == 160 && offsetof(Cpu,mxcsr) == 416 &&
              offsetof(Cpu,ymm_hi) == 432 && offsetof(Cpu,x87) == 688);

void environment(Pair& p) {
    Cpu cpu;
    cpu.mxcsr = 0x5fa0;
    cpu.gpr[Rax] = 0xfeed'face'1234'5678;
    cpu.gpr[Rcx] = data;
    p.put(data,std::uint16_t{0x0b7f});
    p.run(cpu,{0xd9,0x29}); // fldcw [rcx]
    p.run(cpu,{0xd9,0x79,2}); // fnstcw [rcx+2]
    check(p.reference.read<std::uint16_t>(data+2) == 0x0b7f,"x87 rounding control load");
    p.run(cpu,{0xdb,0xe3}); // fninit
    p.run(cpu,{0xd9,0x39}); // fnstcw [rcx]
    p.run(cpu,{0xdf,0xe0}); // fnstsw ax
    check(cpu.gpr[Rax] == 0xfeed'face'1234'0000 && cpu.mxcsr == 0x5fa0 &&
          p.reference.read<std::uint16_t>(data) == 0x037f,"FNINIT environment, AX alias or MXCSR isolation");

    // Seed a legal FXSAVE64 record by hand. TOP=6, physical R6=1, R7=0.
    p.put(data,std::uint16_t{0x037f});
    p.put(data+2,std::uint16_t{0x3021});
    p.put(data+4,std::uint16_t{0x00c0});
    p.put(data+6,std::uint16_t{0x05aa});
    p.put(data+8,Va{0x1234'5678'9abc'def0});
    p.put(data+16,Va{0x1234'abcd'89ab'1000});
    p.put(data+24,std::uint32_t{0x3f80});
    p.put(data+32,Va{0x8000000000000000});
    p.put(data+40,std::uint16_t{0x3fff});
    p.put(data+160,Va{0x778899aabbccddee});
    p.put(data+408,Va{0x0102030405060708});
    cpu.ymm_hi[15][11] = 0x5a;
    p.run(cpu,{0x48,0x0f,0xae,0x09}); // fxrstor64 [rcx]
    check(cpu.mxcsr == 0x3f80 && cpu.xmm[0][0] == 0xee && cpu.xmm[15][15] == 1 &&
          cpu.ymm_hi[15][11] == 0x5a,"FXRSTOR64 vector state");
    p.run(cpu,{0xdf,0xe0});
    check(cpu.gpr[Rax] == 0xfeed'face'1234'3021,"FNSTSW restored status");
    p.run(cpu,{0xdb,0xe2}); // fnclex
    const auto out = data + 512;
    cpu.gpr[Rcx] = out;
    p.put(out+464,Va{0x1122334455667788});
    p.run(cpu,{0x48,0x0f,0xae,0x01}); // fxsave64 [rcx]
    check(p.reference.read<Va>(out) == 0x05aa'00c0'3000'037f &&
          p.reference.read<Va>(out+8) == 0x1234'5678'9abc'def0 &&
          p.reference.read<Va>(out+16) == 0x1234'abcd'89ab'1000 &&
          p.reference.read<Va>(out+24) == 0x0000ffff00003f80 &&
          p.reference.read<Va>(out+32) == 0x8000000000000000 &&
          p.reference.read<Va>(out+48) == 0 &&
          p.reference.read<Va>(out+160) == 0x778899aabbccddee &&
          p.reference.read<Va>(out+408) == 0x0102030405060708 &&
          p.reference.read<Va>(out+464) == 0x1122334455667788,"FXSAVE64 layout or reserved software bytes");
    p.run(cpu,{0x0f,0xae,0x01}); // fxsave [rcx], 32-bit pointer layout
    check(p.reference.read<Va>(out+8) == 0x9abcdef0 && p.reference.read<Va>(out+16) == 0x89ab1000,
          "FXSAVE pointer widths");
    p.run(cpu,{0xdb,0xe3});
    p.run(cpu,{0x48,0x0f,0xae,0x01});
    check(p.reference.read<Va>(out) == 0x037f && !p.reference.read<Va>(out+8) &&
          !p.reference.read<Va>(out+16),"FNINIT did not reset tag word and pointers");
}

void pending(Pair& p) {
    // FLDCW unmasks an existing sticky invalid flag. The following
    // non-waiting FNSTSW can inspect ES/B, and FWAIT then raises #MF.
    Cpu cpu;
    cpu.x87.status = 1;
    cpu.gpr[Rcx] = data;
    p.put(data,std::uint16_t{0x037e});
    p.run(cpu,{0xd9,0x29});
    p.run(cpu,{0xdd,0x79,2});
    check(p.reference.read<std::uint16_t>(data+2) == 0x8081,"FLDCW deferred invalid status");
    p.install({0x83,0xc3,1,0x9b,0x31,0xc0});
    for (auto engine : {&p.interp,&p.jit}) {
        auto state = cpu;
        state.rip = code;
        state.gpr[Rbx] = 0x7fffffff;
        bool fault = false;
        try {
            if (engine == &p.interp) engine->step(state,1);
            engine->step(state,3);
        } catch (const CpuFault& e) { fault = e.address == code + 3 && e.code == 0xc0000090; }
        check(fault && state.rip == code + 3 && state.rflags == 0x896 &&
              state.gpr[Rbx] == 0x80000000 && state.x87.status == 0x8081,"imprecise FWAIT pending invalid");
    }
    p.run(cpu,{0xdb,0xe2}); // FNCLEX ignores the pending fault.
    p.run(cpu,{0x9b});
    check(cpu.x87.status == 0,"FNCLEX left a pending fault");
}

void faults(Pair& p) {
    for (unsigned test = 0; test < 3; ++test) {
        p.install({0x83,0xc3,1,0x48,0x0f,0xae,static_cast<std::uint8_t>(test ? 9 : 1),0x31,0xc0});
        p.put(data+24,std::uint32_t{0x10000}); // reserved MXCSR bit
        p.put(data+page_size-16,Va{0x1122334455667788});
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rcx] = test == 0 ? data + page_size - 16 : test == 1 ? data + 1 : data;
            cpu.xmm[0][0] = 0xa5;
            bool fault = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const MemoryFault& e) {
                fault = !test && e.address == data + page_size && e.access == Write;
            } catch (const CpuFault& e) {
                fault = test && e.code == 0xc0000005 && e.address == code + 3;
            }
            const auto& memory = engine == &p.interp ? p.reference : p.translated;
            check(fault && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.xmm[0][0] == 0xa5 && cpu.mxcsr == 0x1f80 &&
                  memory.read<Va>(data+page_size-16) == 0x1122334455667788,
                  "FXSAVE/FXRSTOR fault imprecise or partial state");
        }
    }
}

} // namespace

int main() try {
    Pair pair;
    const auto start = std::chrono::steady_clock::now();
    environment(pair);
    pending(pair);
    faults(pair);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto& c = pair.jit.counters();
    check(c.jit_instructions && !c.fallback,"x87 MAP_JIT coverage");
    std::printf("x87 jit=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",
                c.jit_instructions,c.code_bytes,c.fallback,
                std::chrono::duration<double,std::milli>(elapsed).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"x87: %s\n",e.what());
    return 1;
}
