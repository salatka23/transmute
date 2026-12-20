#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

#pragma STDC FENV_ACCESS ON

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr Va code = 0x10000, data = 0x20000;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

template<class T> void put(Cpu& cpu, unsigned reg, T value) {
    std::memcpy(cpu.xmm[reg], &value, sizeof(value));
}

template<class T> T get(const Cpu& cpu, unsigned reg) {
    T value;
    std::memcpy(&value, cpu.xmm[reg], sizeof(value));
    return value;
}

struct Pair {
    Memory memory;
    Engine interp{memory,Mode::Interpreter}, jit{memory,Mode::Jit};
    Pair() {
        memory.map(code,page_size,Read | Write | Execute);
        memory.map(data,page_size,Read | Write);
    }
    void install(const Bytes& bytes) { memory.write(code,bytes.data(),bytes.size()); }

    void compare(Cpu& cpu, const Bytes& bytes) {
        cpu.rip = code;
        Cpu other = cpu;
        const int before = std::fetestexcept(FE_ALL_EXCEPT), rounding = std::fegetround();
        interp.step(cpu,1);
        jit.step(other,1);
        check(std::fegetround() == rounding && std::fetestexcept(FE_ALL_EXCEPT) == before,
              "host FP environment leaked");
        if (jit.counters().fallback || cpu.rip != other.rip || cpu.rflags != other.rflags ||
            cpu.mxcsr != other.mxcsr || std::memcmp(cpu.xmm,other.xmm,sizeof(cpu.xmm)) ||
            std::memcmp(cpu.ymm_hi,other.ymm_hi,sizeof(cpu.ymm_hi))) {
            std::fprintf(stderr,"FP mismatch bytes");
            for (auto b : bytes) std::fprintf(stderr," %02x",b);
            std::fprintf(stderr," fallback=%llu MXCSR %#x/%#x\n",jit.counters().fallback,cpu.mxcsr,other.mxcsr);
            for (unsigned i = 0; i < 16; ++i) {
                if (std::memcmp(cpu.xmm[i],other.xmm[i],16))
                    std::fprintf(stderr,"XMM%u low %#llx/%#llx\n",i,get<Va>(cpu,i),get<Va>(other,i));
            }
            throw std::runtime_error("floating-point differential mismatch");
        }
    }
};

void known(Pair& p) {
    Cpu cpu;
    const Bytes add{0xf3,0x0f,0x58,0xc1}; // addss xmm0,xmm1
    p.install(add);
    put(cpu,0,1.0f);
    put(cpu,1,0x1p-24f); // exactly half a binary32 ULP at 1
    cpu.xmm[0][15] = 0x42;
    p.compare(cpu,add);
    check(get<unsigned>(cpu,0) == 0x3f800000 && cpu.mxcsr == 0x1fa0 && cpu.xmm[0][15] == 0x42,
          "round-to-nearest-even, sticky precision, or scalar lane merge");
    cpu.mxcsr = 0x5f80;
    p.compare(cpu,add);
    check(get<unsigned>(cpu,0) == 0x3f800001 && cpu.mxcsr == 0x5fa0, "round upward");
    cpu.mxcsr = 0x1fc0;
    put(cpu,0,1u); put(cpu,1,2u);
    p.compare(cpu,add);
    check(get<unsigned>(cpu,0) == 0 && cpu.mxcsr == 0x1fc0, "denormals are zero");
    cpu.mxcsr = 0x1f80;
    put(cpu,0,1u); put(cpu,1,2u);
    p.compare(cpu,add);
    check(get<unsigned>(cpu,0) == 3 && cpu.mxcsr == 0x1f82, "gradual underflow");
    cpu.mxcsr = 0x9f80;
    put(cpu,0,0x00800000u); put(cpu,1,0x80800001u);
    p.compare(cpu,add);
    check(get<unsigned>(cpu,0) == 0x80000000 && cpu.mxcsr == 0x9fb0, "flush output to negative zero");
    cpu.mxcsr = 0x1f80;
    put(cpu,0,0x7fc00123u); put(cpu,1,0x7f800456u);
    p.compare(cpu,add);
    check(get<unsigned>(cpu,0) == 0x7fc00123 && cpu.mxcsr == 0x1f81, "NaN payload and signaling priority");
    const Bytes divide{0xf2,0x0f,0x5e,0xc1}; // divsd xmm0,xmm1
    p.install(divide);
    put(cpu,0,0.0); put(cpu,1,0.0);
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,divide);
    check(get<Va>(cpu,0) == 0xfff8000000000000 && cpu.mxcsr == 0x1f81, "x86 indefinite quiet NaN");
    put(cpu,0,-1.0); put(cpu,1,0.0);
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,divide);
    check(get<Va>(cpu,0) == 0xfff0000000000000 && cpu.mxcsr == 0x1f84, "negative infinity");
}

void fault(Pair& p) {
    // Preceding arithmetic must retire, faulting DIVSD must not commit, and
    // a later XOR must not erase the old flags during dead-flag elimination.
    const Bytes block{0x83,0xc0,1,0xf2,0x0f,0x5e,0xc1,0x31,0xc0};
    p.install(block);
    Cpu cpu;
    cpu.rip = code;
    cpu.gpr[Rax] = 0x7fffffff;
    put(cpu,0,1.0); put(cpu,1,0.0);
    cpu.mxcsr = 0x1d80; // unmask divide-by-zero
    bool caught = false;
    const auto before = p.jit.counters().jit_instructions;
    try { p.jit.step(cpu,3); }
    catch (const CpuFault& e) { caught = e.code == 0xc000008e && e.address == code + 3; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rax] == 0x80000000 &&
          get<double>(cpu,0) == 1 && cpu.mxcsr == 0x1d84 && p.jit.counters().jit_instructions == before + 1,
          "imprecise unmasked SIMD divide exception");
}

void randomized(Pair& p) {
    std::mt19937_64 random(0x5eed'face);
    std::vector<Bytes> forms;
    for (std::uint8_t op : {0x51,0x58,0x59,0x5c,0x5e}) {
        for (auto prefix : {Bytes{},Bytes{0x66},Bytes{0xf2},Bytes{0xf3}}) {
            prefix.insert(prefix.end(),{0x0f,op,0xc1});
            forms.push_back(prefix);
        }
        // VSQRTPS and VSQRTPD reserve vvvv. Scalar variants use it for the merge source.
        forms.push_back({0xc5,static_cast<std::uint8_t>(op == 0x51 ? 0xfc : 0xec),op,0xd9});
        forms.push_back({0xc5,static_cast<std::uint8_t>(op == 0x51 ? 0xfd : 0xed),op,0xd9});
        forms.push_back({0xc5,0xea,op,0xd9});
        forms.push_back({0xc5,0xeb,op,0xd9});
        forms.push_back({0xf3,0x0f,op,0x01}); // scalar memory operand
    }
    const auto start = std::chrono::steady_clock::now();
    for (const auto& bytes : forms) {
        p.install(bytes);
        for (unsigned iteration = 0; iteration < 256; ++iteration) {
            Cpu cpu;
            for (auto& v : cpu.xmm) for (auto& b : v) b = random();
            for (auto& v : cpu.ymm_hi) for (auto& b : v) b = random();
            cpu.mxcsr = 0x1f80 | ((iteration & 3) << 13) | ((iteration & 4) << 4) | ((iteration & 8) << 12);
            cpu.rflags |= random() & 0x8d5;
            cpu.gpr[Rcx] = data + 3;
            p.memory.write<unsigned>(data + 3,random());
            p.compare(cpu,bytes);
        }
    }
    const auto& count = p.jit.counters();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::printf("seed=0x5eedface forms=%zu jit=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",
        forms.size(),count.jit_instructions,count.code_bytes,count.fallback,
        std::chrono::duration<double,std::milli>(elapsed).count());
}

} // namespace

int main() try {
    Pair pair;
    std::fesetround(FE_DOWNWARD);
    std::feraiseexcept(FE_OVERFLOW);
    known(pair);
    randomized(pair);
    fault(pair);
    check(!pair.jit.counters().fallback && pair.jit.counters().jit_instructions, "missing NEON FP JIT");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"NEON FP: %s\n",e.what());
    return 1;
}
