// Moves and permutes: DUP/INS/UMOV/SMOV, ZIP/UZP/TRN, EXT, TBL/TBX and the
// modified-immediate group (MOVI/MVNI/ORR/BIC) (owner: neon).
#include "fx/translator/emit_neon_internal.hpp"

#include <cstring>

namespace transmute::fx::neon {

namespace {

// imm5 -> element size (0..3) and index, or false if reserved.
bool decode_imm5(unsigned imm5, unsigned& size, unsigned& index) {
    if (imm5 & 1) { size = 0; index = imm5 >> 1; return true; }
    if (imm5 & 2) { size = 1; index = imm5 >> 2; return true; }
    if (imm5 & 4) { size = 2; index = imm5 >> 3; return true; }
    if (imm5 & 8) { size = 3; index = imm5 >> 4; return true; }
    return false;
}

// pshufb control that copies element `index` (of `size`) into every element
// of the low `bytes` bytes and zeroes the rest.
Const128 dup_control(unsigned size, unsigned index, unsigned bytes) {
    std::uint8_t b[16];
    const unsigned esize = 1u << size;
    for (unsigned i = 0; i < 16; ++i)
        b[i] = i < bytes ? static_cast<std::uint8_t>(index * esize + i % esize) : 0x80;
    return bytes_const(b);
}

void vpinsr(V& v, unsigned size, Xmm d, Xmm src, Gp r, unsigned lane) {
    auto& a = v.a;
    if (v.avx) {
        static constexpr VexOp ops[4] = {{1, 3, 0x20, false}, {1, 1, 0xc4, false},
                                         {1, 3, 0x22, false}, {1, 3, 0x22, true}};
        a.vex_rr(ops[size], false, x64::id(d), x64::id(src), x64::id(r));
        a.db(static_cast<std::uint8_t>(lane));
        return;
    }
    v.mov(d, src);
    a.pinsr(8u << size, d, r, static_cast<std::uint8_t>(lane));
}

void pextr(V& v, unsigned size, Gp r, Xmm x, unsigned lane) {
    auto& a = v.a;
    if (v.avx) {
        if (size == 2 && lane == 0) {
            a.vex_rr({1, 1, 0x7e, false}, false, x64::id(x), 0, x64::id(r));
            return;
        }
        if (size == 3 && lane == 0) {
            a.vex_rr({1, 1, 0x7e, true}, false, x64::id(x), 0, x64::id(r));
            return;
        }
        if (size == 1) {
            a.vex_rr({1, 1, 0xc5, false}, false, x64::id(r), 0, x64::id(x));
            a.db(static_cast<std::uint8_t>(lane));
            return;
        }
        a.vex_rr({1, 3, static_cast<std::uint8_t>(size == 0 ? 0x14 : 0x16), size == 3}, false, x64::id(x), 0,
                 x64::id(r));
        a.db(static_cast<std::uint8_t>(lane));
        return;
    }
    if (size == 2 && lane == 0) { a.movd(r, x); return; }
    if (size == 3 && lane == 0) { a.movq(r, x); return; }
    a.pextr(8u << size, r, x, static_cast<std::uint8_t>(lane));
}

constexpr unsigned kMaxTblChain = 8;

std::uint64_t hash_bytes(const std::uint8_t* p, std::size_t n) noexcept {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
    return h;
}

bool can_patch_vpaddusb_dst(const x64::Assembler& a, std::size_t at) noexcept {
    const std::uint8_t* p = a.data();
    if (at + 4 <= a.size() && p[at] == 0xc5 && p[at + 2] == 0xdc) return true;
    if (at + 5 <= a.size() && p[at] == 0xc4 && (p[at + 1] & 0x1fu) == 1 && p[at + 3] == 0xdc) return true;
    return false;
}

void patch_vpaddusb_dst(x64::Assembler& a, std::size_t at, Xmm dst) noexcept {
    const unsigned d = x64::id(dst);
    const std::uint8_t r_bit = static_cast<std::uint8_t>(((~d >> 3) & 1u) << 7);
    const std::uint8_t reg_bits = static_cast<std::uint8_t>((d & 7u) << 3);
    const std::uint8_t* p = a.data();
    if (p[at] == 0xc5) {
        std::uint8_t b[4];
        std::memcpy(b, p + at, 4);
        b[1] = static_cast<std::uint8_t>((b[1] & 0x7fu) | r_bit);
        b[3] = static_cast<std::uint8_t>((b[3] & 0xc7u) | reg_bits);
        std::uint32_t w;
        std::memcpy(&w, b, 4);
        a.put32(at, w);
    } else {
        std::uint8_t b[4];
        std::memcpy(b, p + at + 1, 4);
        b[0] = static_cast<std::uint8_t>((b[0] & 0x7fu) | r_bit);
        b[3] = static_cast<std::uint8_t>((b[3] & 0xc7u) | reg_bits);
        std::uint32_t w;
        std::memcpy(&w, b, 4);
        a.put32(at + 1, w);
    }
}

bool can_patch_vpshufb_idx(const x64::Assembler& a, std::size_t at) noexcept {
    const std::uint8_t* p = a.data();
    return at + 5 <= a.size() && p[at] == 0xc4 && (p[at + 1] & 0x1fu) == 2 && p[at + 3] == 0x00 &&
           (p[at + 4] & 0xc0u) == 0xc0u;
}

void patch_vpshufb_idx(x64::Assembler& a, std::size_t at, Xmm src) noexcept {
    const unsigned s = x64::id(src);
    const std::uint8_t b_bit = static_cast<std::uint8_t>(((~s >> 3) & 1u) << 5);
    const std::uint8_t rm_bits = static_cast<std::uint8_t>(s & 7u);
    std::uint8_t b[4];
    std::memcpy(b, a.data() + at + 1, 4);
    b[0] = static_cast<std::uint8_t>((b[0] & 0xdfu) | b_bit);
    b[3] = static_cast<std::uint8_t>((b[3] & 0xf8u) | rm_bits);
    std::uint32_t w;
    std::memcpy(&w, b, 4);
    a.put32(at + 1, w);
}

// Tracks an immediately preceding AVX TBL in the same straight-line basic
// block (verified by assembler pointer, pc + 4, unchanged control_flow_count,
// exact end_offset with zero intervening bytes, and emitted-byte hash) so
// consecutive TBLs sharing an index register compute vpaddusb(idx, 0x70) once
// and consecutive multi-table TBLs share splat8(0x70) without extra temps.
struct LastTbl {
    const x64::Assembler* as{};
    std::uint64_t pc{};
    std::size_t start_offset{};
    std::size_t end_offset{};
    std::uint64_t tail_hash{};
    std::uint32_t cf_count{};
    unsigned rm{};
    Xmm idx{};
    bool has_adj0{};
    Xmm adj0{};
    bool can_redirect{};
    std::size_t paddusb_at{};
    std::size_t pshufb_at[kMaxTblChain]{};
    unsigned pshufb_count{};
    std::uint32_t chain_tables_mask{};
    std::uint32_t chain_dests_mask{};
    bool has_c70{};
    Xmm c70{};
};

thread_local LastTbl g_last_tbl{};

void record_last_tbl(const x64::Assembler& a, std::uint64_t pc, std::size_t start_offset, LastTbl next) noexcept {
    const std::size_t end_offset = a.size();
    if (end_offset <= start_offset) {
        g_last_tbl = {};
        return;
    }
    next.as = &a;
    next.pc = pc;
    next.start_offset = start_offset;
    next.end_offset = end_offset;
    next.tail_hash = hash_bytes(a.data() + start_offset, end_offset - start_offset);
    next.cf_count = a.control_flow_count();
    g_last_tbl = next;
}

} // namespace

// ============================================================================
// Copy group: DUP, INS, SMOV, UMOV
// ============================================================================

unsigned emit_copy(EmitContext& ctx, std::uint32_t w) {
    const bool q = bit(w, 30), opb = bit(w, 29);
    const unsigned imm5 = bits(w, 20, 16), imm4 = bits(w, 14, 11);
    const unsigned rn = bits(w, 9, 5), rd = bits(w, 4, 0);
    unsigned size = 0, index = 0;
    if (!decode_imm5(imm5, size, index)) return 0;
    auto& a = ctx.as();

    if (opb) {   // INS (element)
        if (!q) return 0;
        const unsigned index2 = imm4 >> size;
        V v(ctx);
        if (size == 2 && rn != rd) {   // insertps also takes the element straight from memory
            const Src n = source(ctx, rn);
            const Xmm dold = ctx.read_vec(rd);
            const Xmm d = ctx.write_vec(rd);
            if (n.is_mem) v.op_imm(op::insertps, d, dold, n.element(2, index2), static_cast<std::uint8_t>(index << 4));
            else if (index == 0 && index2 == 0) v.op(SseOp{0xf3, 1, 0x10}, d, dold, n.reg);   // MOVSS merges registers
            else v.op_imm(op::insertps, d, dold, n.reg, static_cast<std::uint8_t>((index2 << 6) | (index << 4)));
            return 1;
        }
        const Xmm n = ctx.read_vec(rn);
        const Xmm dold = rd == rn ? n : ctx.read_vec(rd);
        switch (size) {
        case 2: {
            const Xmm d = ctx.write_vec(rd);
            v.op_imm(op::insertps, d, dold, n, static_cast<std::uint8_t>((index2 << 6) | (index << 4)));
            return 1;
        }
        case 3: {
            const Xmm d = ctx.write_vec(rd);
            if (index == 0) {
                if (index2 == 0) v.op_imm(op::pblendw, d, dold, n, 0x0f);
                else v.op_imm(op::shufpd, d, n, dold, 0x3);
            } else {
                if (index2 == 0) v.op(op::punpcklqdq, d, dold, n);
                else v.op_imm(op::pblendw, d, dold, n, 0xf0);
            }
            return 1;
        }
        default: {
            if (size == 1 && index == index2) {
                const Xmm d = ctx.write_vec(rd);
                v.op_imm(op::pblendw, d, dold, n, static_cast<std::uint8_t>(1u << index));
                return 1;
            }
            const Gp t = ctx.temp_gpr();
            pextr(v, size, t, n, index2);
            const Xmm d = ctx.write_vec(rd);
            vpinsr(v, size, d, dold, t, index);
            return 1;
        }
        }
    }

    switch (imm4) {
    case 0x0: {   // DUP (element)
        if (size == 3 && !q) return 0;
        V v(ctx);
        if (q) {   // broadcast straight from memory when Vn is there
            if ((size == 2 || size == 3) && index == 0 && rd == rn && v.avx2 &&
                ctx.vec_only_lane0_before_fsqrt(rd, size == 2 ? 32u : 64u)) {
                ctx.note_vec_broadcast(rd, size == 2 ? 32u : 64u);
                return 1;
            }
            const Src n = dup_source(v, size, element_source(ctx, rn, size));
            const Xmm d = ctx.write_vec(rd);
            dup_element(v, size, d, n, index);
            if (size == 2 || size == 3) ctx.note_vec_broadcast(rd, size == 2 ? 32u : 64u);
            return 1;
        }
        const Xmm n = ctx.read_vec(rn);
        const Xmm d = ctx.write_vec(rd);
        v.pshufb(d, n, dup_control(size, index, 8));
        return 1;
    }
    case 0x1: {   // DUP (general)
        if (size == 3 && !q) return 0;
        V v(ctx);
        if (q && rn != 31 && (v.avx2 || (v.avx && size == 2))) {   // broadcast straight from memory
            const auto g = ctx.gsrc(rn);
            if (g.is_mem) {
                static constexpr VexOp ops[4] = {vop::vpbroadcastb, vop::vpbroadcastw, vop::vbroadcastss,
                                                 vop::vpbroadcastq};
                const Xmm d = ctx.write_vec(rd);
                v.vex2(ops[size], d, g.mem);
                if (size == 2 || size == 3) ctx.note_vec_broadcast(rd, size == 2 ? 32u : 64u);
                return 1;
            }
        }
        const Gp r = ctx.read_gpr(rn);
        const Xmm d = ctx.write_vec(rd);
        if (v.avx) {
            a.vex_rr({1, 1, 0x6e, size == 3}, false, x64::id(d), 0, x64::id(r));
        } else if (size == 3) {
            a.movq(d, r);
        } else {
            a.movd(d, r);
        }
        if (q && v.avx2) {
            static constexpr VexOp ops[4] = {vop::vpbroadcastb, vop::vpbroadcastw, vop::vpbroadcastd,
                                             vop::vpbroadcastq};
            v.vex2(ops[size], d, d);
            if (size == 2 || size == 3) ctx.note_vec_broadcast(rd, size == 2 ? 32u : 64u);
            return 1;
        }
        switch (size) {
        case 0: v.pshufb(d, d, dup_control(0, 0, q ? 16 : 8)); break;
        case 1:
            v.un_imm(op::pshuflw, d, d, 0);
            if (q) v.pshufd(d, d, 0x44);
            break;
        case 2: v.pshufd(d, d, q ? 0x00 : 0x50); break;
        default: v.op(op::punpcklqdq, d, d, d, true); break;
        }
        if (q && (size == 2 || size == 3)) ctx.note_vec_broadcast(rd, size == 2 ? 32u : 64u);
        return 1;
    }
    case 0x3: {   // INS (general)
        if (!q) return 0;
        V v(ctx);
        if (rn == 31 && size == 3 && index == 1) {
            const Xmm old = ctx.read_vec(rd);
            v.movq(ctx.write_vec(rd), old);
            ctx.note_vec_zero_above(rd, 64);
            return 1;
        }
        if (rn == 31 && size == 2) {   // MOV Vd.S[i], WZR: insertps zero mask
            const Xmm dold = ctx.read_vec(rd);
            const Xmm d = ctx.write_vec(rd);
            v.op_imm(op::insertps, d, dold, dold, static_cast<std::uint8_t>((index << 6) | (index << 4) | (1u << index)));
            return 1;
        }
        if (v.avx && rn != 31) {   // pinsr reads the element straight from memory
            const auto g = ctx.gsrc(rn);
            if (g.is_mem) {
                static constexpr VexOp ops[4] = {{1, 3, 0x20, false}, {1, 1, 0xc4, false},
                                                 {1, 3, 0x22, false}, {1, 3, 0x22, true}};
                const Xmm dold = ctx.read_vec(rd);
                const Xmm d = ctx.write_vec(rd);
                a.vex_rm(ops[size], false, x64::id(d), x64::id(dold), g.mem, 1);
                a.db(static_cast<std::uint8_t>(index));
                return 1;
            }
        }
        const Gp r = ctx.read_gpr(rn);
        const Xmm dold = ctx.read_vec(rd);
        const Xmm d = ctx.write_vec(rd);
        vpinsr(v, size, d, dold, r, index);
        return 1;
    }
    case 0x5: {   // SMOV
        if (size == 3 || (size == 2 && !q)) return 0;
        V v(ctx);
        const Src n = source(ctx, rn);
        if (n.is_mem) {   // sign-extending load of the element
            const Gp d = ctx.write_gpr(rd);
            a.movsx(q ? 64 : 32, d, n.element(size, index), 8u << size);
            return 1;
        }
        const Gp t = ctx.temp_gpr();
        pextr(v, size, t, n.reg, index);
        const Gp d = ctx.write_gpr(rd);
        a.movsx(q ? 64 : 32, d, t, 8u << size);
        return 1;
    }
    case 0x7: {   // UMOV
        if (q ? size != 3 : size == 3) return 0;
        V v(ctx);
        const Src n = source(ctx, rn);
        const Gp d = ctx.write_gpr(rd);
        if (n.is_mem) {   // zero-extending load of the element
            const Mem m = n.element(size, index);
            if (size < 2) a.movzx(32, d, m, 8u << size);
            else a.mov(size == 3 ? 64 : 32, d, m);
            return 1;
        }
        pextr(v, size, d, n.reg, index);
        return 1;
    }
    default: return 0;
    }
}

unsigned emit_scalar_copy(EmitContext& ctx, std::uint32_t w) {
    const unsigned imm5 = bits(w, 20, 16), imm4 = bits(w, 14, 11);
    if (bit(w, 29) || imm4 != 0) return 0;
    unsigned size = 0, index = 0;
    if (!decode_imm5(imm5, size, index)) return 0;
    const unsigned rn = bits(w, 9, 5), rd = bits(w, 4, 0);
    V v(ctx);
    if (size >= 2) {   // an in-memory element is one zero-extending vector load
        const Src n = source(ctx, rn);
        if (n.is_mem) {
            const Xmm d = ctx.write_vec(rd);
            v.un(size == 2 ? SseOp{0xf3, 1, 0x10} : op::movq_load, d, n.element(size, index));   // movss / movq
            return 1;
        }
    }
    const Xmm n = ctx.read_vec(rn);
    if (size >= 2 && index == 0 && ((ctx.vec_zero_above(8u << size) >> rn) & 1u)) {
        // A scalar producer already cleared the other lanes.
        v.mov(ctx.write_vec(rd), n);
        return 1;
    }
    const Xmm d = ctx.write_vec(rd);
    switch (size) {
    case 0: case 1: v.pshufb(d, n, dup_control(size, index, 1u << size)); break;
    case 2: v.op_imm(op::insertps, d, n, n, static_cast<std::uint8_t>((index << 6) | 0x0e)); break;
    default:
        if (index == 0) v.movq(d, n);
        else v.psrldq(d, n, 8);
        break;
    }
    return 1;
}

// ============================================================================
// ZIP / UZP / TRN
// ============================================================================

unsigned emit_permute(EmitContext& ctx, std::uint32_t w) {
    const bool q = bit(w, 30);
    const unsigned size = bits(w, 23, 22), rm = bits(w, 20, 16), opc = bits(w, 14, 12);
    const unsigned rn = bits(w, 9, 5), rd = bits(w, 4, 0);
    if (opc == 0 || opc == 4) return 0;
    if (size == 3 && !q) return 0;
    V v(ctx);
    const bool second = (opc & 4) != 0;
    if (q && size == 2 && rn == rm && (opc & 3) == 2) {
        // TRN1/2 Vd.4S, Vn.4S, Vn.4S duplicates each even/odd lane.
        const Src n = source(ctx, rn);
        const Xmm d = ctx.write_vec(rd);
        v.un(second ? SseOp{0xf3, 1, 0x16} : SseOp{0xf3, 1, 0x12}, d, n);   // MOVSHDUP / MOVSLDUP
        return 1;
    }
    // Forms that use Vm once, as the second source: it may stay in memory.
    const bool m_once = !q || (opc & 3) == 3 || ((opc & 3) == 1 && size >= 2) || ((opc & 3) == 2 && size == 3);
    const Xmm n = ctx.read_vec(rn);
    const Src ms = rm == rn ? Src{n, {}, false, rm} : source(ctx, rm);
    const Xmm m = m_once ? Xmm{} : in_reg(ctx, ms);
    const Xmm d = ctx.write_vec(rd);
    if (!q) {
        // All three .2S permutations select the same pair of low or high
        // lanes. INSERTPS can also zero the two unused lanes of the result.
        if (size == 2 && !second) {
            if (ms.is_mem) v.op_imm(op::insertps, d, n, ms.mem, 0x1c);
            else v.op_imm(op::insertps, d, n, ms.reg, 0x1c);
        } else if (size == 2 || (opc & 3) == 3) {
            v.op(kUnpackLo[size], d, n, ms);
            if (second) v.psrldq(d, d, 8);
            else v.movq(d, d);
        } else {
            // Concatenate the two D halves. One byte shuffle then selects
            // the even/odd elements in either UZP or TRN order.
            const unsigned lanes = 8 >> size;
            std::uint8_t control[16];
            for (unsigned i = 0; i < 8; ++i) {
                const unsigned k = i >> size;
                const unsigned src = (opc & 3) == 1 ? 2 * k : (k & 1) * lanes + (k & ~1u);
                control[i] = static_cast<std::uint8_t>(((src + second) << size) | (i & ((1u << size) - 1)));
                control[i + 8] = 0x80;
            }
            v.op(op::punpcklqdq, d, n, ms);
            v.pshufb(d, d, bytes_const(control));
        }
        return 1;
    }
    if (m_once) {
        switch (opc & 3) {
        case 3: v.op(second ? kUnpackHi[size] : kUnpackLo[size], d, n, ms); break;   // ZIP1 / ZIP2
        case 1:   // UZP1 / UZP2
            if (size == 2) {
                if (ms.is_mem) v.op_imm(op::shufps, d, n, ms.mem, second ? 0xdd : 0x88);
                else v.op_imm(op::shufps, d, n, ms.reg, second ? 0xdd : 0x88);
            } else {
                v.op(second ? op::punpckhqdq : op::punpcklqdq, d, n, ms);
            }
            break;
        default: v.op(second ? op::punpckhqdq : op::punpcklqdq, d, n, ms); break;   // TRN1 / TRN2 (D)
        }
        return 1;
    }
    switch (opc & 3) {
    case 1: {   // UZP1 / UZP2 (B/H)
        const Xmm a = v.temp();
        const Xmm b = v.temp();
        if (second) {
            if (size == 0) { v.psrlw(a, n, 8); v.psrlw(b, m, 8); }
            else { v.psrld(a, n, 16); v.psrld(b, m, 16); }
        } else {
            const Const128 mask = size == 0 ? splat16(0x00ff) : splat32(0xffff);
            v.op(op::pand, a, n, mask);
            v.op(op::pand, b, m, mask);
        }
        v.op(size == 0 ? op::packuswb : op::packusdw, d, a, b);
        return 1;
    }
    case 2: {   // TRN1 / TRN2
        const Xmm t = v.temp();
        if (size == 0) {
            const Xmm u = v.temp();
            if (!second) {
                v.op(op::pand, t, n, splat16(0x00ff));
                v.psllw(u, m, 8);
            } else {
                v.psrlw(t, n, 8);
                v.op(op::pand, u, m, splat16(0xff00));
            }
            v.por(d, t, u);
        } else if (size == 1) {
            if (!second) {
                v.pslld(t, m, 16);
                v.op_imm(op::pblendw, d, n, t, 0xaa);
            } else {
                v.psrld(t, n, 16);
                v.op_imm(op::pblendw, d, t, m, 0xaa);
            }
        } else {
            if (!second) {
                v.psllq(t, m, 32);
                if (v.avx2) v.vex3_imm(vop::vpblendd, d, n, t, 0x0a);
                else v.op_imm(op::pblendw, d, n, t, 0xcc);
            } else {
                v.psrlq(t, n, 32);
                if (v.avx2) v.vex3_imm(vop::vpblendd, d, t, m, 0x0a);
                else v.op_imm(op::pblendw, d, t, m, 0xcc);
            }
        }
        return 1;
    }
    default: return 0;
    }
}

// ============================================================================
// EXT
// ============================================================================

unsigned emit_extract(EmitContext& ctx, std::uint32_t w) {
    const bool q = bit(w, 30);
    const unsigned rm = bits(w, 20, 16), imm4 = bits(w, 14, 11);
    const unsigned rn = bits(w, 9, 5), rd = bits(w, 4, 0);
    if (!q && (imm4 & 8)) return 0;
    V v(ctx);
    const Src ns = source(ctx, rn);
    if (imm4 == 0) {   // a copy of (the low half of) Vn
        const Xmm d = ctx.write_vec(rd);
        if (ns.is_mem) v.un(q ? op::movdqu : op::movq_load, d, ns.mem);
        else if (q) v.mov(d, ns.reg);
        else v.movq(d, ns.reg);
        return 1;
    }
    if (q) {   // palignr takes Vn (the low part) as its second source
        const Xmm m = ctx.read_vec(rm);
        const Xmm d = ctx.write_vec(rd);
        if (ns.is_mem) v.op_imm(op::palignr, d, m, ns.mem, static_cast<std::uint8_t>(imm4));
        else v.op_imm(op::palignr, d, m, ns.reg, static_cast<std::uint8_t>(imm4));
        return 1;
    }
    const Xmm n = in_reg(ctx, ns);
    const Src m = rm == rn ? Src{n, {}, false, rm} : source(ctx, rm);
    const Xmm d = ctx.write_vec(rd);
    std::uint8_t c[16];
    for (unsigned i = 0; i < 16; ++i)
        c[i] = i < 8 ? static_cast<std::uint8_t>((imm4 + i) & (rm == rn ? 7 : 15)) : 0x80;
    if (rm != rn) v.op(op::punpcklqdq, d, n, m);
    v.pshufb(d, rm == rn ? n : d, bytes_const(c));
    return 1;
}

// ============================================================================
// TBL / TBX
// ============================================================================

unsigned emit_table(EmitContext& ctx, std::uint32_t w) {
    const bool q = bit(w, 30);
    const unsigned rm = bits(w, 20, 16), len = bits(w, 14, 13);
    const bool tbx = bit(w, 12);
    const unsigned rn = bits(w, 9, 5), rd = bits(w, 4, 0);
    const unsigned count = len + 1;
    V v(ctx);
    auto& a = v.a;
    const bool opt_tbl = v.avx && neon_on(neon_no_tbl_dest);
    const bool prev_adjacent =
        opt_tbl && g_last_tbl.as == &a && g_last_tbl.pc + 4 == ctx.pc() &&
        g_last_tbl.cf_count == a.control_flow_count() && g_last_tbl.end_offset == a.size() &&
        g_last_tbl.start_offset < g_last_tbl.end_offset &&
        hash_bytes(a.data() + g_last_tbl.start_offset, g_last_tbl.end_offset - g_last_tbl.start_offset) ==
            g_last_tbl.tail_hash;
    const LastTbl prev = prev_adjacent ? g_last_tbl : LastTbl{};
    g_last_tbl = {};   // cleared up front so RetryTranslation never leaves stale state

    // Tier 2: the adjusted indices precomputed after the index register's
    // definitions (EmitContext::vec_derived; tbl_derive in emit_neon_fusion.cpp).
    if (!tbx && neon_on(neon_no_tbl_derived)) {
        Mem slot[4];
        bool all = true;
        for (unsigned k = 0; k < count && all; ++k) all = ctx.vec_derived(rm, k, slot[k]);
        if (all) {
            Xmm table[4];
            for (unsigned i = 0; i < count; ++i) table[i] = ctx.read_vec((rn + i) & 31);
            const Xmm d = ctx.write_vec(rd);
            if (count == 1) {
                v.op(op::pshufb, d, table[0], slot[0]);
            } else {
                bool d_disjoint = true;
                for (unsigned i = 0; i < count; ++i)
                    if (table[i] == d) d_disjoint = false;
                const Xmm acc = d_disjoint ? d : v.temp();
                const Xmm u = v.temp();
                v.op(op::pshufb, acc, table[0], slot[0]);
                for (unsigned k = 1; k < count; ++k) {
                    v.op(op::pshufb, u, table[k], slot[k]);
                    v.por(k + 1 == count ? d : acc, acc, u);
                }
            }
            v.finish(d, q);
            return 1;
        }
    }

    const std::size_t before_operands = a.size();
    const Xmm idx = ctx.read_vec(rm);
    Xmm table[4];
    for (unsigned i = 0; i < count; ++i) table[i] = ctx.read_vec((rn + i) & 31);
    const Xmm dold = tbx ? ctx.read_vec(rd) : Xmm{};
    const Xmm d = ctx.write_vec(rd);

    const bool quiet = prev_adjacent && a.size() == before_operands && a.control_flow_count() == prev.cf_count;
    const auto reg_in_tables = [&](Xmm reg) {
        for (unsigned i = 0; i < count; ++i)
            if (table[i] == reg) return true;
        return false;
    };
    const bool reuse_c70 =
        quiet && prev.has_c70 && prev.c70 != idx && !reg_in_tables(prev.c70) && (!tbx || prev.c70 != dold);

    // Consecutive AVX single-table TBLs: reuse adjusted indices (adj0) from the
    // immediately preceding TBL on the same index register, or redirect the
    // previous TBL chain's vpaddusb into a surviving register (d or temp).
    if (count == 1 && !tbx && opt_tbl) {
        const std::uint32_t d_bit = 1u << x64::id(d);
        const std::uint32_t idx_bit = 1u << x64::id(idx);
        const std::uint32_t tbl_bit = 1u << x64::id(table[0]);

        if (quiet && prev.has_adj0 && prev.rm == rm && prev.idx == idx && prev.adj0 != table[0]) {
            const std::size_t tbl_start = a.size();
            v.pshufb(d, table[0], prev.adj0);
            v.finish(d, q);
            LastTbl next{};
            if (rd != rm && d != idx && d != prev.adj0) {
                next.rm = rm;
                next.idx = idx;
                next.has_adj0 = true;
                next.adj0 = prev.adj0;
            }
            if (reuse_c70 && d != prev.c70) {
                next.has_c70 = true;
                next.c70 = prev.c70;
            }
            if (next.has_adj0 || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
            return 1;
        }

        bool patchable = quiet && prev.can_redirect && prev.rm == rm && prev.idx == idx &&
                         prev.pshufb_count > 0 && can_patch_vpaddusb_dst(a, prev.paddusb_at);
        for (unsigned i = 0; patchable && i < prev.pshufb_count; ++i)
            patchable = can_patch_vpshufb_idx(a, prev.pshufb_at[i]);

        if (patchable) {
            const std::uint32_t used_mask = prev.chain_tables_mask | prev.chain_dests_mask;
            // Prefer redirecting into d (zero extra scratch registers).
            if (d != table[0] && (used_mask & d_bit) == 0 &&
                (d != idx || (rd == rm && (used_mask & idx_bit) == 0))) {
                patch_vpaddusb_dst(a, prev.paddusb_at, d);
                for (unsigned i = 0; i < prev.pshufb_count; ++i) patch_vpshufb_idx(a, prev.pshufb_at[i], d);
                const std::size_t tbl_start = a.size();
                const std::size_t pshufb_at = a.size();
                v.pshufb(d, table[0], d);
                v.finish(d, q);
                LastTbl next{};
                if (rd != rm && d != idx && prev.pshufb_count < kMaxTblChain) {
                    next.rm = rm;
                    next.idx = idx;
                    next.can_redirect = true;
                    next.paddusb_at = prev.paddusb_at;
                    for (unsigned i = 0; i < prev.pshufb_count; ++i) next.pshufb_at[i] = prev.pshufb_at[i];
                    next.pshufb_at[prev.pshufb_count] = pshufb_at;
                    next.pshufb_count = prev.pshufb_count + 1;
                    next.chain_tables_mask = prev.chain_tables_mask | tbl_bit;
                    next.chain_dests_mask = prev.chain_dests_mask | d_bit;
                }
                if (reuse_c70 && d != prev.c70) {
                    next.has_c70 = true;
                    next.c70 = prev.c70;
                }
                if (next.can_redirect || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
                return 1;
            }
            // d == table[0] already requires a temp: redirect the chain into that temp.
            if (d == table[0]) {
                const Xmm t = v.temp();
                const bool t_quiet = a.size() == before_operands && a.control_flow_count() == prev.cf_count;
                const std::uint32_t t_bit = 1u << x64::id(t);
                if (t_quiet && ((used_mask | idx_bit | tbl_bit | d_bit) & t_bit) == 0) {
                    patch_vpaddusb_dst(a, prev.paddusb_at, t);
                    for (unsigned i = 0; i < prev.pshufb_count; ++i) patch_vpshufb_idx(a, prev.pshufb_at[i], t);
                    const std::size_t tbl_start = a.size();
                    v.pshufb(d, table[0], t);
                    v.finish(d, q);
                    LastTbl next{};
                    if (rd != rm && d != idx) {
                        next.rm = rm;
                        next.idx = idx;
                        next.has_adj0 = true;
                        next.adj0 = t;
                    }
                    if (reuse_c70 && d != prev.c70 && t != prev.c70) {
                        next.has_c70 = true;
                        next.c70 = prev.c70;
                    }
                    if (next.has_adj0 || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
                    return 1;
                }
                const std::size_t tbl_start = a.size();
                if (reuse_c70 && t_quiet) v.op(op::paddusb, t, idx, prev.c70, true);
                else v.op(op::paddusb, t, idx, splat8(0x70));
                v.pshufb(d, table[0], t);
                v.finish(d, q);
                LastTbl next{};
                if (rd != rm && d != idx && t != d) {
                    next.rm = rm;
                    next.idx = idx;
                    next.has_adj0 = true;
                    next.adj0 = t;
                }
                if (reuse_c70 && t_quiet && d != prev.c70 && t != prev.c70) {
                    next.has_c70 = true;
                    next.c70 = prev.c70;
                }
                if (next.has_adj0 || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
                return 1;
            }
        }

        // TBL with one table (AVX): the adjusted indices go into the destination
        // itself unless it is the table register; no scratch (and no eviction of
        // a cached register) needed. TRANSMUTE_FX_NEON=notbltemp: always a temp.
        if (d != table[0]) {
            const std::size_t tbl_start = a.size();
            const std::size_t paddusb_at = a.size();
            if (reuse_c70) v.op(op::paddusb, d, idx, prev.c70, true);
            else v.op(op::paddusb, d, idx, splat8(0x70));   // bit 7 set for idx >= 16
            const std::size_t pshufb_at = a.size();
            v.pshufb(d, table[0], d);
            v.finish(d, q);
            LastTbl next{};
            if (rd != rm && d != idx) {
                next.rm = rm;
                next.idx = idx;
                next.can_redirect = true;
                next.paddusb_at = paddusb_at;
                next.pshufb_at[0] = pshufb_at;
                next.pshufb_count = 1;
                next.chain_tables_mask = tbl_bit;
                next.chain_dests_mask = d_bit;
            }
            if (reuse_c70 && d != prev.c70) {
                next.has_c70 = true;
                next.c70 = prev.c70;
            }
            if (next.can_redirect || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
            return 1;
        }

        // d == table[0]: compute adjusted indices into a temp; it survives for a following TBL.
        const Xmm t = v.temp();
        const bool t_quiet = quiet && a.size() == before_operands && a.control_flow_count() == prev.cf_count;
        const std::size_t tbl_start = a.size();
        if (reuse_c70 && t_quiet) v.op(op::paddusb, t, idx, prev.c70, true);
        else v.op(op::paddusb, t, idx, splat8(0x70));
        v.pshufb(d, table[0], t);
        v.finish(d, q);
        LastTbl next{};
        if (rd != rm && d != idx && t != d) {
            next.rm = rm;
            next.idx = idx;
            next.has_adj0 = true;
            next.adj0 = t;
        }
        if (reuse_c70 && t_quiet && d != prev.c70 && t != prev.c70) {
            next.has_c70 = true;
            next.c70 = prev.c70;
        }
        if (next.has_adj0 || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
        return 1;
    }

    // AVX multi-table TBL/TBX (count == 2..4): reuse `t` instead of a fourth
    // temp `u` (and accumulate directly into `d` when disjoint), cutting count==2
    // from 4 temps to 1-2 temps, and hoisting splat8(0x70) (and splat8(16) on
    // count==4) into registers for count >= 3 so constant loads drop 3x-4x.
    if (count >= 2 && opt_tbl) {
        const bool d_disjoint = !tbx && d != idx && !reg_in_tables(d);
        if (count == 2) {
            const Xmm t = v.temp();
            const Xmm acc = d_disjoint ? d : v.temp();
            const bool t_quiet = quiet && a.size() == before_operands && a.control_flow_count() == prev.cf_count;
            const bool use_c70 = t_quiet && reuse_c70 && prev.c70 != d && prev.c70 != t && prev.c70 != acc;
            const bool use_adj0 = t_quiet && prev.has_adj0 && prev.rm == rm && prev.idx == idx &&
                                  !reg_in_tables(prev.adj0) && (!tbx || prev.adj0 != dold) && prev.adj0 != t &&
                                  prev.adj0 != acc;
            const std::size_t tbl_start = a.size();
            if (use_adj0) {
                v.pshufb(acc, table[0], prev.adj0);
            } else {
                if (use_c70) v.op(op::paddusb, t, idx, prev.c70, true);
                else v.op(op::paddusb, t, idx, splat8(0x70));
                v.pshufb(acc, table[0], t);
            }
            v.op(op::psubb, t, idx, splat8(16));
            if (use_c70) v.op(op::paddusb, t, t, prev.c70, true);
            else v.op(op::paddusb, t, t, splat8(0x70));
            v.pshufb(t, table[1], t);
            v.por(tbx ? acc : d, acc, t);
            if (tbx) {
                v.op(op::pminub, t, idx, splat8(31));
                v.op(op::pcmpeqb, t, t, idx, true);
                v.pandn(t, t, dold);
                v.por(d, acc, t);
            }
            v.finish(d, q);
            if (use_c70) {
                LastTbl next{};
                next.has_c70 = true;
                next.c70 = prev.c70;
                record_last_tbl(a, ctx.pc(), tbl_start, next);
            }
            return 1;
        }

        // count == 3 or 4: load splat8(0x70) once into a scratch register.
        const Xmm t = v.temp();
        const Xmm ik = v.temp();
        const Xmm acc = d_disjoint ? d : v.temp();
        const bool have_c16 = count == 4 && d_disjoint;
        const Xmm c16 = have_c16 ? v.temp() : Xmm{};
        const bool pre_c70_quiet = quiet && a.size() == before_operands && a.control_flow_count() == prev.cf_count;
        const bool use_prev_c70 = pre_c70_quiet && reuse_c70 && prev.c70 != d && prev.c70 != t && prev.c70 != ik &&
                                  prev.c70 != acc && (!have_c16 || prev.c70 != c16);
        const Xmm c70 = use_prev_c70 ? prev.c70 : v.temp();
        const bool all_quiet = pre_c70_quiet && a.size() == before_operands && a.control_flow_count() == prev.cf_count;
        const bool use_adj0 = all_quiet && prev.has_adj0 && prev.rm == rm && prev.idx == idx &&
                              !reg_in_tables(prev.adj0) && (!tbx || prev.adj0 != dold) && prev.adj0 != t &&
                              prev.adj0 != ik && prev.adj0 != acc && prev.adj0 != c70 &&
                              (!have_c16 || prev.adj0 != c16);
        const std::size_t tbl_start = a.size();
        if (!use_prev_c70) v.load_const(c70, splat8(0x70));
        if (have_c16) v.load_const(c16, splat8(16));
        if (use_adj0) {
            v.pshufb(acc, table[0], prev.adj0);
        } else {
            v.op(op::paddusb, t, idx, c70, true);
            v.pshufb(acc, table[0], t);
        }
        for (unsigned k = 1; k < count; ++k) {
            const Xmm src = k == 1 ? idx : ik;
            if (have_c16) v.op(op::psubb, ik, src, c16);
            else v.op(op::psubb, ik, src, splat8(16));
            v.op(op::paddusb, t, ik, c70, true);
            v.pshufb(t, table[k], t);
            v.por(k + 1 == count && !tbx ? d : acc, acc, t);
        }
        if (tbx) {
            v.op(op::pminub, t, idx, splat8(static_cast<std::uint8_t>(16 * count - 1)));
            v.op(op::pcmpeqb, t, t, idx, true);
            v.pandn(t, t, dold);
            v.por(d, acc, t);
        }
        v.finish(d, q);
        LastTbl next{};
        next.has_c70 = true;
        next.c70 = c70;
        record_last_tbl(a, ctx.pc(), tbl_start, next);
        return 1;
    }

    // Single-table TBX on AVX (may reuse surviving adj0 or c70 from previous TBL).
    if (count == 1 && tbx && opt_tbl) {
        const Xmm r = v.temp();
        const bool r_quiet = quiet && a.size() == before_operands && a.control_flow_count() == prev.cf_count;
        if (r_quiet && prev.has_adj0 && prev.rm == rm && prev.idx == idx && prev.adj0 != table[0] &&
            prev.adj0 != dold && prev.adj0 != r) {
            const std::size_t tbl_start = a.size();
            v.pshufb(r, table[0], prev.adj0);
            v.blendv(d, r, dold, prev.adj0);
            v.finish(d, q);
            LastTbl next{};
            if (rd != rm && d != idx && d != prev.adj0) {
                next.rm = rm;
                next.idx = idx;
                next.has_adj0 = true;
                next.adj0 = prev.adj0;
            }
            if (reuse_c70 && d != prev.c70 && r != prev.c70) {
                next.has_c70 = true;
                next.c70 = prev.c70;
            }
            if (next.has_adj0 || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
            return 1;
        }
        const Xmm t = v.temp();
        const bool t_quiet = r_quiet && a.size() == before_operands && a.control_flow_count() == prev.cf_count;
        const std::size_t tbl_start = a.size();
        if (reuse_c70 && t_quiet && prev.c70 != r) v.op(op::paddusb, t, idx, prev.c70, true);
        else v.op(op::paddusb, t, idx, splat8(0x70));
        v.pshufb(r, table[0], t);
        v.blendv(d, r, dold, t);
        v.finish(d, q);
        LastTbl next{};
        if (rd != rm && d != idx && t != d) {
            next.rm = rm;
            next.idx = idx;
            next.has_adj0 = true;
            next.adj0 = t;
        }
        if (reuse_c70 && t_quiet && d != prev.c70 && r != prev.c70 && t != prev.c70) {
            next.has_c70 = true;
            next.c70 = prev.c70;
        }
        if (next.has_adj0 || next.has_c70) record_last_tbl(a, ctx.pc(), tbl_start, next);
        return 1;
    }

    const Xmm t = v.temp();

    if (count == 1) {
        v.op(op::paddusb, t, idx, splat8(0x70));   // bit 7 set for idx >= 16
        if (!tbx) {
            v.pshufb(d, table[0], t);
        } else {
            const Xmm r = v.temp();
            v.pshufb(r, table[0], t);
            if (!v.avx) {
                const Xmm z = v.temp();
                v.zero(z);
                v.op(op::pcmpgtb, t, z, t);   // full mask for out-of-range lanes
            }
            v.blendv(d, r, dold, t);
        }
        v.finish(d, q);
        return 1;
    }

    const Xmm r = v.temp();
    const Xmm ik = v.temp();
    const Xmm u = v.temp();
    v.op(op::paddusb, t, idx, splat8(0x70));
    v.pshufb(r, table[0], t);
    for (unsigned k = 1; k < count; ++k) {
        // idx - 16k keeps the low nibble; lanes outside [16k, 16k + 16)
        // saturate to bit 7 set after + 0x70, so pshufb zeroes them.
        if (k == 1) v.op(op::psubb, ik, idx, splat8(16));
        else v.op(op::psubb, ik, ik, splat8(16));
        v.op(op::paddusb, t, ik, splat8(0x70));
        v.pshufb(u, table[k], t);
        if (k + 1 == count && !tbx) v.por(d, r, u);
        else v.por(r, r, u);
    }
    if (tbx) {   // keep the destination where idx >= 16 * count
        v.op(op::pminub, t, idx, splat8(static_cast<std::uint8_t>(16 * count - 1)));
        v.op(op::pcmpeqb, t, t, idx, true);   // in range
        v.pandn(t, t, dold);
        v.por(d, r, t);
    }
    v.finish(d, q);
    return 1;
}

// ============================================================================
// Modified immediate: MOVI / MVNI / ORR / BIC
// ============================================================================

unsigned emit_modified_immediate(EmitContext& ctx, std::uint32_t w) {
    const bool q = bit(w, 30), opb = bit(w, 29);
    const unsigned cmode = bits(w, 15, 12);
    const unsigned rd = bits(w, 4, 0);
    if (bit(w, 11)) return 0;          // FMOV (half precision)
    if (cmode == 0xf) return 0;        // FMOV (single/double)
    const std::uint64_t imm8 = (bits(w, 18, 16) << 5) | bits(w, 9, 5);
    std::uint64_t imm64 = 0;
    bool modify = false;   // ORR/BIC
    bool invert = false;   // MVNI / BIC
    switch (cmode >> 1) {
    case 0: case 1: case 2: case 3:
        imm64 = rep32(static_cast<std::uint32_t>(imm8 << (8 * (cmode >> 1))));
        modify = (cmode & 1) != 0;
        invert = opb;
        break;
    case 4: case 5:
        imm64 = rep16(static_cast<std::uint16_t>(imm8 << (8 * ((cmode >> 1) & 1))));
        modify = (cmode & 1) != 0;
        invert = opb;
        break;
    case 6:
        imm64 = rep32(cmode & 1 ? static_cast<std::uint32_t>((imm8 << 16) | 0xffff)
                                : static_cast<std::uint32_t>((imm8 << 8) | 0xff));
        invert = opb;
        break;
    default:   // cmode 1110
        if (!opb) {
            imm64 = rep8(static_cast<std::uint8_t>(imm8));
        } else {
            for (unsigned i = 0; i < 8; ++i)
                if (imm8 & (1ULL << i)) imm64 |= 0xffULL << (8 * i);
        }
        break;
    }
    V v(ctx);
    if (!modify) {
        const std::uint64_t value = invert ? ~imm64 : imm64;
        const Xmm d = ctx.write_vec(rd);
        v.load_const(d, Const128{value, q ? value : 0});
        if (q) {
            if ((cmode >> 1) <= 6 || !opb) ctx.note_vec_broadcast(rd, 32);
            else ctx.note_vec_broadcast(rd, 64);
        }
        return 1;
    }
    const Xmm dold = ctx.read_vec(rd);
    const Xmm d = ctx.write_vec(rd);
    if (invert) {   // BIC
        v.op(op::pand, d, dold, Const128{~imm64, q ? ~imm64 : 0});
    } else {        // ORR
        v.op(op::por, d, dold, Const128{imm64, imm64});
        v.finish(d, q);
    }
    return 1;
}

} // namespace transmute::fx::neon
