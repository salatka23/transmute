#include "win64/engine.hpp"
#include "win64/jit/block.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <bit>
#include <cfenv>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string_view>
#include <vector>

#pragma STDC FENV_ACCESS ON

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
              offsetof(Cpu,ymm_hi) == 432 && offsetof(Cpu,x87) == 688 &&
              offsetof(X87State,regs) == 32 && sizeof(X87State) == 160 && sizeof(Cpu) == 848);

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

void legacy_environment(Pair& p) {
    // Intel SDM Vol. 1 section 8.1.10, protected-mode 14/28-byte
    // environments. The saved tag word is physical, ST payloads logical.
    for (bool small : {false,true}) {
        const auto form = [=](bool full, bool store) {
            Bytes op;
            if (small) op.push_back(0x66);
            op.push_back(full ? 0xdd : 0xd9);
            op.push_back(store ? 0x31 : 0x21);
            return op;
        };
        const auto stride = small ? 2u : 4u, header = 7*stride;
        const auto at = data + 3;
        const auto ip = small ? 0x3456u : 0x789a3456u;
        const auto dp = small ? 0x3210u : 0xfedc3210u;
        Cpu cpu;
        cpu.gpr[Rcx] = at;
        cpu.xmm[0][7] = 0x59;
        cpu.mxcsr = 0x3f80;
        auto& f = cpu.x87;
        f.control = 0x037b; // unmasked divide by zero
        f.status = 0xb084;  // TOP=6, ZE pending
        f.opcode = 0x537;
        f.ip = 0x01234567789a3456;
        f.dp = 0x789abcdefedc3210;
        f.tags = 0x1fff;
        f.regs[6] = {};
        f.regs[7] = {0x8000000000000001,0x3fff};
        p.put(at+header,Va{0x1122334455667788});
        p.run(cpu,form(false,true)); // FNSTENV saves then masks pending exceptions.
        check(f.control == 0x037f && f.status == 0x3004 && f.tags == 0x1fff &&
              p.reference.read<std::uint16_t>(at) == 0x037b &&
              p.reference.read<std::uint16_t>(at+stride) == 0xb084 &&
              p.reference.read<std::uint16_t>(at+2*stride) == 0x1fff &&
              p.reference.read<Va>(at+header) == 0x1122334455667788,
              "FNSTENV layout, masking or width");
        if (small) check(p.reference.read<std::uint16_t>(at+6) == ip &&
                         p.reference.read<std::uint16_t>(at+10) == dp, "14-byte x87 pointers");
        else check(p.reference.read<unsigned>(at+12) == ip && p.reference.read<unsigned>(at+20) == dp &&
                   p.reference.read<std::uint16_t>(at+18) == 0x537, "28-byte x87 pointers and opcode");
        p.run(cpu,{0x9b}); // FNSTENV has suppressed the pending exception.
        p.put(at+2*stride,std::uint16_t{0x4fff}); // deliberately wrong valid/zero tags
        p.put(at+4*stride,std::uint16_t{0x33});
        p.put(at+6*stride,std::uint16_t{0x2b});
        f.ip = f.dp = 0;
        f.tags = 0xffff;
        p.run(cpu,form(false,false)); // FLDENV reclassifies nonempty physical registers
        check(f.tags == 0x1fff && f.status == 0xb084 && f.control == 0x037b && f.ip == ip && f.dp == dp,
              "FLDENV must restore control, pointers, TOP and the rebuilt full tags");
        const auto image = data + page_size - header - 80;
        cpu.gpr[Rcx] = image;
        p.run(cpu,form(true,true)); // FNSAVE stores the entire stack before FNINIT.
        check(f.control == 0x037f && !f.status && f.tags == 0xffff && !f.ip && !f.dp &&
              p.reference.read<std::uint16_t>(image+4*stride) == 0x33 &&
              p.reference.read<std::uint16_t>(image+6*stride) == 0x2b &&
              !p.reference.read<Va>(image+header) &&
              p.reference.read<Va>(image+header+10) == 0x8000000000000001 &&
              p.reference.read<std::uint16_t>(image+header+18) == 0x3fff,
              "FNSAVE selector, 10-byte stack or reset semantics");
        f.regs[6] = f.regs[7] = {UINT64_MAX,0xffff};
        p.run(cpu,form(true,false)); // FRSTOR, including pending status
        check(f.control == 0x037b && f.status == 0xb084 && f.tags == 0x1fff &&
              f.ip == ip && f.dp == dp && f.regs[6] == Binary80{} &&
              f.regs[7] == Binary80{0x8000000000000001,0x3fff} &&
              cpu.xmm[0][7] == 0x59 && cpu.mxcsr == 0x3f80, "FRSTOR must not touch the SIMD environment");
        cpu.gpr[Rcx] = data + 256;
        p.run(cpu,{0x0f,0xae,0x01}); // FXSAVE, legacy selector slots
        check(p.reference.read<std::uint16_t>(data+268) == 0x33 &&
              p.reference.read<std::uint16_t>(data+276) == 0x2b, "FXSAVE selector interoperability");
        p.run(cpu,{0xdb,0xe3});
        p.run(cpu,{0x0f,0xae,0x09});
        p.run(cpu,form(false,true));
        check(p.reference.read<std::uint16_t>(data+256+4*stride) == 0x33 &&
              p.reference.read<std::uint16_t>(data+256+6*stride) == 0x2b, "FXRSTOR selector interoperability");
    }
}

void environment_faults(Pair& p) {
    for (bool small : {false,true}) for (bool full : {false,true}) for (bool store : {false,true}) {
        Bytes block{0x83,0xc3,1};
        if (small) block.push_back(0x66);
        block.push_back(full ? 0xdd : 0xd9);
        block.push_back(store ? 0x31 : 0x21);
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        const auto size = (small ? 14 : 28) + (full ? 80 : 0);
        const auto limit = data + page_size;
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rcx] = limit-size+1;
            cpu.x87.control = 0x037b;
            cpu.x87.status = store ? 0xb084 : 0x3000;
            cpu.x87.tags = 0x1fff;
            cpu.x87.regs[7] = {0x8000000000000001,0x3fff};
            const auto prior = cpu.x87;
            auto& m = engine == &p.interp ? p.reference : p.translated;
            const auto version = m.generation(data);
            bool fault = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const MemoryFault& e) { fault = e.address == limit && e.access == (store ? Write : Read); }
            check(fault && cpu.rip == code+3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.x87 == prior && m.generation(data) == version, "faulting x87 environment transfer committed state");
        }
    }
}

void stack(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rcx] = data;
    p.run(cpu,{0xd9,0xe8}); // fld1
    p.run(cpu,{0xd9,0xee}); // fldz
    check(cpu.x87.status == 0x3000 && cpu.x87.tags == 0x1fff &&
          cpu.x87.regs[7] == Binary80{0x8000000000000000,0x3fff} &&
          cpu.x87.regs[6] == Binary80{}, "physical x87 register and full tag order");
    p.run(cpu,{0xd9,0xc9}); // fxch st(1)
    p.run(cpu,{0xd9,0xe0}); // fchs
    p.run(cpu,{0xd9,0xc0}); // fld st(0)
    p.run(cpu,{0xd9,0xe1}); // fabs
    p.run(cpu,{0xdb,0x39}); // fstp m80
    p.run(cpu,{0xdb,0x79,10});
    check(p.reference.read<Va>(data) == 0x8000000000000000 &&
          p.reference.read<std::uint16_t>(data+8) == 0x3fff &&
          p.reference.read<std::uint16_t>(data+18) == 0xbfff &&
          cpu.x87.tags == 0x7fff && cpu.x87.status == 0x3800,"x87 exchange/sign/pop");
    p.run(cpu,{0xd9,0xe5}); // fxam zero
    check((cpu.x87.status & 0x4700) == 0x4000,"FXAM zero");
    p.run(cpu,{0xdd,0xc0}); // ffree st(0)
    p.run(cpu,{0xd9,0xe5});
    check((cpu.x87.status & 0x4500) == 0x4100,"FXAM empty");
    p.run(cpu,{0xd9,0xf7}); // fincstp
    check(!(cpu.x87.status & 0x3800) && cpu.x87.tags == 0xffff,"FINCSTP wrap");
    p.run(cpu,{0xd9,0xf6});
    check((cpu.x87.status & 0x3800) == 0x3800 && cpu.x87.tags == 0xffff,"FDECSTP wrap");

    // Loading an m80 neither truncates the low bits nor quiets an sNaN.
    for (const Binary80 value : {Binary80{0x8000000000000001,0x3fff}, Binary80{1,0},
                                Binary80{0x8000000000000042,0xffff}, Binary80{0,0x8000}}) {
        p.put(data,value.significand);
        p.put(data+8,value.sign_exponent);
        p.run(cpu,{0xdb,0x29}); // fld m80
        p.run(cpu,{0xdb,0x79,16}); // fstp m80
        check(p.reference.read<Va>(data+16) == value.significand &&
              p.reference.read<std::uint16_t>(data+24) == value.sign_exponent &&
              !(cpu.x87.status & 63),"binary80 payload/sign preservation");
    }

    p.run(cpu,{0xdb,0xe3});
    p.run(cpu,{0xd9,0xeb}); // fldpi, nearest-even
    check(cpu.x87.regs[7] == Binary80{0xc90fdaa22168c235,0x4000} && !(cpu.x87.status & 63),
          "FLDPI nearest and exact status");
    p.put(data,std::uint16_t{0x077f});
    p.run(cpu,{0xd9,0x29});
    p.run(cpu,{0xd9,0xeb});
    check(cpu.x87.regs[6] == Binary80{0xc90fdaa22168c234,0x4000} && !(cpu.x87.status & 63),
          "FLDPI round-down");
    for (unsigned i = 0; i < 7; ++i) p.run(cpu,{0xd9,0xe8});
    check((cpu.x87.status & 0x3aff) == 0x3a41 && cpu.x87.regs[7] == Binary80{0xc000000000000000,0xffff},
          "masked x87 stack overflow status and indefinite");
    p.run(cpu,{0xdb,0xe3});
    p.run(cpu,{0xdf,0x19}); // fistp m16 on empty stack
    check(p.reference.read<std::uint16_t>(data) == 0x8000 && cpu.x87.status == 0x0841,
          "masked stack underflow and integer indefinite");
}

void conversions(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rcx] = data;
    for (auto value : {Va{0}, Va{1}, Va{0x7fffffffffffffff}, Va{0x8000000000000000}, Va{0xffffffffffffffff}}) {
        p.put(data,value);
        p.run(cpu,{0xdf,0x29}); // fild m64
        p.run(cpu,{0xdf,0x79,8}); // fistp m64
        check(p.reference.read<Va>(data+8) == value && cpu.x87.status == 0,
              "lossy conversion at the signed 64-bit boundary");
    }
    p.put(data,std::uint16_t{0xfffd});
    p.run(cpu,{0xdf,0x01}); // fild m16
    p.run(cpu,{0xd9,0x51,8}); // fst m32
    p.run(cpu,{0xdd,0x59,16}); // fstp m64
    check(p.reference.read<float>(data+8) == -3 && p.reference.read<double>(data+16) == -3,
          "FILD signed extension or FST pop");
    p.put(data,1u); // smallest binary32 subnormal, 2^-149
    p.run(cpu,{0xd9,0x01});
    check(cpu.x87.regs[7] == Binary80{0x8000000000000000,0x3f6a} && (cpu.x87.status & 63) == 2,
          "FLD denormal normalization and sticky DE");
    p.run(cpu,{0xdd,0x59,16});
    check(p.reference.read<double>(data+16) == 0x1p-149,"FSTP binary64 widening");

    constexpr int integers[][4]{{2,4,-2,-4},{2,3,-3,-4},{3,4,-2,-3},{2,3,-2,-3}};
    constexpr double inputs[]{2.5,3.5,-2.5,-3.5};
    for (unsigned mode = 0; mode < 4; ++mode) {
        p.put(data+64,static_cast<std::uint16_t>(0x037f | mode << 10));
        p.run(cpu,{0xd9,0x69,64}); // fldcw
        for (unsigned i = 0; i < 4; ++i) {
            p.run(cpu,{0xdb,0xe2});
            p.put(data,inputs[i]);
            p.run(cpu,{0xdd,0x01});
            p.run(cpu,{0xdb,0x51,8}); // fist m32
            p.run(cpu,{0xdb,0x49,12}); // fisttp m32
            check(p.reference.read<int>(data+8) == integers[mode][i] &&
                  p.reference.read<int>(data+12) == integers[3][i] && (cpu.x87.status & 63) == 32,
                  "FIST rounding control, FISTTP truncation or inexact");
            p.run(cpu,{0xdd,0x01});
            p.run(cpu,{0xd9,0xfc}); // frndint
            p.run(cpu,{0xdd,0x59,16});
            check(p.reference.read<double>(data+16) == integers[mode][i],"FRNDINT rounding mode");
        }
    }
    p.run(cpu,{0xdb,0xe3});
    p.put(data,0x1p63);
    p.run(cpu,{0xdd,0x01});
    p.run(cpu,{0xdf,0x79,8});
    check(p.reference.read<Va>(data+8) == 0x8000000000000000 && (cpu.x87.status & 63) == 1,
          "out of range FISTP must write integer indefinite");
    // A bit below the binary64 precision limit changes rounding to binary32.
    // 1 + 2^-24 + 2^-63 is strictly above the binary32 halfway point.
    p.put(data,Va{0x8000008000000001});
    p.put(data+8,std::uint16_t{0x3fff});
    p.run(cpu,{0xdb,0x29});
    p.run(cpu,{0xd9,0x59,16});
    check(p.reference.read<unsigned>(data+16) == 0x3f800001,"binary80 to binary32 double rounding");
}

void arithmetic(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rcx] = data;
    p.put(data,Va{1} << 62);
    p.run(cpu,{0xdf,0x29}); // fild m64
    p.run(cpu,{0xd9,0xe8});
    p.run(cpu,{0xde,0xc1}); // faddp st(1),st
    check(cpu.x87.regs[7] == Binary80{0x8000000000000002,0x403d} && cpu.x87.status == 0x3800,
          "binary80 cancellation guard bits");
    p.run(cpu,{0xdf,0x29});
    p.run(cpu,{0xde,0xe9}); // st(1) - st(0), pop
    check(cpu.x87.regs[7] == Binary80{0x8000000000000000,0x3fff},"binary80 cancellation result");
    p.put(data,3.0);
    p.run(cpu,{0xdc,0x31}); // fdiv m64
    check(cpu.x87.regs[7] == Binary80{0xaaaaaaaaaaaaaaab,0x3ffd} && (cpu.x87.status & 0x23f) == 0x220,
          "1/3 binary80 quotient and rounding");
    p.run(cpu,{0xdc,0x09}); // fmul m64
    check(cpu.x87.regs[7] == Binary80{0x8000000000000000,0x3fff},"binary80 rounded product");
    p.put(data,2);
    p.run(cpu,{0xda,0x21}); // fisub m32
    check(cpu.x87.regs[7] == Binary80{0x8000000000000000,0xbfff},"integer-memory subtraction");
    p.put(data,std::int16_t{-2});
    p.run(cpu,{0xde,0x39}); // fidivr m16
    check(cpu.x87.regs[7] == Binary80{0x8000000000000000,0x4000},"integer-memory reverse division");
    p.run(cpu,{0xd9,0xfa}); // fsqrt
    check(cpu.x87.regs[7] == Binary80{0xb504f333f9de6484,0x3fff},"binary80 sqrt(2)");
    p.run(cpu,{0xd9,0xe0});
    p.run(cpu,{0xd9,0xfa});
    check(cpu.x87.regs[7] == Binary80{0xc000000000000000,0xffff} && (cpu.x87.status & 1),
          "negative square root must produce indefinite");

    // PC controls result precision, not the extended exponent range.
    for (unsigned pc : {0u,2u,3u}) {
        for (unsigned mode = 0; mode < 4; ++mode) {
            p.run(cpu,{0xdb,0xe3});
            cpu.x87.control = static_cast<std::uint16_t>(0x7f | (pc << 8) | (mode << 10));
            const unsigned precision = pc == 0 ? 24 : pc == 2 ? 53 : 64;
            p.put(data,std::ldexp(1.0,-static_cast<int>(precision)));
            p.run(cpu,{0xd9,0xe8});
            p.run(cpu,{0xdc,0x01}); // fadd m64
            const auto frac = mode == 2 ? Va{1} << (64-precision) : 0;
            check(cpu.x87.regs[7] == Binary80{0x8000000000000000 | frac,0x3fff} &&
                  (cpu.x87.status & 0x23f) == (mode == 2 ? 0x220 : 0x20),"x87 precision or RC midpoint");
        }
    }

    p.run(cpu,{0xdb,0xe3});
    p.run(cpu,{0xd9,0xe8});
    p.put(data,-0.0);
    p.run(cpu,{0xdc,0x31});
    check(cpu.x87.regs[7] == Binary80{0x8000000000000000,0xffff} && (cpu.x87.status & 63) == 4,
          "x87 divide by negative zero");
    p.run(cpu,{0xdb,0xe3});
    p.run(cpu,{0xd9,0xee});
    p.run(cpu,{0xdc,0x31});
    check(cpu.x87.regs[7] == Binary80{0xc000000000000000,0xffff} && (cpu.x87.status & 63) == 1,
          "zero divided by zero invalid, not divide-by-zero");
    p.run(cpu,{0xdb,0xe3});
    p.run(cpu,{0xd9,0xe8});
    p.run(cpu,{0xd9,0xee});
    cpu.x87.control &= ~4u;
    p.run(cpu,{0xde,0xf9}); // fdivp: 1 / 0, unmasked and deferred
    check(cpu.x87.tags == 0x1fff && cpu.x87.status == 0xb084 &&
          cpu.x87.regs[7] == Binary80{0x8000000000000000,0x3fff},"unmasked x87 exception popped operands");
}

void comparison(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rcx] = data;
    cpu.rflags = 0xed7;
    p.run(cpu,{0xd9,0xe8}); // 1
    p.run(cpu,{0xd9,0xee}); // 0
    p.run(cpu,{0xd8,0xd1}); // fcom st(1)
    check((cpu.x87.status & 0x4700) == 0x100 && cpu.rflags == 0xed7,"FCOM less-than condition");
    p.run(cpu,{0xdb,0xf1}); // fcomi st,st(1)
    check(cpu.rflags == 0x603 && cpu.x87.status == 0x3100,"FCOMI flag clearing or x87 status");
    p.run(cpu,{0xda,0xc1}); // fcmovb st,st(1)
    check(cpu.x87.regs[6] == Binary80{0x8000000000000000,0x3fff},"conditional x87 move");
    p.run(cpu,{0xdf,0xe9}); // fucomip st,st(1)
    check(cpu.rflags == 0x642 && cpu.x87.status == 0x3900,"FUCOMIP equal and pop");
    p.run(cpu,{0xd9,0xe4}); // ftst
    check((cpu.x87.status & 0x4700) == 0,"FTST greater than zero");
    p.put(data,Va{0x7ff8000000000011});
    p.run(cpu,{0xdd,0x01});
    p.run(cpu,{0xdd,0xe1}); // fucom st(1)
    check((cpu.x87.status & 0x473f) == 0x4500,"FUCOM quiet NaN");
    p.run(cpu,{0xde,0xd9}); // fcompp
    check(cpu.x87.status == 0x4501 && cpu.x87.tags == 0xffff,"FCOMPP invalid quiet NaN or pop count");
}

// Intel SDM Vol. 2 FXTRACT / FSCALE and Table 3-43. Walk the entire
// finite normal exponent range and every subnormal normalization shift.
// Decode the unbiased exponent as an independent signed binary80 integer
// before checking the inverse operation; a round trip alone is insufficient.
void scale_and_extract(Pair& p) {
    constexpr Va high = Va{1} << 63;
    const auto exponent = [](int e) {
        if (!e) return Binary80{};
        const auto magnitude = Va(std::abs(e));
        const auto top = std::bit_width(magnitude) - 1;
        return Binary80{magnitude << (63-top),std::uint16_t((e < 0 ? 0xbfff : 0x3fff)+top)};
    };
    p.install({0xd9,0xf4,0xd9,0xfd}); // fxtract; fscale
    std::mt19937_64 random(0xf87ca1e);
    const auto prior = p.jit.counters().jit_instructions;
    for (int e = -16445; e <= 16383; ++e) {
        const auto drop = std::max(0,-16382-e);
        const auto sign = (e & 1) ? 0x8000 : 0;
        const Binary80 input{(high | random()) >> drop,std::uint16_t(sign | (drop ? 0 : e+16383))};
        const Binary80 mantissa{input.significand << drop,std::uint16_t(sign | 0x3fff)};
        Cpu a;
        a.rip = code;
        a.rflags = 0xcd7;
        a.mxcsr = 0xbfa1;
        const unsigned pc[]{0,2,3};
        a.x87.control = 0x7f | (pc[(e+16445)%3] << 8) | ((e & 3) << 10);
        a.x87.status = 0x0200;
        a.x87.tags = drop ? 0xfffe : 0xfffc;
        a.x87.regs[0] = input;
        Cpu b = a;
        p.interp.step(a,1);
        p.jit.step(b,1);
        check(a.rip == code+2 && a.rip == b.rip && a.x87 == b.x87 &&
              a.x87.regs[7] == mantissa && a.x87.regs[0] == exponent(e) &&
              a.x87.status == (drop ? 0x3802 : 0x3800) && a.x87.opcode == 0x1f4 &&
              a.x87.tags == (e ? 0x3ffc : 0x3ffd), "FXTRACT binary80 components or flags");
        p.interp.step(a,1);
        p.jit.step(b,1);
        check(a.rip == code+4 && a.rip == b.rip && a.rflags == 0xcd7 && b.rflags == 0xcd7 &&
              a.mxcsr == 0xbfa1 && b.mxcsr == 0xbfa1 && a.x87 == b.x87 &&
              a.x87.opcode == 0x1fd && a.x87.regs[7] == input && a.x87.regs[0] == exponent(e) &&
              a.x87.status == (drop ? 0x3802 : 0x3800), "FSCALE failed full exponent reconstruction");
    }
    check(p.jit.counters().jit_instructions-prior == 65658 && !p.jit.counters().fallback,
          "FXTRACT/FSCALE coverage");
}

void scale_special(Pair& p) {
    constexpr Va high = Va{1} << 63;
    constexpr Binary80 zero{}, negative_zero{0,0x8000}, one{high,0x3fff}, negative_one{high,0xbfff};
    constexpr Binary80 inf{high,0x7fff}, ninf{high,0xffff};
    constexpr Binary80 snan{high+19,0xffff}, qnan{0xc000000000000013,0xffff};
    constexpr Binary80 invalid{0xc000000000000000,0xffff}, malformed{7,0x1234};
    struct Extract { Binary80 argument, significand, exponent; unsigned flags; };
    for (const auto& t : std::array<Extract,8>{{
            {zero,zero,ninf,4}, {negative_zero,negative_zero,ninf,4},
            {inf,inf,inf,0}, {ninf,ninf,inf,0}, {snan,qnan,qnan,1}, {qnan,qnan,qnan,0},
            {malformed,invalid,invalid,1}, {{0xe000000000000000,0xc000},{0xe000000000000000,0xbfff},one,0}
        }}) {
        Cpu c;
        c.x87.tags = 0xfffe;
        c.x87.regs[0] = t.argument;
        p.run(c,{0xd9,0xf4});
        check(c.x87.regs[7] == t.significand && c.x87.regs[0] == t.exponent &&
              c.x87.status == (0x3800 | t.flags),"FXTRACT special value");
    }
    struct Scale { Binary80 value, by, result; unsigned flags; };
    for (const auto& t : std::array<Scale,16>{{
            {zero,inf,invalid,1}, {ninf,ninf,invalid,1},
            {one,ninf,zero,0}, {negative_one,ninf,negative_zero,0}, {negative_one,inf,ninf,0},
            {inf,inf,inf,0}, {negative_zero,ninf,negative_zero,0}, {inf,negative_one,inf,0},
            {one,snan,qnan,1}, {malformed,zero,invalid,1}, {qnan,one,qnan,0},
            {{3,0},negative_one,{2,0},0x232}, {one,{1,0},one,2},
            {{high,1},negative_one,{high>>1,0},0}, {{high,0x7ffe},one,inf,0x228},
            {{high,0x8001},negative_one,{high>>1,0x8000},0}
        }}) {
        Cpu c;
        c.x87.tags = 0xfff0;
        c.x87.regs[0] = t.value;
        c.x87.regs[1] = t.by;
        p.run(c,{0xd9,0xfd});
        check(c.x87.regs[0] == t.result && c.x87.regs[1] == t.by &&
              c.x87.status == t.flags,"FSCALE exceptional result or status");
    }
    for (unsigned rc = 0; rc < 4; ++rc) for (bool minus : {false,true}) {
        Cpu c;
        c.x87.control = 0x7f | (rc << 10); // PC=24 must not round FSCALE
        c.x87.tags = 0xfff0;
        c.x87.regs[0] = {high+1,0x3fff};
        c.x87.regs[1] = {0xf000000000000000,std::uint16_t(minus ? 0xc000 : 0x4000)}; // +/-3.75
        p.run(c,{0xd9,0xfd});
        check(c.x87.regs[0] == Binary80{high+1,std::uint16_t(minus ? 0x3ffc : 0x4002)} &&
              !c.x87.status, "FSCALE truncation depends on RC or PC");
    }
    // Vol. 1 §§8.5.4-5. Unmasked range exceptions deliver a result
    // biased by 24576. A massive overflow or underflow can exceed even
    // this range, in which case signed infinity or signed zero remains.
    for (bool negative : {false,true}) for (bool massive : {false,true}) {
        Cpu c;
        const auto exception = negative ? 16u : 8u;
        c.x87.control &= ~exception;
        c.x87.tags = 0xfff0;
        c.x87.regs[0] = {high,std::uint16_t(negative ? 0x8001 : 0xfffe)};
        c.x87.regs[1] = {high,std::uint16_t((negative ? 0xbfff : 0x3fff)+(massive ? 20 : 0))};
        const Binary80 adjusted{high,std::uint16_t(negative ? 0xe000 : 0x9fff)};
        p.run(c,{0xd9,0xfd});
        check(c.x87.regs[0] == (massive ? negative ? negative_zero : ninf : adjusted) &&
              c.x87.status == (0x8080 | exception),"FSCALE unmasked exponent adjustment");
    }
    for (bool full : {false,true}) {
        Cpu c;
        c.x87.tags = full ? 0 : 0xffff;
        c.x87.regs[0] = one;
        p.run(c,{0xd9,0xf4});
        check(c.x87.regs[7] == invalid && c.x87.status == (full ? 0x3a41 : 0x3841),
              "FXTRACT masked stack fault");
    }
}

void scale_faults(Pair& p) {
    // Unmasked pre-computation exceptions leave both stack slots
    // intact, set ES/B and reach the waiting instruction as #MF.
    struct Fault { std::uint8_t opcode; std::uint16_t tags; Binary80 x; unsigned flags, status; };
    for (const auto& test : std::array<Fault,5>{{
            {0xf4,0xfffd,{},4,0xc000008e}, {0xf4,0xfffe,{1,0},2,0xc000008d},
            {0xf4,0xfffe,{0x8000000000000042,0x7fff},1,0xc0000090},
            {0xf4,0,{0x8000000000000000,0x3fff},0x241,0xc0000092},
            {0xfd,0xfffc,{0x8000000000000000,0x3fff},0x41,0xc0000092}
        }}) {
        p.install({0x83,0xc3,1,0xd9,test.opcode,0x9b,0x31,0xc0});
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu c;
            c.rip = code;
            c.gpr[Rbx] = 0x7fffffff;
            c.x87.control &= ~(test.flags & 63);
            c.x87.tags = test.tags;
            c.x87.regs[0] = test.x;
            c.x87.regs[7] = {0x8000000000000001,0x3fff};
            const auto prior = c.x87;
            bool fault = false;
            try {
                if (engine == &p.interp) { engine->step(c,1); engine->step(c,1); }
                engine->step(c,4);
            } catch (const CpuFault& e) { fault = e.address == code+5 && e.code == test.status; }
            check(fault && c.rip == code+5 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                  c.x87.ip == code+3 && c.x87.status == (0x8080 | test.flags) &&
                  c.x87.tags == prior.tags && c.x87.regs[0] == prior.regs[0] &&
                  c.x87.regs[7] == prior.regs[7], "FXTRACT/FSCALE changed stack before deferred #MF");
        }
    }
}

using Decimal = std::array<std::uint8_t,10>;

// Independent decimal formatting: use the native standard library's
// text digits, then pair them per Intel SDM Vol. 1, Table 4-4.
Decimal decimal(Va number, bool negative) {
    char text[20];
    const auto end = std::to_chars(text,text+sizeof(text),number).ptr;
    Decimal result{};
    for (unsigned i = 0; i < unsigned(end-text); ++i)
        result[i/2] |= (end[-1-int(i)]-'0') << (4*(i & 1));
    result[9] = negative ? 0x80 : 0;
    return result;
}

void packed_decimal(Pair& p) {
    constexpr Va limit = 1000000000000000000;
    std::mt19937_64 random(0xbcd1987);
    p.install({0xdf,0x21,0xdf,0x71,0x10}); // fbld [rcx]; fbstp [rcx+16]
    for (unsigned i = 0; i < 4096; ++i) {
        const auto magnitude = i < 2 ? Va{0} : i < 4 ? limit-1 : random()%limit;
        const auto negative = bool(i & 1);
        const auto expected = decimal(magnitude,negative);
        auto input = expected;
        input[9] |= 0x7f; // unused sign-byte bits are ignored
        constexpr Va at = data + 13;
        p.put(at,input);
        const auto leading = magnitude ? std::bit_width(magnitude)-1 : 0;
        const Binary80 value{magnitude << (63-leading),
            std::uint16_t((negative ? 0x8000 : 0) | (magnitude ? 0x3fff+leading : 0))};
        for (auto engine : {&p.interp,&p.jit}) {
            auto& memory = engine == &p.interp ? p.reference : p.translated;
            Cpu c;
            c.rip = code;
            c.gpr[Rcx] = at;
            c.x87.control = 0x7f | ((i & 3) << 10);
            engine->step(c,1);
            check(c.rip == code+2 && c.x87.regs[7] == value && c.x87.status == 0x3800 &&
                  c.x87.tags == (magnitude ? 0x3fff : 0x7fff) && c.x87.dp == at,
                  "FBLD lost an integer bit, sign, or stack tag");
            engine->step(c,1);
            check(c.rip == code+5 && c.x87.tags == 0xffff && c.x87.status == 0 &&
                  c.x87.dp == at+16 && memory.read<Decimal>(at+16) == expected &&
                  memory.read<Decimal>(at) == input, "FBSTP packed decimal round trip");
        }
    }

    constexpr Decimal indefinite{0,0,0,0,0,0,0,0xc0,0xff,0xff};
    constexpr Va high = Va{1} << 63;
    // Rounding is to the destination integer before validating its
    // decimal range. The last tie is 10^18-0.5, with odd lower neighbor.
    struct Tie { Va sig, below; unsigned e; };
    for (const auto& test : std::array<Tie,4>{{
            {high,0,0x3ffe}, {0xa000000000000000,2,0x4000}, {0xe000000000000000,3,0x4000},
            {limit*16-8,limit-1,0x403a}
        }}) for (bool negative : {false,true}) for (unsigned rc = 0; rc < 4; ++rc) {
        const bool up = !rc ? bool(test.below & 1) : rc == (negative ? 1u : 2u);
        const auto magnitude = test.below+up;
        const auto expected = magnitude == limit ? indefinite : decimal(magnitude,negative);
        Cpu c;
        c.gpr[Rcx] = data;
        c.x87.control = 0x037f | (rc << 10);
        c.x87.tags = 0xfffc;
        c.x87.regs[0] = {test.sig,std::uint16_t(test.e | (negative ? 0x8000 : 0))};
        p.run(c,{0xdf,0x31});
        const auto flags = magnitude == limit ? 1 : 0x20 | (up ? 0x200 : 0);
        check(c.x87.status == (0x0800 | flags) && c.x87.tags == 0xffff &&
              p.reference.read<Decimal>(data) == expected,"FBSTP RC, decimal limit or C1");
    }
    for (const auto& value : std::array<Binary80,5>{{
            {high,0x7fff}, {high+1,0xffff}, {0xc000000000000001,0x7fff}, {17,0x4321},
            {limit*16,0xc03a}
        }}) {
        Cpu c;
        c.gpr[Rcx] = data;
        c.x87.tags = 0xfffe;
        c.x87.regs[0] = value;
        p.run(c,{0xdf,0x31});
        check(p.reference.read<Decimal>(data) == indefinite && c.x87.status == 0x0801 &&
              c.x87.tags == 0xffff,"FBSTP invalid operand indefinite");
    }
}

void decimal_faults(Pair& p) {
    constexpr Va end = data + page_size, high = Va{1} << 63;
    constexpr auto marker = Va{0x1122334455667788};
    for (bool store : {false,true}) {
        p.install({0x83,0xc3,1,0xdf,std::uint8_t(store ? 0x31 : 0x21),0x31,0xc0});
        for (unsigned spill = 1; spill < 10; ++spill) for (auto engine : {&p.interp,&p.jit}) {
            auto& memory = engine == &p.interp ? p.reference : p.translated;
            memory.write(end-8,marker);
            const auto prior = memory.generation(end-8);
            Cpu c;
            c.rip = code;
            c.gpr[Rbx] = 0x7fffffff;
            c.gpr[Rcx] = end-10+spill;
            c.x87.tags = 0xfffc;
            c.x87.regs[0] = {high,0x3fff};
            const auto initial = c.x87;
            bool fault = false;
            try {
                if (engine == &p.interp) engine->step(c,1);
                engine->step(c,2);
            } catch (const MemoryFault& e) { fault = e.address == end && e.access == (store ? Write : Read); }
            check(fault && c.rip == code+3 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                  c.x87 == initial && prior == memory.generation(end-8) && memory.read<Va>(end-8) == marker,
                  "packed BCD crossed an inaccessible page or committed partial state");
        }
    }
    // A masked invalid operation stores an indefinite. With IM clear
    // the same operand suppresses the write and pop. By contrast an
    // unmasked #P reports a rounded value already stored and popped.
    p.install({0x83,0xc3,1,0xdf,0x31,0x9b,0x31,0xc0});
    for (bool invalid : {false,true}) for (auto engine : {&p.interp,&p.jit}) {
        auto& memory = engine == &p.interp ? p.reference : p.translated;
        const auto original = decimal(123456,false);
        memory.write(data,original);
        const auto prior = memory.generation(data);
        Cpu c;
        c.rip = code;
        c.gpr[Rbx] = 0x7fffffff;
        c.gpr[Rcx] = data;
        c.x87.control &= ~(invalid ? 1 : 32);
        c.x87.tags = 0xfffc;
        c.x87.regs[0] = invalid ? Binary80{high,0x7fff} : Binary80{0xa000000000000000,0x4000};
        bool fault = false;
        try {
            if (engine == &p.interp) engine->step(c,1);
            engine->step(c,2);
            engine->step(c,2);
        } catch (const CpuFault& e) {
            fault = e.address == code+5 && e.code == (invalid ? 0xc0000090 : 0xc000008f);
        }
        check(fault && c.rip == code+5 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
              c.x87.tags == (invalid ? 0xfffc : 0xffff) && c.x87.status == (invalid ? 0x8081 : 0x88a0) &&
              (prior == memory.generation(data)) == invalid &&
              memory.read<Decimal>(data) == (invalid ? original : decimal(2,false)),
              "FBSTP deferred exception committed wrong destination or stack state");
    }
}

void free_operations(Pair& p) {
    for (unsigned top = 0; top < 8; ++top) for (unsigned i = 0; i < 8; ++i) {
        for (auto tags : {0,0x1be4,0xffff}) for (bool pop : {false,true}) {
            Cpu c;
            c.x87.control &= ~1;
            c.x87.status = top << 11;
            c.x87.tags = tags;
            for (unsigned j = 0; j < 8; ++j) c.x87.regs[j] = {0x8000000000000000 + j,0x3fff};
            p.run(c,{std::uint8_t(pop ? 0xdf : 0xdd),std::uint8_t(0xc0+i)});
            const auto freed = 3 << (2*((top+i)&7));
            check(c.x87.tags == (tags | freed | (pop ? 3 << (2*top) : 0)) &&
                  c.x87.status == ((top+pop)&7) << 11,"FFREE(P) tag or TOP change");
            for (unsigned j = 0; j < 8; ++j)
                check(c.x87.regs[j] == Binary80{0x8000000000000000 + j,0x3fff},"FFREE(P) changed data");
        }
    }
}

void exponential_and_log(Pair& p) {
    // Intel SDM Vol. 2, Tables 3-25, 3-57 and 3-58. The finite irrational
    // constants here are rounded from 150 decimal places.
    constexpr Va high = Va{1} << 63;
    constexpr Binary80 zero{}, negative_zero{0,0x8000}, one{high,0x3fff}, minus_one{high,0xbfff},
        half{high,0x3ffe}, neg_half{high,0xbffe}, inf{high,0x7fff}, neg_inf{high,0xffff},
        invalid{0xc000000000000000,0xffff}, snan{high+42,0x7fff}, qnan{0xc00000000000002a,0x7fff};
    const auto test = [&](std::uint8_t op, Binary80 x, Binary80 y, Binary80 expected, unsigned flags) {
        const auto pop = op != 0xf0;
        for (unsigned top : {0,7}) {
            Cpu c;
            c.x87.status = (top << 11) | 0x200;
            c.x87.tags = 0;
            c.x87.regs[top] = x;
            c.x87.regs[(top+1)&7] = y;
            p.run(c,{0xd9,op});
            const unsigned dest = (top + pop) & 7;
            check(c.x87.regs[dest] == expected && c.x87.status == ((dest << 11) | flags) &&
                  (!pop || (c.x87.tags & (3 << (2*top))) == (3 << (2*top))),
                  "x87 exponential/logarithm result, status, or stack mismatch");
        }
    };
    test(0xf0,zero,one,zero,0);
    test(0xf0,negative_zero,one,negative_zero,0);
    test(0xf0,one,zero,one,0);
    test(0xf0,minus_one,zero,neg_half,0);
    test(0xf0,half,zero,{0xd413cccfe7799211,0x3ffd},32);
    test(0xf0,neg_half,zero,{0x95f619980c4336f7,0xbffd},32);
    test(0xf0,{1,0},zero,{1,0},0x232);
    test(0xf1,minus_one,one,invalid,1);
    test(0xf1,neg_inf,one,invalid,1);
    test(0xf1,zero,zero,invalid,1);
    test(0xf1,one,inf,invalid,1);
    test(0xf1,inf,negative_zero,invalid,1);
    test(0xf1,negative_zero,minus_one,inf,4);
    test(0xf1,zero,one,neg_inf,4);
    test(0xf1,zero,neg_inf,inf,0);
    test(0xf1,half,inf,neg_inf,0);
    test(0xf1,half,negative_zero,zero,0);
    test(0xf1,one,minus_one,negative_zero,0);
    test(0xf1,inf,minus_one,neg_inf,0);
    test(0xf1,{high,0x4002},{high,0x4000},{0xc000000000000000,0x4001},0);
    test(0xf9,negative_zero,one,negative_zero,0);
    test(0xf9,negative_zero,minus_one,zero,0);
    test(0xf9,zero,inf,invalid,1);
    test(0xf9,{high,0xbffd},inf,neg_inf,0);
    test(0xf9,{high,0x3ffd},one,{0xa4d3c25e68dc57f2,0x3ffd},32);
    for (std::uint8_t op : {0xf0,0xf1,0xf9}) {
        test(op,snan,one,qnan,1);
        test(op,qnan,one,qnan,0);
        test(op,{1,0x4000},one,invalid,1);
        Cpu c;
        p.run(c,{0xd9,op});
        const auto dest = unsigned(op != 0xf0);
        check(c.x87.status == ((dest << 11) | 0x41) && c.x87.regs[dest] == invalid,
              "masked exponential/logarithm stack underflow");
    }
}

void logarithm_faults(Pair& p) {
    constexpr Va high = Va{1} << 63;
    constexpr Binary80 one{high,0x3fff};
    struct Fault {
        std::uint8_t opcode;
        Binary80 x, y;
        unsigned exception, flags, status;
        Binary80 result{};
    };
    for (const auto& test : std::array<Fault,7>{{
            {0xf0,{high+1,0x7fff},one,1,1,0xc0000090},
            {0xf1,{high,0xbfff},one,1,1,0xc0000090},
            {0xf1,{},one,4,4,0xc000008e},
            {0xf9,{1,0},one,2,2,0xc000008d},
            {0xf9,{high,0x3ffd},one,32,32,0xc000008f,{0xa4d3c25e68dc57f2,0x3ffd}},
            {0xf1,{high,0x4001},{high,0x7ffe},8,8,0xc0000091,{high,0x1fff}},
            {0xf1,{0xc000000000000000,0x3fff},{high,1},16,0x230,0xc0000093,
             {0x95c01a39fbd687a0,0x6000}}
        }}) {
        p.install({0x83,0xc3,1,0xd9,test.opcode,0x9b,0x31,0xc0});
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu c;
            c.rip = code;
            c.gpr[Rbx] = 0x7fffffff;
            c.x87.control &= ~test.exception;
            c.x87.tags = 0xfff0;
            c.x87.regs[0] = test.x;
            c.x87.regs[1] = test.y;
            bool fault = false;
            try {
                if (engine == &p.interp) { engine->step(c,1); engine->step(c,1); }
                engine->step(c,4);
            } catch (const CpuFault& e) { fault = e.address == code+5 && e.code == test.status; }
            const bool pop = test.exception >= 8;
            check(fault && c.rip == code+5 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                  c.x87.ip == code+3 && c.x87.status == (0x8080 | (unsigned(pop)<<11) | test.flags) &&
                  c.x87.tags == (pop ? 0xfff3 : 0xfff0) && c.x87.regs[0] == test.x &&
                  c.x87.regs[1] == (pop ? test.result : test.y),"exponential/logarithm deferred #MF state");
        }
    }
}

void circular(Pair& p) {
    constexpr Va high = Va{1} << 63;
    constexpr Binary80 zero{}, negative_zero{0,0x8000}, one{high,0x3fff}, inf{high,0x7fff},
        neg_inf{high,0xffff}, invalid{0xc000000000000000,0xffff}, nan{0xc00000000000002a,0x7fff},
        sin1{0xd76aa47848677021,0x3ffe}, cos1{0x8a51407da8345c92,0x3ffe},
        tan1{0xc75922e5f71d2dc5,0x3fff}, half_pi{0xc90fdaa22168c235,0x3fff};
    const auto test = [&](std::uint8_t op, Binary80 x, Binary80 expected, unsigned flags,
                          Binary80 pushed = {}) {
        Cpu c;
        c.x87.status = 0x600; // C1 and C2 initially set
        c.x87.tags = 0xfffc;
        c.x87.regs[0] = x;
        const bool push = (op == 0xf2 || op == 0xfb) && !(flags & 0x400);
        p.run(c,{0xd9,op});
        check(c.x87.regs[0] == expected && c.x87.status == ((push ? 0x3800 : 0) | flags) &&
              c.x87.regs[7] == pushed && ((c.x87.tags >> 14) == 3) == !push,
              "x87 circular result, status, or stack mismatch");
    };
    test(0xfe,one,sin1,0x220);
    test(0xff,one,cos1,0x220);
    test(0xfb,one,sin1,0x220,cos1);
    test(0xf2,one,tan1,0x20,one);
    // The nearest binary80 pi/2 exceeds Intel's finite pi/2 by 2^-65.
    test(0xff,half_pi,{high,0xbfbe},0x220);
    test(0xf2,half_pi,{high,0xc040},0x220,one);
    test(0xfe,{UINT64_MAX,0x403d},{0xe0ab9300da6d2684,0x3ffe},0x20); // 2^63 - 1/2
    for (auto z : {zero,negative_zero}) {
        test(0xfe,z,z,0);
        test(0xff,z,one,0);
        test(0xfb,z,z,0,one);
        test(0xf2,z,z,0,one);
    }
    for (std::uint8_t op : {0xfe,0xff,0xfb,0xf2}) {
        const bool push = op == 0xfb || op == 0xf2;
        for (auto v : {Binary80{high,0x403e},Binary80{high,0xc03e},Binary80{UINT64_MAX,0x7ffe}})
            test(op,v,v,0x400); // |x| >= 2^63 leaves ST(0) and TOP unchanged.
        for (auto v : {inf,neg_inf,Binary80{1,0x4000}}) test(op,v,invalid,1,push ? invalid : zero);
        test(op,nan,nan,0,push ? nan : zero);
        test(op,{high+42,0x7fff},nan,1,push ? nan : zero);
        Cpu c;
        p.run(c,{0xd9,op});
        check(c.x87.status == (push ? 0x3841 : 0x41) && c.x87.regs[0] == invalid &&
              (!push || c.x87.regs[7] == invalid),"circular stack underflow");
        if (push) {
            c = Cpu{};
            c.x87.tags = 0;
            c.x87.regs[0] = one;
            p.run(c,{0xd9,op});
            check(c.x87.status == 0x3a41 && c.x87.regs[0] == invalid && c.x87.regs[7] == invalid,
                  "circular stack overflow");
        }
    }

    // Intel SDM Vol. 2, Table 3-39. FPATAN uses signs independently,
    // including the cases 0/0 and infinity/infinity.
    const auto angle = [&](Binary80 x, Binary80 y, Binary80 expected, unsigned flags) {
        Cpu c;
        c.x87.status = 0x3800;
        c.x87.tags = 0x3ffc;
        c.x87.regs[7] = x;
        c.x87.regs[0] = y;
        p.run(c,{0xd9,0xf3});
        check(c.x87.regs[0] == expected && c.x87.status == flags && (c.x87.tags >> 14) == 3,
              "FPATAN signed quadrant, status, or pop");
    };
    angle(zero,negative_zero,negative_zero,0);
    angle(negative_zero,zero,{0xc90fdaa22168c235,0x4000},0x220);
    angle(negative_zero,negative_zero,{0xc90fdaa22168c235,0xc000},0x220);
    angle(zero,one,half_pi,0x220);
    angle(one,neg_inf,{0xc90fdaa22168c235,0xbfff},0x220);
    angle(neg_inf,inf,{0x96cbe3f9990e91a8,0x4000},0x220);
    angle(inf,neg_inf,{0xc90fdaa22168c235,0xbffe},0x220);
    angle(one,one,{0xc90fdaa22168c235,0x3ffe},0x220);
    angle(inf,one,zero,0);
    angle(one,{high+42,0x7fff},nan,1);
    angle(nan,one,nan,0);
    angle({1,1},one,invalid,1);

    // Normalized slopes 2/(2^63 ± 1) and 3/(2^63 ± 1) are so close to
    // rounding boundaries that the cubic term changes the low bit or C1.
    angle({high+1,1},{2,0},{UINT64_MAX-1,0x3fc0},0x222);
    angle({high+1,1},{3,0},{0xbffffffffffffffe,0x3fc1},0x22);
    angle({high-1,0},{3,0},{0xc000000000000001,0x3fc1},0x22);
    for (bool above : {false,true}) {
        Cpu c;
        c.x87.control = 0x0f7f;
        c.x87.tags = 0xfff8;
        c.x87.regs[0] = above ? Binary80{high+1,1} : Binary80{high-1,0};
        c.x87.regs[1] = {2,0};
        p.run(c,{0xd9,0xf3});
        check(c.x87.regs[1] == (above ? Binary80{UINT64_MAX-2,0x3fc0} : Binary80{high,0x3fc1}) &&
              c.x87.status == 0x822,"FPATAN lost the cubic correction when truncating");
    }
}

void circular_faults(Pair& p) {
    constexpr Va high = Va{1} << 63;
    constexpr Binary80 one{high,0x3fff};
    struct Fault {
        std::uint8_t op;
        std::uint16_t tags;
        Binary80 x;
        unsigned exception, flags, status;
    };
    for (const auto& test : std::array<Fault,8>{{
            {0xfe,0xfffe,{high,0x7fff},1,1,0xc0000090},
            {0xff,0xfffe,{1,0},2,2,0xc000008d},
            {0xf2,0,one,1,0x241,0xc0000092},
            {0xfb,0xffff,{},1,0x41,0xc0000092},
            {0xf3,0xfffc,one,1,0x41,0xc0000092},
            {0xfb,0xfffc,one,32,0x3a20,0xc000008f},
            {0xf3,0xfff0,one,32,0x0a20,0xc000008f},
            {0xf2,0xfffe,{1,0},16,0x3832,0xc0000093}
        }}) {
        p.install({0x83,0xc3,1,0xd9,test.op,0x9b,0x31,0xc0});
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu c;
            c.rip = code;
            c.gpr[Rbx] = 0x7fffffff;
            c.x87.control &= ~test.exception;
            c.x87.tags = test.tags;
            c.x87.regs[0] = test.x;
            c.x87.regs[1] = one;
            bool fault = false;
            try {
                if (engine == &p.interp) { engine->step(c,1); engine->step(c,1); }
                engine->step(c,4);
            } catch (const CpuFault& e) { fault = e.address == code+5 && e.code == test.status; }
            check(fault && c.rip == code+5 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                  c.x87.ip == code+3 && c.x87.status == (0x8080 | test.flags),"circular deferred #MF state");
            if (test.exception == 16)
                check(c.x87.regs[0] == Binary80{high,0x5fc2} && c.x87.regs[7] == one,
                      "FPTAN #U result scaled by 2^24576");
            else if (test.exception != 32)
                check(c.x87.tags == test.tags && c.x87.regs[0] == test.x && c.x87.regs[1] == one,
                      "circular pre-computation fault changed stack");
            else if (test.op == 0xfb)
                check(c.x87.regs[0] == Binary80{0xd76aa47848677021,0x3ffe} &&
                      c.x87.regs[7] == Binary80{0x8a51407da8345c92,0x3ffe},"FSINCOS #P result");
            else check(c.x87.regs[1] == Binary80{0xc90fdaa22168c235,0x3ffe},"FPATAN #P result");
        }
    }
}

void legacy_registers(Pair& p) {
    // Intel SDM Vol. 3 §23.18.9. The obsolete 8087 and 287 controls act
    // as integer NOPs, including while an x87 exception is pending.
    constexpr Binary80 one{0x8000000000000000,0x3fff}, two{0x8000000000000000,0x4000};
    for (std::uint8_t op : {0xe0,0xe1,0xe4}) {
        Cpu c;
        c.x87.control &= ~1;
        c.x87.status = 0x8281;
        c.x87.ip = 0x1234;
        c.x87.tags = 0xfffc;
        c.x87.regs[0] = one;
        const auto before = c.x87;
        p.run(c,{0xdb,op});
        check(c.x87 == before && c.rip == code+2,"obsolete FPU control waited or changed state");
    }

    enum Kind { Compare, ComparePop, Exchange, Pop };
    struct Form { std::uint8_t op, field; Kind action; };
    for (const Form test : {Form{0xdc,0xd0,Compare},Form{0xdc,0xd8,ComparePop},Form{0xde,0xd0,ComparePop},
                            Form{0xdd,0xc8,Exchange},Form{0xdf,0xc8,Exchange},
                            Form{0xdf,0xd0,Pop},Form{0xdf,0xd8,Pop},Form{0xd9,0xd8,Pop}}) {
        for (unsigned top = 0; top < 8; ++top) for (unsigned i = 0; i < 8; ++i) {
            Cpu c;
            c.x87.tags = 0;
            c.x87.status = (top << 11) | 0x200;
            for (auto& value : c.x87.regs) value = two;
            c.x87.regs[top] = one;
            const auto mod = std::uint8_t(test.field+i);
            p.run(c,{test.op,mod});
            const bool pop = test.action == Pop || test.action == ComparePop;
            const unsigned flags = test.action == Compare || test.action == ComparePop ? (i ? 0x100 : 0x4000) : 0;
            check(c.x87.status == ((((top+pop)&7) << 11) | flags) && c.x87.tags == (pop ? 3 << (2*top) : 0) &&
                  c.x87.opcode == (((test.op & 7) << 8) | mod),"legacy x87 alias status, tag or FOP");
            for (unsigned j = 0; j < 8; ++j) {
                const bool dest = j == ((top+i)&7);
                const bool is_one = test.action == Exchange ? dest : (j == top || (test.action == Pop && dest));
                check(c.x87.regs[j] == (is_one ? one : two),"legacy x87 register operand");
            }
        }
        // Regular aliases signal #IS before any unmasked pop or write.
        // D9 D8+i is the documented non-signaling FSTP encoding.
        for (const bool masked : {false,true}) {
            Cpu c;
            if (!masked) c.x87.control &= ~1;
            c.x87.tags = 3;
            c.x87.regs[1] = two;
            p.run(c,{test.op,std::uint8_t(test.field+1)});
            if (test.op == 0xd9) {
                check(c.x87.status == 0x800 && (c.x87.tags & 3) == 3,"non-signaling FSTP raised #IS");
            } else if (masked) {
                check((c.x87.status & 0x80c1) == 0x41,"legacy x87 masked underflow");
            } else {
                check(c.x87.status == 0x80c1 && c.x87.tags == 3 && c.x87.regs[1] == two,
                      "legacy x87 unmasked underflow committed data");
            }
        }
    }
}

void x87_inventory(Pair& p) {
    // One bit per memory ModR/M.reg. The register cases follow the
    // instruction tables plus documented aliases, independent of decode().
    constexpr unsigned memory_forms[]{0xff,0xfd,0xff,0xaf,0xff,0xdf,0xff,0xff};
    const auto reg_form = [](unsigned op, unsigned mod) {
        switch (op) {
        case 0xd8: case 0xdc: return true;
        case 0xd9: return mod <= 0xd0 || (mod >= 0xd8 && mod <= 0xe1) || mod == 0xe4 ||
                          mod == 0xe5 || (mod >= 0xe8 && mod <= 0xee) || mod >= 0xf0;
        case 0xda: return mod < 0xe0 || mod == 0xe9;
        case 0xdb: return mod <= 0xe4 || (mod >= 0xe8 && mod <= 0xf7);
        case 0xdd: return mod <= 0xef;
        case 0xde: return mod <= 0xd7 || mod == 0xd9 || mod >= 0xe0;
        default: return mod <= 0xe0 || (mod >= 0xe8 && mod <= 0xf7);
        }
    };
    unsigned recognized{};
    for (unsigned op = 0xd8; op <= 0xdf; ++op) for (unsigned mod = 0; mod < 256; ++mod) {
        const bool memory = mod < 0xc0;
        const bool legal = memory ? memory_forms[op-0xd8] & (1u << ((mod>>3)&7)) : reg_form(op,mod);
        const std::array<std::uint8_t,7> bytes{std::uint8_t(op),std::uint8_t(mod)};
        p.reference.write(code,bytes);
        bool supported = false;
        try {
            const auto d = decode(p.reference,code);
            const bool sib = memory && (mod & 7) == 4;
            const auto disp = (mod & 0xc7) == 5 || (mod >> 6) == 2 ? 4 : (mod >> 6) == 1 ? 1 : 0;
            const auto size = 2 + sib + disp;
            supported = (d.op == Op::X87 || d.op == Op::Nop) && d.next == code+size && jit::supported(d);
        } catch (const std::runtime_error&) {}
        check(supported == legal,"x87 register or memory inventory mismatch");
        recognized += supported;
    }
    std::printf("x87 ModR/M inventory legal=%u reserved=%u\n",recognized,2048-recognized);
}

void remainders(Pair& p) {
    // At 10.5 / 3 the quotient is exactly 3.5. FPREM truncates to 3,
    // FPREM1 chooses even 4, independently of the x87 RC/PC settings.
    for (bool ieee : {false,true}) for (unsigned mode = 0; mode < 4; ++mode) {
        Cpu cpu;
        cpu.gpr[Rcx] = data;
        cpu.x87.control = static_cast<std::uint16_t>(0x7f | (mode << 10));
        p.put(data,3.0);
        p.put(data+8,10.5);
        p.run(cpu,{0xdd,0x01});
        p.run(cpu,{0xdd,0x41,8});
        p.run(cpu,{0xd9,static_cast<std::uint8_t>(ieee ? 0xf5 : 0xf8)});
        check(cpu.x87.status == (ieee ? 0x3100 : 0x7200) &&
              cpu.x87.regs[6] == Binary80{0xc000000000000000,static_cast<std::uint16_t>(ieee ? 0xbfff : 0x3fff)},
              "FPREM quotient bits, sign or ties-to-even");
    }
    Cpu cpu;
    cpu.gpr[Rcx] = data;
    p.put(data,3.0);
    p.put(data+8,0x1p800);
    p.run(cpu,{0xdd,0x01});
    p.run(cpu,{0xdd,0x41,8});
    p.run(cpu,{0xd9,0xf8});
    check(cpu.x87.status & 0x400,"FPREM must report a partial result");
    for (unsigned i = 0; i < 32 && (cpu.x87.status & 0x400); ++i) p.run(cpu,{0xd9,0xf8});
    check(cpu.x87.regs[6] == Binary80{0x8000000000000000,0x3fff} && !(cpu.x87.status & 0x43f),
          "2^800 modulo 3 must terminate exactly at one without PE");
    p.run(cpu,{0xdb,0xe3});
    p.run(cpu,{0xd9,0xee});
    p.run(cpu,{0xd9,0xe8});
    p.run(cpu,{0xd9,0xf8});
    check(cpu.x87.regs[6] == Binary80{0xc000000000000000,0xffff} && (cpu.x87.status & 63) == 1,
          "FPREM modulo zero must signal invalid");

    std::mt19937_64 random(0xf0d'2026u);
    const auto sample = [&]() {
        return std::bit_cast<double>((random() & 0x800fffffffffffffull) | ((random()%2046+1) << 52));
    };
    for (unsigned n = 0; n < 512; ++n) {
        const double x = n < 2 ? -6.0 : sample(), y = n < 2 ? 3.0 : sample();
        p.put(data,y);
        p.put(data+8,x);
        cpu = {};
        cpu.gpr[Rcx] = data;
        cpu.x87.control = static_cast<std::uint16_t>(0x7f | ((n & 3) << 10));
        p.run(cpu,{0xdd,0x01});
        p.run(cpu,{0xdd,0x41,8});
        unsigned steps{};
        do {
            p.run(cpu,{0xd9,static_cast<std::uint8_t>(n & 1 ? 0xf5 : 0xf8)});
            check(++steps <= 66 && !(cpu.x87.status & 32),"non-converging or inexact x87 remainder");
        } while (cpu.x87.status & 0x400);
        p.run(cpu,{0xdd,0x59,16});
        const auto answer = n & 1 ? std::remainder(x,y) : std::fmod(x,y);
        check(p.reference.read<Va>(data+16) == std::bit_cast<Va>(answer),"x87 remainder vs native IEEE reference");
    }
}

void arithmetic_reference(Pair& p) {
    std::mt19937_64 random(0xb180'faceu);
    constexpr int modes[]{FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    std::fenv_t saved;
    std::feholdexcept(&saved);
    // Keep source and result exponents within the host's normal range.
    // PC=53 then has the same significand precision as native binary64.
    const auto sample = [&]() {
        return std::bit_cast<double>((random() & 0x800fffffffffffffull) | ((random()%401+823) << 52));
    };
    Cpu cpu;
    cpu.gpr[Rcx] = data;
    for (unsigned mode = 0; mode < 4; ++mode) {
        std::fesetround(modes[mode]);
        cpu.x87.control = static_cast<std::uint16_t>(0x027f | mode << 10);
        for (unsigned n = 0; n < 128; ++n) {
            volatile double x = sample(), y = sample();
            p.put(data+8,static_cast<double>(y));
            for (std::uint8_t op : {0,1,4,5,6,7,8}) {
                p.put(data,op == 8 ? std::fabs(x) : static_cast<double>(x));
                p.run(cpu,{0xdd,0x01});
                if (op == 8) p.run(cpu,{0xd9,0xfa});
                else p.run(cpu,{0xdc,static_cast<std::uint8_t>(0x41 | (op << 3)),8});
                p.run(cpu,{0xdd,0x59,16});
                const auto expected = op == 0 ? x+y : op == 1 ? x*y : op == 4 ? x-y :
                    op == 5 ? y-x : op == 6 ? x/y : op == 7 ? y/x : std::sqrt(std::fabs(x));
                check(p.reference.read<Va>(data+16) == std::bit_cast<Va>(expected),
                      "binary80 PC=53 disagrees with native binary64 arithmetic");
            }
        }
    }
    std::fesetenv(&saved);
}

// Feed actual guest opcodes to both CPU paths. The companion Python test
// derives independent rational or high-precision decimal answers.
int binary80_reference(Pair& pair) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    constexpr std::array<std::uint8_t,2> ops[]{
        {0xd8,0xc1}, {0xd8,0xe1}, {0xd8,0xc9}, {0xd8,0xf1}, {0xd9,0xfa}, {0xd9,0xfd},
        {0xd9,0xf0}, {0xd9,0xf1}, {0xd9,0xf9},
        {0xd9,0xfe}, {0xd9,0xff}, {0xd9,0xf2}, {0xd9,0xfb}, {0xd9,0xf3}
    };
    for (unsigned i = 0; i < std::size(ops); ++i) {
        pair.reference.write(code+16*i,ops[i]);
        pair.translated.write(code+16*i,ops[i]);
    }
    unsigned op, cw;
    Binary80 x, y;
    Va count{};
    while (std::cin >> op >> cw >> x.significand >> x.sign_exponent >> y.significand >> y.sign_exponent) {
        check(op < std::size(ops) && cw <= 0xffff,"invalid binary80 input");
        Cpu a;
        a.rip = code + 16 * op;
        a.x87.control = cw;
        a.x87.tags = 0xfff0 | ((x.sign_exponent & 0x7fff) ? 0 : 2) | ((y.sign_exponent & 0x7fff) ? 0 : 8);
        a.x87.regs[0] = x;
        a.x87.regs[1] = y;
        Cpu b = a;
        pair.interp.step(a,1);
        pair.jit.step(b,1);
        check(a.x87 == b.x87 && a.rip == b.rip && a.rflags == b.rflags,"binary80 interpreter/JIT mismatch");
        const bool pop = op == 7 || op == 8 || op == 13;
        if (pop) check((b.x87.status & 0x3800) == 0x800 && (b.x87.tags & 3) == 3,"x87 result did not pop");
        const auto& result = b.x87.regs[pop];
        std::cout << result.significand << ' ' << result.sign_exponent << ' '
                  << (b.x87.status & 0x23f);
        if (op == 11 || op == 12) {
            check((b.x87.status & 0x3c00) == 0x3800 && (b.x87.tags >> 14) != 3,"circular result did not push");
            std::cout << ' ' << b.x87.regs[7].significand << ' ' << b.x87.regs[7].sign_exponent;
        }
        std::cout << '\n';
        ++count;
    }
    check(count && pair.jit.counters().jit_instructions == count && !pair.jit.counters().fallback,
          "binary80 reference lacked MAP_JIT coverage");
    return 0;
}

void range_exceptions(Pair& p) {
    Cpu cpu;
    cpu.x87.tags = 0xfff0;
    cpu.x87.regs[0] = {0x8000000000000000,0x7ffe}; // 2^16383
    cpu.x87.regs[1] = {0x8000000000000000,0x4000}; // 2
    p.run(cpu,{0xd8,0xc9});
    check(cpu.x87.regs[0] == Binary80{0x8000000000000000,0x7fff} &&
          cpu.x87.status == 0x228,"masked extended overflow");
    cpu.x87.regs[0] = {0x8000000000000000,0x7ffe};
    cpu.x87.status = 0;
    cpu.x87.control = 0x0377;
    p.run(cpu,{0xd8,0xc9});
    // Unmasked register overflow returns the rounded value divided by
    // 2^24576. 2^(16384-24576) has biased exponent 0x1fff.
    check(cpu.x87.regs[0] == Binary80{0x8000000000000000,0x1fff} &&
          cpu.x87.status == 0x8088,"unmasked scaled overflow result");
    cpu.x87.regs[0] = {0x8000000000000000,1}; // 2^-16382
    cpu.x87.status = 0;
    cpu.x87.control = 0x036f;
    p.run(cpu,{0xd8,0xf1});
    check(cpu.x87.regs[0] == Binary80{0x8000000000000000,0x6000} &&
          cpu.x87.status == 0x8090,"unmasked scaled underflow result");

    cpu.x87.control = 0x037f;
    cpu.x87.status = 0;
    cpu.x87.tags = 0xfff2;
    cpu.x87.regs[0] = {1,0}; // least subnormal / 2, rounds to +0
    p.run(cpu,{0xd8,0xf1});
    check(cpu.x87.regs[0] == Binary80{} && cpu.x87.status == 0x32,"tiny inexact result and denormal input");
    cpu.x87.tags = 0xfffa;
    cpu.x87.status = 0;
    cpu.x87.regs[0] = {1,0};
    cpu.x87.regs[1] = {1,0x8000};
    p.run(cpu,{0xd8,0xc1});
    check(cpu.x87.regs[0] == Binary80{} && cpu.x87.status == 2,"denormal operand in exact cancellation");
    cpu.x87.tags = 0xfffa;
    cpu.x87.status = 0;
    cpu.x87.regs[0] = {0x80000000000000ff,0xffff};
    cpu.x87.regs[1] = {0xc000000000000002,0x7fff};
    p.run(cpu,{0xd8,0xc1});
    check(cpu.x87.regs[0] == Binary80{0xc000000000000002,0x7fff} &&
          cpu.x87.status == 1,"x87 quiet NaN priority over signaling operand");
}

void store_range_exceptions(Pair& p) {
    // Intel SDM Vol. 1 §§8.5.4–6. Unmasked #O/#U on stores suppress both
    // the write and the pop. No new PE or round-up flag is reported.
    constexpr auto target = data+7;
    constexpr Va sentinel = 0x1122334455667788;
    unsigned errors{};
    for (bool wide : {false,true}) for (bool pop : {false,true}) {
        const auto opcode = std::uint8_t(wide ? 0xdd : 0xd9);
        const auto modrm = std::uint8_t(pop ? 0x19 : 0x11);
        const int bias = wide ? 1023 : 127;
        for (bool large : {false,true}) for (bool exact : {false,true}) {
            // ±2^-127 and ±2^-1023 are exact subnormals. ±2^128 and
            // ±2^1024 overflow. A low significand bit makes these inexact.
            const auto exception = large ? 8u : 16u;
            const auto status = large ? 0xc0000091u : 0xc0000093u;
            const auto exponent = std::uint16_t((pop ? 0xbfff : 0x3fff) + (large ? bias+1 : -bias));
            const Binary80 value{0x8000000000000000ull | !exact,exponent};
            p.install({0x83,0xc3,1,opcode,modrm,0x9b,0x31,0xc0});
            p.put(target,sentinel);
            for (auto engine : {&p.interp,&p.jit}) {
                auto& memory = engine == &p.interp ? p.reference : p.translated;
                const auto version = memory.generation(target);
                Cpu cpu;
                cpu.rip = code;
                cpu.gpr[Rbx] = 0x7fffffff;
                cpu.gpr[Rcx] = target;
                cpu.x87.control &= ~exception;
                cpu.x87.status = 0x200;
                cpu.x87.tags = 0xfffc;
                cpu.x87.regs[0] = value;
                bool caught = false;
                try {
                    if (engine == &p.interp) engine->step(cpu,1);
                    engine->step(cpu,2); // FST/FSTP terminates a block.
                    engine->step(cpu,2); // FWAIT reports the store exception.
                } catch (const CpuFault& e) { caught = e.address == code+5 && e.code == status; }
                if (!caught || cpu.rip != code+5 || cpu.rflags != 0x896 || cpu.gpr[Rbx] != 0x80000000 ||
                    cpu.x87.status != (0x8080|exception) || cpu.x87.regs[0] != value ||
                    cpu.x87.tags != 0xfffc || cpu.x87.ip != code+3 || cpu.x87.dp != target ||
                    version != memory.generation(target) || memory.read<Va>(target) != sentinel) {
                    std::fprintf(stderr,"%s FST%s m%d %s %s trap=%d SW=%#x\n",
                        engine == &p.interp ? "interpreter" : "JIT",pop ? "P" : "",wide ? 64 : 32,
                        large ? "overflow" : "underflow",exact ? "exact" : "inexact",caught,cpu.x87.status);
                    ++errors;
                }
            }
        }

        // A value just below the normal boundary can round to a normal
        // result at destination precision with an unbounded exponent.
        for (bool masked : {false,true}) {
            Cpu cpu;
            cpu.gpr[Rcx] = target;
            cpu.x87.tags = 0xfffc;
            if (!masked) cpu.x87.control &= ~16u;
            cpu.x87.regs[0] = {UINT64_MAX,std::uint16_t(0x3fff-bias)};
            p.put(target,sentinel);
            p.run(cpu,{opcode,modrm});
            const Va expected = wide ? 0x0010000000000000ull : 0x1122334400800000ull;
            if (p.reference.read<Va>(target) != expected || cpu.x87.status != ((pop ? 0x800 : 0) | 0x220))
                ++errors;
        }

        // With UM masked, exact tiny results are stored normally and
        // inexact tiny results add UE and PE. No state outside m32/m64 changes.
        for (bool exact : {false,true}) {
            Cpu cpu;
            cpu.gpr[Rcx] = target;
            cpu.x87.tags = 0xfffc;
            cpu.x87.regs[0] = {0x8000000000000000ull | !exact,std::uint16_t(0x3fff-bias)};
            p.put(target,sentinel);
            p.run(cpu,{opcode,modrm});
            const Va expected = wide ? 0x0008000000000000ull : 0x1122334400400000ull;
            check(p.reference.read<Va>(target) == expected &&
                  cpu.x87.status == ((pop ? 0x800 : 0) | (exact ? 0 : 0x30)) &&
                  cpu.x87.tags == (pop ? 0xffff : 0xfffc),"masked x87 tiny store or TOP");
        }
    }
    check(!errors,"unmasked x87 store range exception status or precision");
}

void memory_operand_priority(Pair& p) {
    // Intel SDM Vol. 1 Table 4-7 and §4.9.2. An m32/m64 operand is
    // widened for arithmetic, but is not a separate FLD instruction.
    constexpr auto address = data+11;
    constexpr Binary80 quiet{0xc000000000000005ull,0xffff};
    unsigned errors{};
    for (bool wide : {false,true}) {
        const auto opcode = std::uint8_t(wide ? 0xdc : 0xd8);
        const auto load = std::uint8_t(wide ? 0xdd : 0xd9);
        const Va snan = wide ? 0x7ff0000000000123ull : 0x7f800123u;
        p.put(address,snan);
        Cpu cpu;
        cpu.gpr[Rcx] = address;
        p.run(cpu,{load,0x01}); // A standalone FLD quiets the SNaN.
        const auto payload = Va{0x123} << (wide ? 11 : 40);
        check(cpu.x87.regs[7] == Binary80{0xc000000000000000ull | payload,0x7fff} &&
              cpu.x87.status == 0x3801,"FLD failed to quiet an m32/m64 SNaN");
        cpu.x87.regs[7] = quiet;
        cpu.x87.status = 0x3800;
        p.run(cpu,{opcode,0x01}); // FADD QNaN, SNaN: the quiet operand wins.
        if (cpu.x87.regs[7] != quiet || cpu.x87.status != 0x3801) ++errors;

        p.put(address,Va{1}); // smallest positive subnormal in either format
        cpu.x87.control &= ~2u; // unmask DE to catch a premature load exception
        cpu.x87.regs[7] = quiet;
        cpu.x87.status = 0x3800;
        p.run(cpu,{opcode,0x01});
        if (cpu.x87.regs[7] != quiet || cpu.x87.status != 0x3800) ++errors;

        cpu.x87.regs[7] = {};
        cpu.x87.tags = 0x7fff;
        cpu.x87.status = 0x3800;
        p.run(cpu,{opcode,0x39}); // FDIVR m32/m64: tiny finite / +0
        if (cpu.x87.regs[7] != Binary80{0x8000000000000000ull,0x7fff} ||
            cpu.x87.status != 0x3804) ++errors;

        // A genuine denormal operation must still remain pending.
        cpu.x87.regs[7] = {0x8000000000000000ull,0x3fff};
        cpu.x87.tags = 0x3fff;
        cpu.x87.status = 0x3800;
        p.run(cpu,{opcode,0x01});
        check(cpu.x87.regs[7] == Binary80{0x8000000000000000ull,0x3fff} &&
              cpu.x87.status == 0xb882,"x87 memory operand lost unmasked DE");
    }
    if (errors) std::fprintf(stderr,"x87 memory operand priority failures=%u\n",errors);
    check(!errors,"x87 memory operand exceptions were treated as a separate load");
}

void conversion_reference(Pair& p) {
    // All finite binary64 inputs are exactly representable in binary80.
    // The host's direct IEEE binary64 -> binary32 instruction gives an
    // independent answer for their correctly rounded binary32 stores.
    std::mt19937_64 random(0xb180'2026u);
    constexpr int modes[]{FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    std::fenv_t saved;
    std::feholdexcept(&saved);
    Cpu cpu;
    cpu.gpr[Rcx] = data;
    for (unsigned mode = 0; mode < 4; ++mode) {
        std::fesetround(modes[mode]);
        cpu.x87.control = static_cast<std::uint16_t>(0x037f | mode << 10);
        for (unsigned n = 0; n < 512; ++n) {
            // Include gradual underflow, overflow, finite signed zeros,
            // normal midpoints and some barely-normalized results.
            auto bits = random();
            if (n & 1) bits = (bits & 0x800fffffffffffffull) | ((random() % 312 + 860) << 52);
            if ((bits & 0x7ff0000000000000) == 0x7ff0000000000000) bits &= ~(Va{1} << 52);
            if (n < 2) bits = Va{n} << 63;
            volatile double source = std::bit_cast<double>(bits);
            const auto answer = std::bit_cast<unsigned>(static_cast<float>(source));
            p.put(data,bits);
            p.run(cpu,{0xdd,0x01}); // fld m64
            p.run(cpu,{0xd9,0x59,16}); // fstp m32
            check(p.reference.read<unsigned>(data+16) == answer,"native IEEE narrowing disagreement");
        }
    }
    std::fesetenv(&saved);
}

void stack_faults(Pair& p) {
    for (bool protected_page : {false,true}) {
        p.install({0x83,0xc3,1,0xdb,0x39,0x31,0xc0}); // add ebx,1 / fstp m80 / xor eax,eax
        p.put(data+page_size-8,Va{0x1122334455667788});
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rcx] = data + page_size - (protected_page ? 8 : 10);
            cpu.x87.status = 0x3800;
            cpu.x87.tags = 0x3fff;
            cpu.x87.regs[7] = {0x8000000000000001,0x3fff};
            const auto prior = cpu.x87;
            bool fault = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,2);
            } catch (const MemoryFault& e) { fault = e.address == data + page_size && e.access == Write; }
            const auto& memory = engine == &p.interp ? p.reference : p.translated;
            check(cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 && fault == protected_page,
                  "x87 access violated 10-byte boundary or erased preceding flags");
            if (protected_page) check(cpu.rip == code + 3 && cpu.x87 == prior &&
                memory.read<Va>(data+page_size-8) == 0x1122334455667788,"faulting FSTP popped or modified memory");
            else check(cpu.x87.tags == 0xffff && memory.read<Va>(data+page_size-10) == 0x8000000000000001,
                       "FSTP page-edge store");
        }
    }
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

// Intel SDM Vol. 1 sec. 13.4, 13.7 and 13.8. The standard image is a
// 512-byte legacy area, 64-byte header and sixteen 128-bit upper halves.
void xsave(Pair& p) {
    using Image = std::array<std::uint8_t,832>;
    constexpr auto marker = Va{0xa5a5a5a5a5a5a5a5};
    for (unsigned mask = 0; mask < 8; ++mask) {
        for (bool wide : {false,true}) {
            Image blank;
            blank.fill(0xa5);
            p.put(data,blank);
            p.put(data+512,Va{0x1000});
            Cpu c;
            c.gpr[Rax] = 0x100u | mask; // unsupported mask bits are ignored
            c.gpr[Rdx] = 0xffffffff;
            c.gpr[Rcx] = data;
            c.rflags = 0x8d7;
            c.x87.status = 0x3000;
            c.x87.tags = 0xcfff; // R6 is ST(0)
            c.x87.regs[6] = {0x8000000000000000,0x3fff};
            c.x87.ip = 0x1234'5678'89ab'cdef;
            c.x87.dp = 0x4321'5678'9876'5432;
            c.x87.ip_selector = 0x33;
            c.x87.dp_selector = 0x2b;
            c.mxcsr = 0x5fa0;
            std::memset(c.xmm,0x11,sizeof(c.xmm));
            std::memset(c.ymm_hi,0x22,sizeof(c.ymm_hi));
            p.run(c,wide ? Bytes{0x48,0x0f,0xae,0x21} : Bytes{0x0f,0xae,0x21});
            const auto get = [&](unsigned offset) { return p.reference.read<Va>(data+offset); };
            check(c.rflags == 0x8d7 && get(512) == (0x1000|mask) && get(520) == marker &&
                  get(568) == marker && get(504) == marker && get(416) == marker,
                  "XSAVE overwrote unrequested bitmap bits, XCOMP_BV or reserved state");
            check(get(8) == (mask & 1 ? wide ? c.x87.ip : 0x33'89ab'cdef : marker) &&
                  get(16) == (mask & 1 ? wide ? c.x87.dp : 0x2b'9876'5432 : marker) &&
                  get(32) == (mask & 1 ? 0x8000000000000000 : marker) &&
                  p.reference.read<std::uint8_t>(data+4) == (mask & 1 ? 0x40 : 0xa5),
                  "XSAVE x87 physical tag, logical payload or pointer width");
            check(get(24) == (mask & 6 ? 0xffff'0000'5fa0 : marker) &&
                  get(160) == (mask & 2 ? 0x1111111111111111 : marker) && get(408) == get(160) &&
                  get(576) == (mask & 4 ? 0x2222222222222222 : marker) && get(824) == get(576),
                  "XSAVE MXCSR, XMM or YMM component selection");

            p.put(data+512,Va{mask});
            p.put(data+520,std::array<std::uint8_t,56>{});
            c.x87 = {};
            c.mxcsr = 0x1f80;
            std::memset(c.xmm,0x33,sizeof(c.xmm));
            std::memset(c.ymm_hi,0x44,sizeof(c.ymm_hi));
            p.run(c,wide ? Bytes{0x48,0x0f,0xae,0x29} : Bytes{0x0f,0xae,0x29});
            check(c.x87.tags == (mask & 1 ? 0xcfff : 0xffff) &&
                  c.x87.ip == (mask & 1 ? wide ? 0x1234'5678'89ab'cdef : 0x89ab'cdef : 0) &&
                  c.x87.regs[6].significand == (mask & 1 ? 0x8000000000000000 : 0) &&
                  c.mxcsr == (mask & 6 ? 0x5fa0u : 0x1f80u) && c.rflags == 0x8d7 &&
                  c.xmm[0][0] == (mask & 2 ? 0x11 : 0x33) && c.xmm[15][15] == c.xmm[0][0] &&
                  c.ymm_hi[0][0] == (mask & 4 ? 0x22 : 0x44) && c.ymm_hi[15][15] == c.ymm_hi[0][0],
                  "XRSTOR mismatched component-selection or pointer semantics");

            // A clear XSTATE_BV bit initializes requested components. MXCSR
            // still comes from memory whenever SSE or AVX was requested.
            p.put(data+512,Va{});
            p.put(data+24,std::uint32_t{0x3f80});
            p.run(c,{0x0f,0xae,0x29});
            check(c.x87 == X87State{} && c.mxcsr == (mask & 6 ? 0x3f80u : 0x1f80u) &&
                  c.xmm[15][15] == (mask & 2 ? 0 : 0x33) && c.ymm_hi[15][15] == (mask & 4 ? 0 : 0x44),
                  "XRSTOR initialization or MXCSR independent of XSTATE_BV");
        }
    }
}

void xsave_faults(Pair& p) {
    constexpr Va end = data + page_size;
    using Page = std::array<std::uint8_t,page_size>;
    for (auto mem : {&p.reference,&p.translated}) mem->map(end,page_size,Read | Write);
    for (unsigned test = 0; test < 8; ++test) {
        const bool store = test == 0 || test == 1;
        p.install({0x83,0xc3,1,0x48,0x0f,0xae,std::uint8_t(store ? 0x21 : 0x29),0x31,0xc0});
        const Va at = test < 3 ? end-576 : test == 3 ? data+32 : data;
        p.put(data,Page{});
        p.put(at+512,test == 4 ? Va{8} : Va{7});
        p.put(at+520,test == 5 ? Va{1} << 63 : Va{});
        p.put(at+528,test == 6 ? Va{1} : Va{});
        p.put(at+24,test == 7 ? std::uint32_t{0x10000} : std::uint32_t{0x1f80});
        for (auto engine : {&p.interp,&p.jit}) {
            auto& memory = engine == &p.interp ? p.reference : p.translated;
            const auto prior = memory.read<Page>(data);
            const auto generation = memory.generation(data);
            memory.protect(end,page_size,test == 0 ? Read : Read | Write | Guard);
            Cpu c;
            c.rip = code;
            c.gpr[Rax] = 7;
            c.gpr[Rbx] = 0x7fffffff;
            c.gpr[Rcx] = at;
            c.x87.status = 0x100;
            c.xmm[0][1] = 0x55;
            c.ymm_hi[0][2] = 0x66;
            bool fault = false;
            try {
                if (engine == &p.interp) engine->step(c,1);
                engine->step(c,3);
            } catch (const MemoryFault& e) {
                fault = test < 3 && e.address == end && e.access == (store ? Write : Read) &&
                        e.guard == (test != 0) && !(memory.rights(end) & Guard);
            } catch (const CpuFault& e) {
                fault = test >= 3 && e.code == 0xc0000005 && e.address == code + 3;
            }
            check(fault && c.rip == code+3 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                  c.x87.status == 0x100 && c.xmm[0][1] == 0x55 && c.ymm_hi[0][2] == 0x66 &&
                  c.mxcsr == 0x1f80 && memory.read<Page>(data) == prior && memory.generation(data) == generation,
                  "XSAVE/XRSTOR fault lost prior flags, partially committed or skipped a guard");
        }
    }
    for (auto mem : {&p.reference,&p.translated}) mem->unmap(end,page_size);
    // The YMM area starts on an inaccessible page, but XSAVE of XMM
    // state and an init-only XRSTOR of YMM require no upper-half access.
    Cpu c;
    c.gpr[Rax] = 2;
    c.gpr[Rcx] = end-576;
    c.xmm[15][15] = 0x5a;
    c.ymm_hi[15][15] = 0x6a;
    p.put(data,Page{});
    p.run(c,{0x0f,0xae,0x21});
    c.gpr[Rax] = 4;
    p.run(c,{0x0f,0xae,0x29});
    check(c.ymm_hi[15][15] == 0 && c.xmm[15][15] == 0x5a,"XRSTOR attempted absent YMM load");
}

} // namespace

int main(int argc, char** argv) try {
    Pair pair;
    if (argc == 2 && std::string_view(argv[1]) == "--binary80") return binary80_reference(pair);
    check(argc == 1,"unknown x87 test option");
    const auto start = std::chrono::steady_clock::now();
    environment(pair);
    legacy_environment(pair);
    environment_faults(pair);
    stack(pair);
    conversions(pair);
    arithmetic(pair);
    comparison(pair);
    free_operations(pair);
    exponential_and_log(pair);
    logarithm_faults(pair);
    circular(pair);
    circular_faults(pair);
    legacy_registers(pair);
    x87_inventory(pair);
    remainders(pair);
    scale_and_extract(pair);
    scale_special(pair);
    scale_faults(pair);
    packed_decimal(pair);
    decimal_faults(pair);
    range_exceptions(pair);
    store_range_exceptions(pair);
    memory_operand_priority(pair);
    arithmetic_reference(pair);
    conversion_reference(pair);
    stack_faults(pair);
    pending(pair);
    faults(pair);
    xsave(pair);
    xsave_faults(pair);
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
