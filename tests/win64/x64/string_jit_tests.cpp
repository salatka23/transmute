#include "win64/engine.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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
            cpu.rip != other.rip || cpu.rflags != other.rflags || cpu.mxcsr != other.mxcsr || cpu.x87 != other.x87 ||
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

// Intel SDM Vol. 2, tables 4-2 through 4-7. Build the complete Boolean
// matrix, independently of the scalar string evaluator and NEON lowering.
// Each row holds one pattern element's comparison with all text elements.
void matrix_answer(Cpu& cpu, unsigned op, unsigned control, bool wide, bool vex) {
    const unsigned size = control & 1 ? 8 : 16, width = 16/size;
    const unsigned mode = (control >> 2) & 3, full = (1u << size)-1;
    unsigned lengths[2]{size,size}, values[2][16]{};
    for (unsigned k = 0; k < 2; ++k) {
        for (unsigned i = 0; i < size; ++i) {
            unsigned v = cpu.xmm[k][i*width];
            if (width == 2) v |= unsigned(cpu.xmm[k][i*width+1]) << 8;
            if (!v && lengths[k] == size) lengths[k] = i;
            // A sign-bit bias maps signed ranges onto unsigned comparisons.
            values[k][i] = v ^ (control & 2 ? 1u << (width*8-1) : 0);
        }
        if (!(op & 2)) {
            const auto v = cpu.gpr[k ? Rdx : Rax];
            const std::int64_t n = wide ? static_cast<std::int64_t>(v) : static_cast<std::int32_t>(v);
            lengths[k] = n >= size || n <= -std::int64_t{size} ? size : std::abs(n);
        }
    }
    const auto [na,nb] = lengths;
    constexpr bool invalid[3][4]{
        {false,false,true,true},   // pattern and text both invalid
        {false,false,false,true},  // pattern only invalid
        {false,false,false,false}, // text only invalid
    };
    unsigned rows[16]{};
    for (unsigned i = 0; i < size; ++i) for (unsigned j = 0; j < size; ++j) {
        const auto validity = 2*(i < na) + (j < nb);
        const auto a = values[0][i], b = values[1][j];
        const bool comparison = mode != 1 ? a == b : (i & 1 ? a >= b : a <= b);
        if (validity == 3 ? comparison : invalid[validity][mode]) rows[i] |= 1u << j;
    }
    unsigned mask = mode == 3 ? full : 0;
    for (unsigned i = 0; i < size; ++i) {
        if (mode == 0) mask |= rows[i];
        if (mode == 1 && (i & 1)) mask |= rows[i-1] & rows[i];
        if (mode == 2) mask |= rows[i] & (1u << i);
        if (mode == 3) mask &= (rows[i] >> i) | (full ^ (full >> i));
    }
    if ((control & 0x30) == 0x10) mask ^= full;
    if ((control & 0x30) == 0x30) mask ^= (1u << nb)-1;
    cpu.rflags &= ~Va{0x8d5};
    if (mask) cpu.rflags |= 1;
    if (mask & 1) cpu.rflags |= 0x800;
    if (na < size) cpu.rflags |= 0x80;
    if (nb < size) cpu.rflags |= 0x40;
    if (op & 1) {
        cpu.gpr[Rcx] = size;
        for (unsigned i = 0; i < size; ++i) {
            const unsigned pos = control & 64 ? i : size-1-i;
            if (mask & (1u << pos)) cpu.gpr[Rcx] = pos;
        }
    } else {
        for (unsigned i = 0; i < 16; ++i) {
            if (control & 64) cpu.xmm[0][i] = mask & (1u << (i/width)) ? 255 : 0;
            else cpu.xmm[0][i] = i < 2 ? mask >> (8*i) : 0;
            if (vex) cpu.ymm_hi[0][i] = 0;
        }
    }
}

void movemasks(Pair& p) {
    const auto start = std::chrono::steady_clock::now();
    const auto before = p.jit.counters().jit_instructions;
    struct Form { unsigned width; Bytes bytes; };
    for (auto form : {Form{8,{0x44,0x0f,0xd7,0xce}},              // PMOVMSKB R9D,MM6
                      Form{16,{0x66,0x45,0x0f,0xd7,0xce}},        // PMOVMSKB R9D,XMM14
                      Form{16,{0xc4,0x41,0x79,0xd7,0xce}},        // VPMOVMSKB R9D,XMM14
                      Form{32,{0xc4,0x41,0x7d,0xd7,0xce}},        // VPMOVMSKB R9D,YMM14
                      Form{32,{0xc4,0x41,0xfd,0xd7,0xce}}}) {     // VEX.W ignored
        p.install(form.bytes);
        for (unsigned i = 0; i < (form.width == 8 ? 256u : 65536u); ++i) {
            Cpu cpu;
            cpu.rflags = 0xcd7;
            cpu.gpr[R9] = UINT64_MAX;
            const auto upper = (i*40503u + 17u) & 65535u; // permute all 16-bit masks
            const auto expected = i | (form.width == 32 ? upper << 16 : 0);
            for (unsigned j = 0; j < form.width; ++j) {
                const auto b = ((expected >> j) & 1) << 7 | ((i+j*17) & 127);
                if (form.width == 8) cpu.x87.regs[6].significand |= Va{b} << (8*j);
                else (j < 16 ? cpu.xmm[14] : cpu.ymm_hi[14])[j & 15] = b;
            }
            p.compare(cpu);
            check(cpu.gpr[R9] == expected && cpu.rflags == 0xcd7, "PMOVMSKB sign bits or GPR width");
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::printf("movemask_jit=%llu fallback=%llu time_ms=%.3f\n",p.jit.counters().jit_instructions-before,
        p.jit.counters().fallback,std::chrono::duration<double,std::milli>(elapsed).count());
}

void randomized(Pair& p) {
    std::mt19937_64 random(0x5e42'ca5e);
    const auto start = std::chrono::steady_clock::now();
    unsigned forms{};
    for (std::uint8_t op : {0x60,0x61,0x62,0x63}) {
        for (unsigned control = 0; control < 256; ++control) {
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
                    if (i == 28) cpu.gpr[Rax] = Va{1} << 63;
                    if (i == 29) cpu.gpr[Rdx] = 0x80000000;
                    if (i == 30) cpu.gpr[Rax] = (Va{1} << 32) + 1;
                    if (i == 31) cpu.gpr[Rdx] = -Va{3};
                    Cpu answer = cpu;
                    matrix_answer(answer,op,control,bytes[1] == 0x48 || bytes[2] == 0xf9,bytes[0] == 0xc4);
                    p.compare(cpu);
                    check(answer.rflags == cpu.rflags && answer.gpr[Rcx] == cpu.gpr[Rcx] &&
                          !std::memcmp(answer.xmm[0],cpu.xmm[0],16) &&
                          !std::memcmp(answer.ymm_hi[0],cpu.ymm_hi[0],16), "packed string truth table");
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
    movemasks(pair);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"SSE4.2 packed strings: %s\n",e.what());
    return 1;
}
