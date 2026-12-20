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

void lanes(Pair& pair) {
    Cpu cpu;
    for (unsigned i = 0; i < 16; ++i) {
        cpu.xmm[1][i] = i;
        cpu.xmm[2][i] = i + 16;
        cpu.ymm_hi[1][i] = i + 32;
        cpu.ymm_hi[2][i] = i + 48;
    }
    const Bytes align{0xc4,0xe3,0x75,0x0f,0xd2,15}; // vpalignr ymm2,ymm1,ymm2,15
    pair.install(align);
    pair.compare(cpu,align);
    check(cpu.xmm[2][0] == 31 && cpu.xmm[2][1] == 0 && cpu.ymm_hi[2][0] == 63 &&
          cpu.ymm_hi[2][1] == 32, "VPALIGNR must not cross 128-bit lanes");
    const Bytes insert{0xc4,0xe3,0x75,0x38,0xd2,1};
    pair.install(insert);
    pair.compare(cpu,insert);
    check(cpu.xmm[2][0] == 0 && cpu.ymm_hi[2][0] == 31, "VINSERTI128 source alias");
    const Bytes extract{0xc4,0xe3,0x7d,0x39,0xd2,1};
    pair.install(extract);
    pair.compare(cpu,extract);
    check(cpu.xmm[2][0] == 31 && !cpu.ymm_hi[2][0], "VEXTRACTI128 must clear upper half");

    cpu.gpr[Rcx] = data + page_size - 1;
    pair.reference.write<std::uint8_t>(cpu.gpr[Rcx],0xc7);
    pair.translated.write<std::uint8_t>(cpu.gpr[Rcx],0xc7);
    const Bytes broadcast{0xc4,0xe2,0x7d,0x78,0x11}; // vpbroadcastb ymm2,[rcx]
    pair.install(broadcast);
    pair.compare(cpu,broadcast);
    check(cpu.xmm[2][0] == 0xc7 && cpu.ymm_hi[2][15] == 0xc7, "VPBROADCASTB page edge");
    cpu.gpr[Rcx] = data + 57;
    const Bytes write{0xc4,0xe3,0x7d,0x39,0x11,1}; // vextracti128 [rcx],ymm2,1
    pair.install(write);
    pair.compare(cpu,write);
    check(pair.translated.read<Va>(data+65) == 0xc7c7c7c7c7c7c7c7 && !pair.translated.read<Va>(data+73),
          "VEXTRACTI128 must write exactly 16 bytes");
    const Bytes repeat{0xc4,0xe2,0x7d,0x5a,0x19}; // vbroadcasti128 ymm3,[rcx]
    pair.install(repeat);
    pair.compare(cpu,repeat);
    check(cpu.xmm[3][0] == 0xc7 && cpu.ymm_hi[3][15] == 0xc7, "VBROADCASTI128");
}

void shuffle_and_test(Pair& pair) {
    Cpu cpu;
    const unsigned indexes[]{1,2,3,4};
    std::memcpy(cpu.xmm[0],indexes,16);
    const Bytes shuffle{0x0f,0xc6,0xc0,0x93}; // shufps xmm0,xmm0,0x93
    pair.install(shuffle);
    pair.compare(cpu,shuffle);
    const unsigned expected[]{4,1,2,3};
    check(!std::memcmp(cpu.xmm[0],expected,16), "SHUFPS immediate order");
    const Bytes insert{0xc4,0xc3,0x79,0x22,0xc2,1}; // vpinsrd xmm0,xmm0,r10d,1
    pair.install(insert);
    cpu.gpr[R10] = 0xff0123456789abcd;
    pair.compare(cpu,insert);
    const unsigned inserted[]{4,0x6789abcd,2,3};
    check(!std::memcmp(cpu.xmm[0],inserted,16), "VPINSRD extended source register");
    const Bytes extract{0x66,0x0f,0x3a,0x14,0xc1,4}; // pextrb ecx,xmm0,4
    pair.install(extract);
    cpu.gpr[Rcx] = UINT64_MAX;
    pair.compare(cpu,extract);
    check(cpu.gpr[Rcx] == 0xcd, "PEXTRB must zero-extend");

    const Bytes test{0xc4,0xe2,0x7d,0x17,0xca}; // vptest ymm1,ymm2
    pair.install(test);
    cpu.rflags = 0xcd7;
    pair.compare(cpu,test);
    check(cpu.rflags == 0x443, "VPTEST both operands zero");
    cpu.ymm_hi[2][15] = 0x80;
    pair.compare(cpu,test);
    check(cpu.rflags == 0x442, "VPTEST high-half disjoint bits");
    cpu.ymm_hi[1][15] = 0x80;
    pair.compare(cpu,test);
    check(cpu.rflags == 0x403, "VPTEST second operand subset");
    cpu.xmm[2][3] = 1;
    pair.compare(cpu,test);
    check(cpu.rflags == 0x402, "VPTEST mixed low and high halves");
}

void sign_tests(Pair& pair) {
    for (std::uint8_t op : {0x0e,0x0f}) {
        for (std::uint8_t vex : {0x79,0x7d}) {
            const Bytes instruction{0xc4,0xe2,vex,op,0xca}; // VTESTPS/PD xmm1,xmm2
            pair.install(instruction);
            const auto width = op == 0x0e ? 4u : 8u, size = vex == 0x79 ? 16u : 32u;
            // All four combinations of ZF and CF, including sign bits in
            // different YMM halves. Non-sign bits must have no effect.
            for (unsigned selected = 0; selected < 4; ++selected) {
                Cpu cpu;
                cpu.rflags = 0xcd7;
                cpu.mxcsr = 0; // masked comparisons never raise SIMD exceptions
                std::memset(cpu.xmm[1],0x7f,16);
                std::memset(cpu.xmm[2],0x7f,16);
                std::memset(cpu.ymm_hi[1],0x7f,16);
                std::memset(cpu.ymm_hi[2],0x7f,16);
                if (width == 8) cpu.xmm[2][3] = 0xff; // not a double sign bit
                if (size == 16) cpu.ymm_hi[2][15] = 0xff; // outside XMM
                cpu.xmm[1][width-1] = 0xff;
                if (selected & 1) cpu.xmm[2][width-1] = 0xff;
                if (selected & 2) (size == 16 ? cpu.xmm[2] : cpu.ymm_hi[2])[15] = 0xff;
                pair.compare(cpu,instruction);
                const Va expected[]{0x443,0x403,0x442,0x402};
                check(cpu.rflags == expected[selected] && cpu.mxcsr == 0 && cpu.xmm[1][width-1] == 0xff &&
                      cpu.ymm_hi[1][15] == 0x7f, "VTESTPS/PD sign reductions and preserved operands");
            }
        }
    }
    const Bytes node{0xc4,0xe2,0x7d,0x0e,0xc0}; // VTESTPS ymm0,ymm0
    pair.install(node);
    Cpu cpu;
    cpu.xmm[0][0] = 1;
    pair.compare(cpu,node);
    check(cpu.rflags == 0x43, "VTESTPS ignores non-sign payloads");
    cpu.ymm_hi[0][15] = 0x80;
    pair.compare(cpu,node);
    check(cpu.rflags == 3 && cpu.ymm_hi[0][15] == 0x80, "VTESTPS self-test uses upper half");
}

void sse41(Pair& pair) {
    constexpr std::array<unsigned,4> old{1,2,3,4}, source{0x7f800001,6,7,8};
    for (unsigned control = 0; control < 256; ++control) {
        for (auto op : {Bytes{0x66,0x0f,0x3a,0x21,0xc1},Bytes{0xc4,0xe3,0x69,0x21,0xc1},
                        Bytes{0xc4,0xe3,0x69,0x21,0x01}}) {
            Cpu cpu;
            const bool memory = op.back() == 1, vex = op.front() == 0xc4;
            op.push_back(control);
            pair.install(op);
            std::memcpy(cpu.xmm[vex ? 2 : 0],old.data(),16);
            std::memcpy(cpu.xmm[1],source.data(),16);
            std::memset(cpu.ymm_hi[0],0x5c,16);
            cpu.mxcsr = 0;
            cpu.gpr[Rcx] = data + page_size - 4;
            if (memory) for (auto m : {&pair.reference,&pair.translated}) m->write(cpu.gpr[Rcx],source[0]);
            pair.compare(cpu,op);
            auto answer = old;
            answer[(control >> 4) & 3] = source[memory ? 0 : control >> 6];
            for (unsigned i = 0; i < 4; ++i) if (control & (1u << i)) answer[i] = 0;
            check(!std::memcmp(cpu.xmm[0],answer.data(),16) && cpu.mxcsr == 0 &&
                  cpu.ymm_hi[0][15] == (vex ? 0 : 0x5c), "INSERTPS selectors, zero mask or m32 width");
        }
    }
    Cpu cpu;
    cpu.rflags = 0x8d7;
    const std::uint16_t values[]{0xffff,0x8000,7,0x1234,17,7,99,10};
    std::memcpy(cpu.xmm[1],values,16);
    const Bytes minimum{0x66,0x0f,0x38,0x41,0xc1};
    pair.install(minimum);
    pair.compare(cpu,minimum);
    const unsigned minpos[]{0x00020007,0,0,0};
    check(!std::memcmp(cpu.xmm[0],minpos,16) && cpu.rflags == 0x8d7,
          "PHMINPOSUW must select the first least unsigned element");
    for (unsigned i = 0; i < 16; ++i) {
        cpu.xmm[2][i] = i;
        cpu.ymm_hi[2][i] = i + 16;
        cpu.xmm[1][i] = i/4 * 10;
        cpu.ymm_hi[1][i] = (i/4+4) * 10;
    }
    const Bytes sad{0xc4,0xe3,0x6d,0x42,0xc1,0x1d};
    pair.install(sad);
    pair.compare(cpu,sad);
    const std::uint16_t low[]{18,14,10,6,4,4,6,10}, high[]{210,206,202,198,194,190,186,182};
    check(!std::memcmp(cpu.xmm[0],low,16) && !std::memcmp(cpu.ymm_hi[0],high,16) && cpu.rflags == 0x8d7,
          "VMPSADBW must use separate window selectors for the two halves");
}

void streaming(Pair& pair) {
    using Block = std::array<std::uint8_t,16>;
    constexpr auto at = data + 256;
    Block bytes;
    for (unsigned i = 0; i < 16; ++i) bytes[i] = 0xc0 + i;
    for (auto m : {&pair.reference,&pair.translated}) {
        m->write(at,bytes);
        m->write(at+16,bytes);
        m->protect(data,page_size,Read);
    }
    for (auto op : {Bytes{0x66,0x0f,0x38,0x2a,0x01},Bytes{0xc4,0xe2,0x7d,0x2a,0x01}}) {
        Cpu cpu;
        cpu.gpr[Rcx] = at;
        pair.install(op);
        pair.compare(cpu,op);
        check(!std::memcmp(cpu.xmm[0],bytes.data(),16) && (op.front() == 0x66 ||
              !std::memcmp(cpu.ymm_hi[0],bytes.data(),16)), "MOVNTDQA read-only aligned load");
    }
    for (auto m : {&pair.reference,&pair.translated}) m->protect(data,page_size,Read | Write);
    for (auto op : {Bytes{0x66,0x0f,0xf7,0xc1},Bytes{0xc5,0xf9,0xf7,0xc1}}) {
        pair.install(op);
        for (unsigned mask = 0; mask <= 0xffff; mask += op.front() == 0x66 ? 1 : 257) {
            Cpu cpu;
            cpu.gpr[Rdi] = at + 3;
            cpu.rflags = 0xcd7;
            Block expected{}, initial{};
            for (unsigned i = 0; i < 16; ++i) {
                cpu.xmm[0][i] = bytes[i];
                cpu.xmm[1][i] = mask & (1u << i) ? 0x80 : 0x7f;
                expected[i] = mask & (1u << i) ? bytes[i] : 0;
            }
            for (auto m : {&pair.reference,&pair.translated}) m->write(at+3,initial);
            const auto version = pair.translated.generation(at);
            pair.compare(cpu,op);
            check(pair.reference.read<Block>(at+3) == expected && pair.translated.read<Block>(at+3) == expected &&
                  (version != pair.translated.generation(at)) == bool(mask) &&
                  cpu.gpr[Rdi] == at + 3 && cpu.rflags == 0xcd7, "MASKMOVDQU byte write mask or flags");
        }
    }
    const Bytes op{0x65,0x67,0x66,0x0f,0xf7,0xc1}; // GS:[EDI]
    pair.install(op);
    Cpu cpu;
    cpu.gs_base = data;
    cpu.gpr[Rdi] = 0x1234567800000fff;
    cpu.xmm[0][0] = 0x5a;
    cpu.xmm[1][0] = 0x80;
    for (auto m : {&pair.reference,&pair.translated}) m->protect(data,page_size,Write);
    pair.compare(cpu,op);
    for (auto m : {&pair.reference,&pair.translated}) {
        m->protect(data,page_size,Read | Write);
        check(m->read<std::uint8_t>(data+page_size-1) == 0x5a, "masked GS:[EDI] store to write-only memory");
    }
    for (auto mov : {Bytes{0x0f,0xc3,0x01},Bytes{0x48,0x0f,0xc3,0x01}}) {
        pair.install(mov);
        cpu.gpr[Rax] = 0xaabbccdd12345678;
        cpu.gpr[Rcx] = at+3;
        for (auto m : {&pair.reference,&pair.translated}) m->write<Va>(at+3,UINT64_MAX);
        pair.compare(cpu,mov);
        for (auto m : {&pair.reference,&pair.translated})
            check(m->read<Va>(at+3) == (mov.front() == 0x48 ? 0xaabbccdd12345678 : 0xffffffff12345678),
                  "MOVNTI width or unaligned store");
    }
}

void streaming_faults(Pair& pair) {
    struct FaultCase { Bytes op; Va at; unsigned reason; };
    constexpr auto limit = data + page_size;
    for (const auto& test : {
        FaultCase{{0xc4,0xe2,0x7d,0x0e,0x09},limit-16,Read},
        FaultCase{{0xc4,0xe3,0x69,0x21,0x01,0xef},limit-3,Read},
        FaultCase{{0xc4,0xe2,0x7d,0x2a,0x01},data+16,0xc0000005},
        FaultCase{{0x66,0x0f,0xf7,0xc1},limit-3,Write},
        FaultCase{{0x48,0x0f,0xc3,0x01},limit-4,Write},
        FaultCase{{0xc4,0xe2,0x75,0x0e,0xca},data,0xc000001d},
        FaultCase{{0xc4,0xe3,0x6d,0x21,0xc1,0x00},data,0xc000001d},
        FaultCase{{0x66,0x0f,0xf7,0x01},data,0xc000001d}}) {
        Bytes code_bytes{0x83,0xc3,1};
        code_bytes.insert(code_bytes.end(),test.op.begin(),test.op.end());
        code_bytes.insert(code_bytes.end(),{0x31,0xc0});
        pair.install(code_bytes);
        for (auto engine : {&pair.interp,&pair.jit}) {
            auto& m = engine == &pair.interp ? pair.reference : pair.translated;
            const auto version = m.generation(data);
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rcx] = cpu.gpr[Rdi] = test.at;
            std::memset(cpu.xmm[0],0x2d,16);
            std::memset(cpu.xmm[1],0x80,16);
            bool fault = false;
            try {
                if (engine == &pair.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const MemoryFault& e) { fault = e.access == test.reason && e.address == limit; }
            catch (const CpuFault& e) { fault = e.code == test.reason && e.address == code + 3; }
            check(fault && cpu.rip == code + 3 && cpu.gpr[Rbx] == 0x80000000 && cpu.rflags == 0x896 &&
                  cpu.xmm[0][0] == 0x2d && m.generation(data) == version,
                  "imprecise streaming, vector test or insert fault");
        }
    }
}

void mxcsr(Pair& pair) {
    Cpu cpu;
    const Va edge = data + page_size - 4;
    cpu.gpr[Rcx] = edge;
    cpu.mxcsr = 0xffc1;
    for (const Bytes& bytes : {Bytes{0x0f,0xae,0x19},Bytes{0xc5,0xf8,0xae,0x19}}) {
        pair.install(bytes);
        pair.compare(cpu,bytes);
        check(pair.translated.read<unsigned>(edge) == 0xffc1, "STMXCSR page edge");
    }
    for (const Bytes& bytes : {Bytes{0x0f,0xae,0x11},Bytes{0xc5,0xf8,0xae,0x11}}) {
        cpu.mxcsr = 0x1f80;
        pair.install(bytes);
        pair.compare(cpu,bytes);
        check(cpu.mxcsr == 0xffc1, "LDMXCSR must preserve all legal bits");
    }
    pair.translated.write<unsigned>(edge,0x10000);
    pair.install({0x83,0xc3,1,0x0f,0xae,0x11,0x31,0xc0});
    cpu.rip = code;
    cpu.gpr[Rbx] = 0x7fffffff;
    const auto retired = pair.jit.counters().jit_instructions;
    bool caught = false;
    try { pair.jit.step(cpu,3); }
    catch (const CpuFault& e) { caught = e.code == 0xc0000005 && e.address == code + 3; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
          cpu.mxcsr == 0xffc1 && pair.jit.counters().jit_instructions == retired + 1,
          "LDMXCSR reserved bits must fault before touching guest FP state");
}

void packed_arithmetic(Pair& pair) {
    Cpu cpu;
    std::memset(cpu.xmm[0],255,16);
    const Bytes distance{0x66,0x0f,0xf6,0xc1};
    pair.install(distance);
    pair.compare(cpu,distance);
    const Va sum[]{2040,2040};
    check(!std::memcmp(cpu.xmm[0],sum,16), "PSADBW independent eight-byte sums");
    const Bytes products{0x66,0x0f,0xf5,0xc0};
    const std::int16_t values[]{INT16_MIN,INT16_MIN,1,-1,2,-2,3,-3};
    std::memcpy(cpu.xmm[0],values,16);
    pair.install(products);
    pair.compare(cpu,products);
    const unsigned dots[]{0x80000000,2,8,18};
    check(!std::memcmp(cpu.xmm[0],dots,16), "PMADDWD exceptional signed wrap");

    const Bytes widen{0xc4,0xe2,0x7d,0x21,0xc0}; // vpmovsxbd ymm0,xmm0
    const std::uint8_t input[]{0x80,0xff,0x7f,0,1,2,3,4};
    std::memcpy(cpu.xmm[0],input,8);
    pair.install(widen);
    pair.compare(cpu,widen);
    const int low[]{-128,-1,127,0}, high[]{1,2,3,4};
    check(!std::memcmp(cpu.xmm[0],low,16) && !std::memcmp(cpu.ymm_hi[0],high,16),
          "VPMOVSXBD aliased source");
    const Bytes shift{0xc5,0xf5,0xf3,0x01}; // vpsllq ymm0,ymm1,m128
    cpu.gpr[Rcx] = data + page_size - 16;
    pair.translated.write<Va>(cpu.gpr[Rcx],1);
    pair.reference.write<Va>(cpu.gpr[Rcx],1);
    std::memset(cpu.xmm[1],0x25,16);
    std::memset(cpu.ymm_hi[1],0x17,16);
    pair.install(shift);
    pair.compare(cpu,shift);
    check(cpu.xmm[0][0] == 0x4a && cpu.ymm_hi[0][15] == 0x2e, "VPSLLQ count operand at page edge");
    const Bytes variable{0xc4,0xe2,0x75,0x47,0xc2}; // vpsllvd ymm0,ymm1,ymm2
    const unsigned counts[]{0,1,32,256};
    std::memcpy(cpu.xmm[2],counts,16);
    pair.install(variable);
    pair.compare(cpu,variable);
    const unsigned answer[]{0x25252525,0x4a4a4a4a,0,0};
    check(!std::memcmp(cpu.xmm[0],answer,16), "VPSLLVD must compare all count bits");

    // The full m128 operand still has to be accessible, even though
    // only its low qword value is used as the count.
    pair.install({0x83,0xc3,1,0xc5,0xf5,0xf3,0x01,0x31,0xc0});
    cpu.rip = code;
    cpu.gpr[Rcx] = data + page_size - 8;
    cpu.gpr[Rbx] = 0x7fffffff;
    const auto retired = pair.jit.counters().jit_instructions;
    bool caught = false;
    try { pair.jit.step(cpu,3); }
    catch (const MemoryFault& e) { caught = e.address == data + page_size && e.access == Read; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
          !std::memcmp(cpu.xmm[0],answer,16) && pair.jit.counters().jit_instructions == retired + 1,
          "VPSLLQ skipped the upper bytes of a faulting m128 count");
}

void ssse3(Pair& pair) {
    // All answers below use mathematical signed sums/differences, then
    // either clamp to a word or take the low bits as required by the ISA.
    const std::int16_t a[]{32767,1,-32768,-1,10000,-30000,-32768,32767};
    const std::int16_t b[]{-32768,-32768,32767,-32768,16384,-16384,16384,-16384};
    struct Words { std::uint8_t op; std::int16_t answer[8]; };
    constexpr Words words[]{
        {1,{-32768,32767,-20000,-1,0,-1,0,0}},
        {3,{32767,-32768,-20000,-1,-32768,-1,0,0}},
        {5,{32766,-32767,-25536,1,0,-1,-32768,-32768}},
        {7,{32766,-32767,32767,-32768,0,32767,32767,32767}},
        {11,{-32767,-1,-32767,1,5000,15000,-16384,-16383}}
    };
    Cpu cpu;
    for (const auto& test : words) {
        const Bytes bytes{0x66,0x0f,0x38,test.op,0xc1};
        pair.install(bytes);
        std::memcpy(cpu.xmm[0],a,16);
        std::memcpy(cpu.xmm[1],b,16);
        pair.compare(cpu,bytes);
        check(!std::memcmp(cpu.xmm[0],test.answer,16),"SSSE3 paired words");
    }
    const Bytes rounded{0x66,0x0f,0x38,11,0xc1};
    pair.install(rounded);
    const std::int16_t first[]{-32768,-1,1,-3,3,7,-7,0};
    const std::int16_t second[]{-32768,16384,16384,16384,16384,16384,16384,0};
    const std::int16_t ties[]{-32768,0,1,-1,2,4,-3,0};
    std::memcpy(cpu.xmm[0],first,16);
    std::memcpy(cpu.xmm[1],second,16);
    pair.compare(cpu,rounded);
    check(!std::memcmp(cpu.xmm[0],ties,16),"PMULHRSW wraps 32768 and rounds halfway toward +infinity");

    const Bytes madd{0xc4,0xe2,0x75,4,0xd2}; // vpmaddubsw ymm2,ymm1,ymm2
    pair.install(madd);
    const std::uint8_t positive[]{255,255,255,255,0,255,255,0,1,2,3,4,5,6,7,8};
    const std::int8_t signed_bytes[]{127,127,-128,-128,0,-128,127,0,1,-2,3,-4,5,-6,7,-8};
    const std::int16_t result[]{32767,-32768,-32640,32385,-3,-7,-11,-15};
    std::memcpy(cpu.xmm[1],positive,16);
    std::memcpy(cpu.xmm[2],signed_bytes,16);
    std::memset(cpu.ymm_hi[1],2,16);
    std::memset(cpu.ymm_hi[2],1,16);
    pair.compare(cpu,madd);
    check(!std::memcmp(cpu.xmm[2],result,16) && cpu.ymm_hi[2][14] == 4 && !cpu.ymm_hi[2][15],
          "VPMADDUBSW signedness, saturation or aliasing");
    for (std::uint8_t op : {8,9,10}) {
        const Bytes sign{0x66,0x0f,0x38,op,0xc1};
        pair.install(sign);
        const unsigned width = 1u << (op - 8);
        std::memset(cpu.xmm[0],0,16);
        std::memset(cpu.xmm[1],0,16);
        cpu.xmm[0][width-1] = 0x80;
        cpu.xmm[0][width] = cpu.xmm[0][2*width] = cpu.xmm[0][3*width] = 5;
        cpu.xmm[1][width-1] = cpu.xmm[1][2*width-1] = 0x80;
        cpu.xmm[1][2*width] = 1;
        pair.compare(cpu,sign);
        check(cpu.xmm[0][width-1] == 0x80 && cpu.xmm[0][width] == 251 &&
              cpu.xmm[0][2*width] == 5 && !cpu.xmm[0][3*width], "PSIGN minimum, negative, positive, zero");
    }
    for (std::uint8_t op : {2,6}) {
        const Bytes dwords{0xc4,0xe2,0x75,op,0xca};
        pair.install(dwords);
        const int x[]{INT32_MAX,1,INT32_MIN,-1}, y[]{91,17,-50,20};
        const int plus[]{INT32_MIN,INT32_MAX,108,-30}, minus[]{INT32_MAX-1,INT32_MIN+1,74,-70};
        std::memcpy(cpu.xmm[1],x,16);
        std::memcpy(cpu.xmm[2],y,16);
        std::memcpy(cpu.ymm_hi[1],y,16);
        std::memcpy(cpu.ymm_hi[2],x,16);
        pair.compare(cpu,dwords);
        const auto answer = op == 2 ? plus : minus;
        check(!std::memcmp(cpu.xmm[1],answer,16) && !std::memcmp(cpu.ymm_hi[1],answer+2,8) &&
              !std::memcmp(cpu.ymm_hi[1]+8,answer,8), "VPHADD/SUBD wrap and lane boundaries");
    }
}

void blends(Pair& pair) {
    for (std::uint8_t op : {0x10,0x14,0x15,0x4a,0x4b,0x4c}) {
        const bool legacy = op < 0x40;
        const auto width = op == 0x10 || op == 0x4c ? 1u : op == 0x14 || op == 0x4a ? 4u : 8u;
        const auto bytes = legacy ? Bytes{0x66,0x0f,0x38,op,0xca} : Bytes{0xc4,0xe3,0x6d,op,0xcb,0x4f};
        pair.install(bytes);
        Cpu cpu;
        cpu.rflags = 0xed7;
        for (auto regs : {cpu.xmm,cpu.ymm_hi}) {
            const unsigned mask = legacy ? 0 : 4;
            std::memset(regs[legacy ? 1 : 2],0x11,16);
            std::memset(regs[legacy ? 2 : 3],0x22,16);
            std::memset(regs[mask],0xff,16);
            for (unsigned i = 0; i < 16; i += width)
                regs[mask][i+width-1] = ((i/width) & 1) == (regs == cpu.xmm) ? 0x80 : 0x7f;
        }
        pair.compare(cpu,bytes);
        for (unsigned i = 0; i < 16; ++i) {
            const bool odd = (i/width) & 1;
            check(cpu.xmm[1][i] == (odd ? 0x22 : 0x11) &&
                  cpu.ymm_hi[1][i] == (legacy ? 0x11 : odd ? 0x11 : 0x22) && cpu.rflags == 0xed7,
                  "blend sign bit, mask register or lane width");
        }
    }
    for (unsigned control = 0; control < 256; ++control) {
        const auto imm = static_cast<std::uint8_t>(control);
        for (std::uint8_t op : {0x02,0x0c,0x0d,0x0e}) {
            const auto width = op == 0x0d ? 8u : op == 0x0e ? 2u : 4u;
            const Bytes bytes{0xc4,0xe3,0x6d,op,0xcb,imm};
            pair.install(bytes);
            Cpu cpu;
            for (auto regs : {cpu.xmm,cpu.ymm_hi}) std::memset(regs[3],0xff,16);
            pair.compare(cpu,bytes);
            for (unsigned i = 0; i < 32; ++i) {
                const auto expected = (control >> ((i/width) & 7)) & 1 ? 0xff : 0;
                check((i < 16 ? cpu.xmm[1][i] : cpu.ymm_hi[1][i-16]) == expected,
                      "immediate blend selected wrong lane");
            }
        }
    }
}

void permutes(Pair& pair) {
    auto put = [](Cpu& cpu, unsigned reg, const auto& values) {
        static_assert(sizeof(values) == 32);
        std::memcpy(cpu.xmm[reg],values,16);
        std::memcpy(cpu.ymm_hi[reg],reinterpret_cast<const std::uint8_t*>(values)+16,16);
    };
    auto expect = [](const Cpu& cpu, unsigned reg, const auto& values) {
        static_assert(sizeof(values) == 32);
        return !std::memcmp(cpu.xmm[reg],values,16) &&
               !std::memcmp(cpu.ymm_hi[reg],reinterpret_cast<const std::uint8_t*>(values)+16,16);
    };
    const unsigned source[]{100,101,102,103,104,105,106,107};
    const unsigned indices[]{0xfffffff7u,8,2,13,4,0xfffffff9u,15,3};
    const unsigned full[]{107,100,102,105,104,101,107,103};
    const unsigned local[]{103,100,102,101,104,105,107,107};
    for (std::uint8_t op : {0x16,0x36,0x0c}) {
        for (std::uint8_t modrm : {0xcb,0xd3,0xdb,0x09}) {
            const Bytes bytes{0xc4,0xe2,0x6d,op,modrm};
            pair.install(bytes);
            Cpu cpu;
            put(cpu,op == 0x0c ? 2 : 3,source);
            put(cpu,op == 0x0c ? 3 : 2,indices);
            cpu.gpr[Rcx] = data + 7;
            for (auto mem : {&pair.reference,&pair.translated})
                mem->write(data+7,op == 0x0c ? indices : source,32);
            pair.compare(cpu,bytes);
            check(op == 0x0c ? expect(cpu,(modrm >> 3) & 7,local) : expect(cpu,(modrm >> 3) & 7,full),
                  "VPERMD/PS or variable VPERMILPS indices and aliasing");
        }
    }
    const Va words[]{100,101,102,103}, selectors[]{1,2,3,0};
    const Va variable[]{100,101,103,102}, immediate[]{101,101,102,103};
    const Va reversed[]{103,102,101,100};
    for (std::uint8_t op : {0x0d,0x05,0x00,0x01}) {
        const auto bytes = op == 0x0d ? Bytes{0xc4,0xe2,0x6d,op,0xd3} :
            Bytes{0xc4,0xe3,static_cast<std::uint8_t>(op == 5 ? 0x7d : 0xfd),op,0xd2,0x1b};
        pair.install(bytes);
        Cpu cpu;
        put(cpu,2,words);
        put(cpu,3,selectors);
        pair.compare(cpu,bytes);
        check(op == 0x0d ? expect(cpu,2,variable) : op == 5 ? expect(cpu,2,immediate) : expect(cpu,2,reversed),
              "VPERMILPD bit one, VPERMQ or VPERMPD lane order");
    }
    for (std::uint8_t op : {0x06,0x46}) for (unsigned control = 0; control < 256; ++control) {
        const Bytes bytes{0xc4,0xe3,0x6d,op,0xd3,static_cast<std::uint8_t>(control)};
        pair.install(bytes);
        Cpu cpu;
        put(cpu,2,words);
        put(cpu,3,selectors);
        pair.compare(cpu,bytes);
        const Va combined[]{100,101,102,103,1,2,3,0};
        Va answer[4]{};
        for (unsigned half = 0; half < 2; ++half) {
            const auto select = control >> (4*half);
            if (!(select & 8)) std::memcpy(answer+2*half,combined+2*(select & 3),16);
        }
        check(expect(cpu,2,answer),"VPERM2x128 aliases or zero control bits");
    }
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
    for (std::uint8_t op : {0x10,0x14,0x15}) forms.push_back({0x66,0x0f,0x38,op,0xc1});
    for (std::uint8_t op : {0x0c,0x0d,0x16,0x36}) forms.push_back({0xc4,0xe2,0x6d,op,0xdb});
    for (std::uint8_t index : {0,1,0x1b,0x53,0x80,0x9c,0xf0,0xff}) {
        for (std::uint8_t op : {0x02,0x0c,0x0d,0x0e,0x4a,0x4b,0x4c}) {
            forms.push_back({0xc4,0xe3,0x6d,op,0xcb,index});
            forms.push_back({0xc4,0xe3,0x69,op,0xdb,index});
            if (op >= 0x0c && op <= 0x0e) forms.push_back({0x66,0x0f,0x3a,op,0xc1,index});
        }
        for (std::uint8_t op : {0,1}) forms.push_back({0xc4,0xe3,0xfd,op,0xd2,index});
        for (std::uint8_t op : {4,5}) forms.push_back({0xc4,0xe3,0x7d,op,0xd2,index});
        for (std::uint8_t op : {6,0x46}) forms.push_back({0xc4,0xe3,0x6d,op,0xdb,index});
    }
    for (std::uint8_t op = 1; op <= 11; ++op) {
        forms.push_back({0x66,0x0f,0x38,op,0xc1});
        forms.push_back({0xc4,0xe2,0x71,op,0xc2});
        forms.push_back({0xc4,0xe2,0x75,op,0xd2});
        forms.push_back({0xc4,0xe2,0x75,op,0xca});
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
    for (std::uint8_t op : {0x18,0x19,0x58,0x59,0x78,0x79}) {
        forms.push_back({0xc4,0xe2,0x7d,op,0xd1});
        if (op != 0x19) forms.push_back({0xc4,0xe2,0x79,op,0xd1});
    }
    for (std::uint8_t index : {0,1,7,15,16,17,31,32,255}) {
        forms.push_back({0x66,0x0f,0x3a,0x0f,0xd1,index});
        forms.push_back({0xc4,0xe3,0x75,0x0f,0xd2,index});
        for (std::uint8_t op : {0x18,0x38}) forms.push_back({0xc4,0xe3,0x75,op,0xd2,index});
        for (std::uint8_t op : {0x19,0x39}) forms.push_back({0xc4,0xe3,0x7d,op,0xd2,index});
    }
    for (std::uint8_t index : {0,1,2,7,8,15,0x93,255}) {
        forms.push_back({0x0f,0xc6,0xd1,index});
        forms.push_back({0x66,0x0f,0xc6,0xd1,index});
        forms.push_back({0xc5,0xf4,0xc6,0xc2,index});
        forms.push_back({0xc5,0xf5,0xc6,0xc2,index});
        forms.push_back({0xf2,0x0f,0x70,0xc8,index});
        forms.push_back({0xf3,0x0f,0x70,0xc8,index});
        forms.push_back({0x66,0x0f,0xc4,0xca,index});
        forms.push_back({0x66,0x0f,0xc5,0xca,index});
        for (std::uint8_t op : {0x14,0x15,0x16,0x17,0x20,0x22}) {
            forms.push_back({0x66,0x0f,0x3a,op,0xd1,index});
            forms.push_back({0xc4,0xc3,0xf9,op,0xd8,index});
        }
    }
    for (std::uint8_t op : {0x0e,0x0f}) {
        forms.push_back({0xc4,0xe2,0x7d,op,0xca});
        forms.push_back({0xc4,0xe2,0x79,op,0xca});
    }
    forms.push_back({0x66,0x0f,0x38,0x41,0xc1});
    forms.push_back({0xc4,0xe2,0x79,0x41,0xc0});
    for (std::uint8_t control = 0; control < 64; ++control) {
        if (control < 8) forms.push_back({0x66,0x0f,0x3a,0x42,0xc1,control});
        forms.push_back({0xc4,0xe3,0x6d,0x42,0xc0,control}); // second source aliases destination
    }
    forms.push_back({0x66,0x0f,0x38,0x17,0xc8});
    forms.push_back({0xc4,0xe2,0x7d,0x17,0xca});
    forms.push_back({0xf3,0x0f,0x12,0xc1});
    forms.push_back({0xf3,0x0f,0x16,0xc1});
    forms.push_back({0xc5,0xfe,0x12,0xc1});
    forms.push_back({0xc5,0xfe,0x16,0xc1});
    for (std::uint8_t op : {0xd1,0xd2,0xd3,0xe1,0xe2,0xe4,0xe5,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6}) {
        forms.push_back({0x66,0x0f,op,0xc1});
        forms.push_back({0xc5,0xf5,op,0xd2});
    }
    for (std::uint8_t op : {0x20,0x21,0x22,0x23,0x24,0x25,0x28,0x2b,0x30,0x31,0x32,0x33,0x34,0x35}) {
        forms.push_back({0x66,0x0f,0x38,op,0xd1});
        forms.push_back({0xc4,0xe2,0x7d,op,0xc0});
    }
    for (std::uint8_t op : {0x45,0x46,0x47}) {
        forms.push_back({0xc4,0xe2,0x75,op,0xc2});
        forms.push_back({0xc4,0xe2,0x71,op,0xc2});
        if (op != 0x46) forms.push_back({0xc4,0xe2,0xf5,op,0xc2});
    }
    const auto start = std::chrono::steady_clock::now();
    for (const auto& bytes : forms) {
        pair.install(bytes);
        for (unsigned iteration = 0; iteration < 64; ++iteration) {
            Cpu cpu;
            for (auto& r : cpu.gpr) r = random();
            for (auto& v : cpu.xmm) for (auto& b : v) b = random();
            for (auto& v : cpu.ymm_hi) for (auto& b : v) b = random();
            // Exercise valid packed shift counts as well as overlarge random ones.
            if (iteration < 32) {
                const Va count = iteration * 2;
                std::memcpy(cpu.xmm[1],&count,8);
                std::memcpy(cpu.xmm[2],&count,8);
            }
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

void variable_shifts(Pair& pair) {
    // AVX2 variable shifts consume the entire count element. In particular
    // 256 and 2^32 must not become zero through an A64 low-byte shift count.
    auto verify = [&](std::uint8_t op, const auto& input, const auto& counts, const auto& result) {
        static_assert(sizeof(input) == 32 && sizeof(counts) == 32 && sizeof(result) == 32);
        for (bool ymm : {false,true}) {
            const auto prefix = 0x71 | (sizeof(input[0]) == 8 ? 0x80 : 0) | (ymm ? 4 : 0);
            const Bytes bytes{0xc4,0xe2,std::uint8_t(prefix),op,0xd2}; // destination aliases counts
            Cpu cpu;
            cpu.rflags = 0x8d7;
            std::memcpy(cpu.xmm[1],input,16);
            std::memcpy(cpu.ymm_hi[1],reinterpret_cast<const std::uint8_t*>(input)+16,16);
            std::memcpy(cpu.xmm[2],counts,16);
            std::memcpy(cpu.ymm_hi[2],reinterpret_cast<const std::uint8_t*>(counts)+16,16);
            std::uint8_t high[16]{};
            if (ymm) std::memcpy(high,reinterpret_cast<const std::uint8_t*>(result)+16,16);
            pair.install(bytes);
            pair.compare(cpu,bytes);
            check(!std::memcmp(cpu.xmm[2],result,16) && !std::memcmp(cpu.ymm_hi[2],high,16) &&
                  cpu.rflags == 0x8d7,"AVX2 shift count saturation, alias or lane width");
        }
    };
    constexpr unsigned neg = 0x80000003, pos = 0x7ffffffd;
    const unsigned input[]{neg,neg,neg,neg,pos,pos,neg,neg};
    const unsigned counts[]{0,1,31,32,33,127,256,UINT32_MAX};
    const unsigned right[]{neg,0x40000001,1,0,0,0,0,0};
    const unsigned left[]{neg,6,0x80000000,0,0,0,0,0};
    const unsigned signed_right[]{neg,0xc0000001,UINT32_MAX,UINT32_MAX,0,0,UINT32_MAX,UINT32_MAX};
    verify(0x45,input,counts,right);
    verify(0x46,input,counts,signed_right);
    verify(0x47,input,counts,left);
    constexpr Va n = 0x8000000000000003ull;
    const Va qwords[]{n,n,n,n}, qcounts[]{1,63,64,Va{1} << 32};
    const Va qright[]{0x4000000000000001ull,1,0,0}, qleft[]{6,Va{1} << 63,0,0};
    verify(0x45,qwords,qcounts,qright);
    verify(0x47,qwords,qcounts,qleft);
}

void vex_validation(Pair& pair) {
    // Intel SDM Vol. 2 VEX instructions. Unused vvvv fields must be
    // encoded as 1111b. Register VMOVSS/SD instead merge from that input.
    for (bool wide : {false,true}) {
        const Bytes bytes{0xc5,std::uint8_t(wide ? 0xf3 : 0xf2),0x10,0xc2};
        Cpu c;
        std::memset(c.xmm[0],0x11,16);
        std::memset(c.xmm[1],0x22,16);
        std::memset(c.xmm[2],0x33,16);
        std::memset(c.ymm_hi[0],0x44,16);
        pair.install(bytes);
        pair.compare(c,bytes);
        for (int i = 0; i < 16; ++i)
            check(c.xmm[0][i] == (i < (wide ? 8 : 4) ? 0x33 : 0x22) && !c.ymm_hi[0][i],
                  "VMOVSS/SD register merge or upper clearing");
    }

    // AVX1 VZEROUPPER leaves every low 128-bit lane intact. VZEROALL
    // clears both halves of all sixteen logical YMM registers in 64-bit mode.
    for (bool all : {false,true}) {
        const Bytes bytes{0xc5,std::uint8_t(all ? 0xfc : 0xf8),0x77};
        Cpu c;
        std::memset(c.xmm,0xa5,sizeof(c.xmm));
        std::memset(c.ymm_hi,0x5a,sizeof(c.ymm_hi));
        pair.install(bytes);
        pair.compare(c,bytes);
        for (int reg = 0; reg < 16; ++reg) for (int i = 0; i < 16; ++i)
            check(c.xmm[reg][i] == (all ? 0 : 0xa5) && !c.ymm_hi[reg][i],
                  "VZEROUPPER/ALL register mask");
    }

    // An invalid encoding must raise #UD before checking a memory operand.
    // The guard remains armed and flags from the preceding ADD survive.
    constexpr auto guard = data + page_size;
    for (auto mem : {&pair.reference,&pair.translated}) mem->map(guard,page_size,Read | Write | Guard);
    const Bytes invalid[]{
        {0xc5,0xf0,0x77},               // VZEROUPPER, reserved vvvv
        {0xc5,0xf4,0x77},               // VZEROALL
        {0xc5,0xf4,0x28,0x01},          // VMOVAPS
        {0xc5,0xf2,0x10,0x01},          // VMOVSS load
        {0xc5,0xf3,0x11,0x01},          // VMOVSD store
        {0xc5,0xf5,0x51,0xc2},          // VSQRTPD
        {0xc5,0xf5,0x5a,0xc2},          // VCVTPD2PS
        {0xc5,0xf6,0x6f,0x01},          // VMOVDQU
        {0xc5,0xf5,0x70,0xc2,1},        // VPSHUFD
        {0xc5,0xf0,0x50,0xc2},          // VMOVMSKPS
        {0xc5,0xf2,0x2c,0xc2},          // VCVTTSS2SI
        {0xc5,0xf3,0xf0,0x01},          // VLDDQU
        {0xc5,0xf8,0x2b,0xc2},          // VMOVNTPS requires memory
        {0xc5,0xfd,0x6e,0xc2},          // VMOVD L=1
        {0xc5,0xfc,0x13,0x01},          // VMOVLPS L=1
        {0xc5,0xf9,0x72,0xc2,2},        // invalid packed shift group
        {0xc4,0xe2,0xfd,0x0c,0xc1},     // VPERMILPS W=1
        {0xc4,0xe2,0xfd,0x0d,0xc1},     // VPERMILPD W=1
        {0xc4,0xe2,0xfd,0x0e,0xc1},     // VTESTPS W=1
        {0xc4,0xe2,0x71,0x16,0x01},     // VPERMPS L=0
        {0xc4,0xe2,0xf5,0x16,0x01},     // VPERMPS W=1
        {0xc4,0xe2,0x71,0x36,0x01},     // VPERMD L=0
        {0xc4,0xe2,0xf5,0x36,0x01},     // VPERMD W=1
        {0xc4,0xe2,0xf5,0x46,0x01},     // VPSRAVD W=1
        {0xc4,0xe2,0x7d,0x2c,0xc1},     // VMASKMOVPS requires memory
        {0xc4,0xe2,0xfd,0x2f,0x01},     // VMASKMOVPD W=1
        {0xc4,0xe2,0x75,0x18,0x01},     // VBROADCASTSS reserved vvvv
        {0xc4,0xe2,0x79,0x1a,0x01},     // VBROADCASTF128 L=0
        {0xc4,0xe2,0x71,0x1c,0xc1},     // VPABSB
        {0xc4,0xe2,0x71,0x30,0xc1},     // VPMOVZXBW
        {0xc4,0xe3,0x75,0x08,0xc1,1},   // VROUNDPS
        {0xc4,0xe3,0x71,0x14,0xc1,2},   // VPEXTRB
        {0xc4,0xe3,0x79,0x18,0xc1,1},   // VINSERTF128 L=0
        {0xc4,0xe3,0x75,0x19,0xc1,1},   // VEXTRACTF128 reserved vvvv
        {0xc4,0xe3,0x79,0x06,0xc1,1},   // VPERM2F128 L=0
        {0xc4,0xe3,0x75,0x04,0xc1,1},   // VPERMILPS reserved vvvv
        {0x66,0xc5,0xf8,0x77},          // illegal legacy or REX prefixes
        {0xf2,0xc5,0xf8,0x77},
        {0xf3,0xc5,0xf8,0x77},
        {0xf0,0xc5,0xf8,0x77},
        {0x48,0xc5,0xf8,0x77}
    };
    for (const auto& bytes : invalid) {
        Bytes block{0x83,0xc3,1};
        block.insert(block.end(),bytes.begin(),bytes.end());
        block.insert(block.end(),{0x31,0xc0});
        pair.install(block);
        for (auto engine : {&pair.interp,&pair.jit}) {
            auto& memory = engine == &pair.interp ? pair.reference : pair.translated;
            Cpu c;
            c.rip = code;
            c.gpr[Rcx] = guard;
            c.gpr[Rbx] = 0x7fffffff;
            std::memset(c.xmm,0x80,sizeof(c.xmm));
            std::memset(c.ymm_hi,0x80,sizeof(c.ymm_hi));
            const auto prior = c;
            bool fault = false;
            try {
                if (engine == &pair.interp) engine->step(c,1);
                engine->step(c,3);
            } catch (const CpuFault& e) { fault = e.address == code + 3 && e.code == 0xc000001d; }
            if (!fault) {
                std::fprintf(stderr,"expected #UD for");
                for (auto b : bytes) std::fprintf(stderr," %02x",b);
                std::fprintf(stderr,"\n");
            }
            check(fault && c.rip == code+3 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                  c.mxcsr == prior.mxcsr && !std::memcmp(c.xmm,prior.xmm,sizeof(c.xmm)) &&
                  !std::memcmp(c.ymm_hi,prior.ymm_hi,sizeof(c.ymm_hi)) && (memory.rights(guard) & Guard),
                  "invalid VEX form did not raise a precise #UD");
        }
    }
    for (auto mem : {&pair.reference,&pair.translated}) mem->unmap(guard,page_size);
}

void masked_memory(Pair& pair) {
    // Intel SDM Vol. 2 VMASKMOVPS/PD. Only the sign bit of each
    // dword/qword mask participates, even when mask == destination.
    using Block = std::array<std::uint8_t,32>;
    constexpr auto address = data + 13;
    Block memory, source;
    for (unsigned i = 0; i < 32; ++i) {
        memory[i] = i+1;
        source[i] = 0xc0+i;
    }
    for (bool wide : {false,true}) for (bool ymm : {false,true}) for (bool integer : {false,true}) {
        const auto width = wide ? 8u : 4u;
        const auto bytes = ymm ? 32u : 16u;
        for (bool store : {false,true}) {
            const auto op = static_cast<std::uint8_t>((integer ? 0x8c : 0x2c + unsigned(wide)) + 2*store);
            const auto field = static_cast<std::uint8_t>((store ? 0x69 : 0x79) | (ymm ? 4 : 0) |
                                                       (integer && wide ? 0x80 : 0));
            const Bytes instruction{0xc4,0xe2,field,op,0x01};
            pair.install(instruction);
            for (unsigned selection = 0; selection < (1u << (bytes/width)); ++selection) {
                Cpu cpu;
                cpu.gpr[Rcx] = address;
                std::memcpy(cpu.xmm[0],source.data(),16);
                std::memcpy(cpu.ymm_hi[0],source.data()+16,16);
                Block mask;
                mask.fill(0x7f);
                Block answer = store ? memory : Block{};
                for (unsigned off = 0; off < bytes; off += width) {
                    if (!(selection & (1u << (off/width)))) continue;
                    mask[off+width-1] = 0x80;
                    std::memcpy(answer.data()+off,(store ? source : memory).data()+off,width);
                }
                std::memcpy(cpu.xmm[store ? 2 : 0],mask.data(),16);
                std::memcpy(cpu.ymm_hi[store ? 2 : 0],mask.data()+16,16);
                for (auto mem : {&pair.reference,&pair.translated}) mem->write(address,memory);
                const auto version = pair.translated.generation(address);
                pair.compare(cpu,instruction);
                check(pair.translated.read<Block>(address) == (store ? answer : memory) &&
                      pair.reference.read<Block>(address) == (store ? answer : memory) &&
                      (pair.translated.generation(address) != version) == (store && selection != 0),
                      "masked memory contents or generation");
                if (!store) check(!std::memcmp(cpu.xmm[0],answer.data(),16) &&
                                  !std::memcmp(cpu.ymm_hi[0],answer.data()+16,16),
                                  "masked load zero lanes or aliasing");
            }
        }
    }

    const auto limit = data + page_size;
    for (auto mem : {&pair.reference,&pair.translated}) {
        mem->map(limit,page_size,Read | Write | Guard);
        mem->write<Va>(limit-8,0x1122334455667788);
    }
    for (std::uint8_t op : {0x8c,0x8e,0x2c,0x2e}) {
        const Bytes bytes{0xc4,0xe2,0x6d,op,0x01};
        Cpu cpu;
        cpu.gpr[Rcx] = limit-8;
        cpu.xmm[2][3] = 0xff;
        std::memset(cpu.xmm[0],0x57,16);
        pair.install(bytes);
        pair.compare(cpu,bytes);
        check((pair.reference.rights(limit) & Guard) && (pair.translated.rights(limit) & Guard),
              "masked-out page consumed guard");
        std::memset(cpu.xmm[2],0,16);
        cpu.gpr[Rcx] = 0x55550000;
        pair.compare(cpu,bytes); // Entirely masked, even an unmapped base is allowed.
    }
    for (auto mem : {&pair.reference,&pair.translated}) mem->unmap(limit,page_size);

    // The base address itself is unmapped, and the sole selected lane
    // starts in write-only memory. No read/modify/write is permitted.
    Cpu store;
    store.gpr[Rcx] = data-8;
    store.xmm[2][11] = 0x80;
    store.xmm[0][8] = 0x77;
    const Bytes sparse{0xc4,0xe2,0x6d,0x8e,0x01};
    pair.install(sparse);
    for (auto mem : {&pair.reference,&pair.translated}) {
        mem->write<Va>(data,0x1122334455667788);
        mem->protect(data,page_size,Write);
    }
    pair.compare(store,sparse);
    for (auto mem : {&pair.reference,&pair.translated}) {
        mem->protect(data,page_size,Read | Write);
        check(mem->read<Va>(data) == 0x1122334400000077,"masked store read an inactive page or modified adjacent bytes");
        bool rejected = false;
        try { mem->write_masked(data,source.data(),3,1); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected,"non-power-of-two masked store width");
    }

    for (std::uint8_t op : {0x8c,0x8e,0x2d,0x2f}) {
        pair.install({0x83,0xc3,1,0xc4,0xe2,0x6d,op,0x01,0x31,0xc0});
        // Probe both a later active lane and a first active lane that
        // itself straddles the inaccessible page.
        for (unsigned valid : {8u,3u}) for (auto engine : {&pair.interp,&pair.jit}) {
            auto& mem = engine == &pair.interp ? pair.reference : pair.translated;
            mem.write<Va>(limit-8,0x1122334455667788);
            const auto version = mem.generation(limit-8);
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rcx] = limit-valid;
            std::memset(cpu.xmm[0],0x5c,16);
            std::memset(cpu.ymm_hi[0],0x61,16);
            std::memset(cpu.xmm[2],0xff,16);
            bool fault = false;
            try {
                if (engine == &pair.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const MemoryFault& e) {
                fault = e.address == limit && e.access == (op & 2 ? Write : Read);
            }
            check(fault && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.xmm[0][0] == 0x5c && cpu.ymm_hi[0][15] == 0x61 &&
                  mem.read<Va>(limit-8) == 0x1122334455667788 && version == mem.generation(limit-8),
                  "faulting masked memory instruction escaped a partial result");
        }
    }
}

void alignment_matrix(Pair& pair) {
    // Intel SDM Vol. 1 Tables 14-21 through 14-23, with alignment
    // checking disabled. VEX arithmetic permits arbitrary byte alignment.
    constexpr auto end = data + page_size;
    using Block = std::array<std::uint8_t,32>;
    Block initial, source;
    for (unsigned i = 0; i < 32; ++i) {
        initial[i] = 0xb0+i;
        source[i] = 0x30+i;
    }
    for (auto mem : {&pair.reference,&pair.translated}) mem->map(end,page_size,Read | Write);
    for (unsigned encoding : {0,1,2}) {
        const bool vex = encoding != 0;
        const unsigned width = encoding == 2 ? 32 : 16;
        auto transfer = [&](unsigned prefix, unsigned opcode, bool aligned, bool store, bool logical = false) {
            Bytes op;
            const bool extra_map = opcode == 0x2a; // MOVNTDQA
            if (vex) {
                op.push_back(extra_map ? 0xc4 : 0xc5);
                if (extra_map) op.push_back(0xe2);
                const auto pp = prefix == 0x66 ? 1 : prefix == 0xf3 ? 2 : prefix == 0xf2 ? 3 : 0;
                op.push_back(0xf8 | pp | (width == 32 ? 4 : 0));
                if (extra_map) op.back() &= 0x7f; // W=0
            } else {
                if (prefix) op.push_back(prefix);
                op.push_back(0x0f);
                if (extra_map) op.push_back(0x38);
            }
            op.insert(op.end(),{std::uint8_t(opcode),0x01});
            Bytes block{0x83,0xc3,1};
            block.insert(block.end(),op.begin(),op.end());
            block.insert(block.end(),{0x31,0xc0});
            pair.install(block);

            for (auto engine : {&pair.interp,&pair.jit}) for (unsigned overlap = 1; overlap < width; ++overlap) {
                auto& memory = engine == &pair.interp ? pair.reference : pair.translated;
                const auto at = end-overlap;
                memory.write(at,initial);
                memory.protect(end,page_size,Read | Write | Guard);
                const auto prior = memory.generation(at);
                Cpu cpu;
                cpu.rip = code;
                const auto ac = overlap & 1 ? 0x40000u : 0u;
                cpu.rflags |= ac;
                cpu.gpr[Rbx] = 0x7fffffff;
                cpu.gpr[Rcx] = at;
                std::memcpy(cpu.xmm[0],source.data(),16);
                std::memcpy(cpu.ymm_hi[0],source.data()+16,16);
                bool caught = false;
                try {
                    if (engine == &pair.interp) engine->step(cpu,1);
                    engine->step(cpu,3);
                } catch (const CpuFault& e) {
                    caught = aligned && e.address == code+3 && e.code == 0xc0000005;
                } catch (const MemoryFault& e) {
                    caught = !aligned && e.address == end && e.guard && e.access == (store ? Write : Read);
                }
                check(caught && cpu.rip == code+3 && cpu.rflags == (0x896 | ac) && cpu.gpr[Rbx] == 0x80000000 &&
                      bool(memory.rights(end) & Guard) == aligned && memory.generation(at) == prior &&
                      !std::memcmp(cpu.xmm[0],source.data(),16) && !std::memcmp(cpu.ymm_hi[0],source.data()+16,16),
                      "SIMD alignment precedence, guard or faulting destination");
                if (aligned) memory.protect(end,page_size,Read | Write);
                check(memory.read<Block>(at) == initial,"SIMD transfer partially stored on fault");
                // Correct the address after #GP. Otherwise retry the same
                // unaligned transfer after the one-shot guard was consumed.
                const auto retry = aligned ? end-width : at;
                if (aligned) {
                    cpu.gpr[Rcx] = retry;
                    memory.write(retry,initial);
                }
                engine->step(cpu,1);
                Block reg = source, target = initial;
                for (unsigned i = 0; i < width; ++i) {
                    if (store) target[i] = source[i];
                    else reg[i] = logical ? source[i]^initial[i] : initial[i];
                }
                if (!store && vex && width == 16) std::fill(reg.begin()+16,reg.end(),0);
                check(cpu.rip == code+3+op.size() && cpu.rflags == (0x896 | ac) && target == memory.read<Block>(retry) &&
                      !std::memcmp(cpu.xmm[0],reg.data(),16) && !std::memcmp(cpu.ymm_hi[0],reg.data()+16,16),
                      "unaligned retry, destination width or upper-half preservation");
            }
        };
        for (unsigned prefix : {0,0x66}) {
            transfer(prefix,0x28,true,false); // (V)MOVAPS/PD
            transfer(prefix,0x29,true,true);
            transfer(prefix,0x2b,true,true);  // (V)MOVNTPS/PD
            transfer(prefix,0x10,false,false); // (V)MOVUPS/PD
            transfer(prefix,0x11,false,true);
        }
        transfer(0x66,0x6f,true,false); // (V)MOVDQA
        transfer(0x66,0x7f,true,true);
        transfer(0x66,0xe7,true,true);  // (V)MOVNTDQ
        transfer(0x66,0x2a,true,false); // (V)MOVNTDQA
        transfer(0xf3,0x6f,false,false); // (V)MOVDQU
        transfer(0xf3,0x7f,false,true);
        transfer(0xf2,0xf0,false,false); // (V)LDDQU
        transfer(0x66,0xef,!vex,false,true); // PXOR versus VPXOR
    }
    // The guest models CR0.AM=0. Setting RFLAGS.AC alone must not
    // prevent unaligned 2/4/8-byte loads and stores, including across pages.
    struct Narrow { bool vex; unsigned width; Bytes load, store; };
    const Narrow narrow[]{
        {false,2,{0x66,0x0f,0xc4,0x01,3},{0x66,0x0f,0x3a,0x15,0x01,3}}, // PINSRW, PEXTRW
        {true, 2,{0xc5,0xf9,0xc4,0x01,3},{0xc4,0xe3,0x79,0x15,0x01,3}},
        {false,4,{0x66,0x0f,0x6e,0x01},{0x66,0x0f,0x7e,0x01}}, // MOVD
        {true, 4,{0xc5,0xf9,0x6e,0x01},{0xc5,0xf9,0x7e,0x01}},
        {false,8,{0xf3,0x0f,0x7e,0x01},{0x66,0x0f,0xd6,0x01}}, // MOVQ
        {true, 8,{0xc5,0xfa,0x7e,0x01},{0xc5,0xf9,0xd6,0x01}},
    };
    for (const auto& [vex,width,load,store] : narrow) {
        for (unsigned overlap = 1; overlap < width; ++overlap) {
            Cpu cpu;
            cpu.rflags = 0x408d7;
            cpu.gpr[Rcx] = end-overlap;
            std::memcpy(cpu.xmm[0],source.data(),16);
            std::memcpy(cpu.ymm_hi[0],source.data()+16,16);
            for (auto mem : {&pair.reference,&pair.translated}) mem->write(end-overlap,initial);
            pair.install(load);
            pair.compare(cpu,load);
            auto expected = source;
            if (width > 2) std::fill_n(expected.begin(),16,0);
            std::copy_n(initial.begin(),width,expected.begin()+(width == 2 ? 6 : 0));
            if (vex) std::fill(expected.begin()+16,expected.end(),0);
            check(cpu.rflags == 0x408d7 && !std::memcmp(cpu.xmm[0],expected.data(),16) &&
                  !std::memcmp(cpu.ymm_hi[0],expected.data()+16,16),"unaligned narrow load with AC set");
            for (auto mem : {&pair.reference,&pair.translated}) mem->write(end-overlap,source);
            pair.install(store);
            pair.compare(cpu,store);
            auto answer = source;
            std::copy_n(initial.begin(),width,answer.begin());
            check(cpu.rflags == 0x408d7 && pair.reference.read<Block>(end-overlap) == answer &&
                  pair.translated.read<Block>(end-overlap) == answer,"unaligned narrow store with AC set");
        }
    }
    for (auto mem : {&pair.reference,&pair.translated}) mem->unmap(end,page_size);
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
    for (const Bytes& faulting : {store,Bytes{0xc4,0xe3,0x7d,0x39,0x11,1},Bytes{0x0f,0x28,0x01}}) {
        Bytes block{0x83,0xc3,1}; // add ebx,1
        block.insert(block.end(),faulting.begin(),faulting.end());
        block.insert(block.end(),{0x31,0xc0});
        pair.install(block);
        const bool aligned = faulting.front() == 0x0f; // MOVAPS
        cpu.rip = code;
        cpu.gpr[Rbx] = 0x7fffffff;
        cpu.gpr[Rcx] = aligned ? data + 1 : data + page_size - 8;
        pair.translated.write<Va>(data + page_size - 8,0x1122334455667788);
        const auto retired = pair.jit.counters().jit_instructions;
        bool fault = false;
        try { pair.jit.step(cpu,3); }
        catch (const MemoryFault& e) { fault = !aligned && e.access == Write && e.address == data + page_size; }
        catch (const CpuFault& e) { fault = aligned && e.code == 0xc0000005 && e.address == code + 3; }
        check(fault && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
              pair.jit.counters().jit_instructions == retired + 1 &&
              pair.translated.read<Va>(data + page_size - 8) == 0x1122334455667788,
              "imprecise SIMD memory fault or partial store");
    }
}

} // namespace

int main() try {
    Pair pair;
    known_answers(pair);
    lanes(pair);
    shuffle_and_test(pair);
    sign_tests(pair);
    sse41(pair);
    streaming(pair);
    streaming_faults(pair);
    mxcsr(pair);
    packed_arithmetic(pair);
    ssse3(pair);
    blends(pair);
    permutes(pair);
    variable_shifts(pair);
    vex_validation(pair);
    masked_memory(pair);
    alignment_matrix(pair);
    differential(pair);
    memory(pair);
    check(!pair.jit.counters().fallback && pair.jit.counters().jit_instructions, "missing NEON JIT");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"NEON: %s\n",e.what());
    return 1;
}
