#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
using Vector = std::array<std::uint8_t,32>;
constexpr Va code = 0x10000, data = 0x20000, end = data+page_size;
constexpr unsigned ud = 0xc000001d, gp = 0xc0000005;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    Engine engine;
    Bytes current;
    unsigned cases{}, invalid{}, faults{};

    explicit Harness(Mode mode) : engine(memory,mode) {
        memory.map(code,page_size,Read|Write|Execute);
        memory.map(data,2*page_size,Read|Write);
    }

    void install(Bytes bytes) {
        current = std::move(bytes);
        memory.write(code,current.data(),current.size());
    }

    Cpu run(Cpu c, unsigned expected = 0) {
        c.rip = code;
        const auto start = engine.counters().instructions();
        unsigned status{};
        try { engine.step(c,1); }
        catch (const CpuFault& fault) {
            check(fault.address == code,"incorrect CPU fault address");
            status = fault.code;
        } catch (const MemoryFault& fault) {
            check(fault.address == end && fault.guard,"incorrect page fault address or guard status");
            status = fault.access;
        }
        check(status == expected && c.rip == (expected ? code : code+current.size()) &&
              engine.counters().instructions() == start+!expected,"unexpected status, RIP or retirement count");
        ++cases;
        invalid += expected == ud;
        faults += expected != 0;
        return c;
    }
};

// Intel SDM Vol. 2 register-only and memory-only encodings. A forbidden
// address form must signal #UD without touching the operand or consuming
// its guard, even when the operation has an immediate byte.
void bad_operands(Harness& h) {
    Cpu c;
    c.gpr[Rcx] = end;
    h.memory.protect(end,page_size,Read|Write|Guard);
    const auto tag = h.memory.generation(end);
    for (const Bytes& bytes : {
            Bytes{0x0f,0x50,0x01},Bytes{0x66,0x0f,0x50,0x01},     // MOVMSKPS/PD
            Bytes{0x66,0x0f,0xd7,0x01},Bytes{0x66,0x0f,0xc5,0x01,3}, // PMOVMSKB, PEXTRW
            Bytes{0x0f,0x13,0xc1},Bytes{0x0f,0x17,0xc1},           // MOVLPS/HPS stores
            Bytes{0x66,0x0f,0x13,0xc1},Bytes{0x66,0x0f,0x17,0xc1}, // MOVLPD/HPD stores
            Bytes{0x0f,0x2b,0xc1},Bytes{0x66,0x0f,0x2b,0xc1},     // MOVNTPS/PD
            Bytes{0x66,0x0f,0xe7,0xc1},Bytes{0xf2,0x0f,0xf0,0xc1}, // MOVNTDQ, LDDQU
            Bytes{0xc5,0xfc,0x50,0x01},Bytes{0xc5,0xfd,0xd7,0x01},
            Bytes{0xc5,0xfd,0xe7,0xc1},Bytes{0xc5,0xff,0xf0,0xc1}}) {
        h.install(bytes);
        h.run(c,ud);
    }
    // Table A-6, groups 12–14. Packed immediate shifts consume a
    // register, with a different set of valid suboperations per group.
    for (std::uint8_t op : {0x71,0x72,0x73}) for (unsigned group = 0; group < 8; ++group) {
        const auto legal = op == 0x73 ? 0xccu : 0x54u;
        for (auto prefix : {Bytes{0x66,0x0f},Bytes{0xc5,0xf9},Bytes{0xc5,0xfd}}) {
            prefix.insert(prefix.end(),{op,std::uint8_t((group<<3)|1),7});
            h.install(prefix);
            h.run(c,ud);
            prefix[prefix.size()-2] |= 0xc0;
            h.install(prefix);
            h.run(c,(legal & (1u<<group)) ? 0 : ud);
        }
    }
    check(h.memory.generation(end) == tag && (h.memory.rights(end)&Guard),"invalid operand consumed guard");
}

enum Encoding { Legacy, Vex128, Vex256 };
enum Property {
    Store = 1, Unaligned = 2, Aligned = 4, Immediate = 8, Merge = 16, VexOnly = 32, Wide = 64
};

struct Form {
    unsigned map, prefix, opcode, bytes128, bytes256, flags{};
};

// Reference forms use ModR/M.reg=10, [R9] and, where required, VEX.vvvv=13.
// Explicit byte counts are from the Intel operand tables, including the
// instructions whose source or destination is narrower than vector length.
Bytes encode(Form f, Encoding encoding, bool reg = false) {
    Bytes out;
    if (encoding == Legacy) {
        if (f.prefix) out.push_back(f.prefix);
        out.insert(out.end(),{std::uint8_t(f.flags & Wide ? 0x4d : 0x45),0x0f});
        if (f.map > 1) out.push_back(f.map == 2 ? 0x38 : 0x3a);
    } else {
        const unsigned pp = !f.prefix ? 0 : f.prefix == 0x66 ? 1 : f.prefix == 0xf3 ? 2 : 3;
        const unsigned vvvv = f.flags & Merge ? 13 : 0;
        const auto field = pp | ((15-vvvv)<<3) | (encoding == Vex256 ? 4 : 0) | (f.flags & Wide ? 128 : 0);
        out = {0xc4,std::uint8_t(0x40|f.map),std::uint8_t(field)};
    }
    out.push_back(f.opcode);
    out.push_back(reg ? 0xd1 : 0x11);
    if (f.flags & Immediate) out.push_back(1);
    return out;
}

void spans(Harness& h, Form f) {
    for (auto encoding : {Legacy,Vex128,Vex256}) {
        const unsigned width = encoding == Vex256 ? f.bytes256 : f.bytes128;
        if (!width || (encoding == Legacy && (f.flags & VexOnly))) continue;
        h.install(encode(f,encoding));
        const auto d = decode(h.memory,code);
        const auto& operand = f.flags & Store ? d.dst : d.src;
        check(d.op == Op::Simd && d.next == code+h.current.size() && operand.kind == Kind::Mem &&
              operand.mem.base == R9 && operand.width == 8*width,"wrong memory side, base or byte count");
        Cpu c;
        c.gpr[R9] = end-width;
        // Distinct exact positive binary32 values exercise both halves
        // of a YMM store and both qword selectors of MOVLPS/MOVHPS.
        constexpr std::array<float,8> singles{1,2,3,4,5,6,7,8};
        std::memcpy(c.xmm[10],singles.data(),16);
        std::memcpy(c.ymm_hi[10],singles.data()+4,16);
        h.memory.write(end-32,Vector{});
        h.memory.protect(end,page_size,Read|Write|Guard);
        h.run(c);
        // Direct data stores do not retag non-code pages. A load must leave
        // the zeroed bytes intact; the exact store bytes are checked below.
        check((h.memory.rights(end)&Guard) && ((f.flags&Store) || h.memory.read<Vector>(end-32) == Vector{}),
              "incorrect memory direction or overfetch");
        if (f.flags & Store) {
            Vector expected{};
            auto* out = expected.data()+32-width;
            if (f.map == 3 && f.opcode == 0x1d) {
                constexpr std::uint16_t halves[]{0x3c00,0x4000,0x4200,0x4400,0x4500,0x4600,0x4700,0x4800};
                std::memcpy(out,halves,width);
            } else {
                // PEXTR* and EXTRACTPS use index one in this sweep.
                const auto offset = f.map == 3 ? width : f.opcode == 0x17 ? 8u : 0u;
                std::memcpy(out,reinterpret_cast<const std::uint8_t*>(singles.data())+offset,width);
            }
            check(h.memory.read<Vector>(end-32) == expected,"incorrect SIMD store bytes");
        }
        // Advancing the same operand by one byte now requires the
        // protected page, except where mandatory alignment faults first.
        ++c.gpr[R9];
        const bool aligned = width >= 16 && ((f.flags & Aligned) ||
                             (encoding == Legacy && !(f.flags & Unaligned)));
        const auto tag = h.memory.generation(end-1);
        h.run(c,aligned ? gp : unsigned(f.flags & Store ? Write : Read));
        check(h.memory.generation(end-1) == tag && bool(h.memory.rights(end)&Guard) == aligned,
              "partial store or wrong alignment/guard priority");
    }
}

void scalar_registers(Harness& h) {
    // Intel MOVSX/MOVSXD specifies 63 /r r16,r/m16 with a 66 prefix.
    // Place exactly one word at the edge to distinguish m16 from m32.
    Cpu c;
    c.gpr[R10] = 0x0123456789abcdef;
    c.gpr[R9] = end-2;
    h.memory.write<std::uint16_t>(end-2,0x8001);
    h.memory.protect(end,page_size,Read|Write|Guard);
    h.install({0x66,0x45,0x63,0x11});
    check(h.run(c).gpr[R10] == 0x0123456789ab8001,"16-bit MOVSXD width");
    c.gpr[R9] = end-4;
    h.memory.write<std::uint32_t>(end-4,0x80000001);
    h.install({0x45,0x63,0x11});
    check(h.run(c).gpr[R10] == 0x80000001,"32-bit MOVSXD width");
    h.install({0x4d,0x63,0x11});
    check(h.run(c).gpr[R10] == 0xffffffff80000001 && (h.memory.rights(end)&Guard),"64-bit MOVSXD width");

    // MOVSS/MOVSD register forms use different destination fields for
    // opcodes 10 and 11. VEX takes the remaining XMM bytes from vvvv.
    for (auto encoding : {Legacy,Vex128}) for (unsigned prefix : {0xf3,0xf2}) {
        for (unsigned op : {0x10,0x11}) {
            const unsigned width = prefix == 0xf3 ? 4 : 8;
            const auto dest = op == 0x10 ? 10 : 9, source = op == 0x10 ? 9 : 10;
            std::fill_n(c.xmm[dest],16,0x11);
            std::fill_n(c.ymm_hi[dest],16,0x22);
            std::fill_n(c.xmm[source],16,0x33);
            std::fill_n(c.xmm[13],16,0x44);
            h.install(encode({1,prefix,op,width,0,Merge},encoding,true));
            const auto next = h.run(c);
            for (unsigned i = 0; i < 16; ++i)
                check(next.xmm[dest][i] == (i < width ? 0x33 : encoding == Legacy ? 0x11 : 0x44) &&
                      next.xmm[source][i] == 0x33 && next.xmm[13][i] == 0x44 &&
                      next.ymm_hi[dest][i] == (encoding == Legacy ? 0x22 : 0),"scalar merge or destination");
        }
    }
}

void vector_registers(Harness& h) {
    for (auto encoding : {Legacy,Vex128,Vex256}) {
        Cpu c;
        c.gpr[R10] = UINT64_MAX;
        const unsigned n = encoding == Vex256 ? 32 : 16;
        Vector source;
        for (unsigned i = 0; i < 32; ++i) {
            source[i] = std::uint8_t(i*43+29);
            (i < 16 ? c.xmm[9] : c.ymm_hi[9])[i&15] = source[i];
            (i < 16 ? c.xmm[10] : c.ymm_hi[10])[i&15] = 0xe7;
            (i < 16 ? c.xmm[13] : c.ymm_hi[13])[i&15] = 0x37;
        }
        // PMOVMSKB and MOVMSKPS/PD pack sign bits starting at bit 0.
        for (unsigned bytes : {1,4,8}) {
            const auto op = bytes == 1 ? 0xd7u : 0x50u, prefix = bytes == 4 ? 0u : 0x66u;
            h.install(encode({1,prefix,op,0,0},encoding,true));
            Va mask{};
            for (unsigned i = 0; i < n/bytes; ++i)
                if (source[(i+1)*bytes-1] & 0x80) mask |= Va{1} << i;
            check(h.run(c).gpr[R10] == mask,"sign bit extraction, lane order or zero extension");
        }
        h.install(encode({1,0x66,0xfc,16,32,Merge},encoding,true));
        const auto sum = h.run(c);
        for (unsigned i = 0; i < 32; ++i) {
            const auto byte = (i < 16 ? sum.xmm[10] : sum.ymm_hi[10])[i&15];
            const unsigned expected = i < n ? (source[i]+(encoding == Legacy ? 0xe7 : 0x37)) & 255 :
                                      encoding == Legacy ? 0xe7 : 0;
            check(byte == expected,"PADDB merge, modulo sum or upper half");
        }
    }
}

void operand_sizes(Harness& h) {
    // Scalar, packed and non-temporal transfers.
    for (unsigned prefix : {0,0x66}) {
        spans(h,{1,prefix,0x10,16,32,Unaligned});
        spans(h,{1,prefix,0x11,16,32,Unaligned|Store});
        spans(h,{1,prefix,0x28,16,32,Aligned});
        spans(h,{1,prefix,0x29,16,32,Aligned|Store});
        spans(h,{1,prefix,0x2b,16,32,Aligned|Store});
        for (unsigned op : {0x12,0x16}) spans(h,{1,prefix,op,8,0,Merge});
        for (unsigned op : {0x13,0x17}) spans(h,{1,prefix,op,8,0,Store});
        for (unsigned op : {0x14,0x15,0x54,0x55,0x56,0x57,0x58,0x59,0x5c,0x5d,0x5e,0x5f})
            spans(h,{1,prefix,op,16,32,Merge});
        spans(h,{1,prefix,0x51,16,32});
        spans(h,{1,prefix,0xc6,16,32,Merge|Immediate});
    }
    for (unsigned prefix : {0xf3,0xf2}) {
        const unsigned width = prefix == 0xf3 ? 4 : 8;
        spans(h,{1,prefix,0x10,width,0});
        spans(h,{1,prefix,0x11,width,0,Store});
        for (unsigned op : {0x51,0x58,0x59,0x5a,0x5c,0x5d,0x5e,0x5f})
            spans(h,{1,prefix,op,width,0,Merge});
        for (unsigned op : {0x2c,0x2d}) spans(h,{1,prefix,op,width,0,Wide});
    }
    // SSE2 packed integer operations, shared-count shifts and conversions.
    for (unsigned op : {0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,
                        0x74,0x75,0x76,0xd4,0xd5,0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,0xe0,
                        0xe3,0xe4,0xe5,0xe8,0xe9,0xea,0xeb,0xec,0xed,0xee,0xef,0xf4,0xf5,0xf6,
                        0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe}) spans(h,{1,0x66,op,16,32,Merge});
    for (unsigned op : {0xd1,0xd2,0xd3,0xe1,0xe2,0xf1,0xf2,0xf3}) spans(h,{1,0x66,op,16,16,Merge});
    for (const Form f : {
            Form{1,0x66,0x6f,16,32,Aligned},Form{1,0x66,0x7f,16,32,Aligned|Store},
            Form{1,0xf3,0x6f,16,32,Unaligned},Form{1,0xf3,0x7f,16,32,Unaligned|Store},
            Form{1,0x66,0xe7,16,32,Aligned|Store},Form{1,0xf2,0xf0,16,32,Unaligned},
            Form{1,0,0x5a,8,16},Form{1,0x66,0x5a,16,32},Form{1,0xf3,0xe6,8,16},
            Form{1,0xf2,0xe6,16,32},Form{1,0x66,0xe6,16,32},Form{1,0x66,0xc4,2,0,Merge|Immediate},
            Form{2,0x66,0x2a,16,32,Aligned},Form{2,0x66,0x13,8,16,VexOnly},
            Form{3,0x66,0x1d,8,16,VexOnly|Immediate|Store}}) spans(h,f);
    // SSSE3, SSE4.1/4.2, AVX and AVX2.
    for (unsigned op : {0,1,2,3,4,5,6,7,8,9,10,11,0x28,0x29,0x2b,0x37,0x38,0x39,0x3a,0x3b,
                        0x3c,0x3d,0x3e,0x3f,0x40}) spans(h,{2,0x66,op,16,32,Merge});
    for (unsigned base : {0x20,0x30}) {
        constexpr unsigned source_bytes[]{8,4,2,8,4,8};
        for (unsigned i = 0; i < 6; ++i) spans(h,{2,0x66,base+i,source_bytes[i],2*source_bytes[i]});
    }
    for (unsigned op : {0x60,0x61,0x62,0x63}) spans(h,{3,0x66,op,16,0,Unaligned|Immediate});
    for (unsigned op : {0x45,0x46,0x47}) spans(h,{2,0x66,op,16,32,Merge|VexOnly});
    for (unsigned op : {0x18,0x58}) spans(h,{2,0x66,op,4,4,VexOnly});
    for (unsigned op : {0x1a,0x5a}) spans(h,{2,0x66,op,0,16,VexOnly});
    for (unsigned op : {0x78,0x79}) spans(h,{2,0x66,op,op-0x77,op-0x77,VexOnly});
    for (unsigned op : {0x14,0x15,0x16,0x17}) {
        const unsigned bytes = op == 0x17 ? 4 : 1u << (op-0x14);
        spans(h,{3,0x66,op,bytes,0,Immediate|Store});
    }
    for (unsigned op : {0x98,0xa8,0xb8}) {
        spans(h,{2,0x66,op,16,32,Merge|VexOnly});
        spans(h,{2,0x66,op+1,4,0,Merge|VexOnly});
        spans(h,{2,0x66,op+1,8,0,Merge|VexOnly|Wide});
    }
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    for (auto mode : {Mode::Interpreter,Mode::Jit}) {
        Harness h(mode);
        try {
            scalar_registers(h);
            vector_registers(h);
            bad_operands(h);
            operand_sizes(h);
        } catch (...) {
            std::fprintf(stderr,"encoding");
            for (auto byte : h.current) std::fprintf(stderr," %02x",byte);
            std::fprintf(stderr,"\n");
            throw;
        }
        const auto& stats = h.engine.counters();
        check(!stats.fallback && (mode == Mode::Interpreter ||
              (!stats.interpreted && stats.jit_blocks == h.cases)),"encoding silently interpreted");
        if (mode == Mode::Jit)
            std::printf("encoding cases=%u invalid=%u faults=%u jit=%llu bytes=%llu fallback=0 %.3f ms\n",
                        h.cases,h.invalid,h.faults,stats.jit_instructions,stats.code_bytes,
                        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"encoding suite: %s\n",e.what());
    return 1;
}
