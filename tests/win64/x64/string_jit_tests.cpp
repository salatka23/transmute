#include "win64/engine.hpp"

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

using Bytes = std::vector<std::uint8_t>;
constexpr Va code = 0x10000, data = 0x20000, end = data + page_size;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Pair {
    Memory memory;
    Engine interp{memory,Mode::Interpreter}, jit{memory,Mode::Jit};
    Bytes current;

    Pair() {
        memory.map(code,page_size,Read | Write | Execute);
        memory.map(data,page_size,Read | Write);
    }
    void install(Bytes bytes) {
        current = std::move(bytes);
        memory.write(code,current.data(),current.size());
    }

    void compare(Cpu& cpu) {
        cpu.rip = code;
        Cpu other = cpu;
        const auto before = jit.counters().jit_instructions;
        interp.step(cpu,1);
        jit.step(other,1);
        if (jit.counters().fallback || jit.counters().jit_instructions != before + 1 ||
            cpu.rip != other.rip || cpu.rflags != other.rflags || cpu.mxcsr != other.mxcsr ||
            std::memcmp(cpu.gpr,other.gpr,sizeof(cpu.gpr)) || std::memcmp(cpu.xmm,other.xmm,sizeof(cpu.xmm)) ||
            std::memcmp(cpu.ymm_hi,other.ymm_hi,sizeof(cpu.ymm_hi))) {
            std::fprintf(stderr,"packed string bytes");
            for (auto v : current) std::fprintf(stderr," %02x",v);
            std::fprintf(stderr," flags %#llx/%#llx RCX %#llx/%#llx mask %02x/%02x fallback=%llu\n",
                         cpu.rflags,other.rflags,cpu.gpr[Rcx],other.gpr[Rcx],cpu.xmm[0][0],
                         other.xmm[0][0],jit.counters().fallback);
            throw std::runtime_error("packed string differential mismatch");
        }
    }
};

// Intel SDM volume 2, section 4.1. Expected masks below are computed
// directly from the strings, separately from both implementations.
void known(Pair& p) {
    Cpu cpu;
    std::memcpy(cpu.xmm[1],"za",3);
    std::memcpy(cpu.xmm[2],"cbaxz",6);
    cpu.gpr[Rcx] = UINT64_MAX;
    cpu.rflags = 0x8d7;
    p.install({0x66,0x0f,0x3a,0x63,0xca,0}); // PCMPISTRI equal any, first index
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 2 && cpu.rflags == 0xc3, "first equal-any hit, both strings short");
    p.install({0x66,0x0f,0x3a,0x63,0xca,0x40}); // most significant index
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 4, "last equal-any hit");

    cpu.gpr[Rax] = -Va{2};
    cpu.gpr[Rdx] = 4;
    const std::int8_t bounds[]{-10,2}, values[]{-11,-9,0,3};
    std::memcpy(cpu.xmm[1],bounds,sizeof(bounds));
    std::memcpy(cpu.xmm[2],values,sizeof(values));
    std::memset(cpu.ymm_hi[0],0x41,16);
    p.install({0x66,0x0f,0x3a,0x60,0xca,0x46}); // PCMPESTRM signed byte ranges, unit mask
    p.compare(cpu);
    constexpr std::array<std::uint8_t,16> expected{0,255,255,0};
    check(!std::memcmp(cpu.xmm[0],expected.data(),16) && cpu.ymm_hi[0][0] == 0x41 &&
          cpu.rflags == 0xc3, "signed ranges, explicit negative lengths and zero data");

    std::memcpy(cpu.xmm[1],"ab",3);
    std::memcpy(cpu.xmm[2],"acde",5);
    p.install({0xc4,0xe3,0x79,0x60,0xca,0x18}); // equal each, negative polarity
    p.compare(cpu);
    check(cpu.xmm[0][0] == 14 && !cpu.xmm[0][1] && !cpu.ymm_hi[0][0], "invalid lanes and VEX upper clear");

    std::memcpy(cpu.xmm[1],"b",2);
    std::memcpy(cpu.xmm[2],"bc",3);
    p.install({0x66,0x0f,0x3a,0x62,0xca,0x30}); // masked negative equal any
    p.compare(cpu);
    check(cpu.xmm[0][0] == 2 && !cpu.xmm[0][1], "masked negative polarity");

    std::memcpy(cpu.xmm[1],"AB",3);
    std::memset(cpu.xmm[2],'x',16);
    cpu.xmm[2][15] = 'A';
    p.install({0x66,0x0f,0x3a,0x63,0xca,0x0c});
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 15 && cpu.rflags == 0x83, "ordered prefix at end of a full vector");
    cpu.xmm[2][14] = 0;
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 16 && cpu.rflags == 0xc2, "ordered search must stop at terminator");
    cpu.gpr[Rax] = 0;
    cpu.gpr[Rdx] = 1;
    p.install({0x66,0x0f,0x3a,0x60,0xca,0x0c});
    p.compare(cpu);
    check(cpu.xmm[0][0] == 255 && cpu.xmm[0][1] == 255 && cpu.rflags == 0x8c3, "empty ordered pattern");

    // The UTF-16 form used by x64 CRT routines. Lengths count words.
    cpu.gpr[Rax] = 1;
    cpu.gpr[Rdx] = 0x80000000;
    std::memcpy(cpu.xmm[6],u"π",4);
    std::memcpy(cpu.xmm[0],u"aπxxπxπz",16);
    p.install({0x66,0x0f,0x3a,0x61,0xf0,0x41});
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 6 && cpu.rflags == 0x83, "UTF-16 last hit with INT_MIN length");
    cpu.gpr[Rax] = Va{1} << 32;
    cpu.gpr[Rdx] = 8;
    p.install({0x66,0x48,0x0f,0x3a,0x61,0xf0,1});
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 1 && cpu.rflags == 3, "REX.W length must read the full register");
}

void memory(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rcx] = data + 3;
    std::memcpy(cpu.xmm[1],"abc",4);
    const char text[16] = "zzabc";
    p.memory.write(cpu.gpr[Rcx],text,sizeof(text));
    p.install({0x66,0x0f,0x3a,0x63,0x09,0x0c});
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 2, "unaligned m128 ordered match");

    p.install({0x83,0xc3,1,0x66,0x0f,0x3a,0x63,0x09,0x0c,0x31,0xc0});
    cpu.rip = code;
    cpu.gpr[Rcx] = end - 15; // all zero, but all 16 bytes must be accessible
    cpu.gpr[Rbx] = 0x7fffffff;
    const auto before = p.jit.counters().jit_instructions;
    bool caught = false;
    try { p.jit.step(cpu,3); }
    catch (const MemoryFault& e) { caught = e.address == end && e.access == Read; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
          cpu.gpr[Rcx] == end-15 && p.jit.counters().jit_instructions == before + 1,
          "packed string overread fault is imprecise");
}

void randomized(Pair& p) {
    std::mt19937_64 random(0x5e42'ca5e);
    const auto start = std::chrono::steady_clock::now();
    unsigned forms{};
    for (std::uint8_t op : {0x60,0x61,0x62,0x63}) {
        for (unsigned control = 0; control < 128; ++control) {
            for (Bytes bytes : {Bytes{0x66,0x0f,0x3a},Bytes{0x66,0x48,0x0f,0x3a},
                                Bytes{0xc4,0xe3,0x79},Bytes{0xc4,0xe3,0xf9}}) {
                bytes.insert(bytes.end(),{op,0xc1,static_cast<std::uint8_t>(control)});
                p.install(bytes);
                ++forms;
                for (unsigned i = 0; i < 32; ++i) {
                    Cpu cpu;
                    cpu.gpr[Rax] = i & 1 ? i/2 : -Va{i/2};
                    cpu.gpr[Rdx] = i < 16 ? 16-i : random();
                    cpu.gpr[Rcx] = random();
                    cpu.rflags |= random() & 0xcd5;
                    const auto width = control & 1 ? 2 : 1;
                    for (auto reg : {0,1}) {
                        for (auto& b : cpu.xmm[reg]) b = random() % (i < 16 ? 5 : 256);
                        for (auto& b : cpu.ymm_hi[reg]) b = random();
                        if (i & 1) std::memset(cpu.xmm[reg] + width*(random() % (16/width)),0,width);
                    }
                    p.compare(cpu);
                }
            }
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto& c = p.jit.counters();
    std::printf("seed=0x5e42ca5e forms=%u jit=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",
        forms,c.jit_instructions,c.code_bytes,c.fallback,std::chrono::duration<double,std::milli>(elapsed).count());
}

} // namespace

int main() try {
    Pair pair;
    known(pair);
    memory(pair);
    randomized(pair);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"SSE4.2 packed strings: %s\n",e.what());
    return 1;
}
