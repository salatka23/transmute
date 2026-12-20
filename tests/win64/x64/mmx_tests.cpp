#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
using Word = std::uint64_t;
constexpr Va code = 0x10000, end = 0x21000;
constexpr Word first = 0x8010'7f02'01ff'03aa, second = 0x1234'5678'89ab'cdef;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Cpu initial() {
    Cpu c;
    c.rflags = 0x8d7;
    c.gpr[Rax] = c.gpr[R8] = 0x1234'5678'face'cafe;
    c.gpr[Rcx] = c.gpr[Rdi] = end-8;
    c.x87.status = 0x6b20; // non-zero TOP, sticky precision, C3/C1/C0
    c.x87.tags = 0x5555;
    c.x87.ip = 0x1234;
    c.x87.dp = 0x5678;
    for (unsigned i = 0; i < 8; ++i)
        c.x87.regs[i] = {i == 0 ? first : i == 1 ? second : i,0x3fff};
    std::memset(c.xmm,0x77,sizeof(c.xmm));
    std::memset(c.xmm[8],0x88,16);
    std::memset(c.ymm_hi,0x55,sizeof(c.ymm_hi));
    return c;
}

// Intel SDM Vol. 1 sec. 9.6.2. MM0..MM7 address the physical file,
// independently of the old ST(0). Only a destination MM register gets
// a new all-ones sign/exponent. Moves out also enter MMX mode.
Cpu active(Cpu c) {
    c.x87.status &= ~0x3800;
    c.x87.tags = 0;
    return c;
}

Cpu result(Cpu c, unsigned reg, Word value) {
    c.x87.regs[reg] = {value,0xffff};
    return active(c);
}

struct Rig {
    Memory memory;
    Engine interp{memory,Mode::Interpreter}, jit{memory,Mode::Jit};
    Rig() {
        memory.map(code,page_size,Read | Write | Execute);
        memory.map(end - page_size,page_size,Read | Write);
    }

    void verify(const Cpu& cpu, const Cpu& expected, const Bytes& bytes, Word data, Engine& engine) {
        if (cpu.rip == expected.rip && cpu.rflags == expected.rflags &&
            cpu.mxcsr == expected.mxcsr && cpu.x87 == expected.x87 &&
            !std::memcmp(cpu.gpr,expected.gpr,sizeof(cpu.gpr)) &&
            !std::memcmp(cpu.xmm,expected.xmm,sizeof(cpu.xmm)) &&
            !std::memcmp(cpu.ymm_hi,expected.ymm_hi,sizeof(cpu.ymm_hi)) &&
            memory.read<Word>(end-8) == data && !jit.counters().fallback) return;
        std::fprintf(stderr,"MMX failure in %s",&engine == &jit ? "jit" : "interpreter");
        for (auto byte : bytes) std::fprintf(stderr," %02x",byte);
        std::fprintf(stderr," mm0=%016llx expected=%016llx\n",cpu.x87.regs[0].significand,
                     expected.x87.regs[0].significand);
        throw std::runtime_error("MMX state, memory, or unsupported native lowering");
    }

    void run(const Bytes& bytes, const Cpu& input, Cpu expected, Word data = second, Word before = second) {
        memory.write(code,bytes.data(),bytes.size());
        expected.rip = code + bytes.size();
        for (auto engine : {&interp,&jit}) {
            memory.write(end-8,before);
            auto cpu = input;
            cpu.rip = code;
            engine->step(cpu,1);
            verify(cpu,expected,bytes,data,*engine);
        }
    }

    void fault(Cpu input, const Bytes& bytes, unsigned status, unsigned raised = 0) {
        // The valid ADD must commit RAX, flags and RIP. The XOR after the
        // fault would kill the ADD's flags if the fault boundary were lost.
        Bytes block{0x83,0xc0,1};
        block.insert(block.end(),bytes.begin(),bytes.end());
        block.insert(block.end(),{0x31,0xc0});
        memory.write(code,block.data(),block.size());
        memory.write(end-8,second);
        input.rip = code;
        input.gpr[Rax] = UINT64_MAX;
        auto expected = input;
        expected.gpr[Rax] = 0;
        expected.rflags = 0x57;
        expected.rip = code+3;
        expected.mxcsr |= raised;
        for (auto engine : {&interp,&jit}) {
            auto cpu = input;
            try {
                for (unsigned i = 0; i < 3; ++i) engine->step(cpu,3);
                throw std::runtime_error("expected MMX fault");
            } catch (const MemoryFault&) {
                check(!status,"MMX pending fault must take priority over memory access");
            } catch (const CpuFault& fault) {
                check(status && fault.code == status && fault.address == code+3,"MMX fault code or address");
            }
            verify(cpu,expected,bytes,second,*engine);
        }
    }
};

void transfers(Rig& p) {
    auto c = initial();
    p.run({0x0f,0x6e,0xc0},c,result(c,0,0xfacecafe)); // MOVD mm0,eax
    p.run({0x49,0x0f,0x6e,0xf8},c,result(c,7,c.gpr[R8])); // MOVQ mm7,r8
    p.run({0x0f,0x6f,0xf1},c,result(c,6,second));
    p.run({0x0f,0x7f,0xc1},c,result(c,1,first));
    p.run({0x0f,0x6f,0x01},c,result(c,0,second));
    p.run({0x0f,0x7f,0x01},c,active(c),first);
    p.run({0x0f,0xe7,0x01},c,active(c),first); // MOVNTQ
    p.run({0x0f,0x7e,0x01},c,active(c),(second & 0xffff'ffff'0000'0000) | unsigned(first));
    auto out = active(c);
    out.gpr[R8] = unsigned(first);
    p.run({0x41,0x0f,0x7e,0xc0},c,out);
    out.gpr[R8] = first;
    p.run({0x49,0x0f,0x7e,0xc0},c,out);
    p.run({0xf2,0x41,0x0f,0xd6,0xc0},c,result(c,0,0x8888'8888'8888'8888)); // MOVDQ2Q mm0,xmm8
    out = active(c);
    std::memset(out.xmm[8],0,16);
    std::memcpy(out.xmm[8],&first,8);
    p.run({0xf3,0x44,0x0f,0xd6,0xc0},c,out); // MOVQ2DQ xmm8,mm0
    out = c;
    out.x87.tags = 0xffff;
    p.run({0x0f,0x77},c,out); // EMMS
    c.gpr[Rcx] = end-4;
    p.run({0x0f,0x6e,0x01},c,result(c,0,second >> 32));
    p.fault(c,{0x0f,0x6f,0x01},0);
    p.fault(c,{0x0f,0x7f,0x01},0);
    c.x87.control &= ~1;
    c.x87.status |= 0x8081;
    p.fault(c,{0x0f,0x6f,0x01},0xc0000090);
    p.fault(c,{0x0f,0x6f,0xc1},0xc0000090);
    p.fault(c,{0x0f,0x77},0xc0000090);
}

void packed(Rig& p) {
    // Precomputed by splitting first and second into little-endian lanes
    // and evaluating the specified integer operations with unbounded ints.
    constexpr struct { Byte opcode; Word expected; } cases[]{
        {0x60,0x8901abffcd03efaa}, // PUNPCKLBW
        {0x61,0x89ab01ffcdef03aa}, // PUNPCKLWD
        {0x62,0x89abcdef01ff03aa}, // PUNPCKLDQ
        {0x63,0x7f7f8080807f7f7f}, // PACKSSWB
        {0x64,0x0000ff00ffffff00}, // PCMPGTB
        {0x65,0x0000ffffffffffff}, // PCMPGTW
        {0x66,0x00000000ffffffff}, // PCMPGTD
        {0x67,0xffff000000ffffff}, // PACKUSWB
        {0x68,0x12803410567f7802}, // PUNPCKHBW
        {0x69,0x1234801056787f02}, // PUNPCKHWD
        {0x6a,0x1234567880107f02}, // PUNPCKHDQ
        {0x6b,0x7fff800080007fff}, // PACKSSDW
        {0x74,0x0000000000000000}, // PCMPEQB
        {0x75,0x0000000000000000}, // PCMPEQW
        {0x76,0x0000000000000000}, // PCMPEQD
        {0xd4,0x9244d57a8baad199}, // PADDQ
        {0xd5,0x234034f0cc558db6}, // PMULLW
        {0xd8,0x6e00290000540000}, // PSUBUSB
        {0xd9,0x6ddc288a00000000}, // PSUBUSW
        {0xda,0x1210560201ab03aa}, // PMINUB
        {0xdb,0x0010560001ab01aa}, // PAND
        {0xdc,0x9244d57a8affd0ff}, // PADDUSB
        {0xdd,0x9244d57a8baad199}, // PADDUSW
        {0xde,0x80347f7889ffcdef}, // PMAXUB
        {0xdf,0x122400788800cc45}, // PANDN
        {0xe0,0x49226b3d45d568cd}, // PAVGB
        {0xe3,0x49226abd45d568cd}, // PAVGW
        {0xe4,0x091b2ae6011202f2}, // PMULHUW
        {0xe5,0xf6e72ae6ff13ff48}, // PMULHW
        {0xe8,0x80dc298a785436bb}, // PSUBSB
        {0xe9,0x8000288a785435bb}, // PSUBSW
        {0xea,0x8010567889abcdef}, // PMINSW
        {0xeb,0x92347f7a89ffcfef}, // POR
        {0xec,0x92447f7a8aaad099}, // PADDSB
        {0xed,0x92447fff8baad199}, // PADDSW
        {0xee,0x12347f0201ff03aa}, // PMAXSW
        {0xef,0x9224297a8854ce45}, // PXOR
        {0xf4,0x0112cfe87f918db6}, // PMULUDQ
        {0xf5,0x21cd5830fe5c5a0b}, // PMADDWD
        {0xf6,0x000000000000031c}, // PSADBW
        {0xf8,0x6edc298a785436bb}, // PSUBB
        {0xf9,0x6ddc288a785435bb}, // PSUBW
        {0xfa,0x6ddc288a785335bb}, // PSUBD
        {0xfb,0x6ddc2889785335bb}, // PSUBQ
        {0xfc,0x9244d57a8aaad099}, // PADDB
        {0xfd,0x9244d57a8baad199}, // PADDW
        {0xfe,0x9244d57a8baad199}, // PADDD
    };
    auto c = initial();
    for (const auto& test : cases) {
        const auto expected = result(c,0,test.expected);
        p.run({0x0f,test.opcode,0xc1},c,expected);
        p.run({0x0f,test.opcode,0x01},c,expected);
    }
    c.gpr[Rcx] = end-4;
    // Unpack-low instructions read m32, while unpack-high reads m64.
    p.run({0x0f,0x62,0x01},c,result(c,0,(second & 0xffff'ffff'0000'0000) | unsigned(first)));
    p.fault(c,{0x0f,0x6a,0x01},0);
    c.x87.regs[0].significand = 0x8000'8000'8000'8000;
    p.run({0x0f,0xf5,0xc0},c,result(c,0,0x8000'0000'8000'0000)); // PMADDWD unique wraparound
    p.run({0x0f,0x75,0xc0},c,result(c,0,UINT64_MAX));
}

Word shift_bits(unsigned width, unsigned mode, Word count) {
    // Independent bit selection avoids signed shifts or oversize shifts.
    Word out{};
    for (unsigned base = 0; base < 64; base += width) {
        for (Word lane = 0; lane < width; ++lane) {
            Word index;
            if (mode == 6) {
                if (count > lane) continue;
                index = lane - count;
            } else if (count >= width - lane) {
                if (mode == 2) continue;
                index = width-1;
            } else index = lane + count;
            out |= ((first >> (base + index)) & 1) << (base + lane);
        }
    }
    return out;
}

void shifts(Rig& p) {
    constexpr Word counts[]{0,1,7,15,16,17,31,32,33,63,64,65,127,128,255,256,1ull<<32,UINT64_MAX};
    for (unsigned group = 1; group <= 3; ++group) {
        for (unsigned mode : {2,4,6}) {
            if (group == 3 && mode == 4) continue;
            const Byte shared = (mode == 6 ? 0xf0 : mode == 4 ? 0xe0 : 0xd0) + group;
            for (auto count : counts) {
                auto c = initial();
                c.x87.regs[1].significand = count;
                auto expected = result(c,0,shift_bits(8u << group,mode,count));
                p.run({0x0f,shared,0xc1},c,expected);
                if (count <= 255)
                    p.run({0x0f,Byte(0x70+group),Byte(0xc0 + mode*8),Byte(count)},c,expected);
            }
            auto c = initial();
            p.run({0x0f,shared,0x01},c,result(c,0,shift_bits(8u << group,mode,second)));
        }
    }
}

void controls(Rig& p) {
    for (unsigned imm = 0; imm < 256; ++imm) {
        auto c = initial();
        const auto offset = 16 * (imm & 3);
        auto out = active(c);
        out.gpr[R8] = (second >> offset) & 0xffff;
        p.run({0x44,0x0f,0xc5,0xc1,Byte(imm)},c,out); // PEXTRW r8d,mm1,imm8
        const auto cleared = first & ~(Word{0xffff} << offset);
        p.run({0x41,0x0f,0xc4,0xc0,Byte(imm)},c,result(c,0,cleared | (Word{0xcafe} << offset)));
        c.gpr[Rcx] = end-2;
        p.run({0x0f,0xc4,0x01,Byte(imm)},c,result(c,0,cleared | (Word{0x1234} << offset)));
        Word shuffled{}, mask{}, bytes{};
        for (unsigned i = 0; i < 4; ++i)
            shuffled |= ((second >> (16*((imm >> (2*i)) & 3))) & 0xffff) << (16*i);
        p.run({0x0f,0x70,0xc1,Byte(imm)},c,result(c,0,shuffled));
        for (unsigned i = 0; i < 8; ++i) {
            const bool select = (imm >> i) & 1;
            mask |= Word(select ? 0x80 : 0x7f) << (8*i);
            bytes |= (select ? first : second) & (Word{0xff} << (8*i));
        }
        c.x87.regs[1].significand = mask;
        out = active(c);
        out.gpr[R8] = imm;
        p.run({0x44,0x0f,0xd7,0xc1},c,out); // PMOVMSKB
        p.run({0x0f,0xf7,0xc1},c,active(c),bytes); // MASKMOVQ
    }
    auto c = initial();
    c.gpr[Rdi] = end-1;
    c.x87.regs[1].significand = 0x80;
    p.run({0x0f,0xf7,0xc1},c,active(c),(second & 0x00ff'ffff'ffff'ffff) | (first << 56));
    c.x87.regs[1].significand |= 0x8000;
    p.fault(c,{0x0f,0xf7,0xc1},0);
    // PSLLDQ/PSRLDQ are XMM-only. The MOVQ crossover forms require registers.
    p.fault(c,{0x0f,0x73,0xd8,1},0xc000001d);
    p.fault(c,{0xf2,0x0f,0xd6,0x01},0xc000001d);
}

void supplemental(Rig& p) {
    constexpr struct { Byte opcode; Word expected; } cases[]{
        {0x00,0xff0210aa00000000}, // PSHUFB
        {0x01,0x68ac579aff1205a9}, // PHADDW
        {0x02,0x9be02467820f82ac}, // PHADDD
        {0x03,0x68ac8000ff1205a9}, // PHADDSW
        {0x04,0x0c402b9aaadef41d}, // PMADDUBSW
        {0x05,0x44444444fef201ab}, // PHSUBW
        {0x06,0x7777777781ee84a8}, // PHSUBD
        {0x07,0x444444447fff01ab}, // PHSUBSW
        {0x08,0x80107f02ff01fd56}, // PSIGNB
        {0x09,0x80107f02fe01fc56}, // PSIGNW
        {0x0a,0x80107f02fe00fc56}, // PSIGND
        {0x0b,0xedce55ccfe28fe91}, // PMULHRSW
        {0x1c,0x1234567877553311}, // PABSB
        {0x1d,0x1234567876553211}, // PABSW
        {0x1e,0x1234567876543211}, // PABSD
    };
    auto c = initial();
    for (const auto& test : cases) {
        const auto expected = result(c,0,test.expected);
        p.run({0x0f,0x38,test.opcode,0xc1},c,expected);
        p.run({0x0f,0x38,test.opcode,0x01},c,expected);
    }
    for (unsigned i = 0; i < 256; ++i) {
        Word expected{};
        if (!i) expected = second;
        else if (i < 8) expected = (second >> (8*i)) | (first << (64-8*i));
        else if (i < 16) expected = first >> (8*(i-8));
        p.run({0x0f,0x3a,0x0f,0xc1,Byte(i)},c,result(c,0,expected)); // PALIGNR
    }
    c.x87.regs[1].significand = 0x0f0e'0d0c'0b0a'0908;
    p.run({0x0f,0x38,0,0xc1},c,result(c,0,first)); // PSHUFB ignores bits 3..6
    c.x87.regs[0].significand = 0x8000'8000'8000'8000;
    p.run({0x0f,0x38,0x0b,0xc0},c,result(c,0,c.x87.regs[0].significand)); // PMULHRSW wraps
}

template<class T>
void pair(Cpu& c, T x, T y) {
    std::memcpy(c.xmm[8],&x,sizeof(T));
    std::memcpy(c.xmm[8]+sizeof(T),&y,sizeof(T));
}

void conversions(Rig& p) {
    constexpr Word ints = 0xfeff'ffff'0100'0001; // -(2^24 + 1), +(2^24 + 1)
    constexpr Word singles = 0xc020'0000'3fc0'0000; // 1.5, -2.5
    constexpr Word nearest[]{0xffff'fffe'0000'0002,0xffff'fffd'0000'0001,
                             0xffff'fffe'0000'0002,0xffff'fffe'0000'0001};
    for (unsigned rc = 0; rc < 4; ++rc) {
        auto c = initial();
        c.mxcsr |= rc << 13;
        c.x87.regs[1].significand = ints;
        auto out = active(c);
        pair(out,rc == 2 ? 16777218.f : 16777216.f,rc == 1 ? -16777218.f : -16777216.f);
        out.mxcsr |= 32;
        p.run({0x44,0x0f,0x2a,0xc1},c,out); // CVTPI2PS, preserve XMM8 high
        p.run({0x44,0x0f,0x2a,0x01},c,out,ints,ints);
        out = active(c);
        pair(out,16777217.,-16777217.);
        p.run({0x66,0x44,0x0f,0x2a,0xc1},c,out); // CVTPI2PD
        pair(c,1.5f,-2.5f);
        out = result(c,0,nearest[rc]);
        out.mxcsr |= 32;
        p.run({0x41,0x0f,0x2d,0xc0},c,out); // CVTPS2PI mm0,xmm8
        p.run({0x0f,0x2d,0x01},c,out,singles,singles); // CVTPS2PI m64 at page end
        out.x87.regs[0].significand = nearest[3];
        p.run({0x41,0x0f,0x2c,0xc0},c,out); // CVTTPS2PI
        pair(c,1.5,-2.5);
        c.gpr[Rcx] = end-16;
        p.memory.write(end-16,1.5);
        constexpr Word negative = 0xc004'0000'0000'0000; // -2.5
        out = result(c,0,nearest[rc]);
        out.mxcsr |= 32;
        p.run({0x66,0x41,0x0f,0x2d,0xc0},c,out); // CVTPD2PI
        p.run({0x66,0x0f,0x2d,0x01},c,out,negative,negative);
        out.x87.regs[0].significand = nearest[3];
        p.run({0x66,0x41,0x0f,0x2c,0xc0},c,out); // CVTTPD2PI
    }
    auto c = initial();
    pair(c,0x7f80'0001u,0x7f80'0000u); // signaling NaN and infinity
    auto out = result(c,0,0x8000'0000'8000'0000);
    out.mxcsr |= 1;
    p.run({0x41,0x0f,0x2d,0xc0},c,out);
    c.mxcsr &= ~0x80;
    p.fault(c,{0x41,0x0f,0x2d,0xc0},0xc0000090,1);
    c = initial();
    pair(c,2147483647.5,-2147483648.);
    out = result(c,0,0x8000'0000'8000'0000);
    out.mxcsr |= 1; // invalid suppresses precision for the overflowing lane
    p.run({0x66,0x41,0x0f,0x2d,0xc0},c,out);
    pair(c,0x0000'0001u,0x8000'0001u);
    out = result(c,0,0);
    out.mxcsr |= 32; // denormal input itself never raises DE on conversion to integer
    p.run({0x41,0x0f,0x2c,0xc0},c,out);
    c.mxcsr |= 64;
    p.run({0x41,0x0f,0x2c,0xc0},c,result(c,0,0));
    c.mxcsr &= ~0x1000;
    c.x87.regs[1].significand = ints;
    p.fault(c,{0x44,0x0f,0x2a,0xc1},0xc000008f,32);
    c.x87.control &= ~1;
    c.x87.status |= 0x8081;
    // The CVTPI2PD memory operand is explicitly exempt from MMX state
    // transitions and pending x87 exceptions (Intel SDM Vol. 2).
    out = c;
    pair(out,16777217.,-16777217.);
    p.run({0x66,0x44,0x0f,0x2a,0x01},c,out,ints,ints);
    p.fault(c,{0x66,0x44,0x0f,0x2a,0xc1},0xc0000090);
    p.fault(c,{0x44,0x0f,0x2a,0x01},0xc0000090);
    p.fault(initial(),{0x66,0x0f,0x2c,0x01},0xc0000005); // misaligned m128
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    Rig p;
    transfers(p);
    packed(p);
    shifts(p);
    controls(p);
    supplemental(p);
    conversions(p);
    const auto& counters = p.jit.counters();
    check(counters.jit_instructions && !counters.fallback,"MMX generated code did not execute");
    const auto ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
    std::printf("MMX known answers jit=%llu fallback=%llu code_bytes=%llu elapsed_ms=%.3f\n",
                counters.jit_instructions,counters.fallback,counters.code_bytes,ms);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"MMX test failed: %s\n",e.what());
    return 1;
}
