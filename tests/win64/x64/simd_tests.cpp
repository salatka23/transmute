#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <stdexcept>

using namespace transmute::win64;

namespace {

using Bytes = std::initializer_list<std::uint8_t>;
constexpr Va code = 0x10000;
constexpr Va data = 0x20000;

void require(bool passed, const char* message) {
    if (!passed) throw std::runtime_error(message);
}

struct Test {
    Cpu cpu;
    Memory memory;

    Test() {
        memory.map(code, page_size, Read | Write | Execute);
        memory.map(data, page_size, Read | Write);
        cpu.gpr[Rcx] = data;
    }

    void run(Bytes bytes) {
        memory.write(code, bytes.begin(), bytes.size());
        cpu.rip = code;
        const auto d = decode(memory, code);
        require(d.next == code + bytes.size(), "wrong instruction length");
        interpret(cpu, memory, d);
        require(cpu.rip == d.next, "SIMD RIP");
    }

    template<class T> T get(unsigned index, unsigned lane = 0) const {
        T result;
        const unsigned offset = lane * sizeof(T);
        const auto p = offset < 16 ? cpu.xmm[index] : cpu.ymm_hi[index];
        std::memcpy(&result, p + (offset & 15), sizeof(T));
        return result;
    }

    template<class T> void put(unsigned index, T value, unsigned lane = 0) {
        const unsigned offset = lane * sizeof(T);
        auto p = offset < 16 ? cpu.xmm[index] : cpu.ymm_hi[index];
        std::memcpy(p + (offset & 15), &value, sizeof(T));
    }
};

void moves() {
    Test t;
    auto& cpu = t.cpu;
    cpu.gpr[Rcx] = data + 3;
    constexpr Va first = 0x1234567887654321, second = 0x3435363738394041;
    t.memory.write<Va>(data + 3, first);
    t.memory.write<Va>(data + 11, second);
    t.run({0x0f,0x10,0x01}); // movups xmm0,[rcx]
    require(t.get<Va>(0) == first && t.get<Va>(0,1) == second, "unaligned MOVUPS");
    t.run({0x0f,0x28,0xc8}); // movaps xmm1,xmm0
    require(t.get<Va>(1) == first && t.get<Va>(1,1) == second, "MOVAPS register");
    bool fault = false;
    try { t.run({0x0f,0x28,0x09}); } // movaps xmm1,[rcx]
    catch (const CpuFault& e) { fault = e.code == 0xc0000005 && e.address == code; }
    require(fault && cpu.rip == code && t.get<Va>(1) == first, "MOVAPS alignment exception");
    t.run({0x66,0x0f,0xef,0xc0}); // pxor xmm0,xmm0
    require(t.get<Va>(0) == 0 && t.get<Va>(0,1) == 0, "PXOR");
    t.run({0xf2,0x0f,0x10,0xc8}); // movsd xmm1,xmm0
    require(t.get<Va>(1) == 0 && t.get<Va>(1,1) == second, "MOVSD reg merges high half");
    t.run({0xf2,0x0f,0x10,0x09}); // movsd xmm1,[rcx]
    require(t.get<Va>(1) == first && t.get<Va>(1,1) == 0, "MOVSD memory clears high half");
    cpu.gpr[R8] = first;
    t.run({0x66,0x49,0x0f,0x6e,0xd0}); // movq xmm2,r8
    t.run({0x66,0x49,0x0f,0x7e,0xd1}); // movq r9,xmm2
    require(cpu.gpr[R9] == first && !t.get<Va>(2,1), "MOVQ REX.W");
    cpu.gpr[Rbx] = UINT64_MAX;
    t.run({0x66,0x0f,0x7e,0xd3}); // movd ebx,xmm2
    require(cpu.gpr[Rbx] == 0x87654321, "MOVD zero extension");
    cpu.gpr[Rcx] = data + page_size - 4;
    t.memory.write<unsigned>(cpu.gpr[Rcx], 0x3f800000);
    t.run({0xf3,0x0f,0x10,0x09}); // movss xmm1,[rcx]
    require(t.get<float>(1) == 1 && t.get<unsigned>(1,1) == 0, "scalar page edge load");
}

void packed() {
    Test t;
    for (unsigned i = 0; i < 4; ++i) t.put(2, 0x11111111 * (i + 1), i);
    t.run({0x66,0x0f,0x70,0xca,0x1b}); // pshufd xmm1,xmm2,0x1b
    require(t.get<unsigned>(1) == 0x44444444 && t.get<unsigned>(1,3) == 0x11111111, "PSHUFD");
    t.run({0x66,0x0f,0xfe,0xca}); // paddd xmm1,xmm2
    require(t.get<Va>(1) == 0x5555555555555555 && t.get<Va>(1,1) == 0x5555555555555555, "PADDD");
    t.cpu.xmm[2][4] = t.cpu.xmm[2][15] = 0x55;
    t.run({0x66,0x0f,0x74,0xca}); // pcmpeqb xmm1,xmm2
    t.run({0x66,0x0f,0xd7,0xd1}); // pmovmskb edx,xmm1
    require(t.cpu.gpr[Rdx] == 0x8010, "PCMPEQB and PMOVMSKB");
    t.run({0x66,0x0f,0xdc,0xca}); // paddusb xmm1,xmm2
    require(t.cpu.xmm[1][4] == 255 && t.cpu.xmm[1][3] == 0x11, "unsigned saturation");
    t.put<std::int16_t>(1, -32000);
    t.put<std::int16_t>(2, 1000);
    t.run({0x66,0x0f,0xe9,0xca}); // psubsw xmm1,xmm2
    require(t.get<std::int16_t>(1) == -32768, "signed saturation");
    t.run({0x66,0x0f,0x67,0xca}); // packuswb xmm1,xmm2
    require(t.cpu.xmm[1][0] == 0 && t.cpu.xmm[1][8] == 255, "PACKUSWB");
    t.put(1, 0x80000005u);
    t.run({0x66,0x0f,0x72,0xf1,0x05}); // pslld xmm1,5
    require(t.get<unsigned>(1) == 160, "PSLLD immediate");
    for (unsigned i = 0; i < 16; ++i) t.cpu.xmm[1][i] = i;
    t.run({0x66,0x0f,0x73,0xd9,0x03}); // psrldq xmm1,3
    require(t.cpu.xmm[1][0] == 3 && t.cpu.xmm[1][12] == 15 && !t.cpu.xmm[1][13], "PSRLDQ");
    t.cpu.gpr[Rax] = 0xcafef00d;
    t.run({0x66,0x0f,0x3a,0x22,0xc8,0x02}); // pinsrd xmm1,eax,2
    t.run({0x66,0x0f,0xc5,0xc9,0x04}); // pextrw ecx,xmm1,4
    require(t.cpu.gpr[Rcx] == 0xf00d, "PINSRD and PEXTRW");
}

void vector_shifts() {
    Test t;
    t.cpu.gpr[Rcx] = data + page_size - 16;
    t.memory.write<Va>(t.cpu.gpr[Rcx],1);
    for (unsigned i = 0; i < 4; ++i) t.put(1,Va{3}+i,i);
    t.run({0xc5,0xf5,0xf3,0x01}); // vpsllq ymm0,ymm1,m128
    require(t.get<Va>(0) == 6 && t.get<Va>(0,3) == 12, "VPSLLQ must read only an XMM count");

    t.put(1,0x80000000u); t.put(1,0x7fffffffu,1);
    t.put(2,0xffffffffu); t.put(2,32u,1);
    t.run({0xc4,0xe2,0x75,0x46,0xc2}); // vpsravd ymm0,ymm1,ymm2
    require(t.get<unsigned>(0) == UINT32_MAX && t.get<unsigned>(0,1) == 0,
            "VPSRAVD saturates counts and replicates sign");
    t.put(2,256u); t.put(2,1u,1);
    t.run({0xc4,0xe2,0x75,0x47,0xc2}); // vpsllvd ymm0,ymm1,ymm2
    require(!t.get<unsigned>(0) && t.get<unsigned>(0,1) == 0xfffffffe, "VPSLLVD full-width counts");

    t.put(1,-3); t.put(1,INT32_MIN,2);
    t.put(2,7); t.put(2,-1,2);
    t.run({0x66,0x0f,0x38,0x28,0xca}); // pmuldq xmm1,xmm2
    require(t.get<Va>(1) == -Va{21} && t.get<Va>(1,1) == 0x80000000, "PMULDQ signed even dword product");
    t.put(1,-1); t.put(1,65536,1); t.put(2,32345);
    t.run({0x66,0x0f,0x38,0x2b,0xca}); // packusdw xmm1,xmm2
    require(t.get<unsigned>(1) == 0xffff0000 && t.get<std::uint16_t>(1,4) == 32345, "PACKUSDW saturation");
}

void floating_point() {
    Test t;
    t.put(1, 0.75f);
    t.put(0, 0.5f);
    t.put(1, 0x12345678u, 3);
    t.run({0xf3,0x0f,0x58,0xc8}); // addss xmm1,xmm0
    require(t.get<float>(1) == 1.25f && t.get<unsigned>(1,3) == 0x12345678, "scalar add merge");
    t.run({0xf3,0x0f,0x5a,0xd1}); // cvtss2sd xmm2,xmm1
    require(t.get<double>(2) == 1.25, "CVTSS2SD");
    t.cpu.rflags = 0x8d7;
    t.put(1, 1.0);
    t.put(2, 0x7ff8000000000123ULL); // quiet NaN
    t.run({0x66,0x0f,0x2e,0xca}); // ucomisd xmm1,xmm2
    require(t.cpu.rflags == 0x47 && !(t.cpu.mxcsr & 1), "UCOMISD quiet NaN flags");
    t.run({0x66,0x0f,0x2f,0xca}); // comisd xmm1,xmm2
    require(t.cpu.rflags == 0x47 && (t.cpu.mxcsr & 1), "COMISD quiet NaN invalid");
    t.cpu.mxcsr = 0x1f80;
    t.run({0xf2,0x0f,0x2c,0xc2}); // cvttsd2si eax,xmm2
    require(t.cpu.gpr[Rax] == 0x80000000 && (t.cpu.mxcsr & 1), "CVTTSD2SI indefinite");
    t.put(2, -3.75);
    t.run({0xf2,0x48,0x0f,0x2c,0xc2});
    require(t.cpu.gpr[Rax] == -Va{3}, "CVTTSD2SI truncation");
    t.put(2, 2.5);
    t.cpu.mxcsr = 0x1f80;
    t.run({0xf2,0x0f,0x2d,0xc2}); // cvtsd2si eax,xmm2
    require(t.cpu.gpr[Rax] == 2 && (t.cpu.mxcsr & 32), "nearest-even integer conversion");
    t.cpu.mxcsr = 0x1f80;
    t.put(2, Va{1}); // smallest binary64 subnormal
    t.run({0xf2,0x0f,0x2c,0xc2});
    require(t.cpu.gpr[Rax] == 0 && t.cpu.mxcsr == 0x1fa0,
            "CVTTSD2SI only raises precision for a subnormal source");
    t.cpu.mxcsr = 0x1fc0;
    t.run({0xf2,0x0f,0x2d,0xc2});
    require(t.cpu.gpr[Rax] == 0 && t.cpu.mxcsr == 0x1fc0, "CVTSD2SI DAZ");
    t.cpu.mxcsr = 0x1f80;
    t.put(2, 2147483647.75);
    t.run({0xf2,0x0f,0x2d,0xc2});
    require(t.cpu.gpr[Rax] == 0x80000000 && t.cpu.mxcsr == 0x1f81,
            "CVTSD2SI invalid rounded integer must suppress precision");
    t.put(2, 2.5);
    t.memory.write<unsigned>(data, 0x5f80);
    t.run({0x0f,0xae,0x11}); // ldmxcsr [rcx]
    const int mode = std::fegetround();
    t.run({0xf2,0x0f,0x2d,0xc2});
    require(t.cpu.gpr[Rax] == 3 && std::fegetround() == mode, "round upward and restore host FP mode");
    t.run({0x0f,0xae,0x19}); // stmxcsr [rcx]
    require(t.memory.read<unsigned>(data) == 0x5fa0, "sticky precision bit");
    t.cpu.mxcsr = 0x1f80;
    t.put(2, 1u);
    t.run({0x66,0x0f,0x3a,0x0a,0xca,2}); // roundss xmm1,xmm2,up
    require(t.get<float>(1) == 1 && t.cpu.mxcsr == 0x1fa0,
            "ROUNDSS raises precision, never denormal");
    t.cpu.mxcsr = 0x1f80;
    t.run({0x66,0x0f,0x3a,0x0a,0xca,10});
    require(t.get<float>(1) == 1 && t.cpu.mxcsr == 0x1f80, "ROUNDSS suppress precision");
    t.put(1,1.0);
    t.put(0, 0.0);
    t.run({0xf2,0x0f,0x5e,0xc8}); // divsd xmm1,xmm0
    require(t.get<Va>(1) == 0x7ff0000000000000 && (t.cpu.mxcsr & 4), "masked floating divide by zero");
}

void vex() {
    Test t;
    for (unsigned i = 0; i < 8; ++i) {
        t.put(1, static_cast<float>(i + 1), i);
        t.memory.write<float>(data + 4*i, static_cast<float>(8 - i));
    }
    t.run({0xc5,0xfc,0x10,0x11}); // vmovups ymm2,[rcx]
    t.run({0xc5,0xf4,0x58,0xe2}); // vaddps ymm4,ymm1,ymm2
    for (unsigned i = 0; i < 8; ++i) require(t.get<float>(4,i) == 9, "AVX lane arithmetic");
    t.run({0xc5,0xe9,0xef,0xcb}); // vpxor xmm1,xmm2,xmm3
    require(t.get<float>(1) == 8 && t.get<Va>(1,2) == 0, "VEX.128 clears high half");
    for (unsigned i = 0; i < 16; ++i) {
        t.cpu.xmm[1][i] = i;
        t.cpu.xmm[2][i] = i + 16;
        t.cpu.ymm_hi[2][i] = i + 32;
    }
    t.run({0xc4,0xe3,0x75,0x38,0xd2,1}); // vinserti128 ymm2,ymm1,xmm2,1
    for (unsigned i = 0; i < 16; ++i) {
        require(t.cpu.xmm[2][i] == i && t.cpu.ymm_hi[2][i] == 16 + i, "aliased VINSERTI128");
    }
    t.run({0xc4,0xe3,0x7d,0x19,0xd2,1}); // vextractf128 xmm2,ymm2,1
    require(t.cpu.xmm[2][0] == 16 && t.cpu.xmm[2][15] == 31 && !t.get<Va>(2,2), "VEXTRACTF128");
    t.run({0xc4,0xe2,0x7d,0x79,0xd1}); // vpbroadcastw ymm2,xmm1
    for (unsigned i = 0; i < 16; ++i) require(t.get<std::uint16_t>(2,i) == 0x100, "VPBROADCASTW");
    t.cpu.gpr[Rcx] = data + page_size - 16;
    t.memory.write<Va>(t.cpu.gpr[Rcx], 0x1020304050607080);
    t.memory.write<Va>(t.cpu.gpr[Rcx]+8, 0x8192a3b4c5d6e7f8);
    t.run({0xc4,0xe2,0x7d,0x1a,0x11}); // vbroadcastf128 ymm2,[rcx]
    require(t.get<Va>(2,2) == 0x1020304050607080 && t.get<Va>(2,3) == 0x8192a3b4c5d6e7f8,
            "VBROADCASTF128 memory width");
    t.run({0xc5,0xf8,0x77}); // vzeroupper
    require(t.get<float>(4) == 9 && t.get<Va>(4,2) == 0 && t.get<Va>(2,3) == 0, "VZEROUPPER");
}

} // namespace

int main() try {
    moves();
    packed();
    vector_shifts();
    floating_point();
    vex();
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "SIMD oracle: %s\n", e.what());
    return 1;
}
