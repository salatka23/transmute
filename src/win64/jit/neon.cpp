#include "win64/jit/neon.hpp"

#include "win64/jit/a64.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/chain.hpp"
#include "win64/jit/regs.hpp"
#include "win64/x64/simd.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace transmute::win64::jit {
namespace {

using U = std::uint32_t;
using Code = a64::Code;
constexpr U store_access = 0x80, aligned_access = 0x40, load_mxcsr = 0x100;
constexpr U masked_access = 0x200, wide_mask = 0x400, byte_mask = 0x800, mask_shift = 16;
constexpr U scratch = offsetof(Frame, vector_scratch);
constexpr U vector_at(unsigned reg, unsigned half) {
    return (half == 0 ? offsetof(Cpu,xmm) : offsetof(Cpu,ymm_hi)) + 16 * reg;
}

void load_vector(Code& a, U v, U base, U offset, U bits = 128) {
    if (a.vectors && a.vectors->load(v, base, offset)) return;
    if (bits == 8) a.mem(0x3d400000, v, base, offset, 1);
    else if (bits == 16) a.mem(0x7d400000, v, base, offset, 2);
    else if (bits == 32) a.mem(0xbd400000, v, base, offset, 4);
    else if (bits == 64) a.mem(0xfd400000, v, base, offset, 8);
    else a.mem(0x3dc00000, v, base, offset, 16);
}

void store_vector(Code& a, U v, U base, U offset, U bits = 128) {
    if (a.vectors && a.vectors->store(v, base, offset)) return;
    if (bits == 8) a.mem(0x3d000000, v, base, offset, 1);
    else if (bits == 16) a.mem(0x7d000000, v, base, offset, 2);
    else if (bits == 32) a.mem(0xbd000000, v, base, offset, 4);
    else if (bits == 64) a.mem(0xfd000000, v, base, offset, 8);
    else a.mem(0x3d800000, v, base, offset, 16);
}

// Guest GPR operands are in their pins, except R10..R15.
void load_gpr(Code& a, U v, U cpu, U guest, U bits) {
    if (regs::pinned(guest)) a.fmov_to_vector(v, regs::pin(guest), bits == 64);
    else load_vector(a, v, cpu, offsetof(Cpu,gpr) + 8*guest, bits);
}
void store_gpr(Code& a, U rs, U cpu, U guest) {
    if (regs::pinned(guest)) a.mov(regs::pin(guest), rs);
    else a.store(rs, cpu, offsetof(Cpu,gpr) + 8*guest);
}

// Each half of a 256-bit operation uses v0 = first source, v1 = second
// source, v2 = scratch. The selected encodings all write v0 directly.
U binary_word(const Decoded& d) {
    if (d.simd_map == 2) {
        switch (d.variant) {
        case 0x6601: return 0x4e61bc00; // ADDP .8H
        case 0x6602: return 0x4ea1bc00; // ADDP .4S
        case 0x661c: return 0x4e20b820; // ABS .16B
        case 0x661d: return 0x4e60b820;
        case 0x661e: return 0x4ea0b820;
        case 0x662a: return 0x4ea11c20; // MOV v0,v1 (MOVNTDQA)
        case 0x6629: return 0x6ee18c00; // CMEQ .2D
        case 0x6637: return 0x4ee13400; // CMGT .2D
        case 0x6638: return 0x4e216c00; // SMIN .16B
        case 0x6639: return 0x4ea16c00;
        case 0x663a: return 0x6e616c00; // UMIN .8H
        case 0x663b: return 0x6ea16c00;
        case 0x663c: return 0x4e216400; // SMAX .16B
        case 0x663d: return 0x4ea16400;
        case 0x663e: return 0x6e616400; // UMAX .8H
        case 0x663f: return 0x6ea16400;
        case 0x6640: return 0x4ea19c00; // MUL .4S
        default: return 0;
        }
    }
    if (d.simd_map != 1) return 0;
    const auto size = (d.variant & 3u) << 22;
    switch (d.variant) {
    case 0x0054: case 0x6654: case 0x66db: return 0x4e211c00; // AND
    case 0x0055: case 0x6655: case 0x66df: return 0x4e601c20; // BIC v0,v1,v0
    case 0x0056: case 0x6656: case 0x66eb: return 0x4ea11c00; // ORR
    case 0x0057: case 0x6657: case 0x66ef: return 0x6e211c00; // EOR
    case 0x66fc: case 0x66fd: case 0x66fe: return 0x4e218400 | size; // ADD
    case 0x66d4: return 0x4ee18400;
    case 0x66f8: case 0x66f9: case 0x66fa: case 0x66fb: return 0x6e218400 | size; // SUB
    case 0x6674: case 0x6675: case 0x6676: return 0x6e218c00 | size; // CMEQ
    case 0x6664: case 0x6665: case 0x6666: return 0x4e213400 | size; // CMGT
    case 0x6660: case 0x6661: case 0x6662: return 0x4e013800 | size; // ZIP1
    case 0x6668: case 0x6669: case 0x666a: return 0x4e017800 | size; // ZIP2
    case 0x666c: case 0x6614: return 0x4ec13800;
    case 0x666d: case 0x6615: return 0x4ec17800;
    case 0x0014: return 0x4e813800;
    case 0x0015: return 0x4e817800;
    case 0xf212: return 0x4e080420; // DUP v0.2D,v1.D[0]
    case 0xf312: return 0x4e812820; // TRN1 v0.4S,v1.4S,v1.4S
    case 0xf316: return 0x4e816820; // TRN2
    case 0x66d5: return 0x4e619c00; // MUL .8H
    case 0x66da: return 0x6e216c00; // UMIN .16B
    case 0x66de: return 0x6e216400; // UMAX .16B
    case 0x66ea: return 0x4e616c00; // SMIN .8H
    case 0x66ee: return 0x4e616400; // SMAX .8H
    case 0x66e0: return 0x6e211400; // URHADD
    case 0x66e3: return 0x6e611400;
    case 0x66dc: case 0x66dd: return 0x6e210c00 | size; // UQADD
    case 0x66d8: case 0x66d9: return 0x6e212c00 | size; // UQSUB
    case 0x66ec: case 0x66ed: return 0x4e210c00 | size; // SQADD
    case 0x66e8: case 0x66e9: return 0x4e212c00 | size; // SQSUB
    default: return 0;
    }
}

bool saturating(const Decoded& d) {
    if (d.simd_map == 2) return d.variant == 0x6603 || d.variant == 0x6604 ||
        d.variant == 0x6607 || d.variant == 0x662b;
    if (d.simd_map != 1) return false;
    switch (d.variant) {
    case 0x6663: case 0x6667: case 0x666b: case 0x66dc: case 0x66dd: case 0x66d8:
    case 0x66d9: case 0x66ec: case 0x66ed: case 0x66e8: case 0x66e9: return true;
    default: return false;
    }
}

void shift(Code& a, const Decoded& d) {
    const auto amount = static_cast<unsigned>(d.aux.imm);
    const auto bits = 16u << (d.variant - 0x6671);
    if (!amount) return a.emit(0x4ea11c20); // MOV v0,v1
    if (d.cc == 3 || d.cc == 7) {
        if (amount >= 16) return a.emit(0x6f00e400); // zero
        a.emit(0x6f00e402); // MOVI v2.2D,#0
        if (d.cc == 3) a.emit(0x6e020020 | (amount << 11)); // EXT v0,v1,v2,#n
        else a.emit(0x6e010040 | ((16 - amount) << 11)); // EXT v0,v2,v1,#(16-n)
    } else if (d.cc == 4) {
        a.emit(0x4f000420 | ((2*bits - std::min(amount,bits)) << 16)); // SSHR
    } else if (amount >= bits) {
        a.emit(0x6f00e400);
    } else if (d.cc == 6) {
        a.emit(0x4f005420 | ((bits + amount) << 16)); // SHL
    } else {
        a.emit(0x6f000420 | ((2*bits - amount) << 16)); // USHR
    }
}

using ByteVector = std::array<std::uint8_t,16>;

void byte_literal(Code& a, U dst, const ByteVector& values) {
    if (std::ranges::all_of(values,[&](auto v) { return v == values[0]; }))
        return a.emit(0x4f00e400 | (values[0] >> 5 << 16) | ((values[0] & 31u) << 5) | dst); // MOVI
    if (a.vectors) return a.vectors->constant(dst,values);
    const auto halves = std::bit_cast<std::array<std::uint64_t,2>>(values);
    a.imm(9,halves[0]);
    a.emit(0x9e670120 | dst); // FMOV Dd,x9
    if (halves[0] != halves[1]) a.imm(9,halves[1]);
    a.emit(0x4e181d20 | dst); // INS Vd.D[1],x9
}

// The instruction that takes byte i of v`rd` from byte p[i] of v0 (0..15) and
// v1 (16..31), or zero if one is not enough.
U arrangement(U rd, const ByteVector& p) {
    const auto matches = [&p](auto from) {
        for (U i = 0; i < 16; ++i) if (p[i] != from(i)) return false;
        return true;
    };
    const U first = p[0] & 16u, second = p[15] & 16u, at = p[0] & 15u;
    const U one = rd | (first << 1), both = one | (second << 12); // Rn and Rm
    if (matches([=](U i) { return first + i; })) return 0x4ea01c00 | one | (first << 12); // MOV
    if (at && matches([=](U i) { return i + at < 16 ? first + at + i : second + i + at - 16; }))
        return 0x6e000000 | both | (at << 11); // EXT
    for (U size = 4; size-- > 0;) {
        const U bytes = 1u << size, lanes = 16u >> size;
        const auto lanewise = [&](auto lane) { // lane(i) is an index in `first`, or in `second` from 16 on
            return matches([&](U i) {
                const U from = lane(i >> size);
                return (from < 16 ? first + (from << size) : second + ((from - 16) << size)) + (i & (bytes - 1));
            });
        };
        const U word = both | (size << 22);
        if (!(at & (bytes - 1)) && lanewise([=](U) { return at >> size; }))
            return 0x4e000400 | one | ((2 * (at >> size) + 1) << (16 + size)); // DUP
        for (const U odd : {0u,1u}) {
            const U high = odd << 14;
            if (lanewise([=](U i) { return i / 2 + odd * (lanes / 2) + (i & 1) * 16; })) return 0x4e003800 | word | high; // ZIP
            if (lanewise([=](U i) { return i < lanes / 2 ? 2 * i + odd : 2 * i - lanes + odd + 16; }))
                return 0x4e001800 | word | high; // UZP
            if (lanewise([=](U i) { return (i & ~1u) + odd + (i & 1) * 16; })) return 0x4e002800 | word | high; // TRN
        }
        for (const U group : {8u,4u,2u})
            if (bytes < group && lanewise([=](U i) { return i ^ (group / bytes - 1); }))
                return (group == 4 ? 0x6e200800u : group == 8 ? 0x4e200800u : 0x4e201800u) | one | (size << 22); // REV
        if (rd) continue;
        U changed = lanes, count = 0;
        for (U i = 0; i < lanes; ++i) if (p[i << size] != i << size) changed = i, ++count;
        if (count != 1) continue;
        const U from = p[changed << size];
        if (!(from & (bytes - 1)) && matches([=](U i) { return (i >> size) == changed ? from + (i & (bytes - 1)) : i; }))
            return 0x6e000400 | ((from & 16) << 1) | ((2 * changed + 1) << (16 + size)) | ((from & 15) << 11); // INS
    }
    return 0;
}

// Changes v2.
void arrange(Code& a, U rd, ByteVector p) {
    if (const U word = arrangement(rd,p)) return a.emit(word);
    const bool first = std::ranges::all_of(p,[](auto i) { return i < 16; });
    const bool second = std::ranges::all_of(p,[](auto i) { return i >= 16; });
    if (second) for (auto& i : p) i -= 16;
    byte_literal(a,2,p);
    a.emit((first || second ? 0x4e020000u : 0x4e022000u) | (second ? 1u << 5 : 0u) | rd); // TBL of v0, v1 or both
}

void blend(Code& a, const Decoded& d, U cpu, U half, U width) {
    if (d.simd_map == 2 || d.variant >= 0x664a) {
        const auto mask = d.vex ? d.aux.imm >> 4 : 0;
        load_vector(a,2,cpu,vector_at(mask,half));
        a.emit(0x4f000442 | ((8*width+1) << 16)); // SSHR to replicate each sign bit.
    } else {
        ByteVector mask, from;
        for (unsigned i = 0; i < 16; ++i) {
            const auto lane = (16*half+i) / width;
            mask[i] = d.aux.imm & (1u << (lane & 7)) ? 255 : 0;
            from[i] = static_cast<std::uint8_t>(i + (mask[i] & 16));
        }
        if (const U word = arrangement(0,from)) return a.emit(word);
        byte_literal(a,2,mask);
    }
    a.emit(0x6ea21c20); // BIT v0.16B,v1.16B,v2.16B
}

void zero_ymm_hi(Code& a, U cpu, unsigned reg, std::uint16_t& ymm_hi_zero) {
    const auto bit = static_cast<std::uint16_t>(1u << reg);
    if (ymm_hi_zero & bit) return;
    a.emit(0x6f00e400); // MOVI v0.2D,#0
    store_vector(a, 0, cpu, vector_at(reg, 1));
    ymm_hi_zero |= bit;
}

void permute(Code& a, const Decoded& d, U cpu, U frame, std::uint16_t& ymm_hi_zero) {
    const U op = d.variant & 255;
    const auto& src = d.src;
    const auto input = [&](U v, U half) {
        if (src.kind == Kind::Mem) load_vector(a,v,frame,scratch + 16*half);
        else load_vector(a,v,cpu,vector_at(src.reg,half));
    };
    if (d.simd_map == 3 && (op == 6 || op == 0x46)) {
        // Select both halves before overwriting either aliased source.
        for (U half = 0; half < 2; ++half) {
            const U control = d.aux.imm >> (4*half);
            if (control & 8) a.emit(0x6f00e400 | half); // MOVI zero
            else if (control & 2) input(half,control & 1);
            else load_vector(a,half,cpu,vector_at(d.vvvv,control & 1));
        }
        for (U half = 0; half < 2; ++half) store_vector(a,half,cpu,vector_at(d.dst.reg,half));
        ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << d.dst.reg);
        return;
    }
    const bool full = d.simd_map == 2 ? op == 0x16 || op == 0x36 : op < 2;
    const U width = d.simd_map == 2 ? (op == 0x0d ? 8 : 4) : (op == 4 ? 4 : 8);
    if (full) {
        input(0,0);
        input(1,1);
    }
    for (U half = 0; half < d.vector_bits / 128u; ++half) {
        if (d.simd_map == 2) {
            if (full) load_vector(a,2,cpu,vector_at(d.vvvv,half));
            else {
                load_vector(a,0,cpu,vector_at(d.vvvv,half));
                input(2,half);
            }
            // Replicate the low control byte, reduce to a dword index,
            // then add 0..3 (or 0..7) to form a byte-wise table lookup.
            ByteVector lanes, offsets;
            for (U i = 0; i < 16; ++i) {
                lanes[i] = (i / width)*width;
                offsets[i] = i % width;
            }
            byte_literal(a,3,lanes);
            a.emit(0x4e030042); // TBL v2.16B,{v2.16B},v3.16B
            a.emit(0x4f00e403 | ((full ? 7 : width == 8 ? 2 : 3) << 5)); // MOVI mask
            a.emit(0x4e231c42); // AND v2,v2,v3
            a.emit(0x4f0a5442); // SHL v2.16B,v2.16B,#2
            byte_literal(a,3,offsets);
            a.emit(0x4e238442); // ADD v2,v2,v3
        } else {
            if (!full) input(0,half);
            ByteVector selectors;
            for (U i = 0; i < 16; ++i) {
                const U lane = i / width;
                const U shift = full ? 4*half + 2*lane : width == 8 ? 2*half + lane : 2*lane;
                const U index = (d.aux.imm >> shift) & (full || width == 4 ? 3 : 1);
                selectors[i] = width*index + i % width;
            }
            arrange(a,2,selectors);
        }
        if (d.simd_map == 2) a.emit(full ? 0x4e022002 : 0x4e020002); // TBL v2,{v0[,v1]},v2
        store_vector(a,2,cpu,vector_at(d.dst.reg,half));
    }
    if (d.vector_bits == 128) zero_ymm_hi(a, cpu, d.dst.reg, ymm_hi_zero);
    else ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << d.dst.reg);
}

void shuffle(Code& a, const Decoded& d, U half) {
    // SHUFPD selects two bits of the immediate per 128-bit half.
    std::array<std::uint8_t,16> positions;
    const auto imm = static_cast<unsigned>(d.aux.imm);
    for (unsigned i = 0; i < 16; ++i) {
        if (d.variant == 0x66c6) {
            positions[i] = (i >= 8 ? 16 : 0) + 8*((imm >> (2*half + i/8)) & 1) + i%8;
        } else if (d.variant == 0xf270 || d.variant == 0xf370) {
            const bool select = (i >= 8) == (d.variant == 0xf370);
            const auto mapped = (i & 8) + 2*((imm >> (2*((i/2) & 3))) & 3) + i%2;
            positions[i] = 16 + (select ? mapped : i);
        } else {
            const unsigned base = d.variant == 0x00c6 && i < 8 ? 0 : 16;
            positions[i] = base + 4*((imm >> (2*(i/4))) & 3) + i%4;
        }
    }
    arrange(a,0,positions);
}

void movemask(Code& a, unsigned half, U out = 12) {
    // Zero-constant sign-bit reduction: USHR isolates each byte sign bit at bit 0,
    // then three USRA steps pack bits 0..7 into byte 0 and bits 8..15 into byte 8
    // with zero bit overlap or carry propagation.
    a.emit(0x6f090420); // USHR v0.16B,v1.16B,#7
    a.emit(0x6f191400); // USRA v0.8H,v0.8H,#7
    a.emit(0x6f321400); // USRA v0.4S,v0.4S,#14
    a.emit(0x6f641400); // USRA v0.2D,v0.2D,#28
    a.emit(0x6e034400); // INS  v0.B[1],v0.B[8]
    if (half == 0) a.emit(0x0e023c00 | out); // UMOV w12,v0.H[0]
    else {
        a.emit(0x0e023c09); // UMOV w9,v0.H[0]
        a.rr(0xaa000000 | (16 << 10),out,out,9); // ORR
    }
}
// The masks of v1 and v3 together. Pairwise additions gather the bits.
void movemask_wide(Code& a, U out, bool compared) {
    byte_literal(a,2,{1,2,4,8,16,32,64,128,1,2,4,8,16,32,64,128});
    if (!compared) { // CMEQ and CMGT have already replicated the sign bit.
        a.emit(0x4e20a821); // CMLT v1.16B,v1.16B,#0
        a.emit(0x4e20a863);
    }
    a.emit(0x4e221c21); // AND v1.16B,v1.16B,v2.16B
    a.emit(0x4e221c63);
    a.emit(0x4e23bc20); // ADDP v0.16B,v1.16B,v3.16B
    a.emit(0x4e20bc00);
    a.emit(0x4e20bc00);
    a.fmov_from_vector(out,0,false);
}

bool packed_strings(const Decoded& d) {
    return d.simd_map == 3 && d.variant >= 0x6660 && d.variant <= 0x6663;
}

// Keep the pattern and text in v4/v5, lengths in x13/x14 and validity
// masks in v6/v7. x11 is the capacity in elements. Explicit lengths use
// unsigned magnitudes so even INT_MIN clamps to a full vector.
void string_lengths(Code& a, const Decoded& d, [[maybe_unused]] U cpu, bool words) {
    a.imm(11,words ? 8 : 16);
    for (U i = 0; i < 2; ++i) {
        const U length = 13 + i;
        if (d.variant & 2) {
            a.emit((words ? 0x4e609801 : 0x4e209801) | ((4+i) << 5)); // CMEQ v1,v4/5,#0
            movemask(a,0);
            a.imm(9,0x10000); // sentinel at byte 16 for an unterminated string
            a.rr(0x2a000000,12,12,9);
            a.emit(0xdac00189); // RBIT x9,x12
            a.emit(0xdac01120 | length); // CLZ
            if (words) a.extract(length,length,5,1);
        } else {
            a.mov(length,regs::pin(i ? Rdx : Rax));
            if (!d.rex_w) a.extract(length,length,32,0,true);
            a.emit(0xf100001f | (length << 5)); // CMP length,#0
            a.emit(0xda805400 | (length << 16) | (length << 5) | length); // CNEG length,length,MI
            a.rr(0x6b000000,Code::zr,length,11);
            a.emit(0x9a8b3000 | (length << 5) | length); // CSEL length,length,x11,LO
        }
    }
    a.imm(9,words ? 0x0003000200010000ULL : 0x0706050403020100ULL);
    a.imm(10,words ? 0x0007000600050004ULL : 0x0f0e0d0c0b0a0908ULL);
    a.emit(0x9e670123); // FMOV d3,x9
    a.emit(0x4e181d43); // MOV v3.D[1],x10
    a.emit(words ? 0x4e020da6 : 0x4e010da6); // DUP v6,w13
    a.emit(words ? 0x4e020dc7 : 0x4e010dc7); // DUP v7,w14
    const U size = words ? 1u << 22 : 0;
    a.emit(0x6e2334c6 | size); // CMHI v6,v6,v3
    a.emit(0x6e2334e7 | size);
}

void string_matches(Code& a, U control) {
    const bool words = control & 1;
    const auto kind = (control >> 2) & 3;
    const U size = words ? 1u << 22 : 0;
    const U step = (words ? 2u : 1u) << 11;
    if (kind == 2) { // equal each, including pairs of invalid elements
        a.emit(0x6e258c81 | size); // CMEQ v1,v4,v5
        a.emit(0x4ea71cc0); // ORR v0,v6,v7
        a.emit(0x6e205800); // MVN
        a.emit(0x4e261c21); // AND v1,v1,v6
        a.emit(0x4e271c21); // AND v1,v1,v7
        a.emit(0x4ea01c21); // ORR v1,v1,v0
    } else {
        const bool ranges = kind == 1, ordered = kind == 3;
        if (ranges) a.extract(9,13,4,1); // count of complete endpoint pairs
        else a.mov(9,13);
        if (ordered) {
            a.emit(0x4f07e7e1); // all possible start positions initially match
            a.emit(0x4f07e7e2);
            a.emit(0x4f00e403); // v3 tracks lanes shifted past the end
            a.emit(0x4ea71ce6); // MOV v6,v7
        } else a.emit(0x4f00e401);
        const auto empty = a.mark();
        a.emit(0xb4000009);
        const auto loop = a.mark();
        a.emit(words ? 0x4e020480 : 0x4e010480); // DUP v0,v4[0]
        if (ranges) {
            const U sign = control & 2 ? 0 : 1u << 29;
            a.emit(words ? 0x4e060482 : 0x4e030482); // DUP v2,v4[1]
            a.emit(0x4e203ca0 | sign | size); // CMGE/CMHS v0,v5,v0
            a.emit(0x4e253c42 | sign | size); // CMGE/CMHS v2,v2,v5
            a.emit(0x4e221c00); // AND v0,v0,v2
        } else a.emit(0x6e258c00 | size); // CMEQ v0,v0,v5
        if (ordered) {
            a.emit(0x4e261c00); // AND with valid text positions
            a.emit(0x4ea31c00); // ORR in positions past the physical vector end
            a.emit(0x4e201c21); // AND into match accumulator
            a.emit(0x6e0500a5 | step); // EXT v5,v5,v5
            a.emit(0x6e0600c6 | step); // EXT v6,v6,v6
            a.emit(0x6e020063 | step); // EXT v3,v3,v2
        } else a.emit(0x4ea01c21); // ORR into match accumulator
        a.emit(0x6e040084 | (ranges ? 2*step : step)); // advance pattern
        a.offset(9,9,-1);
        const auto repeat = a.mark();
        a.emit(0xb5000009);
        a.fix19(repeat,loop);
        a.fix19(empty,a.mark());
        if (!ordered) a.emit(0x4e271c21); // AND v1,v1,v7
    }
    if (control & 16) a.emit(control & 32 ? 0x6e271c21 : 0x6e205821); // EOR valid or MVN all
}

void string_comparison(Code& a, const Decoded& d, U cpu, U frame, std::uint16_t& ymm_hi_zero) {
    const auto control = static_cast<U>(d.aux.imm);
    const bool words = control & 1, index = d.variant & 1;
    load_vector(a,4,cpu,vector_at(d.dst.reg,0));
    if (d.src.kind == Kind::Mem) load_vector(a,5,frame,scratch);
    else load_vector(a,5,cpu,vector_at(d.src.reg,0));
    string_lengths(a,d,cpu,words);
    string_matches(a,control);
    if (!index && (control & 64)) store_vector(a,1,cpu,vector_at(0,0));
    if (words) a.emit(0x0e212821); // XTN v1.8B,v1.8H
    movemask(a,0);

    a.load(9,cpu,offsetof(Cpu,rflags));
    a.imm(10,0x8d5);
    a.rr(0x0a200000,9,9,10);
    a.insert(9,12,1,11); // OF = first bit of the final mask
    for (U i = 0; i < 2; ++i) {
        a.rr(0x6b000000,Code::zr,13+i,11); // compare length to capacity
        a.emit(0x9a9f27ea); // CSET x10,LO
        a.insert(9,10,1,7-i); // SF for pattern, ZF for text
    }
    a.emit(0xf100019f); // CMP x12,#0
    a.emit(0x9a9f07ea); // CSET x10,NE
    a.insert(9,10,1,0); // CF = any bit set
    a.store(9,cpu,offsetof(Cpu,rflags));
    if (index) {
        if (control & 64) {
            a.emit(0xdac01189); // CLZ x9,x12
            a.imm(10,63);
            a.rr(0x4b000000,9,10,9);
        } else {
            a.emit(0xdac00189); // RBIT x9,x12
            a.emit(0xdac01129); // CLZ x9,x9
        }
        a.emit(0x9a8b1129); // CSEL x9,x9,x11,NE from the mask test
        store_gpr(a,9,cpu,Rcx);
    } else {
        if (!(control & 64)) {
            a.emit(0x9e670180); // FMOV d0,x12
            store_vector(a,0,cpu,vector_at(0,0));
        }
        if (d.vex) zero_ymm_hi(a, cpu, 0, ymm_hi_zero);
    }
}

void floating_mask(Code& a, bool doubles, unsigned half, U out = 12) {
    // Pack the dword sign bits of each 64-bit lane into its low two
    // bits. The W-register ORR discards the leftover high dword.
    if (doubles) a.emit(0x6f410420); // USHR v0.2D,v1.2D,#63
    else {
        a.emit(0x6f210420); // USHR v0.4S,v1.4S,#31
        a.emit(0x6f611400); // USRA v0.2D,v0.2D,#31
    }
    a.emit(0x9e660009); // FMOV x9,d0
    a.emit(0x4e183c0a); // UMOV x10,v0.D[1]
    a.rr(0x2a000000 | ((doubles ? 1u : 2u) << 10), half ? 9 : out, 9, 10, false);
    if (half) a.rr(0x2a000000 | ((doubles ? 2u : 4u) << 10), out, out, 9, false);
}

// Reduce both YMM halves together. UZP2 retains the sign bit in each
// narrowed lane. No floating operation may observe a NaN or denormal.
void floating_mask_wide(Code& a, bool doubles, U out) {
    if (doubles) byte_literal(a,2,{1,0,0,0,2,0,0,0,4,0,0,0,8,0,0,0});
    else byte_literal(a,2,{1,0,2,0,4,0,8,0,16,0,32,0,64,0,128,0});
    const U size = doubles ? 2u << 22 : 1u << 22;
    a.emit(0x4e035820 | size); // UZP2 v0,v1,v3
    a.emit(0x4e20a800 | size); // CMLT v0,v0,#0
    a.emit(0x4e221c00);        // AND v0.16B,v0.16B,v2.16B
    a.emit(0x4e31b800 | size); // ADDV
    a.fmov_from_vector(out,0,false);
}

bool broadcast(const Decoded& d) {
    if (d.simd_map != 2 || !d.vex) return false;
    switch (d.variant) {
    case 0x6618: case 0x6619: case 0x661a: case 0x6658:
    case 0x6659: case 0x665a: case 0x6678: case 0x6679: return true;
    default: return false;
    }
}

bool lane_transfer(const Decoded& d) {
    return d.simd_map == 3 && d.vex && (d.variant == 0x6618 || d.variant == 0x6619 ||
                                          d.variant == 0x6638 || d.variant == 0x6639);
}

// These instructions transfer a lane between the two 128-bit halves.
// Read every source first to handle destination/source aliasing.
void transfer(Code& a, const Decoded& d, U cpu, U frame, std::uint16_t& ymm_hi_zero) {
    const auto index = static_cast<U>(d.aux.imm & 1);
    const auto& src = d.src;
    const auto& dst = d.dst;
    if (lane_transfer(d) && (d.variant & 1)) {
        load_vector(a,0,cpu,vector_at(src.reg,index));
        if (dst.kind == Kind::Mem) store_vector(a,0,frame,scratch);
        else {
            store_vector(a,0,cpu,vector_at(dst.reg,0));
            zero_ymm_hi(a, cpu, dst.reg, ymm_hi_zero);
        }
        return;
    }
    if (src.kind == Kind::Xmm) load_vector(a,1,cpu,vector_at(src.reg,0));
    else load_vector(a,1,frame,scratch,src.width);
    if (broadcast(d)) {
        if (src.width == 128) a.emit(0x4ea11c20); // MOV v0,v1
        else a.emit(0x4e000420 | ((src.width/8) << 16)); // DUP v0,v1[0]
        store_vector(a,0,cpu,vector_at(dst.reg,0));
        if (d.vector_bits == 128) zero_ymm_hi(a, cpu, dst.reg, ymm_hi_zero);
        else {
            store_vector(a,0,cpu,vector_at(dst.reg,1));
            ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << dst.reg);
        }
    } else {
        load_vector(a,0,cpu,vector_at(d.vvvv,index ^ 1));
        store_vector(a,0,cpu,vector_at(dst.reg,index ^ 1));
        store_vector(a,1,cpu,vector_at(dst.reg,index));
        ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << dst.reg);
    }
}

unsigned element_bytes(const Decoded& d) {
    if (d.vector_bits != 128) return 0;
    if (d.simd_map == 1) return d.variant == 0x66c4 || d.variant == 0x66c5 ? 2 : 0;
    if (d.simd_map != 3) return 0;
    switch (d.variant) {
    case 0x6614: case 0x6620: return 1;
    case 0x6615: return 2;
    case 0x6616: case 0x6622: return d.rex_w ? 8 : 4;
    case 0x6617: return 4;
    default: return 0;
    }
}

void packed_test(Code& a, const Decoded& d, U cpu, U frame) {
    // OR each half into an accumulator, then test whether the maximum
    // unsigned byte is zero. ZF tests A & B and CF tests (~A) & B.
    const bool same = d.src.kind == Kind::Xmm && d.src.reg == d.dst.reg;
    for (U half = 0; half < d.vector_bits / 128u; ++half) {
        load_vector(a,same && !half ? 4 : 0,cpu,vector_at(d.dst.reg,half));
        if (same) {
            if (half) a.emit(0x4ea01c84); // ORR v4,v4,v0
            continue;
        }
        if (d.src.kind == Kind::Mem) load_vector(a,1,frame,scratch + 16*half);
        else load_vector(a,1,cpu,vector_at(d.src.reg,half));
        a.emit(half ? 0x4e211c02 : 0x4e211c04); // AND
        a.emit(half ? 0x4e601c23 : 0x4e601c25); // BIC
        if (!half) continue;
        a.emit(0x4ea21c84); // ORR v4,v4,v2
        a.emit(0x4ea31ca5); // ORR v5,v5,v3
    }
    if (d.variant != 0x6617) {
        // VTESTPS/PD reduces only bit 31 or 63 of each lane. Isolate
        // signs after merging halves so irrelevant data cannot affect ZF/CF.
        a.emit(d.variant == 0x660e ? 0x6f210484 : 0x6f410484); // USHR v4,#31/63
        if (!same) a.emit(d.variant == 0x660e ? 0x6f2104a5 : 0x6f4104a5);
    }
    if (same) a.imm(10,1); // (~A) & A is always zero
    else {
        a.emit(0x6e30a8a1);
        a.emit(0x0e013c2a);
        a.emit(0x7100015f); // CMP w10,#0
        a.emit(0x1a9f17ea); // CSET w10,EQ
    }
    a.emit(0x6e30a880); // UMAXV b0,v4.16B
    a.emit(0x0e013c09); // UMOV w9,v0.B[0]
    a.emit(0x7100013f); // CMP w9,#0, leaves Z live for Jcc
    a.emit(0x1a9f17e9); // CSET w9,EQ
    a.load(16,cpu,offsetof(Cpu,rflags));
    a.imm(17,0x8d5);
    a.rr(0x0a200000,16,16,17);
    a.insert(16,9,1,6);
    a.insert(16,10,1,0);
    a.store(16,cpu,offsetof(Cpu,rflags));
}

bool widening(const Decoded& d) {
    return d.simd_map == 2 && ((d.variant >= 0x6620 && d.variant <= 0x6625) ||
                               (d.variant >= 0x6630 && d.variant <= 0x6635));
}

void widen(Code& a, const Decoded& d, U cpu, U frame) {
    constexpr U input[]{8,8,8,16,16,32}, output[]{16,32,64,32,64,64};
    const U index = d.variant & 7;
    const auto from = input[index], to = output[index];
    const U word = d.variant & 0x10 ? 0x2f00a400 : 0x0f00a400; // USHLL or SSHLL
    if (d.src.kind == Kind::Mem) load_vector(a,1,frame,scratch,d.src.width);
    else load_vector(a,1,cpu,vector_at(d.src.reg,0));
    // Capture the second input slice before the first result can alias it.
    if (d.vector_bits == 256) a.emit(0x6e010022 | ((16 * from/to) << 11)); // EXT v2,v1,v1
    for (U half = 0; half < d.vector_bits/128u; ++half) {
        U src = 1 + half;
        for (auto width = from; width < to; width *= 2) {
            a.emit(word | (width << 16) | (src << 5));
            src = 0;
        }
        store_vector(a,0,cpu,vector_at(d.dst.reg,half));
    }
}

// Register-count shifts read a single unsigned qword from an XMM/m128
// operand even with a YMM destination. AArch64 shifts read the low signed
// byte of each count, so explicitly clamp before replicating or negating.
bool shared_count(const Decoded& d) {
    if (d.simd_map != 1) return false;
    switch (d.variant) {
    case 0x66d1: case 0x66d2: case 0x66d3: case 0x66e1: case 0x66e2:
    case 0x66f1: case 0x66f2: case 0x66f3: return true;
    default: return false;
    }
}

U prepare_count(Code& a, const Decoded& d) {
    const U size = d.variant & 3;
    const bool arithmetic = (d.variant & 0xf0) == 0xe0;
    a.imm(10,8u << size);
    a.emit(0xeb0a013f); // CMP x9,x10
    a.emit(0x9a8a3129); // CSEL x9,x9,x10,LO
    if ((d.variant & 0xf0) != 0xf0) a.emit(0xcb0903e9); // NEG x9,x9
    a.emit(0x4e000d21 | ((1u << size) << 16)); // DUP v1,w9/x9
    return (arithmetic ? 0x4e214400 : 0x6e214400) | (size << 22); // SSHL or USHL
}

void count_shift(Code& a, const Decoded& d, U cpu, U frame) {
    if (d.src.kind == Kind::Mem) load_vector(a,1,frame,scratch);
    else load_vector(a,1,cpu,vector_at(d.src.reg,0));
    a.fmov_from_vector(9,1);
    const auto instruction = prepare_count(a,d);
    for (U half = 0; half < d.vector_bits/128u; ++half) {
        load_vector(a,0,cpu,vector_at(d.vex ? d.vvvv : d.dst.reg,half));
        a.emit(instruction);
        store_vector(a,0,cpu,vector_at(d.dst.reg,half));
    }
}

void variable_shift(Code& a, const Decoded& d) {
    const U size = d.rex_w ? 1u << 22 : 0;
    a.imm(9,d.rex_w ? 64 : 32);
    a.emit(d.rex_w ? 0x4e080d22 : 0x4e040d22); // DUP v2,w9/x9
    a.emit(0x6ea23423 | size); // CMHI v3,v1,v2
    a.emit(0x6e611c43); // BSL v3,v2,v1 clamps to the lane width
    if (d.variant != 0x6647) a.emit(0x6ea0b863 | size); // NEG v3,v3
    a.emit((d.variant == 0x6646 ? 0x4ea34400 : 0x6ea34400) | size); // SSHL or USHL
}

void ssse3(Code& a, U op) {
    if (op == 11) { // PMULHRSW rounds and narrows without saturation.
        a.emit(0x0e61c002); // SMULL v2.4S,v0.4H,v1.4H
        a.emit(0x4e61c003); // SMULL2 v3.4S,v0.8H,v1.8H
        a.emit(0x0f118c40); // RSHRN v0.4H,v2.4S,#15
        return a.emit(0x4f118c60); // RSHRN2 v0.8H,v3.4S,#15
    }
    if (op >= 8) { // PSIGN multiplies by (positive - negative).
        const U size = (op - 8) << 22;
        a.emit(0x4e208822 | size); // CMGT v2,v1,#0
        a.emit(0x4e20a821 | size); // CMLT v1,v1,#0
        a.emit(0x6e228421 | size); // SUB v1,v1,v2
        return a.emit(0x4e219c00 | size); // MUL v0,v0,v1
    }
    if (op == 4) { // PMADDUBSW products fit signed 16 bits individually.
        a.emit(0x2f08a402); // USHLL v2.8H,v0.8B,#0
        a.emit(0x6f08a400); // USHLL2 v0.8H,v0.16B,#0
        a.emit(0x0f08a423); // SSHLL v3.8H,v1.8B,#0
        a.emit(0x4f08a421); // SSHLL2 v1.8H,v1.16B,#0
        a.emit(0x4e619c01); // MUL v1.8H,v0.8H,v1.8H
        a.emit(0x4e639c40); // MUL v0.8H,v2.8H,v3.8H
    }
    const U size = (op == 6 ? 2u : 1u) << 22;
    a.emit(0x4e011802 | size); // UZP1 v2,v0,v1
    a.emit(0x4e015803 | size); // UZP2 v3,v0,v1
    if (op == 5 || op == 6) return a.emit(0x6e238440 | size); // SUB v0,v2,v3
    a.emit(op == 7 ? 0x4e632c40 : 0x4e630c40); // SQSUB or SQADD .8H
}

void minimum_position(Code& a) {
    // Pack the eight equality masks into bytes. Count trailing zeros
    // in the resulting 64-bit bitmap to resolve ties in lane order.
    a.emit(0x6e71a820); // UMINV h0,v1.8H
    a.emit(0x4e020402); // DUP v2.8H,v0.H[0]
    a.emit(0x6e628c22); // CMEQ v2.8H,v1.8H,v2.8H
    a.emit(0x0f088442); // SHRN v2.8B,v2.8H,#8
    a.emit(0x9e660049); // FMOV x9,d2
    a.emit(0xdac00129); // RBIT x9,x9
    a.emit(0xdac01129); // CLZ x9,x9
    a.emit(0xd343fd29); // LSR x9,x9,#3
    a.emit(0x4e061d20); // INS v0.H[1],w9
}

void sliding_sad(Code& a, unsigned control) {
    // Assemble the eight overlapping four-byte windows in two tables,
    // then sum each group of four absolute byte differences.
    ByteVector first, last;
    for (unsigned i = 0; i < first.size(); ++i) {
        first[i] = (control & 4) + i/4 + i%4;
        last[i] = first[i] + 4;
    }
    byte_literal(a,4,first);
    byte_literal(a,5,last);
    a.emit(0x4e040421 | ((control & 3) << 19)); // DUP v1.4S,v1.S[block]
    a.emit(0x4e040002); // TBL v2.16B,{v0.16B},v4.16B
    a.emit(0x4e050003);
    a.emit(0x6e217442); // UABD v2.16B,v2.16B,v1.16B
    a.emit(0x6e217463);
    a.emit(0x6e202842); // UADDLP v2.8H,v2.16B
    a.emit(0x6e202863);
    a.emit(0x6e602842); // UADDLP v2.4S,v2.8H
    a.emit(0x6e602863);
    a.emit(0x4e431840); // UZP1 v0.8H,v2.8H,v3.8H
}

void reciprocal(Code& a, const Decoded& d) {
    // FRECPE alone has insufficient precision for the x86 1.5*2^-12
    // bound. The caller has selected nearest-even and flush-to-zero.
    const bool scalar = d.variant >> 8;
    a.emit(0x4f03f602); // FMOV v2.4S,#1.0
    if ((d.variant & 255) == 0x52) {
        a.emit(scalar ? 0x1e21c023 : 0x6ea1f823); // FSQRT
        a.emit(scalar ? 0x1e231842 : 0x6e23fc42); // FDIV
        // x86 uses the negative indefinite NaN for negative nonzero
        // operands. FCMLT excludes all NaNs and treats denormals as zero.
        a.emit(0x4ea0e823); // FCMLT v3.4S,v1.4S,#0
        a.emit(0x4f3f5463); // SHL v3.4S,v3.4S,#31
        a.emit(0x4ea31c42); // ORR v2.16B,v2.16B,v3.16B
    } else a.emit(scalar ? 0x1e211842 : 0x6e21fc42); // FDIV
    a.emit(scalar ? 0x6e040440 : 0x4ea21c40); // INS S[0] or MOV
}

void operation(Code& a, const Decoded& d, U half) {
    if (d.simd_map == 1 && ((d.variant & 255) == 0x52 || (d.variant & 255) == 0x53))
        return reciprocal(a,d);
    if (masked_lane_bytes(d)) return a.emit(0x4ea11c20); // MOV v0,v1
    if (d.simd_map == 2 && d.variant == 0x6641) return minimum_position(a);
    if (d.simd_map == 3 && d.variant == 0x6642) return sliding_sad(a,d.aux.imm >> (3*half));
    if (d.simd_map == 3 && d.variant == 0x6621) {
        const U control = d.aux.imm;
        const U from = d.src.kind == Kind::Mem ? 0 : control >> 6;
        const U to = (control >> 4) & 3;
        a.emit(0x6e040420 | (to << 19) | (from << 13)); // INS v0.S[to],v1.S[from]
        for (U i = 0; i < 4; ++i) if (control & (1u << i))
            a.emit(0x4e041fe0 | (i << 19)); // INS v0.S[i],wzr
        return;
    }
    if (const auto width = element_bytes(d)) {
        const auto index = static_cast<U>(d.aux.imm) & (16/width - 1);
        const auto field = (2*index + 1)*width;
        // INS merges element zero. Scalar DUP extracts and zero-extends.
        return a.emit((d.dst.kind == Kind::Xmm ? 0x6e000420 : 0x5e000420) | (field << 16));
    }
    if (const auto word = binary_word(d)) return a.emit(word);
    if (d.simd_map == 2 && d.variant >= 0x6603 && d.variant <= 0x660b)
        return ssse3(a,d.variant & 15);
    if (d.simd_map == 2 && d.variant >= 0x6645 && d.variant <= 0x6647) return variable_shift(a,d);
    if (d.simd_map == 2 && d.variant == 0x662b) {
        a.emit(0x2e612800); // SQXTUN v0.4H,v0.4S
        return a.emit(0x6e612820); // SQXTUN2
    }
    if ((d.simd_map == 2 && d.variant == 0x6628) || (d.simd_map == 1 && d.variant == 0x66f4)) {
        a.emit(0x4e801800); // UZP1 v0.4S,v0.4S,v0.4S keeps even dwords
        a.emit(0x4e811821);
        return a.emit(d.simd_map == 2 ? 0x0ea1c000 : 0x2ea1c000); // SMULL or UMULL
    }

    if (d.simd_map == 3 && d.variant == 0x660f) { // PALIGNR
        const auto count = static_cast<U>(d.aux.imm);
        if (count < 16) return a.emit(0x6e000020 | (count << 11)); // EXT v0,v1,v0,#count
        if (count >= 32) return a.emit(0x6f00e400);
        a.emit(0x6f00e402);
        return a.emit(0x6e020000 | ((count - 16) << 11)); // EXT v0,v0,v2,#(count-16)
    }

    if (d.simd_map == 2 && d.variant == 0x6600) { // PSHUFB
        a.emit(d.mmx() ? 0x4f04e4e2 : 0x4f04e5e2); // MOVI v2.16B,#0x87 or #0x8f
        a.emit(0x4e221c21); // AND v1.16B,v1.16B,v2.16B
        return a.emit(0x4e010000); // TBL v0.16B,{v0.16B},v1.16B
    }
    switch (d.variant) {
    case 0xf210: case 0xf211: case 0xf310: case 0xf311:
        if (d.src.kind == Kind::Xmm && d.dst.kind == Kind::Xmm) {
            // VEX scalar register moves merge from vvvv. Legacy scalar
            // loads from guest memory instead zero the upper elements.
            return a.emit(d.src.width == 64 ? 0x6e080420 : 0x6e040420);
        }
        return a.emit(0x4ea11c20); // MOV v0,v1
    case 0x0012: case 0x6612: return a.emit(d.src.kind == Kind::Mem ? 0x6e080420 : 0x6e084420);
    case 0x0016: case 0x6616: return a.emit(0x6e180420);
    case 0x0017: case 0x6617: return a.emit(0x5e180420); // MOV d0,v1.D[1]
    case 0x666e: case 0x667e: case 0xf37e: case 0x66d6:
        return a.emit(0x5e080420); // MOV d0,v1.D[0] zeroes upper half
    case 0x6663: case 0x666b: {
        const auto size = d.variant == 0x666b ? 1u << 22 : 0;
        a.emit(0x0e214800 | size); // SQXTN
        return a.emit(0x4e214820 | size); // SQXTN2
    }
    case 0x6667:
        a.emit(0x2e212800); // SQXTUN
        return a.emit(0x6e212820); // SQXTUN2
    case 0x66e4: case 0x66e5: case 0x66f5: {
        const U op = d.variant == 0x66e4 ? 1u << 29 : 0;
        a.emit(0x0e61c002 | op); // SMULL or UMULL v2.4S,v0.4H,v1.4H
        a.emit(0x4e61c003 | op); // SMULL2 or UMULL2 v3.4S,v0.8H,v1.8H
        return a.emit(d.variant == 0x66f5 ? 0x4ea3bc40 : 0x4e435840); // ADDP or UZP2
    }
    case 0x66f6:
        a.emit(0x6e217400); // UABD v0.16B,v0.16B,v1.16B
        a.emit(0x6e202800); // UADDLP widens and sums adjacent bytes
        a.emit(0x6e602800);
        return a.emit(0x6ea02800);
    case 0x6670: case 0xf270: case 0xf370: case 0x00c6: case 0x66c6: return shuffle(a,d,half);
    case 0x6671: case 0x6672: case 0x6673: return shift(a,d);
    case 0x0010: case 0x0011: case 0x6610: case 0x6611: case 0x0013: case 0x6613:
    case 0x0028: case 0x0029: case 0x6628: case 0x6629: case 0x002b: case 0x662b:
    case 0x666f: case 0x667f: case 0xf36f: case 0xf37f: case 0x66e7: case 0xf2f0:
        return a.emit(0x4ea11c20);
    default: throw std::logic_error("unhandled NEON operation");
    }
}

constexpr U mm_at(unsigned reg) {
    return offsetof(Cpu,x87) + offsetof(X87State,regs) + reg*sizeof(Binary80);
}

void mmx_operation(Code& a, Decoded d) {
    // The integer MMX family shares arithmetic with its 66-prefixed
    // counterpart. Scalar LDR S/D zeroes the rest of the NEON register.
    const auto op = d.variant & 255;
    d.variant |= 0x6600;
    if (d.simd_map == 3) { // PALIGNR
        if (d.aux.imm >= 16) return a.emit(0x6f00e400);
        a.emit(0x4ec03822); // ZIP1 v2.2D,v1.2D,v0.2D
        a.emit(0x6f00e403); // MOVI v3.16B,#0
        return a.emit(0x6e030040 | (U(d.aux.imm) << 11)); // EXT v0,v2,v3,#n
    }
    if (op == 0x70) {
        d.variant = 0xf270; // PSHUFLW shuffles the low four words as PSHUFW.
        return shuffle(a,d,0);
    }
    if (op == 0xc4) return a.emit(0x6e020420 | (U(d.aux.imm & 3) << 18)); // INS H
    if (shared_count(d)) {
        a.emit(0x9e660029); // FMOV x9,d1
        return a.emit(prepare_count(a,d));
    }
    if (op >= 0x68 && op <= 0x6a)
        return a.emit(binary_word(d) & ~(1u << 30)); // ZIP2 in a 64-bit lane
    if (saturating(d)) a.emit(0xd53b442b); // MRS x11,FPSR
    // PACK and horizontal arithmetic concatenate the two 64-bit sources
    // before narrowing or pairing. PMADDUBSW (op 4) multiplies first.
    if (op == 0x63 || op == 0x67 || op == 0x6b ||
        (d.simd_map == 2 && op >= 1 && op <= 7 && op != 4))
        a.emit(0x4ec13800); // ZIP1 .2D
    operation(a,d,0);
    if (saturating(d)) a.emit(0xd51b442b); // MSR FPSR,x11
}

void mmx(Code& a, const Decoded& d, U cpu, U frame) {
    if (d.variant == 0x77) return; // EMMS has no data transfer.
    const auto& src = d.src;
    const auto& dst = d.dst;
    if (src.kind == Kind::Mmx) load_vector(a,1,cpu,mm_at(src.reg),64);
    else if (src.kind == Kind::Xmm) load_vector(a,1,cpu,vector_at(src.reg,0),64);
    else if (src.kind == Kind::Reg) load_gpr(a,1,cpu,src.reg,src.width);
    else load_vector(a,1,frame,scratch,src.width);
    if (dst.kind == Kind::Mmx) {
        U value = 1;
        switch (d.variant) {
        case 0x6e: case 0x6f: case 0x7f: case 0xf2d6: break;
        default:
            load_vector(a,0,cpu,mm_at(dst.reg),64);
            mmx_operation(a,d);
            value = 0;
        }
        store_vector(a,value,cpu,mm_at(dst.reg),64);
        a.imm(9,0xffff);
        a.mem(0x79000000,9,cpu,mm_at(dst.reg) + offsetof(Binary80,sign_exponent),2);
    } else if (dst.kind == Kind::Xmm) store_vector(a,1,cpu,vector_at(dst.reg,0));
    else if (dst.kind == Kind::Reg) {
        if (d.variant == 0xd7) {
            movemask(a,0);
            store_gpr(a,12,cpu,dst.reg);
            return;
        }
        if (d.variant == 0xc5) a.emit(0x0e023c29 | (U(d.aux.imm & 3) << 18)); // UMOV w9,v1.H[i]
        else a.emit(dst.width == 64 ? 0x9e660029 : 0x1e260029); // FMOV x9,d1 or w9,s1
        store_gpr(a,9,cpu,dst.reg);
    } else store_vector(a,1,frame,scratch,dst.width);
}

} // namespace

bool neon_supported(const Decoded& d) {
    if (d.mmx()) return true;
    if (masked_lane_bytes(d) || blend_lane_bytes(d) || vector_permute(d)) return true;
    if (binary_word(d) || broadcast(d) || lane_transfer(d) || element_bytes(d) ||
        widening(d) || shared_count(d)) return true;
    if (d.simd_map == 3) return d.variant == 0x660f || d.variant == 0x6621 ||
        d.variant == 0x6642 || packed_strings(d);
    if (d.simd_map == 2) return (d.variant >= 0x6600 && d.variant <= 0x660b) ||
        vector_test(d) || d.variant == 0x6641 || d.variant == 0x6628 ||
        d.variant == 0x662b || (d.variant >= 0x6645 && d.variant <= 0x6647);
    if (d.simd_map != 1) return false;
    switch (d.variant) {
    case 0x0077: return d.vex;
    case 0x0052: case 0x0053: case 0xf352: case 0xf353: return true;
    case 0x66e4: case 0x66e5: case 0x66f4: case 0x66f5: case 0x66f6: return true;
    case 0x00ae: case 0xf312: case 0xf316: case 0xf270: case 0xf370:
    case 0x00c6: case 0x66c6: return true;
    case 0x0010: case 0x0011: case 0x6610: case 0x6611:
    case 0x0028: case 0x0029: case 0x6628: case 0x6629: case 0x002b: case 0x662b:
    case 0x666f: case 0x667f: case 0xf36f: case 0xf37f: case 0x66e7: case 0xf2f0:
    case 0x6663: case 0x6667: case 0x666b: case 0x6670: case 0x6671: case 0x6672: case 0x6673:
    case 0x0050: case 0x6650: case 0x66d7: case 0xf212: return true;
    case 0xf210: case 0xf211: case 0xf310: case 0xf311:
    case 0x0012: case 0x0013: case 0x6612: case 0x6613:
    case 0x0016: case 0x0017: case 0x6616: case 0x6617:
    case 0x666e: case 0x667e: case 0xf37e: case 0x66d6: return d.vector_bits == 128;
    default: return false;
    }
}

// x0 is the transfer descriptor. Read the full mask before a load can
// overwrite it, including VPMASKMOVD ymm0,ymm0,[base+index].
void emit_vector_mask(Code& a, const Decoded& d, U cpu) {
    const auto width = masked_lane_bytes(d);
    if (!width) return;
    if (d.mmx()) {
        load_vector(a,1,cpu,mm_at(d.aux.reg),64);
        movemask(a,0);
    }
    if (width > 1 && d.vector_bits == 256 && a.vectors) {
        load_vector(a,1,cpu,vector_at(d.vvvv,0));
        load_vector(a,3,cpu,vector_at(d.vvvv,1));
        floating_mask_wide(a,width == 8,12);
    } else for (U half = 0; half < d.vector_bits / 128u; ++half) {
        load_vector(a,1,cpu,vector_at(width == 1 ? d.aux.reg : d.vvvv,half));
        if (width == 1) movemask(a,half);
        else floating_mask(a,width == 8,half);
    }
    a.rr(0x2a000000 | (mask_shift << 10),0,0,12); // ORR x0,x0,x12,LSL #16
}

unsigned vector_access(const Decoded& d, const Operand& m) {
    const auto bytes = m.width / 8;
    if (const auto width = masked_lane_bytes(d))
        return bytes | masked_access | (width == 8 ? wide_mask : width == 1 ? byte_mask : 0) |
               (d.dst.kind == Kind::Mem ? store_access : 0);
    if (d.simd_map == 1 && d.variant == 0xae && d.cc == 2) return bytes | load_mxcsr;
    bool aligned = (!d.vex && !packed_strings(d)) || (d.simd_map == 2 && d.variant == 0x662a);
    if (d.simd_map == 1) {
        switch (d.variant) {
        case 0x0010: case 0x0011: case 0x6610: case 0x6611:
        case 0xf36f: case 0xf37f: case 0xf2f0: aligned = false; break;
        case 0x0028: case 0x0029: case 0x6628: case 0x6629: case 0x002b: case 0x662b:
        case 0x666f: case 0x667f: case 0x66e7: aligned = true; break;
        default: break;
        }
    }
    return bytes | ((aligned && bytes >= 16) ? aligned_access : 0) |
           (d.dst.kind == Kind::Mem ? store_access : 0);
}

// A single VM operation covers both halves of a YMM transfer. No partial
// writes escape when the upper half hits a protected guest page.
void vector_memory(Frame* frame, Va address, unsigned access, Va rip) noexcept {
    try {
        const auto n = access & 63;
        if (!n || n > sizeof(frame->vector_scratch)) throw std::logic_error("invalid vector transfer size");
        if ((access & aligned_access) && (address & (n - 1)))
            throw CpuFault(0xc0000005, rip, "x64 misaligned SIMD operand");
        if (access & masked_access) {
            const auto mask = access >> mask_shift;
            const auto width = access & wide_mask ? 8u : access & byte_mask ? 1u : 4u;
            if (n/width < 32 && (mask >> (n/width))) throw std::logic_error("invalid vector memory mask");
            if (access & store_access)
                return frame->ordinary().write_masked(address,frame->vector_scratch,width,mask);
            std::memset(frame->vector_scratch,0,n);
            for (auto selected = mask; selected; selected &= selected-1) {
                const auto offset = std::countr_zero(selected)*width;
                if (offset > UINT64_MAX - address) throw MemoryFault(address,Read);
                frame->read(address+offset,frame->vector_scratch+offset,width);
            }
            return;
        }
        // Share private page translations with scalar operations. The VM
        // decides whether this transfer can fill the TLB. In particular a
        // split store is still a single checked operation, even for a YMM.
        const bool store = access & store_access;
        if (frame->batch && frame->stubs && frame->load == frame->stubs->fast_load) {
            auto* page = store ? frame->batch->write_page(address,frame->vector_scratch,n)
                               : frame->batch->read_page(address,frame->vector_scratch,n,false);
            if (page && frame->batch->held() && address < (Va{1} << 47)) {
                auto& chain = reinterpret_cast<NativeFrame*>(frame)->chain;
                const auto vpn = address >> 12;
                auto& entry = store ? chain.write_tlb[vpn & (write_tlb_size - 1)]
                                    : chain.read_tlb[vpn & (read_tlb_size - 1)];
                entry = {chain.tlb_tag_hi | vpn,page};
            }
        } else if (store) frame->write(address,frame->vector_scratch,n);
        else frame->read(address,frame->vector_scratch,n);
        if (access & load_mxcsr) {
            U value;
            std::memcpy(&value,frame->vector_scratch,sizeof(value));
            if (value > 0xffff) throw CpuFault(0xc0000005,rip,"x64 reserved MXCSR bits");
        }
    } catch (...) {
        *frame->error = std::current_exception();
        frame->failed = 1;
    }
}

U vector_word(const Decoded& d) {
    return d.mmx() || saturating(d) ? 0 : binary_word(d);
}

bool keeps_vectors(const Decoded& d) {
    return !d.mmx() && !neon_fp(d) && !packed_strings(d) && !masked_lane_bytes(d) &&
        !(d.simd_map == 1 && (d.variant == 0xae || d.variant == 0x77));
}

bool changes_nzcv(const Decoded& d) { return shared_count(d) || vector_test(d); }

bool simd_touches_flags(const Decoded& d) {
    if (d.simd_map == 1 && ((d.variant & 255) == 0x2e || (d.variant & 255) == 0x2f)) return true;
    return vector_test(d) || packed_strings(d);
}

bool is_pure_vector_move(const Decoded& d) {
    if (d.mmx() || neon_fp(d) || masked_lane_bytes(d)) return false;
    const bool mem_to_xmm = d.src.kind == Kind::Mem && d.dst.kind == Kind::Xmm;
    const bool xmm_to_mem = d.dst.kind == Kind::Mem && d.src.kind == Kind::Xmm;
    if (!mem_to_xmm && !xmm_to_mem) return false;
    if (d.simd_map == 2) return d.variant == 0x662a && mem_to_xmm; // MOVNTDQA
    if (d.simd_map != 1) return false;
    switch (d.variant) {
    case 0x0010: case 0x0011: case 0x6610: case 0x6611:
    case 0x0028: case 0x0029: case 0x6628: case 0x6629:
    case 0x002b: case 0x662b:
    case 0x666f: case 0x667f: case 0xf36f: case 0xf37f:
    case 0x66e7: case 0xf2f0:
        return true;
    case 0xf210: case 0xf211: case 0xf310: case 0xf311:
    case 0x666e: case 0x667e: case 0xf37e: case 0x66d6:
        return d.vector_bits == 128;
    default: return false;
    }
}

void emit_neon(Code& a, const Decoded& d, U cpu, U frame) {
    std::uint16_t ymm_hi_zero = 0;
    emit_neon(a, d, cpu, frame, ymm_hi_zero);
}

void emit_neon(Code& a, const Decoded& d, U cpu, U frame, std::uint16_t& ymm_hi_zero, bool compared, bool native_fp) {
    if (d.mmx()) return mmx(a,d,cpu,frame);
    if (packed_strings(d)) return string_comparison(a,d,cpu,frame,ymm_hi_zero);
    if (vector_permute(d)) return permute(a,d,cpu,frame,ymm_hi_zero);
    if (d.simd_map == 1 && d.variant == 0xae) {
        if (d.cc == 2) {
            a.mem(0xb9400000,9,frame,scratch,4);
            a.mem(0xb9000000,9,cpu,offsetof(Cpu,mxcsr),4);
        } else {
            a.mem(0xb9400000,9,cpu,offsetof(Cpu,mxcsr),4);
            a.mem(0xb9000000,9,frame,scratch,4);
        }
        return;
    }
    if (vector_test(d)) return packed_test(a,d,cpu,frame);
    if (broadcast(d) || lane_transfer(d)) return transfer(a,d,cpu,frame,ymm_hi_zero);
    if (widening(d) || shared_count(d)) {
        if (widening(d)) widen(a,d,cpu,frame);
        else count_shift(a,d,cpu,frame);
        if (d.vector_bits == 256) ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << d.dst.reg);
        else if (d.vex && d.vector_bits == 128) zero_ymm_hi(a, cpu, d.dst.reg, ymm_hi_zero);
        return;
    }

    if (d.simd_map == 1 && d.variant == 0x77) {
        if (d.vector_bits == 256 || ymm_hi_zero != 0xffffu) {
            a.emit(0x6f00e400); // MOVI v0.2D,#0
            for (unsigned r = 0; r < 16; ++r) {
                if (!(ymm_hi_zero & (1u << r))) store_vector(a,0,cpu,vector_at(r,1));
                if (d.vector_bits == 256) store_vector(a,0,cpu,vector_at(r,0));
            }
        }
        ymm_hi_zero = 0xffffu;
        return;
    }
    const auto& src = d.src;
    const auto& dst = d.dst;
    // The lane number is part of UMOV/INS. Avoid ferrying a pin
    // through lane zero and a temporary GPR for PEXTR* and PINSR*.
    if (const U width = element_bytes(d); width && (dst.kind == Kind::Reg ||
        (src.kind == Kind::Reg && regs::pinned(src.reg)))) {
        const U index = static_cast<U>(d.aux.imm) & (16 / width - 1);
        const U field = ((2 * index + 1) * width) << 16;
        if (dst.kind == Kind::Reg) {
            const U out = regs::pinned(dst.reg) ? regs::pin(dst.reg) : 9;
            load_vector(a,1,cpu,vector_at(src.reg,0));
            a.emit((width == 8 ? 0x4e003c20u : 0x0e003c20u) | field | out); // UMOV
            return store_gpr(a,out,cpu,dst.reg);
        }
        load_vector(a,0,cpu,vector_at(d.vex ? d.vvvv : dst.reg,0));
        a.emit(0x4e001c00u | field | (regs::pin(src.reg) << 5)); // INS
        store_vector(a,0,cpu,vector_at(dst.reg,0));
        if (d.vex) zero_ymm_hi(a,cpu,dst.reg,ymm_hi_zero);
        return;
    }
    const bool mask = d.simd_map == 1 &&
        (d.variant == 0x66d7 || d.variant == 0x0050 || d.variant == 0x6650);
    // RCP/RSQRT and saturation must not leak sticky status into a pending
    // FP group. Keep one environment across both halves of a YMM register.
    const bool estimate = d.simd_map == 1 && (d.variant & 0xfe) == 0x52;
    const bool save_status = estimate || saturating(d);
    if (save_status) a.emit(0xd53b4430); // MRS x16,FPSR
    if (estimate && !native_fp) {
        a.emit(0xd53b440a); // MRS x10,FPCR
        a.imm(9,1u << 24);
        a.emit(0xd51b4409); // MSR FPCR,x9
    }
    const U out = mask && regs::pinned(dst.reg) ? regs::pin(dst.reg) : 16;
    if (mask && d.vector_bits == 256 && (d.variant == 0x66d7 || a.vectors)) {
        load_vector(a,1,cpu,vector_at(src.reg,0));
        load_vector(a,3,cpu,vector_at(src.reg,1));
        if (d.variant == 0x66d7) movemask_wide(a,out,compared);
        else floating_mask_wide(a,d.variant == 0x6650,out);
    } else for (U half = 0; half < d.vector_bits / 128u; ++half) {
        if (dst.kind == Kind::Xmm) {
            const auto first = d.vex ? d.vvvv : dst.reg;
            load_vector(a,0,cpu,vector_at(first,half));
        }
        if (src.kind == Kind::Xmm) load_vector(a,1,cpu,vector_at(src.reg,half));
        else if (src.kind == Kind::Reg) load_gpr(a,1,cpu,src.reg,src.width);
        else load_vector(a,1,frame,scratch + 16 * half,src.width);

        if (mask) {
            if (d.variant == 0x66d7) movemask(a,half,out);
            else floating_mask(a,d.variant == 0x6650,half,out);
            continue;
        }
        if (const auto width = blend_lane_bytes(d)) blend(a,d,cpu,half,width);
        else operation(a,d,half);
        if (dst.kind == Kind::Xmm) store_vector(a,0,cpu,vector_at(dst.reg,half));
        else if (dst.kind == Kind::Reg) {
            a.emit(dst.width == 64 ? 0x9e660009 : 0x1e260009); // FMOV x9,d0 or w9,s0
            store_gpr(a,9,cpu,dst.reg);
        } else store_vector(a,0,frame,scratch + 16 * half,dst.width);
    }
    if (estimate && !native_fp) a.emit(0xd51b440a); // MSR FPCR,x10
    if (save_status) a.emit(0xd51b4430); // MSR FPSR,x16
    if (mask && out == 16) store_gpr(a,16,cpu,dst.reg);
    if (dst.kind == Kind::Xmm) {
        if (d.vector_bits == 256) ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << dst.reg);
        else if (d.vex && d.vector_bits == 128) zero_ymm_hi(a, cpu, dst.reg, ymm_hi_zero);
    }
}

} // namespace transmute::win64::jit
