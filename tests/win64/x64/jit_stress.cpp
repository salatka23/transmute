// Optional one-command differential run, including self-modifying guest code.
// mkdir -p build-stress
// clang++ -std=c++20 -O2 -Isrc src/win64/x64/*.cpp src/win64/jit/*.cpp src/win64/engine.cpp \
//   src/win64/host/darwin/{jit_arena,memory}.cpp tests/win64/x64/jit_stress.cpp \
//   -o build-stress/jit_stress && build-stress/jit_stress
#include "win64/engine.hpp"
#include "win64/jit/block.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string_view>

using namespace transmute::win64;

namespace {

using Bytes = std::array<std::uint8_t,16>;
constexpr Va code = 0x10000, data = 0x20000;

struct Outcome {
    unsigned code{};
    Va address{};
    bool guard{};
    bool operator==(const Outcome&) const = default;
};

Outcome execute(Engine& engine, Cpu& cpu) {
    try { engine.step(cpu,1); }
    catch (const MemoryFault& e) { return {e.access,e.address,e.guard}; }
    catch (const CpuFault& e) { return {e.code,e.address}; }
    return {};
}

bool equal_state(const Cpu& x, const Cpu& y) {
    return x.rip == y.rip && x.rflags == y.rflags && x.gs_base == y.gs_base && x.fs_base == y.fs_base &&
           x.mxcsr == y.mxcsr &&
           x.tsc_aux == y.tsc_aux && !std::memcmp(x.gpr,y.gpr,sizeof(x.gpr)) && !std::memcmp(x.xmm,y.xmm,sizeof(x.xmm)) &&
           !std::memcmp(x.ymm_hi,y.ymm_hi,sizeof(x.ymm_hi)) && x.x87 == y.x87;
}

template<std::size_t N>
bool equal_range(const Memory& lhs, const Memory& rhs, Va start) {
    using Block = std::array<std::uint8_t,N>;
    return lhs.read<Block>(start) == rhs.read<Block>(start);
}

void bias(std::mt19937_64& random, Bytes& bytes, unsigned n) {
    switch (n % 16) {
    case 0: bytes[0] = 0x66; bytes[1] = 0x0f; break;
    case 1: bytes[0] = 0xc4; bytes[1] = 0xe2; bytes[2] = 0x7d; break;
    case 2: bytes[0] = 0xf2; bytes[1] = 0x0f; break;
    case 3: bytes[0] = 0xc5; break;
    case 4: bytes[0] = 0x0f; break;
    case 5: bytes[0] = 0x48; break;
    case 6: bytes[0] = 0xf0; break;
    case 7: bytes[0] = 0x66; break;
    case 8: bytes[0] = 0xf3; bytes[1] = 0x0f; break;
    case 9: bytes[0] = 0xc4; bytes[1] = 0xe3; bytes[2] = random(); break;
    case 10: bytes[0] = 0x66; bytes[1] = 0x0f; bytes[2] = 0x38; break;
    case 11: bytes[0] = 0x66; bytes[1] = 0x0f; bytes[2] = 0x3a; break;
    case 12: bytes[0] = 0xd8 | (bytes[0] & 7); break;
    case 13:
        bytes[0] = 0xc4;
        bytes[1] = (bytes[1] & 0xe0) | 2;
        bytes[2] &= 0xfb;
        bytes[3] = 0xf2 + bytes[3] % 6; // VEX BMI1/2, including unrestricted r/m and VEX.vvvv
        break;
    case 14:
        bytes[0] = bytes[0] & 1 ? 0x66 : 0xf3;
        bytes[1] = 0x40 | (bytes[1] & 15);
        bytes[2] = 0x0f;
        bytes[3] = 0x38;
        bytes[4] = 0xf6; // independent carry chains
        break;
    case 15:
        if (bytes[0] & 1) {
            bytes[0] = 0x0f;
            bytes[1] = 0x38;
            bytes[2] %= 12; // supplemental packed MMX arithmetic
        } else if (bytes[0] & 2) {
            bytes[0] = bytes[0] & 4 ? 0x64 : 0x65; // synthetic FS or GS
        }
        break;
    }
}

} // namespace

int main(int argc, char** argv) {
    const Va seed = argc > 1 ? std::strtoull(argv[1],nullptr,0) : 0x1234'5eed;
    const unsigned samples = argc > 2 ? std::strtoul(argv[2],nullptr,0) : 200000;
    const auto start = std::chrono::steady_clock::now();
    std::mt19937_64 random(seed);
    Memory reference, translated;
    Engine interp(reference,Mode::Interpreter), jit(translated,Mode::Jit);
    for (auto mem : {&reference,&translated}) {
        mem->map(code,page_size,Read | Write | Execute);
        mem->map(data,2 * page_size,Read | Write);
    }
    Bytes bytes;
    unsigned undecoded{}, no_lowering{}, faults{}, vectors{};
    for (unsigned n = 0; n < samples; ++n) {
        Cpu initial;
        initial.rip = code;
        for (auto& r : initial.gpr) r = random() & 1 ? random() : data + (random() & 8191);
        initial.rflags |= random() & 0xcd5;
        initial.mxcsr = (random() & 0xffff) | (n & 1 ? 0x1f80 : 0);
        initial.gs_base = data;
        initial.fs_base = page_size;
        initial.tsc_aux = 0xad000000u | n;
        for (auto& v : initial.xmm) for (auto& b : v) b = random();
        for (auto& v : initial.ymm_hi) for (auto& b : v) b = random();
        for (auto& b : bytes) b = random();
        bias(random,bytes,n);
        reference.write(code,bytes);
        translated.write(code,bytes);
        Decoded d;
        try { d = decode(reference,code); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).starts_with("x64 ")) throw;
            ++undecoded;
            continue;
        }
        if (!jit::supported(d)) { ++no_lowering; continue; }
        if (d.op == Op::Simd) ++vectors;
        if (d.op == Op::X87 || d.mmx()) {
            initial.x87.control = (random() & 0x1f3f) | 0x40;
            initial.x87.status = random() & 0x7f7f;
            initial.x87.tags = random();
            for (auto& r : initial.x87.regs) r = {random(),static_cast<std::uint16_t>(random())};
        }
        auto a = initial, b = initial;
        const auto before = jit.counters().jit_blocks;
        try {
            const auto outcome = execute(interp,a), native = execute(jit,b);
            if (outcome.code) ++faults;
            if (d.op == Op::Rdtsc || d.op == Op::Rdtscp) {
                // Engines execute consecutively. RDTSC is ordered here
                // but the two clock samples can differ by any duration.
                const auto ticks = [](const Cpu& c) {
                    if ((c.gpr[Rax] | c.gpr[Rdx]) > UINT32_MAX)
                        throw std::runtime_error("RDTSC high halves not cleared");
                    return (c.gpr[Rdx] << 32) | c.gpr[Rax];
                };
                if (ticks(a) > ticks(b)) throw std::runtime_error("TSC went backwards");
                a.gpr[Rax] = b.gpr[Rax];
                a.gpr[Rdx] = b.gpr[Rdx];
            }
            if (outcome != native || !equal_state(a,b) || a.tsc_aux != initial.tsc_aux ||
                jit.counters().jit_blocks != before + 1 ||
                jit.counters().fallback || !equal_range<page_size>(reference,translated,code) ||
                !equal_range<2*page_size>(reference,translated,data)) {
                std::fprintf(stderr,"fault %#x@%#llx vs %#x@%#llx RIP %#llx/%#llx flags %#llx/%#llx MXCSR %#x/%#x\n",
                    outcome.code,outcome.address,native.code,native.address,a.rip,b.rip,a.rflags,b.rflags,a.mxcsr,b.mxcsr);
                throw std::runtime_error("generated block differs from the reference CPU");
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr,"seed=%#llx case=%u %s bytes",seed,n,e.what());
            for (auto b : bytes) std::fprintf(stderr," %02x",b);
            std::fprintf(stderr,"\n");
            for (unsigned i=0;i<16;++i) {
                if (a.gpr[i] != b.gpr[i])
                    std::fprintf(stderr,"R%u %#llx -> %#llx/%#llx\n",i,initial.gpr[i],a.gpr[i],b.gpr[i]);
                if (std::memcmp(a.xmm[i],b.xmm[i],16) || std::memcmp(a.ymm_hi[i],b.ymm_hi[i],16))
                    std::fprintf(stderr,"vector %u changed\n",i);
            }
            return 1;
        }
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
    const auto& c = jit.counters();
    std::printf("seed=%#llx samples=%u undecoded=%u no_lowering=%u SIMD=%u jit=%llu faults=%u "
                "fallback=%llu bytes=%llu s=%.3f\n",seed,samples,undecoded,no_lowering,vectors,
                c.jit_instructions,faults,c.fallback,c.code_bytes,seconds);
    return c.jit_instructions && vectors && faults && !c.fallback &&
           c.jit_blocks + undecoded + no_lowering == samples ? 0 : 1;
}
