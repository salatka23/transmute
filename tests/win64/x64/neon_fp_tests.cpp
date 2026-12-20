#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <random>
#include <string_view>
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
            cpu.mxcsr != other.mxcsr || std::memcmp(cpu.gpr,other.gpr,sizeof(cpu.gpr)) ||
            std::memcmp(cpu.xmm,other.xmm,sizeof(cpu.xmm)) ||
            std::memcmp(cpu.ymm_hi,other.ymm_hi,sizeof(cpu.ymm_hi))) {
            std::fprintf(stderr,"FP mismatch bytes");
            for (auto b : bytes) std::fprintf(stderr," %02x",b);
            std::fprintf(stderr," fallback=%llu MXCSR %#x/%#x\n",jit.counters().fallback,cpu.mxcsr,other.mxcsr);
            for (unsigned i = 0; i < 16; ++i) {
                if (cpu.gpr[i] != other.gpr[i])
                    std::fprintf(stderr,"GPR%u %#llx/%#llx\n",i,cpu.gpr[i],other.gpr[i]);
                if (std::memcmp(cpu.xmm[i],other.xmm[i],16))
                    std::fprintf(stderr,"XMM%u low %#llx/%#llx\n",i,get<Va>(cpu,i),get<Va>(other,i));
            }
            throw std::runtime_error("floating-point differential mismatch");
        }
    }
};

// Darwin callers can enter a guest callback with flush-to-zero and
// default-NaN modes enabled. Guest RC, DAZ, flags and NaN payloads must
// depend only on MXCSR, even when resuming from a SIMD exception.
void ambient(Pair& p) {
    auto fpcr = [] {
        Va value;
        __asm__ volatile("mrs %0, fpcr" : "=r"(value));
        return value;
    };
    auto fpsr = [] {
        Va value;
        __asm__ volatile("mrs %0, fpsr" : "=r"(value));
        return value;
    };
    const auto host = fpcr();
    struct Restore {
        Va control;
        ~Restore() { __asm__ volatile("msr fpcr, %0" : : "r"(control) : "memory"); }
    } restore{host};
    const auto alternate = host | (Va{3} << 24); // DN and FZ
    __asm__ volatile("msr fpcr, %0" : : "r"(alternate) : "memory");
    check(fpcr() == alternate, "could not set host FPCR");
    const auto flags = fpsr();
    const unsigned left[]{1,0x80000001,0x7f800123,0x3f800000};
    const unsigned right[]{2,0x80000002,0,0x33800000};
    const unsigned sum[]{3,0x80000003,0x7fc00123,0x3f800000};
    for (auto engine : {&p.interp,&p.jit}) {
        p.install({0x0f,0x58,0xc1}); // ADDPS
        Cpu cpu;
        cpu.rip = code;
        std::memcpy(cpu.xmm[0],left,16);
        std::memcpy(cpu.xmm[1],right,16);
        engine->step(cpu,1);
        check(!std::memcmp(cpu.xmm[0],sum,16) && cpu.mxcsr == 0x1fa3, "host FPCR leaked into ADDPS");
        check(fpcr() == alternate && fpsr() == flags, "ADDPS changed host FPCR or FPSR");
        cpu = {};
        cpu.rip = code;
        cpu.mxcsr = 0x1e80;
        std::memcpy(cpu.xmm[0],left,16);
        std::memcpy(cpu.xmm[1],right,16);
        bool trapped = false;
        try { engine->step(cpu,1); }
        catch (const CpuFault& e) { trapped = e.code == 0xc000008d && e.address == code; }
        check(trapped && cpu.mxcsr == 0x1e83 && !std::memcmp(cpu.xmm[0],left,16),
              "host FPCR suppressed guest SIMD trap");
        check(fpcr() == alternate && fpsr() == flags, "ADDPS trap changed host FPCR or FPSR");
        p.install({0x0f,0x5a,0xc1}); // CVTPS2PD
        cpu = {};
        cpu.rip = code;
        const unsigned in[]{0x7f800123,1};
        const Va out[]{0x7ff8000000000000 | (Va{0x123} << 29),Va{1023-149} << 52};
        std::memcpy(cpu.xmm[1],in,8);
        engine->step(cpu,1);
        check(!std::memcmp(cpu.xmm[0],out,16) && cpu.mxcsr == 0x1f83, "host FPCR leaked into CVTPS2PD");
        check(fpcr() == alternate && fpsr() == flags, "CVTPS2PD changed host FPCR or FPSR");
    }
}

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

void conversions(Pair& p) {
    // At 2^53 the two closest binary64 numbers to this odd integer are
    // adjacent even integers. The lower magnitude has an even mantissa.
    Cpu cpu;
    const Bytes to_double{0xf2,0x48,0x0f,0x2a,0xc2}; // cvtsi2sd xmm0,rdx
    cpu.gpr[Rdx] = -Va{9007199254740993};
    cpu.xmm[0][15] = 0x67;
    p.install(to_double);
    p.compare(cpu,to_double);
    check(get<double>(cpu,0) == -0x1p53 && cpu.mxcsr == 0x1fa0 && cpu.xmm[0][15] == 0x67,
          "CVTSI2SD signed 64-bit, nearest-even and scalar merge");
    cpu.mxcsr = 0x3f80;
    p.compare(cpu,to_double);
    check(get<double>(cpu,0) == -9007199254740994.0 && cpu.mxcsr == 0x3fa0, "CVTSI2SD round down");

    const Bytes trunc{0xf2,0x48,0x0f,0x2c,0xc2}; // cvttsd2si rax,xmm2
    p.install(trunc);
    put(cpu,2,-3.75);
    cpu.mxcsr = 0x3f80;
    p.compare(cpu,trunc);
    check(cpu.gpr[Rax] == -Va{3} && cpu.mxcsr == 0x3fa0, "CVTTSD2SI ignores MXCSR rounding");
    put(cpu,2,Va{1});
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,trunc);
    check(!cpu.gpr[Rax] && cpu.mxcsr == 0x1fa0, "CVTTSD2SI subnormal precision only");
    put(cpu,2,Va{0x7ff8000000000123});
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,trunc);
    check(cpu.gpr[Rax] == 0x8000000000000000 && cpu.mxcsr == 0x1f81, "CVTTSD2SI masked NaN");

    const Bytes round{0xf2,0x0f,0x2d,0xc2}; // cvtsd2si eax,xmm2
    p.install(round);
    cpu.mxcsr = 0x1f80;
    put(cpu,2,2147483647.75);
    p.compare(cpu,round);
    check(cpu.gpr[Rax] == 0x80000000 && cpu.mxcsr == 0x1f81, "CVTSD2SI rounding overflow");
    cpu.mxcsr = 0x1f80;
    put(cpu,2,2.5);
    p.compare(cpu,round);
    check(cpu.gpr[Rax] == 2 && cpu.mxcsr == 0x1fa0, "CVTSD2SI nearest even");

    const Bytes quiet{0x66,0x0f,0x2e,0xc2}, signaling{0x66,0x0f,0x2f,0xc2};
    p.install(quiet);
    cpu.mxcsr = 0x1f80;
    cpu.rflags = 0x8d7;
    put(cpu,2,Va{0x7ff8000000000123});
    p.compare(cpu,quiet);
    check(cpu.rflags == 0x47 && cpu.mxcsr == 0x1f80, "UCOMISD quiet unordered flags");
    p.install(signaling);
    p.compare(cpu,signaling);
    check(cpu.rflags == 0x47 && cpu.mxcsr == 0x1f81, "COMISD unordered invalid");
}

// Intel SDM Vol. 1 §4.9.1.5. Let u be one gradual ULP. At a positive
// minimum-normal boundary L, exact results of L-u/2 and L-u*2^-23
// both store L at nearest, but only the former remains tiny at full
// precision. Masked FTZ therefore flushes the first result and retains
// L for the second. Check both cases in one vector.
void products(Pair& p) {
    constexpr unsigned u = 0x00800000, one = 0x3f800000, sign = 0x80000000;
    const unsigned left[]{u+1,u,u+1,u,u+1,u+1,sign+u+1,sign+u};
    const unsigned right[]{one-2,one-1,one-3,one,one-2,one-2,one-2,one-1};
    const unsigned correct[]{u,0,0,u,u,u,sign+u,sign};
    const Bytes multiply{0xc5,0xf4,0x59,0xc2}; // vmulps ymm0,ymm1,ymm2
    p.install(multiply);
    Cpu cpu;
    std::memcpy(cpu.xmm[1],left,16);
    std::memcpy(cpu.ymm_hi[1],left+4,16);
    std::memcpy(cpu.xmm[2],right,16);
    std::memcpy(cpu.ymm_hi[2],right+4,16);
    cpu.mxcsr = 0x9f80;
    p.compare(cpu,multiply);
    check(!std::memcmp(cpu.xmm[0],correct,16) && !std::memcmp(cpu.ymm_hi[0],correct+4,16) &&
          cpu.mxcsr == 0x9fb0, "VMULPS per-lane underflow or FTZ");
    const Bytes scalar{0xf3,0x0f,0x59,0xc1};
    p.install(scalar);
    cpu = {};
    put(cpu,0,u+1);
    put(cpu,1,one-2);
    cpu.mxcsr = 0x1780; // unmasked underflow
    p.compare(cpu,scalar);
    check(get<unsigned>(cpu,0) == u && cpu.mxcsr == 0x17a0,
          "MULSS spurious unmasked underflow");
    constexpr Va normal = 0x0010000000000000, unity = 0x3ff0000000000000;
    const Bytes wide{0x66,0x0f,0x59,0xc1};
    p.install(wide);
    const Va x[]{normal+1,normal};
    const Va y[]{unity-2,unity-1};
    std::memcpy(cpu.xmm[0],x,16);
    std::memcpy(cpu.xmm[1],y,16);
    cpu.mxcsr = 0x9f80;
    p.compare(cpu,wide);
    const Va expected[]{normal,0};
    check(!std::memcmp(cpu.xmm[0],expected,16) &&
          cpu.mxcsr == 0x9fb0, "MULPD round-to-normal FTZ");
    // Largest number below 2 times L, divided by exactly 2, yields
    // L-u/2. Test an adjacent exact L in the other lane.
    const Bytes division{0x66,0x0f,0x5e,0xc1};
    p.install(division);
    const Va numerators[]{normal * 2 - 1,normal * 2};
    const Va denominators[]{unity+normal,unity+normal};
    std::memcpy(cpu.xmm[0],numerators,16);
    std::memcpy(cpu.xmm[1],denominators,16);
    cpu.mxcsr = 0x9f80;
    p.compare(cpu,division);
    check(get<Va>(cpu,0) == 0 && !std::memcmp(cpu.xmm[0]+8,&normal,8) &&
          cpu.mxcsr == 0x9fb0, "DIVPD round-to-normal FTZ");
}

// DPPS stages each multiplier at binary32 precision. The flushed
// product must not reach the pairwise additions, whereas a product
// rounded into the normal range must survive. Both YMM halves matter.
void dot_boundary(Pair& p) {
    constexpr unsigned u = 0x00800000, one = 0x3f800000;
    const Bytes dot{0xc4,0xe3,0x75,0x40,0xc2,0x3f}; // vdpps ymm0,ymm1,ymm2,0x3f
    const unsigned left[]{u,u+1,0x7f800001,0}, right[]{one-1,one-2,0,0};
    const unsigned retained[]{u,u,u,u};
    p.install(dot);
    Cpu cpu;
    std::memcpy(cpu.xmm[1],left,16);
    std::memcpy(cpu.xmm[2],right,16);
    std::memcpy(cpu.ymm_hi[1],left,16);
    std::memcpy(cpu.ymm_hi[2],right,16);
    cpu.mxcsr = 0x9f80;
    p.compare(cpu,dot);
    check(!std::memcmp(cpu.xmm[0],retained,16) && !std::memcmp(cpu.ymm_hi[0],retained,16) &&
          cpu.mxcsr == 0x9fb0, "VDPPS rounded product FTZ before add");
    const Bytes wide{0x66,0x0f,0x3a,0x41,0xc1,0x13}; // dppd xmm0,xmm1,0x13
    p.install(wide);
    constexpr Va normal = 0x0010000000000000, unity = 0x3ff0000000000000;
    put(cpu,0,normal+1);
    put(cpu,1,unity-2);
    cpu.mxcsr = 0x1780;
    p.compare(cpu,wide);
    check(get<Va>(cpu,0) == normal && !std::memcmp(cpu.xmm[0]+8,&normal,8) &&
          cpu.mxcsr == 0x17a0, "DPPD spurious unmasked underflow");
}

void precision(Pair& p) {
    Cpu cpu;
    const std::int32_t integers[]{INT32_MIN,INT32_MAX,-1,16777217};
    std::memcpy(cpu.xmm[7],integers,16);
    const Bytes widen_int{0xf3,0x0f,0xe6,0xff}; // cvtdq2pd xmm7,xmm7
    p.install(widen_int);
    p.compare(cpu,widen_int);
    const double expected[]{-2147483648.0,2147483647.0};
    check(!std::memcmp(cpu.xmm[7],expected,16) && cpu.mxcsr == 0x1f80, "CVTDQ2PD signed widening");
    const Bytes int_to_single{0x0f,0x5b,0xc9}; // cvtdq2ps xmm1,xmm1
    std::memcpy(cpu.xmm[1],integers,16);
    p.install(int_to_single);
    p.compare(cpu,int_to_single);
    const float singles[]{-0x1p31f,0x1p31f,-1,0x1p24f};
    check(!std::memcmp(cpu.xmm[1],singles,16) && cpu.mxcsr == 0x1fa0, "CVTDQ2PS sticky precision");

    const Bytes narrow{0x66,0x0f,0x5a,0xf6}; // cvtpd2ps xmm6,xmm6
    // Tiny is determined after rounding with an unbounded exponent.
    // These neighbors all round to the same stored magnitude without FTZ.
    // Only the last pair remains tiny at full binary32 precision.
    const Bytes boundary{0xc5,0xfd,0x5a,0xc1};
    const Va near[]{0x380fffffffffffff,0xb80ffffff0000000,0x380fffffefffffff,0xb80fffffe0000000};
    const unsigned flushed[]{0x00800000,0x80800000,0,0x80000000};
    p.install(boundary);
    std::memcpy(cpu.xmm[1],near,16);
    std::memcpy(cpu.ymm_hi[1],near+2,16);
    cpu.mxcsr = 0x9f80;
    p.compare(cpu,boundary);
    check(!std::memcmp(cpu.xmm[0],flushed,16) && cpu.mxcsr == 0x9fb0, "VCVTPD2PS lane-specific FTZ");
    p.install(narrow);
    std::memcpy(cpu.xmm[6],near,16);
    cpu.mxcsr = 0x1780;
    p.compare(cpu,narrow);
    check(get<Va>(cpu,6) == 0x8080000000800000 && cpu.mxcsr == 0x17a0,
          "CVTPD2PS spuriously unmasked underflow");

    cpu.mxcsr = 0x1fa0;
    const double pair[]{1.0 + 0x1p-24,-0x1p-149};
    std::memcpy(cpu.xmm[6],pair,16);
    std::memset(cpu.ymm_hi[6],0x55,16);
    p.install(narrow);
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,narrow);
    const unsigned packed[]{0x3f800000,0x80000001,0,0};
    check(!std::memcmp(cpu.xmm[6],packed,16) && cpu.mxcsr == 0x1fa0 && cpu.ymm_hi[6][0] == 0x55,
          "CVTPD2PS half-way rounding, subnormal result and zero padding");
    std::memcpy(cpu.xmm[6],pair,16);
    cpu.mxcsr = 0x9f80;
    p.compare(cpu,narrow);
    check(get<Va>(cpu,6) == 0x800000003f800000 && cpu.mxcsr == 0x9fb0, "CVTPD2PS FTZ");

    const Bytes widen{0xc5,0xfc,0x5a,0xd1}; // vcvtps2pd ymm2,xmm1
    const unsigned raw[]{0x80000000,1,0x7f800123,0xff800000};
    std::memcpy(cpu.xmm[1],raw,16);
    p.install(widen);
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,widen);
    constexpr Va low[]{0x8000000000000000,0x36a0000000000000};
    constexpr Va high[]{0x7ff8002460000000,0xfff0000000000000};
    check(!std::memcmp(cpu.xmm[2],low,16) && !std::memcmp(cpu.ymm_hi[2],high,16) &&
          cpu.mxcsr == 0x1f83, "VCVTPS2PD signed zero, subnormal, signaling NaN payload and infinity");

    const Bytes scalar{0xc5,0xdb,0x5a,0xd1}; // vcvtsd2ss xmm2,xmm4,xmm1
    put(cpu,1,0.5);
    std::memset(cpu.xmm[4],0x73,16);
    cpu.mxcsr = 0x1f80;
    p.install(scalar);
    p.compare(cpu,scalar);
    check(get<float>(cpu,2) == 0.5f && cpu.xmm[2][4] == 0x73 && !cpu.ymm_hi[2][7],
          "VCVTSD2SS must merge using the destination element size");

    const Bytes page{0x0f,0x5a,0x01}; // cvtps2pd xmm0,[rcx]
    cpu.gpr[Rcx] = data + page_size - 8;
    p.memory.write<Va>(cpu.gpr[Rcx],0x3f800000bf800000);
    p.install(page);
    p.compare(cpu,page);
    const double from_page[]{-1.0,1.0};
    check(!std::memcmp(cpu.xmm[0],from_page,16), "CVTPS2PD page-edge operand width");
}

void selection(Pair& p) {
    Cpu cpu;
    const Bytes smaller{0xf2,0x0f,0x5d,0xc8}; // minsd xmm1,xmm0
    p.install(smaller);
    put(cpu,1,0.0);
    put(cpu,0,-0.0);
    p.compare(cpu,smaller);
    check(get<Va>(cpu,1) == 0x8000000000000000, "MINSD selects second signed zero");
    put(cpu,1,Va{0x7ff8000000000077});
    put(cpu,0,9.0);
    p.compare(cpu,smaller);
    check(get<double>(cpu,1) == 9.0 && cpu.mxcsr == 0x1f81, "MINSD quiet NaN and invalid");
    put(cpu,0,Va{0xfff0000000000123});
    p.compare(cpu,smaller);
    check(get<Va>(cpu,1) == 0xfff0000000000123, "MINSD second signaling NaN payload must survive");

    // Four relationships with the same right operand. The mask bits are
    // listed in order less, equal, greater, unordered for each predicate.
    constexpr unsigned truth[]{2,1,3,8,13,14,12,7,10,9,11,0,5,6,4,15};
    constexpr unsigned signaling[]{1,2,5,6,9,10,13,14,16,19,20,23,24,27,28,31};
    const unsigned left[]{0xbf800000,0,0x3f800000,0x7fc00003};
    std::memcpy(cpu.xmm[1],left,16);
    std::memset(cpu.xmm[2],0,16);
    for (std::uint8_t predicate = 0; predicate < 32; ++predicate) {
        const Bytes cmp{0xc5,0xf0,0xc2,0xc2,predicate}; // vcmpps xmm0,xmm1,xmm2,predicate
        cpu.mxcsr = 0x1f80;
        p.install(cmp);
        p.compare(cpu,cmp);
        unsigned lanes[4];
        std::memcpy(lanes,cpu.xmm[0],16);
        for (unsigned i = 0; i < 4; ++i) {
            check(lanes[i] == ((truth[predicate & 15] >> i) & 1 ? UINT32_MAX : 0), "VCMPPS truth table");
        }
        bool invalid = false;
        for (auto v : signaling) invalid |= v == predicate;
        check(cpu.mxcsr == 0x1f80u + invalid, "VCMPPS quiet/signaling selector");
    }
    const Bytes round{0x66,0x0f,0x3a,0x0b,0xc1,1}; // roundsd xmm0,xmm1,down
    p.install(round);
    cpu.mxcsr = 0x5f80;
    put(cpu,1,-1.25);
    p.compare(cpu,round);
    check(get<double>(cpu,0) == -2 && cpu.mxcsr == 0x5fa0, "ROUNDSD immediate rounding override");
    const Bytes suppress{0x66,0x0f,0x3a,0x0b,0xc1,12}; // use MXCSR, suppress precision
    p.install(suppress);
    cpu.mxcsr = 0x5f80;
    put(cpu,1,Va{1});
    p.compare(cpu,suppress);
    check(get<double>(cpu,0) == 1 && cpu.mxcsr == 0x5f80, "ROUNDSD suppresses precision and denormal");
}

void fused(Pair& p) {
    // Independent exact results from the FX neon and fp_math inputs.
    // 0x1.5555555555555p-2 * 3 and 0x1.999999999999ap-4 * 10
    // are 1-2^-54 and 1+2^-54 before the single rounding.
    Cpu cpu;
    const Bytes fma{0xc4,0xe2,0xf1,0xa9,0xc2}; // vfmadd213sd xmm0,xmm1,xmm2
    p.install(fma);
    put(cpu,0,3.0); put(cpu,1,1.0/3.0); put(cpu,2,-1.0);
    cpu.xmm[0][15] = 0xba;
    cpu.xmm[1][15] = 0xab;
    cpu.ymm_hi[0][15] = 1;
    p.compare(cpu,fma);
    check(get<double>(cpu,0) == -0x1p-54 && cpu.mxcsr == 0x1f80 &&
          cpu.xmm[0][15] == 0xba && !cpu.ymm_hi[0][15], "213 fused cancellation or scalar merge");
    put(cpu,0,10.0); put(cpu,1,0.1);
    p.compare(cpu,fma);
    check(get<double>(cpu,0) == 0x1p-54 && cpu.mxcsr == 0x1f80, "fused tenth cancellation");
    // Intel SDM vol. 1 table 14-17 selects x before y before z, even
    // when an operand later in the multiplication order is signaling.
    put(cpu,0,Va{0x7ff0000000000333}); put(cpu,1,Va{0xfff8000000000444});
    put(cpu,2,Va{0x7ff8000000000555});
    p.compare(cpu,fma);
    check(get<Va>(cpu,0) == 0xfff8000000000444 && cpu.mxcsr == 0x1f81, "213 NaN priority");
    put(cpu,0,Va{0x7ff0000000000000}); put(cpu,1,0.0);
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,fma);
    check(get<Va>(cpu,0) == 0x7ff8000000000555 && cpu.mxcsr == 0x1f80, "quiet NaN addend");
    put(cpu,0,Va{0x7ff0000000000000}); put(cpu,2,1.0);
    p.compare(cpu,fma);
    check(get<Va>(cpu,0) == 0xfff8000000000000 && cpu.mxcsr == 0x1f81, "infinity times zero");
    // Constants 2,3,5 distinguish all six signed combinations and all
    // three register orderings without using floating-point arithmetic.
    constexpr int expected[][6]{{13,7,-7,-13,7,13},{11,1,-1,-11,1,11},{17,13,-13,-17,13,17}};
    constexpr unsigned ops[]{8,10,12,14,6,7};
    for (unsigned order = 0; order < 3; ++order) for (unsigned i = 0; i < 6; ++i) {
        const auto opcode = static_cast<std::uint8_t>(0x90 + 16 * order + ops[i]);
        const Bytes packed{0xc4,0xe2,0x75,opcode,0xc2};
        p.install(packed);
        for (auto regs : {cpu.xmm,cpu.ymm_hi}) {
            for (unsigned lane = 0; lane < 4; ++lane) {
                for (unsigned j = 0; j < 3; ++j) {
                    const float values[]{2,3,5};
                    std::memcpy(regs[j] + lane * 4,&values[j],4);
                }
            }
        }
        cpu.mxcsr = 0x1f80;
        p.compare(cpu,packed);
        for (auto regs : {cpu.xmm,cpu.ymm_hi}) for (unsigned lane = 0; lane < 4; ++lane) {
            float value;
            std::memcpy(&value,regs[0] + lane * 4,4);
            const auto index = i >= 4 ? i ^ (lane & 1) : i;
            check(value == expected[order][index] && cpu.mxcsr == 0x1f80, "packed fused sign/order");
        }
    }
}

// Intel SDM Vol. 1, §4.9.2 and Table 14-17. An invalid product or
// invalid infinity sum takes priority over a denormal in the same lane.
// Other lanes still report their own pre-computation exceptions.
void fused_priority(Pair& p) {
    constexpr Va infinity = 0x7ff0000000000000, neg = Va{1} << 63;
    const Bytes scalar{0xc4,0xe2,0xf1,0xa9,0xc2}; // 213: (xmm1 * xmm0) + xmm2
    p.install(scalar);
    for (auto v : {std::array<Va,3>{infinity,0,1},std::array<Va,3>{1,infinity,neg | infinity},
                   std::array<Va,3>{neg | infinity,neg | 1,neg | infinity}}) {
        Cpu cpu;
        cpu.mxcsr = 0x1e80; // unmask DE only
        for (unsigned i = 0; i < 3; ++i) put(cpu,i,v[i]);
        p.compare(cpu,scalar);
        check(get<Va>(cpu,0) == 0xfff8000000000000 && cpu.mxcsr == 0x1e81,
              "FMA invalid did not suppress same-lane denormal");
    }
    const Bytes packed{0xc4,0xe2,0xf1,0xa8,0xc2};
    p.install(packed);
    Cpu cpu;
    put(cpu,0,std::array<Va,2>{infinity,0});
    put(cpu,2,std::array<Va,2>{1,1});
    p.compare(cpu,packed);
    check(get<Va>(cpu,0) == 0xfff8000000000000 && cpu.mxcsr == 0x1f83,
          "invalid FMA suppressed a different lane's denormal");
}

void packed_conversion(Pair& p) {
    Cpu cpu;
    const Bytes trunc{0xf3,0x0f,0x5b,0xc1};
    p.install(trunc);
    const float values[]{3e9f,-3e9f,-7.9f,std::bit_cast<float>(0x7fc00123u)};
    std::memcpy(cpu.xmm[1],values,16);
    std::memset(cpu.ymm_hi[0],0xaa,16);
    p.compare(cpu,trunc);
    const unsigned expected[]{0x80000000u,0x80000000u,0xfffffff9u,0x80000000u};
    check(!std::memcmp(cpu.xmm[0],expected,16) && cpu.mxcsr == 0x1fa1 && cpu.ymm_hi[0][15] == 0xaa,
          "packed truncation, independent sticky exceptions or legacy upper lanes");
    const Bytes rounded{0xc5,0xff,0xe6,0xc1}; // vcvtpd2dq xmm0,ymm1
    p.install(rounded);
    const double ties[]{2.5,3.5,-2.5,0.49999999999999994};
    std::memcpy(cpu.xmm[1],ties,16);
    std::memcpy(cpu.ymm_hi[1],ties+2,16);
    cpu.mxcsr = 0x1f80;
    p.compare(cpu,rounded);
    const int nearest[]{2,4,-2,0};
    check(!std::memcmp(cpu.xmm[0],nearest,16) && cpu.mxcsr == 0x1fa0 && !cpu.ymm_hi[0][15],
          "packed nearest-even narrowing or zero upper lanes");
    const Bytes narrow{0xf2,0x0f,0xe6,0xc1};
    p.install(narrow);
    const double edge[]{2147483647.75,-2147483648.25};
    std::memcpy(cpu.xmm[1],edge,16);
    cpu.mxcsr = 0x5f80;
    p.compare(cpu,narrow);
    check(get<Va>(cpu,0) == 0x8000000080000000 && !cpu.xmm[0][15] && cpu.mxcsr == 0x5fa1,
          "packed integer indefinite with another inexact lane");
    put(cpu,1,2147483647.75);
    std::memset(cpu.xmm[1]+8,0,8);
    cpu.mxcsr = 0x5f80;
    p.compare(cpu,narrow);
    check(cpu.mxcsr == 0x5f81, "out-of-range rounding must suppress precision for its lane");
}

void horizontal(Pair& p) {
    // All values are exact integers. Each instruction must use a separate
    // pair ordering in the upper 128-bit lane, even when dst == src2.
    const float a[]{4,1,-2,8}, b[]{7,-2,3,-4};
    const float add[]{5,6,5,-1}, sub[]{3,-10,9,7}, alternate[]{-3,-1,-5,4};
    const float upper[]{3,-1,5,4};
    for (std::uint8_t op : {0x7c,0x7d,0xd0}) {
        const Bytes bytes{0xc5,0xf7,op,0xd2}; // vhaddps, vhsubps, vaddsubps ymm2,ymm1,ymm2
        p.install(bytes);
        Cpu cpu;
        std::memcpy(cpu.xmm[1],a,16);
        std::memcpy(cpu.xmm[2],b,16);
        std::memcpy(cpu.ymm_hi[1],b,16);
        std::memcpy(cpu.ymm_hi[2],a,16);
        p.compare(cpu,bytes);
        const auto answer = op == 0x7c ? add : op == 0x7d ? sub : alternate;
        check(!std::memcmp(cpu.xmm[2],answer,16) && cpu.mxcsr == 0x1f80,"packed horizontal arithmetic");
        if (op == 0xd0) check(!std::memcmp(cpu.ymm_hi[2],upper,16),"ADDSUB upper signs");
        else check(!std::memcmp(cpu.ymm_hi[2],answer+2,8) && !std::memcmp(cpu.ymm_hi[2]+8,answer,8),
                   "horizontal arithmetic crossed 128-bit halves");
    }
    const Bytes hadd{0x66,0x0f,0x7c,0xc1};
    p.install(hadd);
    Cpu cpu;
    const Va first[]{0x7ff8000000000400,0x7ff0000000000333};
    const Va second[]{0x7ff0000000000000,0xfff0000000000000};
    std::memcpy(cpu.xmm[0],first,16);
    std::memcpy(cpu.xmm[1],second,16);
    cpu.ymm_hi[0][15] = 0x9a;
    p.compare(cpu,hadd);
    const Va answer[]{0x7ff8000000000400,0xfff8000000000000};
    check(!std::memcmp(cpu.xmm[0],answer,16) && cpu.mxcsr == 0x1f81 &&
          cpu.ymm_hi[0][15] == 0x9a,"HADDPD NaN result and legacy lane preservation");
}

void estimates(Pair& p) {
    // Intel SDM Vol. 2, RCPPS/RSQRTPS. The estimate is implementation
    // dependent, with a relative error bound of 1.5 * 2^-12. MXCSR is
    // ignored, including unmasked invalid and divide-by-zero exceptions.
    const unsigned source[]{0,0x80000000,1,0x80000001,0x7f800000,0xff800000,0x7f800023,0xffc00042};
    const unsigned reciprocal[]{0x7f800000,0xff800000,0x7f800000,0xff800000,
                                0,0x80000000,0x7fc00023,0xffc00042};
    const unsigned square_root[]{0x7f800000,0xff800000,0x7f800000,0xff800000,
                                 0,0xffc00000,0x7fc00023,0xffc00042};
    std::mt19937_64 random(0x5ee25eed);
    for (std::uint8_t op : {0x52,0x53}) {
        const bool root = op == 0x52;
        const Bytes packed{0xc5,0xfc,op,0xc1};
        p.install(packed);
        const auto expected = root ? square_root : reciprocal;
        for (auto mxcsr : {0,0x1f80,0x3fc0,0x9fc0,0xffff}) {
            Cpu cpu;
            cpu.mxcsr = mxcsr;
            std::memcpy(cpu.xmm[1],source,16);
            std::memcpy(cpu.ymm_hi[1],source+4,16);
            p.compare(cpu,packed);
            check(!std::memcmp(cpu.xmm[0],expected,16) && !std::memcmp(cpu.ymm_hi[0],expected+4,16) &&
                  cpu.mxcsr == unsigned(mxcsr), "reciprocal special cases or MXCSR propagation");
        }
        // Compare normal values across all binary32 exponents to an
        // independent higher-precision result. Tiny reciprocals flush.
        for (unsigned exponent = 1; exponent < 255; ++exponent) {
            Cpu cpu;
            cpu.mxcsr = (exponent & 3) << 13;
            for (unsigned i = 0; i < 8; ++i) {
                unsigned raw = (exponent << 23) | (i ? random() & 0x7fffff : 0);
                if (!root && (i & 1)) raw |= 0x80000000;
                std::memcpy((i < 4 ? cpu.xmm[1] : cpu.ymm_hi[1])+4*(i & 3),&raw,4);
            }
            p.compare(cpu,packed);
            for (unsigned i = 0; i < 8; ++i) {
                float input, output;
                std::memcpy(&input,(i < 4 ? cpu.xmm[1] : cpu.ymm_hi[1])+4*(i & 3),4);
                std::memcpy(&output,(i < 4 ? cpu.xmm[0] : cpu.ymm_hi[0])+4*(i & 3),4);
                const auto reference = 1.0 / (root ? std::sqrt(double(input)) : double(input));
                if (std::abs(reference) < 0x1p-126)
                    check(output == 0 && std::signbit(output) == std::signbit(input), "tiny RCP flush");
                else check(std::abs(output / reference - 1.0) <= 1.5 * 0x1p-12, "estimate relative error bound");
            }
        }
        for (auto form : {Bytes{0xf3,0x0f,op,0x01},Bytes{0xc5,0xea,op,0x01}}) {
            p.install(form);
            Cpu cpu;
            cpu.gpr[Rcx] = data + page_size - 4;
            std::memset(cpu.xmm[0],0x57,16);
            std::memset(cpu.xmm[2],0x63,16);
            std::memset(cpu.ymm_hi[0],0xaf,16);
            p.memory.write<float>(cpu.gpr[Rcx],4.0f);
            p.compare(cpu,form);
            const bool vex = form.front() == 0xc5;
            check(get<float>(cpu,0) == (root ? 0.5f : 0.25f) && cpu.xmm[0][15] == (vex ? 0x63 : 0x57) &&
                  cpu.ymm_hi[0][15] == (vex ? 0 : 0xaf), "scalar reciprocal m32, merge and upper lanes");
        }
    }
}

void dot_products(Pair& p) {
    // Powers of two make the masked dot product equal to the numeric
    // value of the high nibble. Masking a result never suppresses a multiply.
    for (unsigned control = 0; control < 256; ++control) {
        const auto mask = static_cast<std::uint8_t>(control);
        const Bytes packed{0xc4,0xe3,0x6d,0x40,0xc1,mask};
        p.install(packed);
        Cpu cpu;
        cpu.rflags = 0x8d7;
        const float low[]{1,2,4,8}, high[]{16,32,64,128}, ones[]{1,1,1,1};
        std::memcpy(cpu.xmm[2],low,16);
        std::memcpy(cpu.ymm_hi[2],high,16);
        std::memcpy(cpu.xmm[1],ones,16);
        std::memcpy(cpu.ymm_hi[1],ones,16);
        p.compare(cpu,packed);
        for (unsigned i = 0; i < 4; ++i) {
            const float target = control & (1u << i) ? control >> 4 : 0;
            const float upper = target * 16;
            check(get<std::array<float,4>>(cpu,0)[i] == target &&
                  !std::memcmp(cpu.ymm_hi[0]+4*i,&upper,4) &&
                  cpu.rflags == 0x8d7 && cpu.mxcsr == 0x1f80, "VDPPS input/output mask or lane boundary");
        }
        const Bytes doubles{0x66,0x0f,0x3a,0x41,0xc1,mask};
        p.install(doubles);
        const double a[]{1,2}, b[]{1,1};
        std::memcpy(cpu.xmm[0],a,16);
        std::memcpy(cpu.xmm[1],b,16);
        std::memset(cpu.ymm_hi[0],0x57,16);
        p.compare(cpu,doubles);
        for (unsigned i = 0; i < 2; ++i) {
            const double target = control & (1u << i) ? (control >> 4) & 3 : 0;
            check(get<std::array<double,2>>(cpu,0)[i] == target &&
                  cpu.ymm_hi[0][15] == 0x57 && cpu.mxcsr == 0x1f80, "DPPD ignores unused mask bits");
        }
    }
    const Bytes dot{0x66,0x0f,0x3a,0x40,0xc1,0xf1};
    p.install(dot);
    Cpu cpu;
    const float a[]{0x1p25f,1,-0x1p25f,1}, ones[]{1,1,1,1};
    std::memcpy(cpu.xmm[0],a,16);
    std::memcpy(cpu.xmm[1],ones,16);
    p.compare(cpu,dot);
    check(get<unsigned>(cpu,0) == 0 && cpu.mxcsr == 0x1fa0,
          "DPPS pairwise sums must round separately before cancellation");
    const Bytes selected{0xc4,0xe3,0x69,0x41,0xc1,0x11};
    p.install(selected);
    const Va raw[]{0x3ff0000000000000,0x7ff0000000000042};
    std::memcpy(cpu.xmm[2],raw,16);
    std::memcpy(cpu.xmm[1],raw,16);
    cpu.mxcsr = 0x1f00;
    p.compare(cpu,selected);
    check(get<double>(cpu,0) == 1 && cpu.mxcsr == 0x1f00 && !cpu.ymm_hi[0][15],
          "VDPPD masked-off SNaNs must not raise invalid");
    cpu = {};
    p.install(dot);
    put(cpu,0,0x7f800123u);
    put(cpu,1,1.0f);
    p.compare(cpu,dot);
    check(get<unsigned>(cpu,0) == 0x7fc00123 && cpu.mxcsr == 0x1f81,
          "DPPS signaling NaN payload and sticky invalid");
    for (unsigned mode : {0x1f80,0x1fc0,0x9f80,0x9fc0}) {
        cpu = {};
        put(cpu,0,0x00800000u);
        put(cpu,1,0.5f);
        cpu.mxcsr = mode;
        p.compare(cpu,dot);
        check(get<unsigned>(cpu,0) == (mode == 0x1f80 ? 0x00400000u : 0u) &&
              cpu.mxcsr == (mode | (mode & 0x8000 ? 0x30u : mode & 64 ? 0u : 2u)),
              "DPPS must apply DAZ and FTZ at intermediate arithmetic stages");
    }
}

void dot_faults(Pair& p) {
    for (bool memory : {false,true}) {
        // The entire m256 is read even with mask zero. The same output
        // mask in a register operation must still report an enabled 0*inf.
        const std::uint8_t rm = memory ? 0x01 : 0xc1;
        const std::uint8_t mask = memory ? 0 : 0x10;
        p.install({0x83,0xc3,1,0xc4,0xe3,0x6d,0x40,rm,mask,0x31,0xc0});
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rcx] = data + page_size - 16;
            cpu.mxcsr = 0x1f00;
            cpu.xmm[0][1] = 0x91;
            cpu.ymm_hi[0][7] = 0x63;
            const auto infinity = 0x7f800000u;
            std::memcpy(cpu.ymm_hi[1],&infinity,4);
            bool caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const CpuFault& e) { caught = !memory && e.address == code+3 && e.code == 0xc0000090; }
            catch (const MemoryFault& e) { caught = memory && e.address == data+page_size && e.access == Read; }
            check(caught && cpu.rip == code+3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.xmm[0][1] == 0x91 && cpu.ymm_hi[0][7] == 0x63 && cpu.mxcsr == (memory ? 0x1f00u : 0x1f01u),
                  "VDPPS protected read or upper half unmasked invalid");
        }
    }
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

    // Under an unmasked invalid exception neither the indefinite result
    // nor the following XOR may overwrite architectural state.
    p.install({0x83,0xc3,1,0xf2,0x0f,0x2d,0xc2,0x31,0xc0});
    cpu.rip = code;
    cpu.gpr[Rax] = 0x1122334455667788;
    cpu.gpr[Rbx] = 0x7fffffff;
    put(cpu,2,Va{0x7ff8000000000001});
    cpu.mxcsr = 0x1f00;
    caught = false;
    const auto retired = p.jit.counters().jit_instructions;
    try { p.jit.step(cpu,3); }
    catch (const CpuFault& e) { caught = e.code == 0xc0000090 && e.address == code + 3; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
          cpu.gpr[Rax] == 0x1122334455667788 && cpu.mxcsr == 0x1f01 &&
          p.jit.counters().jit_instructions == retired + 1, "imprecise unmasked SIMD conversion");

    for (const Bytes& operation : {Bytes{0xc4,0xe2,0xf5,0xa8,0xc2},Bytes{0xc5,0xff,0xe6,0xc1}}) {
        Bytes block{0x83,0xc3,1};
        block.insert(block.end(),operation.begin(),operation.end());
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        for (auto engine : {&p.interp,&p.jit}) {
            cpu = {};
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.mxcsr = 0x1f00;
            const Va snan = 0x7ff0000000000001;
            std::memcpy(cpu.ymm_hi[1],&snan,8);
            put(cpu,0,1.0);
            cpu.ymm_hi[0][15] = 0x5f;
            caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const CpuFault& e) { caught = e.code == 0xc0000090 && e.address == code + 3; }
            check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  get<double>(cpu,0) == 1 && cpu.ymm_hi[0][15] == 0x5f && cpu.mxcsr == 0x1f01,
                  "packed high-lane invalid must suppress all destination writes");
        }
    }

    // Overflow in the second YMM half must prevent even the low result
    // from becoming visible. The preceding ADD remains committed.
    p.install({0x83,0xc3,1,0xc5,0xfd,0x5a,0xd1,0x31,0xc0});
    cpu.rip = code;
    cpu.gpr[Rbx] = 0x7fffffff;
    put(cpu,1,1.0);
    const double huge = 0x1p256;
    std::memcpy(cpu.ymm_hi[1],&huge,sizeof(huge));
    std::memset(cpu.xmm[2],0x57,16);
    std::memset(cpu.ymm_hi[2],0x71,16);
    cpu.mxcsr = 0x1b80;
    caught = false;
    const auto committed = p.jit.counters().jit_instructions;
    try { p.jit.step(cpu,3); }
    catch (const CpuFault& e) { caught = e.code == 0xc0000091 && e.address == code + 3; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
          get<Va>(cpu,2) == 0x5757575757575757 && cpu.ymm_hi[2][15] == 0x71 &&
          p.jit.counters().jit_instructions == committed + 1, "partial packed conversion on overflow");

}

void exception_priority(Pair& p) {
    // Intel SDM Vol. 1 §§4.9.2, 10.2.3.3 and 11.5.2–3. Tiny exact
    // results fault if UM is clear. FTZ only affects masked underflow.
    unsigned errors{};
    auto fault = [&](const char* name, Bytes bytes, Cpu initial, unsigned status, unsigned raised) {
        Bytes block{0x83,0xc3,1};
        block.insert(block.end(),bytes.begin(),bytes.end());
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        initial.gpr[Rbx] = 0x7fffffff;
        initial.rip = code;
        initial.ymm_hi[0][15] = 0x74;
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu = initial;
            bool caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const CpuFault& e) { caught = e.code == status && e.address == code + 3; }
            if (!caught || cpu.rip != code+3 || cpu.rflags != 0x896 || cpu.gpr[Rbx] != 0x80000000 ||
                cpu.mxcsr != (initial.mxcsr | raised) || std::memcmp(cpu.xmm,initial.xmm,sizeof(cpu.xmm)) ||
                std::memcmp(cpu.ymm_hi,initial.ymm_hi,sizeof(cpu.ymm_hi))) {
                std::fprintf(stderr,"%s %s trap=%d MXCSR=%#x expected=%#x\n",name,
                             engine == &p.interp ? "interpreter" : "JIT",caught,cpu.mxcsr,initial.mxcsr|raised);
                ++errors;
            }
        }
    };
    for (unsigned mode : {0x1780,0x9780}) {
        Cpu c;
        c.mxcsr = mode;
        put(c,0,0x1p-126f);
        put(c,1,0.5f);
        fault("MULSS tiny exact",{0xf3,0x0f,0x59,0xc1},c,0xc0000093,16);
        put(c,1,0x1p-127);
        fault("CVTSD2SS tiny exact",{0xf2,0x0f,0x5a,0xc1},c,0xc0000093,16);
        c = {};
        c.mxcsr = mode;
        const double a = 0x1p-1022, b = 0.5;
        std::memcpy(c.ymm_hi[2]+8,&a,8);
        std::memcpy(c.ymm_hi[1]+8,&b,8);
        fault("VMULPD high tiny exact",{0xc5,0xed,0x59,0xc1},c,0xc0000093,16);
    }

    // One lane raises #Z before another can report overflow or precision.
    // Flags set by an earlier instruction (DE in this case) remain sticky.
    Cpu c;
    c.mxcsr = 0x1d82;
    const float numerators[]{1,0x1p127f,1,2}, divisors[]{0,0.25f,3,2};
    std::memcpy(c.xmm[0],numerators,16);
    std::memcpy(c.xmm[1],divisors,16);
    fault("DIVPS pre-computation priority",{0x0f,0x5e,0xc1},c,0xc000008e,4);
    c.mxcsr = 0x1f80;
    const Bytes div{0x0f,0x5e,0xc1};
    p.install(div);
    p.compare(c,div);
    check(c.mxcsr == 0x1fac,"masked DIVPS must report all enabled stages");

    c = {};
    c.mxcsr = 0x1f00;
    const float invalid[]{0x1p34f,1.5f,1,2};
    std::memcpy(c.xmm[1],invalid,16);
    fault("CVTPS2DQ pre-computation priority",{0x66,0x0f,0x5b,0xc1},c,0xc0000090,1);

    // Within a single lane, NaNs, invalid operations and division by
    // zero take precedence over a denormal operand.
    auto scalar = [&](const char* name, std::uint8_t opcode, unsigned a, unsigned b,
                      unsigned value, unsigned raised) {
        Cpu cpu;
        put(cpu,0,a);
        put(cpu,1,b);
        const Bytes bytes{0xf3,0x0f,opcode,0xc1};
        p.install(bytes);
        p.compare(cpu,bytes);
        if (cpu.mxcsr != (0x1f80 | raised) || get<unsigned>(cpu,0) != value) {
            std::fprintf(stderr,"%s MXCSR=%#x expected=%#x bits=%#x\n",name,cpu.mxcsr,0x1f80|raised,
                         get<unsigned>(cpu,0));
            ++errors;
        }
    };
    scalar("ADDSS QNaN",0x58,0x7fc00123,1,0x7fc00123,0);
    scalar("SUBSS SNaN",0x5c,1,0x7f800123,0x7fc00123,1);
    scalar("MINSS QNaN",0x5d,0x7fc00123,1,1,1);
    scalar("DIVSS zero",0x5e,0x80000001,0,0xff800000,4);
    scalar("SQRTSS negative",0x51,0,0x80000001,0xffc00000,1);
    scalar("ADDSS denormal",0x58,1,2,3,2);
    scalar("MULSS tiny masked",0x59,0x00800000,0x3f000000,0x00400000,0);
    for (std::uint8_t op : {0x2e,0x2f}) {
        Cpu cmp;
        const Bytes bytes{0x0f,op,0xc1};
        cmp.rflags = 0x8d7;
        put(cmp,0,1u);
        put(cmp,1,0x7fc00123u);
        p.install(bytes);
        p.compare(cmp,bytes);
        check(cmp.rflags == 0x47 && cmp.mxcsr == (op == 0x2e ? 0x1f80u : 0x1f81u),
              "COMISS/UCOMISS NaN priority over denormal");
    }

    // A masked invalid operation in one lane is still reported alongside
    // an unmasked denormal in another, but subsequent precision is not.
    c = {};
    c.mxcsr = 0x1e80;
    const unsigned left[]{0x7f800123,1,0x3f800000,0x3f800000};
    const unsigned right[]{0,0x3f800000,0x33800000,0};
    std::memcpy(c.xmm[0],left,16);
    std::memcpy(c.xmm[1],right,16);
    fault("ADDPS mixed masked + unmasked",{0x0f,0x58,0xc1},c,0xc000008d,3);
    check(!errors,"SIMD exception ordering, exact underflow or FTZ");
}

void randomized(Pair& p) {
    std::mt19937_64 random(0x5eed'face);
    std::vector<Bytes> forms;
    for (std::uint8_t op : {0x51,0x58,0x59,0x5c,0x5d,0x5e,0x5f}) {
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
    for (std::uint8_t op : {0x7c,0x7d,0xd0}) {
        forms.push_back({0x66,0x0f,op,0xc1});
        forms.push_back({0xf2,0x0f,op,0xc1});
        for (std::uint8_t prefix : {0xf1,0xf3,0xf5,0xf7}) {
            forms.push_back({0xc5,prefix,op,0xc2});
            forms.push_back({0xc5,prefix,op,0x01});
        }
    }
    for (std::uint8_t op : {0x2a,0x2c,0x2d}) {
        for (std::uint8_t prefix : {0xf2,0xf3}) {
            forms.push_back({prefix,0x0f,op,0xc2});
            forms.push_back({prefix,0x48,0x0f,op,0xc2});
            forms.push_back({prefix,0x0f,op,0x01});
            forms.push_back({prefix,0x48,0x0f,op,0x01});
            const auto code = static_cast<std::uint8_t>((op == 0x2a ? 0xe8 : 0xf8) | (prefix == 0xf2 ? 3 : 2));
            forms.push_back({0xc5,code,op,0xd9});
            forms.push_back({0xc4,0xe1,code,op,0xda});
        }
    }
    for (std::uint8_t op : {0x2e,0x2f}) {
        forms.push_back({0x0f,op,0xc1});
        forms.push_back({0x66,0x0f,op,0xc1});
        forms.push_back({0x0f,op,0x01});
        forms.push_back({0x66,0x0f,op,0x01});
        forms.push_back({0xc5,0xf8,op,0xd9});
        forms.push_back({0xc5,0xf9,op,0xd9});
    }
    for (const Bytes& bytes : {Bytes{0xf3,0x0f,0xe6,0xff},Bytes{0x41,0x0f,0x5a,0xc5},
             Bytes{0x66,0x0f,0x5a,0xf6},Bytes{0xf2,0x0f,0x5a,0xf1},Bytes{0xf3,0x0f,0x5a,0xdb},
             Bytes{0x0f,0x5b,0xc9},Bytes{0xc5,0xfe,0xe6,0xd1},Bytes{0xc5,0xfc,0x5a,0xd1},
             Bytes{0xc5,0xfd,0x5a,0xd1},Bytes{0xc5,0xdb,0x5a,0xd1},Bytes{0xc5,0xda,0x5a,0xd1},
             Bytes{0xc5,0xfc,0x5b,0xd1},Bytes{0xf3,0x0f,0xe6,0x01},Bytes{0x0f,0x5a,0x01},
             Bytes{0xc5,0xfd,0x5a,0x11},Bytes{0xc5,0xfe,0xe6,0x11},Bytes{0xc5,0xfc,0x5b,0x11}}) {
        forms.push_back(bytes);
    }
    for (std::uint8_t base : {0x90,0xa0,0xb0}) for (std::uint8_t form = 6; form < 16; ++form) {
        const auto op = static_cast<std::uint8_t>(base + form);
        for (std::uint8_t width : {0x71,0xf1}) {
            forms.push_back({0xc4,0xe2,width,op,0xc2});
            forms.push_back({0xc4,0xe2,width,op,0x01});
            if (form >= 8 && (form & 1)) continue;
            const auto ymm = static_cast<std::uint8_t>(width | 4);
            forms.push_back({0xc4,0xe2,ymm,op,0xc2});
            forms.push_back({0xc4,0xe2,ymm,op,0x01});
        }
    }
    for (const Bytes& bytes : {Bytes{0x66,0x0f,0x5b,0xc1},Bytes{0xf3,0x0f,0x5b,0xc1},
            Bytes{0xf2,0x0f,0xe6,0xc1},Bytes{0x66,0x0f,0xe6,0xc1},
            Bytes{0xc5,0xfd,0x5b,0xc1},Bytes{0xc5,0xfe,0x5b,0xc1},
            Bytes{0xc5,0xff,0xe6,0xc1},Bytes{0xc5,0xfd,0xe6,0xc1},
            Bytes{0xc5,0xfd,0x5b,0x01},Bytes{0xc5,0xfe,0x5b,0x01},
            Bytes{0xc5,0xff,0xe6,0x01},Bytes{0xc5,0xfd,0xe6,0x01}}) forms.push_back(bytes);
    for (std::uint8_t op : {0x52,0x53}) {
        forms.push_back({0x0f,op,0xc1});
        forms.push_back({0xf3,0x0f,op,0xc1});
        forms.push_back({0xc5,0xfc,op,0xc1});
        forms.push_back({0xc5,0xea,op,0xc2});
        forms.push_back({0xc5,0xfc,op,0x01});
        forms.push_back({0xc5,0xea,op,0x01});
    }
    for (std::uint8_t mask : {0,0x11,0x21,0x32,0x54,0x83,0xc1,0xf0,0xf1,0xff}) {
        forms.push_back({0x66,0x0f,0x3a,0x40,0xc1,mask});
        forms.push_back({0x66,0x0f,0x3a,0x41,0xc1,mask});
        forms.push_back({0xc4,0xe3,0x69,0x40,0xc1,mask});
        forms.push_back({0xc4,0xe3,0x69,0x41,0xc1,mask});
        forms.push_back({0xc4,0xe3,0x6d,0x40,0xc0,mask});
        forms.push_back({0xc4,0xe3,0x6d,0x40,0x01,mask});
    }
    for (std::uint8_t index = 0; index < 32; ++index) {
        forms.push_back({0xc5,0xf4,0xc2,0xc2,index});
        forms.push_back({0xc5,0xf5,0xc2,0xc2,index});
        forms.push_back({0xc5,0xf2,0xc2,0xc2,index});
        forms.push_back({0xc5,0xf3,0xc2,0xc2,index});
        if (index >= 16) continue;
        forms.push_back({0x66,0x0f,0xc2,0xc1,index});
        forms.push_back({0xf3,0x0f,0xc2,0xc1,index});
        for (std::uint8_t op : {8,9,10,11}) {
            forms.push_back({0x66,0x0f,0x3a,op,0xc1,index});
            forms.push_back({0xc4,0xe3,static_cast<std::uint8_t>(op < 10 ? 0x7d : 0x69),op,0xc1,index});
        }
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
            cpu.gpr[Rdx] = random();
            for (unsigned lane = 0; lane < 4; ++lane) p.memory.write<Va>(data + 3 + lane*8,random());
            p.compare(cpu,bytes);
        }
    }
    const auto& count = p.jit.counters();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::printf("seed=0x5eedface forms=%zu jit=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",
        forms.size(),count.jit_instructions,count.code_bytes,count.fallback,
        std::chrono::duration<double,std::milli>(elapsed).count());
}

// Feed synthesized FP encodings and raw lanes from the exact
// integer reference. Neither native floating-point casts nor host NaN
// handling participate in generating the independent expected results.
int fp_reference(Pair& pair, bool arithmetic) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    std::size_t forms;
    check(bool(std::cin >> forms) && forms && forms <= page_size/16, "invalid FP form count");
    std::vector<unsigned> length(forms);
    for (unsigned slot = 0; slot < forms; ++slot) {
        Va bytes;
        check(bool(std::cin >> bytes >> length[slot]) && length[slot] && length[slot] <= sizeof(bytes),
              "invalid FP opcode");
        pair.memory.write(code+16*slot,bytes);
    }
    unsigned slot, mxcsr;
    Va input[4], rcx, count = 0, faults = 0;
    while (std::cin >> slot >> mxcsr >> rcx >> input[0] >> input[1] >> input[2] >> input[3]) {
        check(slot < forms && mxcsr <= 0xffff, "invalid FP oracle input");
        Cpu initial;
        initial.rip = code+16*slot;
        initial.mxcsr = mxcsr;
        initial.gpr[Rax] = 0x1122334455667788;
        initial.gpr[Rcx] = rcx;
        if (arithmetic) {
            Va lhs[4];
            check(bool(std::cin >> lhs[0] >> lhs[1] >> lhs[2] >> lhs[3]),"missing FP arithmetic input");
            std::memcpy(initial.xmm[0],lhs,16);
            std::memcpy(initial.ymm_hi[0],lhs+2,16);
        } else {
            std::memset(initial.xmm[0],0xa5,16);
            std::memset(initial.ymm_hi[0],0x5a,16);
        }
        std::memcpy(initial.xmm[1],input,16);
        std::memcpy(initial.ymm_hi[1],input+2,16);
        std::memset(initial.xmm[2],0xc3,16);
        auto execute = [&](Engine& engine, Cpu& cpu) {
            try {
                engine.step(cpu,1);
                check(cpu.rip == initial.rip+length[slot],"FP decoded wrong length");
                return 0u;
            } catch (const CpuFault& fault) {
                check(fault.address == initial.rip && cpu.rip == initial.rip &&
                      !std::memcmp(cpu.gpr,initial.gpr,sizeof(cpu.gpr)) &&
                      !std::memcmp(cpu.xmm,initial.xmm,sizeof(cpu.xmm)) &&
                      !std::memcmp(cpu.ymm_hi,initial.ymm_hi,sizeof(cpu.ymm_hi)),
                      "faulting FP changed guest state");
                return fault.code;
            }
        };
        Cpu a = initial, b = initial;
        const auto status = execute(pair.interp,a);
        const auto native = execute(pair.jit,b);
        check(status == native && a.mxcsr == b.mxcsr && a.rflags == initial.rflags &&
              b.rflags == initial.rflags && !std::memcmp(a.gpr,b.gpr,sizeof(a.gpr)) &&
              !std::memcmp(a.xmm,b.xmm,sizeof(a.xmm)) && !std::memcmp(a.ymm_hi,b.ymm_hi,sizeof(a.ymm_hi)),
              "FP interpreter/JIT mismatch");
        Va result[4];
        std::memcpy(result,a.xmm[0],16);
        std::memcpy(result+2,a.ymm_hi[0],16);
        std::cout << status << ' ' << a.mxcsr << ' ' << a.gpr[Rax];
        for (auto v : result) std::cout << ' ' << v;
        std::cout << '\n';
        ++count;
        if (status) ++faults;
    }
    const auto& c = pair.jit.counters();
    check(count && c.jit_blocks == count && c.jit_instructions + faults == count && !c.fallback,
          "FP reference lacked MAP_JIT coverage");
    return 0;
}

// A single selected lane per vector keeps the independent reference's
// expected exception bits independent of other SIMD lanes.
int fma_reference(Pair& pair) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    for (unsigned slot = 0; slot < 120; ++slot) {
        const auto vex = 0x71 | ((slot/20 & 1) << 7) | ((slot/10 & 1) << 2);
        const auto op = 0x96 + 16*(slot/40) + slot%10;
        const std::uint8_t bytes[]{0xc4,0xe2,std::uint8_t(vex),std::uint8_t(op),0xc2};
        pair.memory.write(code+16*slot,bytes,sizeof(bytes));
    }
    unsigned slot, lane, mxcsr;
    Va input[3], count = 0;
    while (std::cin >> slot >> lane >> mxcsr >> input[0] >> input[1] >> input[2]) {
        const auto size = slot/20 & 1 ? 8u : 4u;
        const auto length = slot/10 & 1 ? 32u : 16u;
        check(slot < 120 && lane < length/size && (mxcsr & 0x1f80) == 0x1f80 && mxcsr <= 0xffff,
              "invalid FMA oracle input");
        Cpu a;
        a.rip = code+16*slot;
        a.mxcsr = mxcsr;
        const auto address = [&](unsigned reg) {
            return (lane*size < 16 ? a.xmm[reg] : a.ymm_hi[reg]) + (lane*size % 16);
        };
        for (unsigned i = 0; i < 3; ++i) std::memcpy(address(i),input+i,size);
        Cpu b = a;
        pair.interp.step(a,1);
        pair.jit.step(b,1);
        check(a.rip == code+16*slot+5 && b.rip == a.rip && a.mxcsr == b.mxcsr &&
              !std::memcmp(a.xmm,b.xmm,sizeof(a.xmm)) && !std::memcmp(a.ymm_hi,b.ymm_hi,sizeof(a.ymm_hi)),
              "FMA interpreter/JIT mismatch");
        Va result = 0;
        std::memcpy(&result,address(0),size);
        std::cout << result << ' ' << a.mxcsr << '\n';
        ++count;
    }
    check(count && pair.jit.counters().jit_instructions == count && !pair.jit.counters().fallback,
          "FMA reference lacked MAP_JIT coverage");
    return 0;
}

} // namespace

int main(int argc, char** argv) try {
    Pair pair;
    if (argc == 2 && std::string_view(argv[1]) == "--fma") return fma_reference(pair);
    if (argc == 2 && std::string_view(argv[1]) == "--convert") return fp_reference(pair,false);
    if (argc == 2 && std::string_view(argv[1]) == "--arithmetic") return fp_reference(pair,true);
    check(argc == 1,"unknown FP test option");
    std::fesetround(FE_DOWNWARD);
    std::feraiseexcept(FE_OVERFLOW);
    ambient(pair);
    known(pair);
    conversions(pair);
    precision(pair);
    products(pair);
    dot_boundary(pair);
    selection(pair);
    fused(pair);
    fused_priority(pair);
    packed_conversion(pair);
    horizontal(pair);
    estimates(pair);
    dot_products(pair);
    dot_faults(pair);
    exception_priority(pair);
    randomized(pair);
    fault(pair);
    check(!pair.jit.counters().fallback && pair.jit.counters().jit_instructions, "missing NEON FP JIT");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"NEON FP: %s\n",e.what());
    return 1;
}
