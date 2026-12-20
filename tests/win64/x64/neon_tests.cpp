#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

constexpr Va code = 0x10000, data = 0x40000;
using Bytes = std::vector<std::uint8_t>;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Pair {
    Memory reference, translated;
    Engine interp{reference, Mode::Interpreter}, jit{translated, Mode::Jit};
    Pair() {
        for (auto m : {&reference,&translated}) {
            m->map(code,page_size,Read | Write | Execute);
            m->map(data,page_size,Read | Write);
        }
    }

    void install(const Bytes& bytes) {
        reference.write(code,bytes.data(),bytes.size());
        translated.write(code,bytes.data(),bytes.size());
    }

    void compare(Cpu& cpu, const Bytes& bytes) {
        cpu.rip = code;
        Cpu other = cpu;
        interp.step(cpu,1);
        jit.step(other,1);
        if (jit.counters().fallback || cpu.rip != other.rip || cpu.rflags != other.rflags ||
            cpu.mxcsr != other.mxcsr || std::memcmp(cpu.gpr,other.gpr,sizeof(cpu.gpr)) ||
            std::memcmp(cpu.xmm,other.xmm,sizeof(cpu.xmm)) ||
            std::memcmp(cpu.ymm_hi,other.ymm_hi,sizeof(cpu.ymm_hi))) {
            std::fprintf(stderr, "NEON byte sequence");
            for (auto b : bytes) std::fprintf(stderr, " %02x", b);
            std::fprintf(stderr, " at RIP %#llx, fallback=%llu, MXCSR %#x/%#x\n", code,
                         jit.counters().fallback,cpu.mxcsr,other.mxcsr);
            throw std::runtime_error("SIMD differential mismatch or fallback");
        }
    }
};

void known_answers(Pair& pair) {
    Cpu cpu;
    std::memset(cpu.xmm[0],0xa5,16);
    std::memset(cpu.xmm[1],0x3c,16);
    std::memset(cpu.ymm_hi[0],0xff,16);
    const Bytes logical{0x66,0x0f,0xef,0xc1}; // pxor xmm0,xmm1
    pair.install(logical);
    pair.compare(cpu,logical);
    for (unsigned i = 0; i < 16; ++i)
        check(cpu.xmm[0][i] == 0x99 && cpu.ymm_hi[0][i] == 0xff, "legacy XOR and YMM preservation");
    const Bytes add{0xc5,0xf5,0xfc,0xc0}; // vpaddb ymm0,ymm1,ymm0
    pair.install(add);
    cpu.ymm_hi[1][12] = 3;
    pair.compare(cpu,add);
    check(cpu.xmm[0][0] == 0xd5 && cpu.ymm_hi[0][12] == 2, "AVX2 byte arithmetic");
    const Bytes movmask{0xc5,0xfd,0xd7,0xd0}; // vpmovmskb edx,ymm0
    pair.install(movmask);
    pair.compare(cpu,movmask);
    check(cpu.gpr[Rdx] == 0xefffffff, "VPMOVMSKB sign bits");
    cpu.gpr[Rax] = UINT64_MAX;
    std::memset(cpu.xmm[0],0x7f,16);
    std::memset(cpu.ymm_hi[0],0,16);
    cpu.xmm[0][3] = 0x80;
    cpu.xmm[0][15] = 0xff;
    cpu.ymm_hi[0][7] = 0x80;
    const Bytes signs{0x0f,0x50,0xc0}; // movmskps eax,xmm0
    pair.install(signs);
    pair.compare(cpu,signs);
    check(cpu.gpr[Rax] == 9, "MOVMSKPS lane order and GPR zero extension");
    const Bytes wide_signs{0xc5,0xfd,0x50,0xd0}; // vmovmskpd edx,ymm0
    pair.install(wide_signs);
    pair.compare(cpu,wide_signs);
    check(cpu.gpr[Rdx] == 6, "VMOVMSKPD lane order across 128-bit halves");

}

void differential(Pair& pair) {
    std::mt19937_64 random(0x5eed'2026u);
    std::vector<Bytes> forms{
        {0x0f,0x10,0xc1}, {0x0f,0x11,0xc1}, {0xf3,0x0f,0x10,0xc1}, {0xf2,0x0f,0x11,0xc1},
        {0x0f,0x12,0xc1}, {0x0f,0x16,0xc1}, {0x0f,0x28,0xc1}, {0x66,0x0f,0x29,0xc1},
        {0x66,0x49,0x0f,0x6e,0xd0}, {0x66,0x49,0x0f,0x7e,0xd1}, {0x66,0x0f,0x7e,0xd3},
        {0xf3,0x0f,0x7e,0xc1}, {0x66,0x0f,0xd6,0xc1},
        {0x66,0x0f,0x70,0xc1,0x1b}, {0x66,0x0f,0x70,0xc1,0}, {0xc5,0xfd,0x70,0xc1,0x39},
        {0x66,0x0f,0x38,0x00,0xc1}, {0xc4,0xe2,0x6d,0x00,0xcb}, {0x66,0x0f,0xd7,0xd1},
        {0x0f,0x50,0xc0}, {0x66,0x0f,0x50,0xd1}, {0x45,0x0f,0x50,0xc8},
        {0xc5,0xf8,0x50,0xd0}, {0xc5,0xf9,0x50,0xd0}, {0xc5,0xfc,0x50,0xd1}, {0xc5,0xfd,0x50,0xd1},
        {0xc5,0xf8,0x77}, {0xc5,0xfc,0x77}, {0xc5,0xe9,0xef,0xcb}
    };
    for (std::uint8_t op : {0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,
                             0x74,0x75,0x76,0xd4,0xd5,0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,0xe0,0xe3,
                             0xe8,0xe9,0xea,0xeb,0xec,0xed,0xee,0xef,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe}) {
        forms.push_back({0x66,0x0f,op,0xc1});
        forms.push_back({0xc5,0xed,op,0xd9});
    }
    for (std::uint8_t op : {0x1c,0x1d,0x1e,0x29,0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,0x40})
        forms.push_back({0x66,0x0f,0x38,op,0xc1});
    for (std::uint8_t count : {0,1,7,8,15,16,31,32,63,64,255}) {
        for (std::uint8_t op : {0x71,0x72,0x73}) {
            forms.push_back({0x66,0x0f,op,0xd0,count});
            forms.push_back({0x66,0x0f,op,0xf0,count});
            if (op < 0x73) forms.push_back({0x66,0x0f,op,0xe0,count});
        }
        forms.push_back({0x66,0x0f,0x73,0xd8,count});
        forms.push_back({0x66,0x0f,0x73,0xf8,count});
    }
    const auto start = std::chrono::steady_clock::now();
    for (const auto& bytes : forms) {
        pair.install(bytes);
        for (unsigned iteration = 0; iteration < 64; ++iteration) {
            Cpu cpu;
            for (auto& r : cpu.gpr) r = random();
            for (auto& v : cpu.xmm) for (auto& b : v) b = random();
            for (auto& v : cpu.ymm_hi) for (auto& b : v) b = random();
            cpu.rflags |= random() & 0x8d5;
            pair.compare(cpu,bytes);
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto& count = pair.jit.counters();
    std::printf("seed=0x5eed2026 forms=%zu jit=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",
        forms.size(),count.jit_instructions,count.code_bytes,count.fallback,
        std::chrono::duration<double,std::milli>(elapsed).count());
}

void memory(Pair& pair) {
    Cpu cpu;
    cpu.gpr[Rcx] = data + 7;
    std::array<std::uint8_t,32> bytes;
    for (unsigned i = 0; i < bytes.size(); ++i) bytes[i] = i;
    pair.reference.write(cpu.gpr[Rcx],bytes);
    pair.translated.write(cpu.gpr[Rcx],bytes);
    for (Bytes form : {Bytes{0x0f,0x10,0x01},Bytes{0xc5,0xfe,0x6f,0x09},Bytes{0xf3,0x0f,0x10,0x11},
                       Bytes{0xf2,0x0f,0x10,0x19},Bytes{0x66,0x0f,0x6e,0x21}}) {
        pair.install(form);
        pair.compare(cpu,form);
    }
    cpu.gpr[Rcx] = data + 513;
    const Bytes store{0xc5,0xfe,0x7f,0x09}; // vmovdqu [rcx],ymm1
    pair.install(store);
    pair.compare(cpu,store);
    check(pair.translated.read<decltype(bytes)>(cpu.gpr[Rcx]) == bytes, "unaligned AVX store");
    cpu.gpr[Rcx] = data + page_size - 16;
    cpu.rip = code;
    bool fault = false;
    try { pair.jit.step(cpu,1); }
    catch (const MemoryFault& e) { fault = e.access == Write && e.address == data + page_size; }
    check(fault && cpu.rip == code && pair.translated.read<Va>(cpu.gpr[Rcx]) == 0,
          "partial store across a non-writable page");
    pair.install({0x0f,0x28,0x01}); // movaps xmm0,[rcx]
    cpu.gpr[Rcx] = data + 1;
    fault = false;
    try { pair.jit.step(cpu,1); }
    catch (const CpuFault& e) { fault = e.code == 0xc0000005 && e.address == code; }
    check(fault && cpu.rip == code, "misaligned MOVAPS accepted");
}

} // namespace

int main() try {
    Pair pair;
    known_answers(pair);
    differential(pair);
    memory(pair);
    check(!pair.jit.counters().fallback && pair.jit.counters().jit_instructions, "missing NEON JIT");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"NEON: %s\n",e.what());
    return 1;
}
