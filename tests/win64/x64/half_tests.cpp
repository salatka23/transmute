#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

#pragma STDC FENV_ACCESS ON

using namespace transmute::win64;

namespace {

using Byte = std::uint8_t;
using Half = std::uint16_t;
using Bytes = std::vector<Byte>;
using Halves = std::array<Half,8>;
using Singles = std::array<unsigned,8>;
constexpr Va code = 0x10000, data = 0x20000, end = data + page_size;
constexpr unsigned rwx = Read | Write | Execute;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

// Compute exact values by scaling a small integer significand. All finite
// half values, including subnormals, are representable as normal binary32
// values or signed zero. NaNs retain sign and payload and become quiet.
unsigned single(Half h) {
    const unsigned sign = (h & 0x8000u) << 16;
    const unsigned e = (h >> 10) & 31, f = h & 1023;
    if (e == 31) return sign | 0x7f800000 | (f ? 0x400000 | (f << 13) : 0);
    const auto value = std::ldexp(float(f + (e ? 1024 : 0)),int(e ? e : 1)-25);
    return sign | std::bit_cast<unsigned>(value);
}

void inputs(Cpu& cpu, const Singles& values) {
    std::memcpy(cpu.xmm[1],values.data(),16);
    std::memcpy(cpu.ymm_hi[1],values.data()+4,16);
}

struct Pair {
    Memory memory;
    Engine interp{memory,Mode::Interpreter}, jit{memory,Mode::Jit};
    Pair() {
        memory.map(code,page_size,rwx);
        memory.map(data,2*page_size,rwx);
    }
    void install(const Bytes& bytes) { memory.write(code,bytes.data(),bytes.size()); }

    void compare(Cpu& cpu) {
        cpu.rip = code;
        Cpu other = cpu;
        const int flags = std::fetestexcept(FE_ALL_EXCEPT), mode = std::fegetround();
        const auto before = jit.counters().jit_instructions;
        interp.step(cpu,1);
        jit.step(other,1);
        check(std::fegetround() == mode && std::fetestexcept(FE_ALL_EXCEPT) == flags,
              "host FP environment changed");
        if (jit.counters().jit_instructions != before+1 || jit.counters().fallback ||
            cpu.rip != other.rip || cpu.rflags != other.rflags || cpu.mxcsr != other.mxcsr ||
            std::memcmp(cpu.gpr,other.gpr,sizeof(cpu.gpr)) || std::memcmp(cpu.xmm,other.xmm,sizeof(cpu.xmm)) ||
            std::memcmp(cpu.ymm_hi,other.ymm_hi,sizeof(cpu.ymm_hi))) {
            unsigned input;
            std::memcpy(&input,cpu.xmm[1],4);
            std::fprintf(stderr,"input=%#x MXCSR=%#x/%#x RIP=%#llx/%#llx\n",
                         input,cpu.mxcsr,other.mxcsr,cpu.rip,other.rip);
            throw std::runtime_error("F16C differential mismatch");
        }
    }
};

void expand(Pair& p) {
    // All half encodings, including 2046 NaNs. DAZ/FTZ must have no
    // effect on widening. XMM consumes exactly four input words.
    for (unsigned lanes : {4,8}) {
        p.install({0xc4,0xe2,Byte(lanes == 4 ? 0x79 : 0x7d),0x13,0xc1});
        for (unsigned base = 0; base < 65536; base += lanes) {
            Cpu cpu;
            cpu.mxcsr = 0x9fc0;
            Halves h;
            h.fill(0x7c01);
            Singles expected{};
            unsigned flags = 0;
            for (unsigned i = 0; i < lanes; ++i) {
                h[i] = base+i;
                expected[i] = single(h[i]);
                if ((h[i] & 0x7fff) > 0x7c00 && !(h[i] & 0x200)) flags = 1;
            }
            std::memcpy(cpu.xmm[1],h.data(),16);
            std::memset(cpu.ymm_hi[0],0xaa,16);
            p.compare(cpu);
            check(cpu.mxcsr == (0x9fc0 | flags) && !std::memcmp(cpu.xmm[0],expected.data(),16) &&
                  !std::memcmp(cpu.ymm_hi[0],expected.data()+4,16), "VCVTPH2PS expansion or status");
        }
    }
}

void intervals(Pair& p) {
    // Cover both signs of every half interval, including the boundary
    // between maximum finite and the next exponent. Construct the exact
    // midpoint, then the two adjacent binary32 numbers by stepping one ULP.
    for (unsigned mode = 0; mode < 4; ++mode) for (bool use_mxcsr : {false,true}) {
        const auto control = Byte(0xf8 | (use_mxcsr ? 4 | (mode^3) : mode));
        const auto csr = 0x9f80 | ((use_mxcsr ? mode : mode^3) << 13);
        p.install({0xc4,0xe3,0x7d,0x1d,0xc8,control});
        for (unsigned lower = 0; lower < 0x7c00; ++lower) {
            const auto lo = std::bit_cast<float>(single(lower));
            const auto hi = lower == 0x7bff ? 65536.f : std::bit_cast<float>(single(lower+1));
            const auto mid = std::bit_cast<unsigned>((lo+hi)*0.5f);
            Cpu cpu;
            cpu.mxcsr = csr;
            Singles src{};
            Halves expected{};
            unsigned status = 32;
            for (unsigned i = 0; i < 8; ++i) {
                const auto k = i & 3;
                const bool negative = i >= 4;
                src[i] = (k ? mid+k-2 : single(lower)) | (unsigned(negative) << 31);
                const bool up = mode == 0 ? k == 3 || (k == 2 && (lower & 1)) :
                                k && (mode == (negative ? 1u : 2u));
                expected[i] = (negative ? 0x8000 : 0) | (lower + up);
                if (lower == 0x7bff && up) status |= 8;
                if (lower < 0x400) status |= 16;
            }
            inputs(cpu,src);
            std::memset(cpu.ymm_hi[0],0xbb,16);
            p.compare(cpu);
            check(!std::memcmp(cpu.xmm[0],expected.data(),16) && cpu.mxcsr == (csr | status) &&
                  !std::memcmp(cpu.ymm_hi[0],Halves{}.data(),16), "VCVTPS2PH interval rounding or status");
        }
    }
}

void aliases(Pair& p) {
    // All immediate bits and both encoding widths including VEX register
    // extensions. In-place conversion must read the entire old source.
    for (unsigned lanes : {4,8}) for (unsigned imm = 0; imm < 256; ++imm) {
        const auto vex = Byte(lanes == 4 ? 0x79 : 0x7d);
        Cpu cpu;
        cpu.mxcsr = 0x5f80; // round upward when imm[2] selects MXCSR
        const auto mode = imm & 4 ? 2 : imm & 3;
        const Singles src{0x3f801000,0xbf801000,0x3f803000,0xbf803000,0,0x80000000,0x7f800000,0xff800000};
        const Halves expected{Half(0x3c00+(mode == 2)),Half(0xbc00+(mode == 1)),
            Half(0x3c01+(mode == 0 || mode == 2)),Half(0xbc01+(mode == 0 || mode == 1)),
            0,Half(lanes == 8 ? 0x8000 : 0),Half(lanes == 8 ? 0x7c00 : 0),Half(lanes == 8 ? 0xfc00 : 0)};
        std::memcpy(cpu.xmm[14],src.data(),16);
        std::memcpy(cpu.ymm_hi[14],src.data()+4,16);
        p.install({0xc4,0x43,vex,0x1d,0xf6,Byte(imm)});
        p.compare(cpu);
        check(!std::memcmp(cpu.xmm[14],expected.data(),16) && !std::memcmp(cpu.ymm_hi[14],Halves{}.data(),16)
              && cpu.mxcsr == 0x5fa0, "F16C aliased narrowing or immediate rounding");
        p.install({0xc4,0x42,vex,0x13,0xf6});
        p.compare(cpu);
        Singles expanded{};
        for (unsigned i = 0; i < lanes; ++i) expanded[i] = single(expected[i]);
        check(!std::memcmp(cpu.xmm[14],expanded.data(),16) && !std::memcmp(cpu.ymm_hi[14],expanded.data()+4,16),
              "F16C aliased expansion");
    }
}

void reserved(Pair& p) {
    for (bool narrow : {false,true}) for (Byte vex : {0xf9,0xfd,0x71,0x75}) {
        Bytes block{0x83,0xc3,1,0xc4,Byte(narrow ? 0xe3 : 0xe2),vex,
                    Byte(narrow ? 0x1d : 0x13),0x01};
        if (narrow) block.push_back(0);
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rcx] = UINT64_MAX;
            cpu.gpr[Rbx] = 0x7fffffff;
            bool caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,2);
            } catch (const CpuFault& f) { caught = f.code == 0xc000001d && f.address == code+3; }
            check(caught && cpu.rip == code+3 && cpu.rflags == 0x896 && cpu.mxcsr == 0x1f80,
                  "F16C reserved W or vvvv must #UD before addressing memory");
        }
    }
}

void special(Pair& p) {
    // Intel SDM Vol. 2, Table 5-3. Immediate bit 3 does not suppress
    // precision exceptions. FTZ is ignored even on an inexact tiny result.
    struct Example { unsigned value, mode, csr, expected, flags; };
    for (auto e : {Example{0x80000000,0,0x1f80,0x8000,0}, // -0
                   Example{0xff800000,0,0x1f80,0xfc00,0}, // -infinity
                   Example{0xff800003,0,0x1f80,0xfe00,1}, // signaling NaN
                   Example{0x7fc92000,0,0x1f80,0x7e49,0}, // quiet NaN
                   Example{0x33800000,0,0x9f80,0x0001,0}, // 2^-24
                   Example{0x33000000,0,0x9f80,0x0000,48}, // tie at 2^-25
                   Example{0x33000000,2,0x9f80,0x0001,48},
                   // Intel SDM Vol. 1 §4.9.1.5: test tininess after
                   // rounding to 11 bits with an unbounded exponent.
                   Example{0x387fffff,0,0x1f80,0x0400,32},
                   Example{0x387ff000,0,0x1f80,0x0400,32}, // even tie at the normal boundary
                   Example{0x387fefff,0,0x1f80,0x0400,48},
                   Example{0x387fe001,2,0x1f80,0x0400,32},
                   Example{0x387fe000,2,0x1f80,0x0400,48},
                   Example{0xb87fe001,1,0x1f80,0x8400,32},
                   Example{0xb87fe000,1,0x1f80,0x8400,48},
                   Example{0x80000001,1,0x9f80,0x8001,50},
                   Example{0x80000001,1,0x9fc0,0x8000,0}, // DAZ
                   Example{0x477ff000,0,0x1f80,0x7c00,40}, // 65520 at overflow tie
                   Example{0x47800000,3,0x1f80,0x7bff,40},
                   Example{0x3f801000,8,0x1f80,0x3c00,32}}) {
        p.install({0xc4,0xe3,0x79,0x1d,0xc8,Byte(e.mode)});
        Cpu cpu;
        cpu.mxcsr = e.csr;
        inputs(cpu,{e.value,0,0,0,0x7f800001}); // ignored upper half must not signal
        std::memset(cpu.xmm[0],0xaa,16);
        std::memset(cpu.ymm_hi[0],0xaa,16);
        p.compare(cpu);
        check(cpu.mxcsr == (e.csr | e.flags) &&
              !std::memcmp(cpu.xmm[0],Halves{Half(e.expected)}.data(),16) &&
              !std::memcmp(cpu.ymm_hi[0],Halves{}.data(),16), "VCVTPS2PH special value or lane clearing");
    }
}

void faults(Pair& p) {
    constexpr unsigned invalid = 0xc0000090, denormal = 0xc000008d, overflow = 0xc0000091;
    constexpr unsigned tiny = 0xc0000093, precision = 0xc000008f;
    struct Example { unsigned input, unmask, code, flags; };
    p.install({0x83,0xc3,1,0xc4,0xe2,0x7d,0x13,0xc1,0x31,0xc0});
    for (auto engine : {&p.interp,&p.jit}) {
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rbx] = 0x7fffffff;
        cpu.mxcsr = 0x1fc0 & ~0x80u;
        const Halves source{1,2,3,4,5,6,7,0x7c01};
        std::memcpy(cpu.xmm[1],source.data(),16);
        bool caught = false;
        try {
            if (engine == &p.interp) engine->step(cpu,1);
            engine->step(cpu,2);
        } catch (const CpuFault& f) { caught = f.code == invalid && f.address == code+3; }
        check(caught && cpu.rip == code+3 && cpu.rflags == 0x896 && cpu.mxcsr == 0x1f41 &&
              !std::memcmp(cpu.xmm[0],Halves{}.data(),16) && !std::memcmp(cpu.ymm_hi[0],Halves{}.data(),16),
              "F16C signaling half or partial expansion");
    }
    for (auto e : {Example{0x7f800001,1,invalid,1}, Example{1,2,denormal,2},
                   Example{1,16,tiny,50}, Example{1,32,precision,50},
                   Example{0x33800000,16,tiny,16}, Example{0x47800000,8,overflow,40},
                   Example{0x3f801000,32,precision,32}}) {
        p.install({0x83,0xc3,1,0xc4,0xe3,0x79,0x1d,0xc8,8,0x31,0xc0});
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            const auto csr = cpu.mxcsr &= ~(e.unmask << 7);
            inputs(cpu,{e.input});
            std::memset(cpu.xmm[0],0xc1,16);
            const auto before = engine->counters().instructions();
            bool caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,2);
            } catch (const CpuFault& f) { caught = f.code == e.code && f.address == code+3; }
            check(caught && cpu.rip == code+3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.mxcsr == (csr | e.flags) && engine->counters().instructions() == before+1 &&
                  std::all_of(std::begin(cpu.xmm[0]),std::end(cpu.xmm[0]),[](Byte b){ return b == 0xc1; }),
                  "F16C unmasked exception or partial register commit");
        }
    }
}

void memory(Pair& p) {
    auto& m = p.memory;
    for (auto engine : {&p.interp,&p.jit}) for (unsigned lanes : {4,8}) {
        const auto vex = Byte(lanes == 4 ? 0x79 : 0x7d);
        const auto address = end-2*lanes+1; // Last byte crosses a 4 KiB guest boundary.
        const Halves original{1,2,3,4,5,6,7,8};
        m.write(address,original);
        auto unchanged = [&] { return m.read<Halves>(address) == original; };
        p.install({0x83,0xc3,1,0xc4,0xe3,vex,0x1d,0x09,0,0x31,0xc0});
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rcx] = address;
        cpu.gpr[Rbx] = 0x7fffffff;
        cpu.mxcsr &= ~0x80u; // unmask invalid
        inputs(cpu,{0x7f800001,0x3f800000});
        const auto prior = m.generation(data);
        m.protect(end,page_size,rwx | Guard);
        bool caught = false;
        try {
            if (engine == &p.interp) engine->step(cpu,1);
            engine->step(cpu,2);
        } catch (const MemoryFault& f) { caught = f.address == end && f.guard && f.access == Write; }
        check(caught && unchanged() && m.generation(data) == prior && cpu.rip == code+3 &&
              cpu.rflags == 0x896 && cpu.mxcsr == 0x1f00, "F16C guard must precede #XM");
        caught = false;
        const auto after_guard = m.generation(end);
        try { engine->step(cpu,1); }
        catch (const CpuFault& f) { caught = f.code == 0xc0000090 && f.address == code+3; }
        check(caught && unchanged() && m.generation(data) == prior && m.generation(end) == after_guard &&
              cpu.rip == code+3 && cpu.mxcsr == 0x1f01, "F16C suppressed store changed code");
        m.protect(end,page_size,Read);
        cpu.mxcsr = 0x1f80;
        caught = false;
        try { engine->step(cpu,1); }
        catch (const MemoryFault& f) { caught = f.address == end && !f.guard && f.access == Write; }
        check(caught && unchanged() && m.generation(data) == prior && cpu.mxcsr == 0x1f80,
              "F16C faulting masked store modified state");
        m.protect(end,page_size,rwx);
        const auto before = m.generation(end);
        engine->step(cpu,1);
        auto expected = original;
        std::fill_n(expected.begin(),lanes,0);
        expected[0] = 0x7e00;
        expected[1] = 0x3c00;
        check(cpu.rip == code+9 && cpu.mxcsr == 0x1f81 && m.read<Halves>(address) == expected &&
              m.generation(data) != prior && m.generation(end) != before, "F16C split store or code tags");

        p.install({0xc4,0xe2,vex,0x13,0x01}); // VCVTPH2PS [RCX]
        cpu.rip = code;
        cpu.mxcsr = 0x1fc0;
        m.protect(end,page_size,rwx | Guard);
        caught = false;
        try { engine->step(cpu,1); }
        catch (const MemoryFault& f) { caught = f.address == end && f.guard && f.access == Read; }
        check(caught && cpu.rip == code && cpu.mxcsr == 0x1fc0, "F16C split load guard");
        engine->step(cpu,1);
        const Singles result{0x7fc00000,0x3f800000};
        check(!std::memcmp(cpu.xmm[0],result.data(),16) && !std::memcmp(cpu.ymm_hi[0],result.data()+4,16),
              "F16C split load value");
    }
}

void smc(Pair& p) {
    // Replace MOV EAX,7 with MOV EAX,42 using a real packed FP store.
    constexpr Halves pattern{0x2ab8,0,0x9000,0x9090};
    for (auto engine : {&p.interp,&p.jit}) {
        p.memory.write<Va>(data,0x90909000000007b8);
        p.install({0xc4,0xe3,0x79,0x1d,0x09,0});
        Cpu cpu;
        cpu.rip = data;
        cpu.gpr[Rcx] = data;
        inputs(cpu,{single(pattern[0]),0,single(pattern[2]),single(pattern[3])});
        engine->step(cpu,1);
        check(cpu.gpr[Rax] == 7, "F16C initial guest code");
        const auto before = engine->counters().invalidations;
        cpu.rip = code;
        engine->step(cpu,1);
        cpu.rip = data;
        engine->step(cpu,1);
        check(cpu.gpr[Rax] == 42 && (engine == &p.interp || engine->counters().invalidations > before),
              "F16C store failed to invalidate translated code");
    }
}

} // namespace

int main() try {
    Pair pair;
    const auto start = std::chrono::steady_clock::now();
    expand(pair);
    intervals(pair);
    special(pair);
    aliases(pair);
    reserved(pair);
    faults(pair);
    memory(pair);
    smc(pair);
    const auto elapsed = std::chrono::steady_clock::now()-start;
    const auto& c = pair.jit.counters();
    check(c.jit_instructions && !c.fallback,"F16C JIT coverage");
    std::printf("F16C jit=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",c.jit_instructions,c.code_bytes,
                c.fallback,std::chrono::duration<double,std::milli>(elapsed).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"F16C: %s\n",e.what());
    return 1;
}
