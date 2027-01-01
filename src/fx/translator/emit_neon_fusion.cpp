// NEON fusions (owner: neon): SIMD mask reductions and long-multiply pairs.
// Mask reductions: Embree and similar code turns a vector
// compare into a lane bit mask with
//   AND  Vd.16B, Vn.16B, Vm.16B      (Vm = {1,1,1,1})   or   USHR Vd.4S, Vn.4S, #31
//   USHL Vd.4S, Vd.4S, Vs.4S         (Vs = {0,1,2,3})
//   ADDV Sd, Vd.4S
//   [FMOV Wt, Sd]
// which x64 does with MOVMSKPS. BIC Vd, {1,1,1,1}, Vm in place of the AND
// gives the complemented mask. Each instruction may write its own register,
// but one that is not the ADDV destination must be dead after the span
// (EmitContext::vec_dead_after): only the ADDV result (a scalar: its other
// bits zero) and Wt are live there. A preceding CMHI.4S can supply the
// complemented mask directly. FP comparisons stay outside the span.
//
// The short form needs Vs == {0,1,2,3} (and Vm == {1,1,1,1} for AND). The
// register values are never inferred from register numbers or addresses:
//  * EmitContext::vec_fact exact: the only reaching definition proves them
//    (MOVI for Vm); no check.
//  * flag: the only reaching definition is a 128-bit load (Embree loads Vs
//    once from .rdata); FamilyFacts::check ran right after it, so a test of
//    one flag selects the short form or the exact general path.
//  * otherwise both values are compared inline (the first lowering).
// The general path computes AND/USHR, USHL (signed low-byte counts: negative
// shifts right, magnitudes >= 32 give zero) and the wrapping ADDV exactly.
// If Vn holds lane masks (its only reaching definition is a vector compare),
// AND 1 keeps each lane's sign bit and MOVMSKPS reads Vn directly.
// The shorter AND {1,2,4,8}, ADDV form needs no USHL. Only use it when
// Vn is proven to contain lane masks and the weights are proven or guarded.
//
// TRANSMUTE_FX_NEON=nomaskfusion keeps the instructions separate;
// TRANSMUTE_FX_CORE=nofacts disables the weighted form and compares
// the shifted form's operands inline.
#include "fx/translator/emit_neon_internal.hpp"

#include <algorithm>
#include <bit>
#include <climits>
#include <cstdlib>
#include <string>

namespace transmute::fx::neon {

namespace {

using Value = EmitContext::VecValue;
constexpr Value kLaneIndex{0x0000000100000000ull, 0x0000000300000002ull};
constexpr Value kOnes32{0x0000000100000001ull, 0x0000000100000001ull};
constexpr Value kWeights{0x0000000200000001ull, 0x0000000800000004ull};

struct MaskIdiom {
    bool weighted{};             // AND with {1,2,4,8}, no USHL
    bool ushr{};                 // USHR #31 form (else AND / BIC)
    bool inv{};                  // BIC form: the lanes of rn are complemented
    unsigned rd{};               // ADDV destination
    unsigned t0{}, t1{};         // destinations of the first instruction and of USHL
    unsigned rn{}, rm{}, shifts{};   // lanes, {1,1,1,1} or weights, shift counts
    bool extract{};              // FMOV Wt, Sd follows
    unsigned wt{};
};

bool match_mask_idiom(std::span<const std::uint32_t> words, MaskIdiom& m) {
    if (words.size() < 3) return false;
    const auto w0 = words[0], w1 = words[1], w2 = words[2];
    if ((w0 & 0xffe0fc00u) == 0x4e201c00u) {        // AND Vd.16B, Vn.16B, Vm.16B
        m.ushr = false;
        m.rm = (w0 >> 16) & 31u;
    } else if ((w0 & 0xffe0fc00u) == 0x4e601c00u) { // BIC Vd.16B, Vn.16B, Vm.16B: the ones are Vn
        m.inv = true;
        m.rm = (w0 >> 5) & 31u;
    } else if ((w0 & 0xfffffc00u) == 0x6f210400u) { // USHR Vd.4S, Vn.4S, #31
        m.ushr = true;
    } else {
        return false;
    }
    m.rd = m.t0 = m.t1 = w0 & 31u;
    m.rn = m.inv ? (w0 >> 16) & 31u : (w0 >> 5) & 31u;
    if (!m.ushr && !m.inv && (w1 & 0xfffffc00u) == 0x4eb1b800u && (w1 & 31u) == m.rd && ((w1 >> 5) & 31u) == m.rd &&
        (w2 & 0xfffffc00u) == 0x1e260000u && ((w2 >> 5) & 31u) == m.rd) {
        m.weighted = m.extract = true;
        m.wt = w2 & 31u;
        return true;
    }
    if ((w1 & 0xffe0fc00u) != 0x6ea04400u ||        // USHL Vt1.4S, Vt0.4S, Vs.4S
        (w2 & 0xfffffc00u) != 0x4eb1b800u)          // ADDV Sd, Vt1.4S
        return false;
    m.shifts = (w1 >> 16) & 31u;
    m.t1 = w1 & 31u;
    m.rd = w2 & 31u;
    // The shift counts are not the first write's.
    if (((w1 >> 5) & 31u) != m.t0 || ((w2 >> 5) & 31u) != m.t1 || m.shifts == m.t0) return false;
    m.extract = words.size() >= 4 && (words[3] & 0xfffffc00u) == 0x1e260000u && ((words[3] >> 5) & 31u) == m.rd;
    m.wt = m.extract ? (words[3] & 31u) : 0u;
    return true;
}

// Request weight/count facts at the comparison when it starts the fusion.
// The mask must not also supply the weights or counts after CMHI writes it.
bool match_movemask(std::span<const std::uint32_t> words, MaskIdiom& m, bool& hi) {
    hi = (words[0] & 0xffe0fc00u) == 0x6ea03400u;   // CMHI.4S
    if (!match_mask_idiom(words.subspan(hi ? 1 : 0), m)) return false;
    return !hi || (m.rn == (words[0] & 31u) && (m.ushr || m.rm != m.rn) && (m.weighted || m.shifts != m.rn));
}

// FCMxx / FACxx / CMxx (register and zero forms) with 32- or 64-bit lanes,
// plus SSHR .4S/.2S #31 and SSHR .2D #63 (sign-bit splat to all ones/zeros):
// each 32-bit lane of the result is all ones or all zeros.
bool is_lane_mask_compare(std::uint32_t w) {
    static constexpr std::uint32_t kThree[] = {   // mask 0xffa0fc00 (bit 22: S/D)
        0x4e20e400u, 0x6e20e400u, 0x6ea0e400u, 0x6e20ec00u, 0x6ea0ec00u,   // FCMEQ FCMGE FCMGT FACGE FACGT
        0x4ea03400u, 0x4ea03c00u, 0x6ea03400u, 0x6ea03c00u, 0x6ea08c00u, 0x4ea08c00u,   // CMGT CMGE CMHI CMHS CMEQ CMTST
    };
    static constexpr std::uint32_t kZero[] = {    // mask 0xffbffc00 (bit 22: S/D)
        0x4ea0c800u, 0x6ea0c800u, 0x4ea0d800u, 0x6ea0d800u, 0x4ea0e800u,   // FCMGT FCMGE FCMEQ FCMLE FCMLT #0
        0x4ea08800u, 0x6ea08800u, 0x4ea09800u, 0x6ea09800u, 0x4ea0a800u,   // CMGT CMGE CMEQ CMLE CMLT #0
    };
    for (const auto e : kThree)
        if ((w & 0xffa0fc00u) == e) return true;
    for (const auto e : kZero)
        if ((w & 0xffbffc00u) == e) return true;
    if ((w & 0xbffffc00u) == 0x0f210400u) return true;   // SSHR Vd.4S/.2S, Vn, #31 (upper 64 zero for 2S)
    if ((w & 0xfffffc00u) == 0x4f410400u) return true;   // SSHR Vd.2D, Vn.2D, #63
    return false;
}

// LDR Q (unsigned offset, unscaled, pre/post-index, register offset,
// literal) and LDP/LDNP Q: a full 128-bit load into V`vec`.
bool is_q_load(std::uint32_t w, unsigned vec) {
    const unsigned rt = w & 31u, rt2 = (w >> 10) & 31u;
    if ((w & 0xffc00000u) == 0x3dc00000u) return rt == vec;                       // LDR Q, [Xn, #uimm]
    if ((w & 0xffe00000u) == 0x3cc00000u && ((w >> 10) & 3u) != 2u) return rt == vec;   // LDUR / post / pre
    if ((w & 0xffe00c00u) == 0x3ce00800u) return rt == vec;                       // LDR Q, [Xn, Xm{, ext}]
    if ((w & 0xff000000u) == 0x9c000000u) return rt == vec;                       // LDR Q, literal
    if ((w & 0xffc00000u) == 0xad400000u || (w & 0xffc00000u) == 0xacc00000u ||   // LDP Q offset / post
        (w & 0xffc00000u) == 0xadc00000u || (w & 0xffc00000u) == 0xac400000u)     // LDP Q pre / LDNP Q
        return rt != rt2 && (rt == vec || rt2 == vec);
    return false;
}

// MOVI / MVNI (not the ORR/BIC forms, not FMOV): the written constant.
bool modified_immediate_value(std::uint32_t w, Value& value) {
    if ((w & 0x9ff80400u) != 0x0f000400u || bit(w, 11)) return false;
    const bool q = bit(w, 30), opb = bit(w, 29);
    const unsigned cmode = bits(w, 15, 12);
    if (cmode == 0xf) return false;
    const std::uint64_t imm8 = (bits(w, 18, 16) << 5) | bits(w, 9, 5);
    std::uint64_t imm64 = 0;
    bool invert = false;
    switch (cmode >> 1) {
    case 0: case 1: case 2: case 3:
        if (cmode & 1) return false;   // ORR / BIC
        imm64 = rep32(static_cast<std::uint32_t>(imm8 << (8 * (cmode >> 1))));
        invert = opb;
        break;
    case 4: case 5:
        if (cmode & 1) return false;
        imm64 = rep16(static_cast<std::uint16_t>(imm8 << (8 * ((cmode >> 1) & 1))));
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
    const auto v = invert ? ~imm64 : imm64;
    value = {v, q ? v : 0};
    return true;
}

// VEX-aware move/extract helpers so AVX hosts stay cleanly in VEX space.
void emit_vmovd_to_gpr(x64::Assembler& a, bool avx, Gp d, Xmm s) {
    if (avx) a.vex_rr({1, 1, 0x7e, false}, false, x64::id(s), 0, x64::id(d));
    else a.movd(d, s);
}
void emit_vmovd_from_gpr(x64::Assembler& a, bool avx, Xmm d, Gp s) {
    if (avx) a.vex_rr({1, 1, 0x6e, false}, false, x64::id(d), 0, x64::id(s));
    else a.movd(d, s);
}
void emit_vmovq_to_gpr(x64::Assembler& a, bool avx, Gp d, Xmm s) {
    if (avx) a.vex_rr({1, 1, 0x7e, true}, false, x64::id(s), 0, x64::id(d));
    else a.movq(d, s);
}
void emit_vpmovmskb(x64::Assembler& a, bool avx, Gp d, Xmm s) {
    if (avx) a.vex_rr({1, 1, 0xd7, false}, false, x64::id(d), 0, x64::id(s));
    else a.pmovmskb(d, s);
}
void emit_vmovmskps(x64::Assembler& a, bool avx, Gp d, Xmm s) {
    if (avx) a.vex_rr({0, 1, 0x50, false}, false, x64::id(d), 0, x64::id(s));
    else a.movmskps(d, s);
}
void emit_vmovdqu_load(x64::Assembler& a, bool avx, Xmm d, const Mem& m) {
    if (avx) a.vex_rm({2, 1, 0x6f, false}, false, x64::id(d), 0, m);
    else a.movdqu(d, m);
}
void emit_vmovdqu_store(x64::Assembler& a, bool avx, const Mem& m, Xmm s) {
    if (avx) a.vex_rm({2, 1, 0x7f, false}, false, x64::id(s), 0, m);
    else a.movdqu(m, s);
}
void emit_vmovups_load(x64::Assembler& a, bool avx, Xmm d, const Mem& m) {
    if (avx) a.vex_rm({0, 1, 0x10, false}, false, x64::id(d), 0, m);
    else a.movups(d, m);
}
void emit_vmovups_store(x64::Assembler& a, bool avx, const Mem& m, Xmm s) {
    if (avx) a.vex_rm({0, 1, 0x11, false}, false, x64::id(s), 0, m);
    else a.movups(m, s);
}

// t = (src == value) per 32-bit lane (all ones / zeros), src in a register or memory.
void lanes_equal(V& v, Xmm t, const Src& src, const Value& value) {
    if (!src.is_mem) {
        v.op(op::pcmpeqd, t, src.reg, v.k(Const128{value.lo, value.hi}));
        return;
    }
    v.un(op::movdqa, t, v.k(Const128{value.lo, value.hi}));
    v.op(op::pcmpeqd, t, t, src.mem);
}

} // namespace

namespace {

bool is_smull_smlal_h_elem(std::uint32_t w, bool accumulate) {
    return (w & 0xbfc0f400u) == (accumulate ? 0x0f402000u : 0x0f40a000u);
}

unsigned h_element_index(std::uint32_t w) { return (bits(w, 11, 11) << 2) | (bits(w, 21, 21) << 1) | bits(w, 20, 20); }

// SMULL|SMLAL + SMLAL by element into one accumulator (emit_mull_pair below).
struct MullPair {
    unsigned rd, ra, rb, rm, i, j;
    bool q, acc;
};

bool match_mull_pair(std::span<const std::uint32_t> words, MullPair& p) {
    if (words.size() < 2 || !neon_on(neon_no_mull_pair)) return false;
    const auto w0 = words[0], w1 = words[1];
    p.acc = is_smull_smlal_h_elem(w0, true);
    if (!p.acc && !is_smull_smlal_h_elem(w0, false)) return false;
    if (!is_smull_smlal_h_elem(w1, true)) return false;
    p.rd = w0 & 31u;
    p.ra = (w0 >> 5) & 31u;
    p.rm = (w0 >> 16) & 15u;
    p.rb = (w1 >> 5) & 31u;
    p.q = bit(w0, 30);
    p.i = h_element_index(w0);
    p.j = h_element_index(w1);
    return bit(w1, 30) == p.q && (w1 & 31u) == p.rd && ((w1 >> 16) & 15u) == p.rm && p.rb != p.rd && p.rm != p.rd;
}

} // namespace

// Tier 2: by-element multiplies read their broadcast element precomputed after
// Vm's definitions (EmitContext::vec_derived) instead of shuffling it out each
// time (8-tap filters keep the taps in one register across the loop). Kinds:
// 16 + i = halfword i in every lane (MUL/MLA/MLS .4H/.8H), 24 + k = word k in
// every lane (MUL/MLA/MLS .2S/.4S; halfwords 2k, 2k+1 for SMULL/SMLAL/SMLSL by
// an even element and the long-multiply pairs). TRANSMUTE_FX_NEON=noelemderived.
unsigned element_derived_kind(std::uint32_t w) {
    if ((w & 0x9f000400u) != 0x0f000000u || !neon_on(neon_no_elem_derived)) return 0;   // vector x indexed element
    const bool u = bit(w, 29);
    const unsigned size = bits(w, 23, 22), opc = bits(w, 15, 12);
    const bool mul = (opc == 0x8 && !u) || ((opc == 0x0 || opc == 0x4) && u);
    if (mul && size == 1) return 16 + h_element_index(w);
    if (mul && size == 2) return 24 + ((bits(w, 11, 11) << 1) | bits(w, 21, 21));
    const bool smull = !u && (opc == 0xa || opc == 0x2 || opc == 0x6) && size == 1;
    if (smull && neon_on(neon_old_mull_elem) && (h_element_index(w) & 1u) == 0) return 24 + h_element_index(w) / 2;
    return 0;
}

// Tier 2: widening ops on bytes (three different, size 0: [SU]ADDL/SUBL,
// [SU]ADDW/SUBW, [SU]MULL/MLAL/MLSL, low or high halves) read a source widened
// after its definitions (blend masks set once per row or block): kind 40 +
// 2 * signed + high. `which`: 0 = Vn, 1 = Vm; 0 if that source is not widened.
// TRANSMUTE_FX_NEON=nowidenderived.
unsigned widen_derived_kind(std::uint32_t w, unsigned which) {
    if ((w & 0x9f200c00u) != 0x0e200000u || bits(w, 23, 22) != 0 || !neon_on(neon_no_widen_derived)) return 0;
    const unsigned opc = bits(w, 15, 12);
    const bool both = opc == 0x0 || opc == 0x2 || opc == 0x8 || opc == 0xa || opc == 0xc;
    const bool m_only = opc == 0x1 || opc == 0x3;
    if (!(both || (m_only && which == 1))) return 0;
    return 40 + (bit(w, 29) ? 0u : 2u) + (bit(w, 30) ? 1u : 0u);
}

// The kind a long-multiply pair at words[0] reads (its elements a word apart), else 0.
unsigned mull_pair_derived_kind(std::span<const std::uint32_t> words) {
    MullPair p;
    if (!neon_on(neon_no_elem_derived) || !match_mull_pair(words, p) || p.j != p.i + 1 || (p.i & 1u)) return 0;
    return 24 + p.i / 2;
}

// TBL (not TBX) with `count` table registers: its adjusted indices, one per
// table register (emit_neon_perm.cpp), may come precomputed (tier 2).
bool tbl_word(std::uint32_t w, unsigned& rm, unsigned& count) {
    if ((w & 0xbfe09c00u) != 0x0e000000u) return false;   // TBL/TBX (q, len, op), op = TBL
    rm = (w >> 16) & 31u;
    count = ((w >> 13) & 3u) + 1;
    return true;
}

namespace {

// Counts of set lane masks (macOS Embree: any ray of a packet of eight left?):
//   CMLT Vt.4S, Va.4S, #0      SSRA Vt.4S, Vb.4S, #31      ADDV Sd, Vt.4S
//   SSRA Vt.4S, Vb.4S, #31     ADDV Sd, Vt.4S              (Vt holds lane masks)
//   ADD  Vt.4S, Va.4S, Vb.4S   ADDV Sd, Vt.4S              (Va and Vb hold lane masks)
// each with an optional FMOV Wt, Sd. The sum is minus the number of negative
// lanes of a and b. Exact for any input of the first form (CMLT and SSRA #31
// read only signs) and for lane masks in the others, whose sign is the lane.
struct MaskCount {
    unsigned rd{}, t{}, a{}, b{};   // ADDV destination, accumulator, the two sources
    unsigned lanes{};               // registers that must hold lane masks (bit per register)
    unsigned consumed{};
    bool extract{};
    unsigned wt{};
};

bool match_mask_count(std::span<const std::uint32_t> words, MaskCount& m) {
    if (words.size() < 2) return false;
    const auto w0 = words[0];
    unsigned i = 1;   // index of the ADDV
    m.t = w0 & 31u;
    if ((w0 & 0xffe0fc00u) == 0x4ea08400u) {          // ADD Vt.4S, Va.4S, Vb.4S
        m.a = (w0 >> 5) & 31u;
        m.b = (w0 >> 16) & 31u;
        m.lanes = (1u << m.a) | (1u << m.b);
    } else if ((w0 & 0xfffffc00u) == 0x4f211400u) {   // SSRA Vt.4S, Vb.4S, #31
        m.a = m.t;
        m.b = (w0 >> 5) & 31u;
        m.lanes = 1u << m.a;
    } else if ((w0 & 0xfffffc00u) == 0x4ea0a800u && words.size() >= 3 &&   // CMLT Vt.4S, Va.4S, #0
               (words[1] & 0xfffffc1fu) == (0x4f211400u | m.t)) {
        m.a = (w0 >> 5) & 31u;
        m.b = (words[1] >> 5) & 31u;
        if (m.b == m.t) m.b = m.a;   // reads CMLT's result: the same signs
        i = 2;
    } else {
        return false;
    }
    const auto addv = words[i];
    if ((addv & 0xfffffc00u) != 0x4eb1b800u || ((addv >> 5) & 31u) != m.t) return false;   // ADDV Sd, Vt.4S
    m.rd = addv & 31u;
    m.consumed = i + 1;
    if (words.size() > i + 1 && (words[i + 1] & 0xfffffc00u) == 0x1e260000u && ((words[i + 1] >> 5) & 31u) == m.rd) {
        m.extract = true;
        m.wt = words[i + 1] & 31u;
        ++m.consumed;
    }
    return true;
}

} // namespace

unsigned mask_fact_want(std::span<const std::uint32_t> words, FamilyFactWant* out) {
    if (unsigned rm, count; tbl_word(words[0], rm, count) && neon_on(neon_no_tbl_derived)) {
        for (unsigned k = 0; k < count; ++k)
            out[k] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(rm), {k, 0}};
        return count;
    }
    if (const unsigned kind = mull_pair_derived_kind(words)) {
        out[0] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>((words[0] >> 16) & 15u), {kind, 0}};
        return 1;
    }
    if (const unsigned kind = element_derived_kind(words[0])) {
        const unsigned size = bits(words[0], 23, 22);
        out[0] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(bits(words[0], 19, 16) | (size == 2 ? bits(words[0], 20, 20) << 4 : 0u)),
                  {kind, 0}};
        return 1;
    }
    if (const unsigned km = widen_derived_kind(words[0], 1)) {
        unsigned count = 0;
        out[count++] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(bits(words[0], 20, 16)), {km, 0}};
        if (const unsigned kn = widen_derived_kind(words[0], 0))
            out[count++] = {FamilyFactWant::K::derived, static_cast<std::uint8_t>(bits(words[0], 9, 5)), {kn, 0}};
        return count;
    }
    // BSL/BIT/BIF with a proven 32-bit all-ones/all-zeros lane mask lowers to
    // a single 1-uop vblendvps with zero scratch XMM registers.
    if ((words[0] & 0xbf20fc00u) == 0x2e201c00u) {
        const unsigned size = (words[0] >> 22) & 3u;
        if (size != 0) {
            const unsigned mask_reg = size == 1 ? (words[0] & 31u) : ((words[0] >> 16) & 31u);
            out[0] = {FamilyFactWant::K::lane_masks, static_cast<std::uint8_t>(mask_reg), {}};
            return 1;
        }
    }
    if (!neon_on(neon_no_mask_fusion)) return 0;
    if (MaskCount c; match_mask_count(words, c)) {
        if (!c.lanes) return 0;
        out[0] = {FamilyFactWant::K::lane_masks, static_cast<std::uint8_t>(c.a), {}};
        out[1] = {FamilyFactWant::K::lane_masks, static_cast<std::uint8_t>(c.b), {}};
        return 2;
    }
    MaskIdiom m;
    bool hi;
    if (!match_movemask(words, m, hi)) return 0;
    unsigned n = 0;
    if (!m.weighted) out[n++] = {FamilyFactWant::K::value, static_cast<std::uint8_t>(m.shifts), kLaneIndex};
    if (!m.ushr) {
        out[n++] = {FamilyFactWant::K::value, static_cast<std::uint8_t>(m.rm), m.weighted ? kWeights : kOnes32};
        if (!hi) out[n++] = {FamilyFactWant::K::lane_masks, static_cast<std::uint8_t>(m.rn), {}};
    }
    return n;
}

FamilyFactDef mask_fact_def(std::uint32_t w, unsigned vec, Value& value) {
    if ((w & 31u) == vec && modified_immediate_value(w, value)) return FamilyFactDef::constant;
    if ((w & 31u) == vec && is_lane_mask_compare(w)) return FamilyFactDef::lane_masks;
    if (is_q_load(w, vec)) return FamilyFactDef::load128;
    return FamilyFactDef::unknown;
}

// Invert the byte equality mask without touching EFLAGS. A matching
// vector leaves a zero word, so two adjacent guards still share a CMP.
void mask_fact_check(EmitContext& ctx, Xmm reg, bool in_reg, const Mem& slot, const Value& value, const Mem& flag) {
    auto& as = ctx.as();
    begin_instruction_constants(as);
    V v(ctx);
    const Xmm t = ctx.temp_vec();
    const Gp r = ctx.temp_gpr();
    Src src;
    src.is_mem = !in_reg;
    src.reg = reg;
    src.mem = slot;
    lanes_equal(v, t, src, value);
    emit_vpmovmskb(as, v.avx, r, t);
    as.not_(32, r);
    as.mov(16, flag, r);
    flush_instruction_constants(as);
}

// Derived value `kind` of TBL's index vector: idx - 16 * kind with bit 7
// set where it lies outside [0, 16) (pshufb then zeroes the lane). Kinds 16+:
// broadcast elements (element_derived_kind); 40+: widened bytes
// (widen_derived_kind).
void tbl_derive(EmitContext& ctx, Xmm src, unsigned kind, const Mem& out) {
    auto& as = ctx.as();
    begin_instruction_constants(as);
    V v(ctx);
    const Xmm t = ctx.temp_vec();
    if (kind >= 40) {
        widen(v, 0, (kind & 2u) != 0, (kind & 1u) != 0, t, src);
    } else if (kind >= 24) {
        v.pshufd(t, src, static_cast<std::uint8_t>((kind - 24) * 0x55));
    } else if (kind >= 16) {
        dup_element(v, 1, t, src, kind - 16);
    } else if (kind == 0) {
        v.op(op::paddusb, t, src, splat8(0x70));
    } else {
        v.op(op::psubb, t, src, splat8(static_cast<std::uint8_t>(16 * kind)));
        v.op(op::paddusb, t, t, splat8(0x70));
    }
    emit_vmovdqu_store(as, v.avx, out, t);
    flush_instruction_constants(as);
}

namespace {

unsigned emit_movemask(EmitContext& ctx, std::span<const std::uint32_t> words) {
    MaskIdiom m;
    bool hi;
    if (!neon_on(neon_no_mask_fusion) || !match_movemask(words, m, hi)) return 0;
    const unsigned consumed = (m.extract && !m.weighted ? 4u : 3u) + hi;
    if (hi) {
        if (m.rn != m.rd && !ctx.vec_dead_after(consumed, m.rn)) return 0;
        m.inv = !m.inv;   // compare m >= n, then exchange AND and BIC
    }
    for (const unsigned t : {m.t0, m.t1})
        if (t != m.rd && !ctx.vec_dead_after(consumed, t)) return 0;   // an observable intermediate
    using K = EmitContext::VecFact::K;
    const auto counts_fact = m.weighted ? EmitContext::VecFact{K::exact, {}} : ctx.vec_fact(m.shifts, kLaneIndex);
    const auto mask_fact = m.ushr ? EmitContext::VecFact{K::exact, {}} : ctx.vec_fact(m.rm, m.weighted ? kWeights : kOnes32);
    // AND 1 keeps bit 0; MOVMSKPS reads bit 31. Equal for lane masks.
    const bool sign_is_bit0 = hi || m.ushr || ctx.vec_lane_masks(m.rn);
    if (m.weighted && !sign_is_bit0) return 0;
    // Two adjacent mismatch flags can be checked together: both must be zero.
    const bool exact = counts_fact.k == K::exact && mask_fact.k == K::exact;
    const EmitContext::VecFact* flag = nullptr;
    bool pair = false;
    bool inline_counts = false, inline_mask = false;
    if (!exact) {
        if (counts_fact.k == K::flag && mask_fact.k == K::exact) flag = &counts_fact;
        else if (mask_fact.k == K::flag && counts_fact.k == K::exact) flag = &mask_fact;
        else if (counts_fact.k == K::flag && mask_fact.k == K::flag &&
                 counts_fact.flag.base == Gp::r15 && mask_fact.flag.base == Gp::r15 &&
                 counts_fact.flag.index == Gp::none && mask_fact.flag.index == Gp::none &&
                 mask_fact.flag.disp == counts_fact.flag.disp + 2) {
            flag = &counts_fact;
            pair = true;
        } else {
            inline_counts = counts_fact.k != K::exact;
            inline_mask = mask_fact.k != K::exact;
        }
    }
    if (!exact && !features().avx2) return 0;   // the general path uses vpsllvd/vpsrlvd
    if (hi && (inline_counts || inline_mask)) return 0;   // keep the compare separate under scratch pressure

    const bool defer = !exact && ctx.can_defer_cold();
    if (m.weighted && !exact && (!flag || !defer)) return 0;
    const bool flags_live = ctx.host_flags_live();
    const bool invert_bits = m.inv && !flags_live;
    if (exact && invert_bits) ctx.clobber_host_flags();
    // A preceding compare often still feeds a later B.cond: a guard with RCX
    // (JRCXZ) keeps the host flags; when host flags are dead, a direct flag
    // compare avoids RCX/JRCXZ and macro-fuses with jne.
    Gp counter = Gp::none;
    if (!exact) {
        if (!flags_live) {
            ctx.clobber_host_flags();
        } else {
            counter = neon_on(neon_mask_no_rcx) ? ctx.temp_gpr_prefer(Gp::rcx) : Gp::none;
            if (counter == Gp::none) ctx.clobber_host_flags();
        }
    }
    V v(ctx);
    auto& a = v.a;
    // Rule 5: every operand and temp before the first label. The shift and
    // mask sources stay in memory when they are there: only the general
    // path (or an inline comparison) reads them.
    Xmm n;
    if (hi) {
        const Xmm rhs = ctx.read_vec(bits(words[0], 20, 16));
        const Src lhs = source(ctx, bits(words[0], 9, 5));
        n = v.temp();
        v.op(kMaxU[2], n, rhs, lhs, true);
        v.op(kCmpEq[2], n, n, rhs, true);
    } else {
        n = in_reg(ctx, source(ctx, m.rn));
    }
    // A source only the general path reads stays in its slot when that is
    // current (no load on the short path); else it is already in a register.
    const auto lazy = [&](unsigned index) {
        Src s;
        s.guest = index;
        if (ctx.vec_slot(index, s.mem)) s.is_mem = true;
        else s = source(ctx, index);
        return s;
    };
    Src counts{}, mask{};
    if (!exact) {
        if (!m.weighted) counts = inline_counts ? source(ctx, m.shifts) : lazy(m.shifts);
        if (!m.ushr) mask = inline_mask ? source(ctx, m.rm) : lazy(m.rm);
        else if (hi) {
            // Even on a counts mismatch, USHR #31 of a full mask is
            // exactly BIC {1,1,1,1}, complemented_mask.
            m.ushr = false;
            mask.is_mem = true;
            mask.mem = v.k(splat32(1));
        }
    }
    const bool need_inline_cmp = inline_counts || inline_mask;
    const Xmm t0 = ((!exact && (!defer || need_inline_cmp)) || !sign_is_bit0 || (m.inv && !invert_bits)) ? ctx.temp_vec() : Xmm{};
    const Xmm t1 = (!exact && (!defer || inline_mask)) ? ctx.temp_vec() : Xmm{};
    const Xmm t2 = (!exact && !defer) ? ctx.temp_vec() : Xmm{};
    const Gp guard = !exact && (counter != Gp::none || need_inline_cmp)
                         ? (counter != Gp::none ? counter : ctx.temp_gpr())
                         : Gp::none;
    const Gp out = m.extract ? ctx.write_gpr(m.wt) : ctx.temp_gpr();
    // The destination too: allocated after the labels it could evict a dirty
    // cached register there, a write-back retry that leaves the whole region
    // without write-back (every vector result stored at once). Allocating it
    // early is safe: dst is written only by the final MOVD, after every read
    // of n, the counts and the mask (also when one of them is Vd: its host
    // or its unchanged slot still holds the old value until then). When the
    // fused FMOV extracts the result to Wt and Vd is dead immediately after,
    // skip writing Vd (saves MOVD and frees an XMM register).
    const bool drop_vd = m.extract && ctx.vec_dead_after(consumed, m.rd);
    const Xmm dst = drop_vd ? Xmm{} : ctx.write_vec(m.rd);
    const auto fast = a.new_label(), done = a.new_label();
    // {0,1,2,3} shifts of single bits: the sum is the lane bit mask.
    const auto short_form = [&] {
        Xmm x = n;
        if (!sign_is_bit0) {
            v.pslld(t0, x, 31);
            x = t0;
        }
        if (m.inv && !invert_bits) {
            if (hi) {
                v.ones(t0);
                v.pxor(t0, x, t0);
            } else v.not_(t0, x);
            x = t0;
        }
        emit_vmovmskps(a, v.avx, out, x);
        if (invert_bits) a.xor_(32, out, 15);
    };

    if (!exact) {
        if (flag) {
            if (counter == Gp::none) a.cmp(pair ? 32 : 16, flag->flag, 0);
            else if (pair) a.mov(32, counter, flag->flag);
            else a.movzx(32, counter, flag->flag, 16);
        } else {
            if (inline_counts) lanes_equal(v, t0, counts, kLaneIndex);
            if (inline_mask) {
                lanes_equal(v, t1, mask, kOnes32);
                if (inline_counts) v.pand(t0, t0, t1);
                else v.mov(t0, t1);
            }
            emit_vmovmskps(a, v.avx, guard, t0);
            if (counter != Gp::none) a.lea(64, counter, x64::ptr(counter, -15));
            else a.cmp(32, guard, 15);
        }
        if (defer) {
            const auto cold = a.new_label();
            if (counter != Gp::none) {
                a.jrcxz_short(fast);
                a.jmp(cold);
                a.bind(fast);
            } else {
                a.jcc(x64::Cond::ne, cold);
            }
            // Schedule the independent guard between the lane compare and
            // MOVMSKPS. Keep CMP/JNE together and skip the vector-to-GPR
            // transfer entirely on the fallback path.
            short_form();
            a.bind(done);
            if (!drop_vd) {
                emit_vmovd_from_gpr(a, v.avx, dst, out);   // every source is consumed
                ctx.note_vec_zero_above(m.rd, 32);
            }

            const Mem neg1 = m.weighted ? Mem{} : v.k(splat32(0xffffffffu));
            std::uint32_t used = 1u << x64::id(n);
            if (!drop_vd) used |= 1u << x64::id(dst);
            if (!m.weighted && !counts.is_mem) used |= 1u << x64::id(counts.reg);
            if (!m.ushr && !mask.is_mem) used |= 1u << x64::id(mask.reg);
            const auto pick_free = [&]() {
                for (unsigned r = 0; r < 16; ++r) {
                    if (!((used >> r) & 1u)) {
                        used |= 1u << r;
                        return x64::xmm(r);
                    }
                }
                throw std::logic_error("neon: no free xmm for cold mask_reduce stub");
            };
            // In the weighted form VPAND consumes both sources before
            // writing its result. The shift form still needs its counts.
            const bool use_dst = m.weighted && !drop_vd;
            const Xmm ct0 = pick_free(), ct1 = pick_free(), ct2 = use_dst ? dst : pick_free();
            auto* const as = &a;
            const bool ushr = m.ushr;
            const bool weighted = m.weighted;
            const VexOp combine{1, 1, static_cast<std::uint8_t>(m.inv ? 0xdf : 0xdb), false};   // vpandn / vpand

            ctx.defer_cold([=]() {
                const auto vspill = [](unsigned slot) {
                    return x64::ptr(Gp::r15, ctx_disp(offsetof(GuestContext, vspill) + 16u * slot));
                };
                as->bind(cold);
                if (!weighted) {
                    emit_vmovups_store(*as, true, vspill(28), ct0);
                    emit_vmovups_store(*as, true, vspill(29), ct1);
                }
                if (!use_dst) emit_vmovups_store(*as, true, vspill(30), ct2);

                if (ushr) {
                    as->vex_rr({1, 1, 0x72, false}, false, 2, x64::id(ct2), x64::id(n));   // vpsrld ct2, n, 31
                    as->db(31);
                } else if (mask.is_mem) {
                    as->vex_rm(combine, false, x64::id(ct2), x64::id(n), mask.mem);
                } else {
                    as->vex_rr(combine, false, x64::id(ct2), x64::id(n), x64::id(mask.reg));
                }
                if (!weighted) {
                    Xmm c = ct1;
                    if (counts.is_mem) emit_vmovdqu_load(*as, true, c, counts.mem);
                    else c = counts.reg;
                    as->vex_rr({1, 1, 0x72, false}, false, 6, x64::id(ct1), x64::id(c));     // vpslld ct1, c, 24
                    as->db(24);
                    as->vex_rr({1, 1, 0x72, false}, false, 4, x64::id(ct1), x64::id(ct1));   // vpsrad ct1, ct1, 24
                    as->db(24);
                    as->vex_rr(vop::vpsllvd, false, x64::id(ct0), x64::id(ct2), x64::id(ct1));
                    as->vex_rm({1, 2, 0x0a, false}, false, x64::id(ct1), x64::id(ct1), neg1);   // vpsignd
                    as->vex_rr(vop::vpsrlvd, false, x64::id(ct2), x64::id(ct2), x64::id(ct1));
                    as->vex_rr({1, 1, 0xeb, false}, false, x64::id(ct2), x64::id(ct2), x64::id(ct0));   // vpor
                }
                as->vex_rr({1, 2, 0x02, false}, false, x64::id(ct2), x64::id(ct2), x64::id(ct2));   // vphaddd
                as->vex_rr({1, 2, 0x02, false}, false, x64::id(ct2), x64::id(ct2), x64::id(ct2));   // vphaddd
                emit_vmovd_to_gpr(*as, true, out, ct2);

                if (!use_dst) emit_vmovups_load(*as, true, ct2, vspill(30));
                if (!weighted) {
                    emit_vmovups_load(*as, true, ct1, vspill(29));
                    emit_vmovups_load(*as, true, ct0, vspill(28));
                }
                as->jmp(done);
            });
            return consumed;
        }
        if (counter != Gp::none) a.jrcxz_short(fast);
        else a.jcc_short(x64::Cond::e, fast);

        // General path. t2 = the first instruction's result.
        if (m.ushr) v.psrld(t2, n, 31);
        else v.op(m.inv ? op::pandn : op::pand, t2, n, mask);
        Xmm c = t1;   // signed low bytes of the counts
        if (counts.is_mem) emit_vmovdqu_load(a, v.avx, c, counts.mem);
        else c = counts.reg;
        v.pslld(t1, c, 24);
        v.psrad(t1, t1, 24);
        v.vex3(vop::vpsllvd, t0, t2, t1);          // counts 0..31 (larger and negative ones: 0)
        v.op(op::psignd, t1, t1, v.k(splat32(0xffffffffu)));   // -counts
        v.vex3(vop::vpsrlvd, t2, t2, t1);          // counts -1..-31 (others: 0, or count 0: x)
        v.por(t2, t2, t0);                          // count 0: x | x
        v.op(op::phaddd, t2, t2, t2);
        v.op(op::phaddd, t2, t2, t2);
        emit_vmovd_to_gpr(a, v.avx, out, t2);
        a.jmp_short(done);
        a.bind(fast);
    }
    short_form();
    a.bind(done);
    if (!drop_vd) {
        emit_vmovd_from_gpr(a, v.avx, dst, out);   // every source is consumed
        ctx.note_vec_zero_above(m.rd, 32);
    }
    return consumed;
}

// Mask counts (match_mask_count): the signs of both sources packed to eight
// bytes, then counted. With live host flags the lanes that are not negative
// are summed instead (count - 8 is the result), which leaves EFLAGS alone.
unsigned emit_mask_count(EmitContext& ctx, std::span<const std::uint32_t> words) {
    MaskCount m;
    if (!neon_on(neon_no_mask_fusion) || !match_mask_count(words, m)) return 0;
    if (m.lanes && !(ctx.vec_lane_masks(m.a) && (m.b == m.a || !((m.lanes >> m.b) & 1u) || ctx.vec_lane_masks(m.b))))
        return 0;
    if (m.t != m.rd && !ctx.vec_dead_after(m.consumed, m.t)) return 0;
    const bool flags_live = ctx.host_flags_live();
    if (!flags_live) ctx.clobber_host_flags();
    V v(ctx);
    const auto [a, b] = bin_operands(ctx, source(ctx, m.a), source(ctx, m.b), true);
    const Xmm t = v.temp();
    const Gp out = m.extract ? ctx.write_gpr(m.wt) : ctx.temp_gpr();
    const bool drop_vd = m.extract && ctx.vec_dead_after(m.consumed, m.rd);
    const Xmm d = drop_vd ? Xmm{} : ctx.write_vec(m.rd);
    v.op(op::packssdw, t, a, b, true);          // saturation keeps the signs
    v.op(op::packsswb, t, t, Const128{0, 0});
    if (flags_live) {
        v.op(op::pandn, t, t, Const128{rep8(0x80), 0});
        v.op(op::psadbw, t, t, Const128{0, 0});
        v.psrld(t, t, 7);
        emit_vmovd_to_gpr(v.a, v.avx, out, t);
        v.a.lea(32, out, x64::ptr(out, -8));
    } else {
        emit_vpmovmskb(v.a, v.avx, out, t);
        v.a.popcnt(32, out, out);
        v.a.neg(32, out);
    }
    if (!drop_vd) {
        emit_vmovd_from_gpr(v.a, v.avx, d, out);
        ctx.note_vec_zero_above(m.rd, 32);
    }
    return m.consumed;
}

// ADDV Sd, Vn.4S; FMOV Wt, Sd with Vd dead after: the sum goes straight to
// Wt, without clearing the bits of Vd above it.
unsigned emit_addv_extract(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (!neon_on(neon_no_mask_fusion) || words.size() < 2 || (words[0] & 0xfffffc00u) != 0x4eb1b800u) return 0;
    const unsigned rd = words[0] & 31u;
    if ((words[1] & 0xffffffe0u) != (0x1e260000u | (rd << 5)) || !ctx.vec_dead_after(2, rd)) return 0;
    V v(ctx);
    const Xmm n = ctx.read_vec((words[0] >> 5) & 31u);
    const Gp out = ctx.write_gpr(words[1] & 31u);
    const Xmm t = v.temp();
    hsum32(v, t, n);
    emit_vmovd_to_gpr(v.a, v.avx, out, t);
    return 2;
}

// ARM64 64-bit logical bitmask immediate decoder (AND/ANDS/TST X-forms).
bool decode_bitmask64(std::uint32_t w, std::uint64_t& mask) {
    const unsigned n = (w >> 22) & 1u;
    const unsigned immr = (w >> 16) & 0x3fu;
    const unsigned imms = (w >> 10) & 0x3fu;
    const unsigned pattern = (n << 6) | (~imms & 0x3fu);
    if (pattern == 0) return false;
    const unsigned len = static_cast<unsigned>(std::bit_width(pattern)) - 1;
    if (len < 1 || len > 6u) return false;
    const unsigned esize = 1u << len;
    const unsigned levels = esize - 1;
    const unsigned s = imms & levels, r = immr & levels;
    if (s == levels) return false;
    const std::uint64_t emask = esize == 64 ? ~0ULL : (1ULL << esize) - 1;
    const std::uint64_t welem = (s + 1 == 64) ? ~0ULL : (1ULL << (s + 1)) - 1;
    const std::uint64_t elem = r == 0 ? welem : (((welem >> r) | (welem << (esize - r))) & emask);
    std::uint64_t result = 0;
    for (unsigned b = 0; b < 64u; b += esize) result |= elem << b;
    mask = result;
    return true;
}

// Conservative straight-line A64 decoder for pure, non-faulting, non-branching
// GPR instructions. Used only to prove a GPR or NZCV is overwritten before any
// read, fault, branch, or region exit inside `words` (which never crosses a
// branch target / leader).
struct PureGprOp {
    std::uint32_t read_mask{};
    std::uint32_t write_mask{};
    bool reads_flags{};
    bool writes_flags{};
    bool foldable{};   // non-flag ADD/SUB or MOVZ/MOVN that core may fold into a following load
};

bool decode_pure_gpr(std::uint32_t w, PureGprOp& op) {
    op = {};
    const unsigned rd = w & 31u;
    const unsigned rn = (w >> 5) & 31u;
    const unsigned rm = (w >> 16) & 31u;
    const bool sf = ((w >> 31) & 1u) != 0;

    // Move wide immediate: MOVN (opc=0), MOVZ (opc=2), MOVK (opc=3; reads Rd).
    if ((w & 0x1f800000u) == 0x12800000u) {
        const unsigned opc = (w >> 29) & 3u;
        const unsigned hw = (w >> 21) & 3u;
        if (opc == 1u || (!sf && (hw & 2u))) return false;
        if (rd < 31u) {
            op.write_mask = 1u << rd;
            if (opc == 3u) op.read_mask = 1u << rd;
        }
        op.foldable = true;
        return true;
    }
    // Add/subtract immediate: ADD/ADDS/SUB/SUBS.
    if ((w & 0x1f800000u) == 0x11000000u) {
        const bool s = ((w >> 29) & 1u) != 0;
        if (rn < 31u) op.read_mask = 1u << rn;
        if (rd < 31u) op.write_mask = 1u << rd;
        op.writes_flags = s;
        op.foldable = !s;
        return true;
    }
    // Add/subtract shifted register: ADD/ADDS/SUB/SUBS.
    if ((w & 0x1f200000u) == 0x0b000000u) {
        const unsigned shift = (w >> 22) & 3u;
        const unsigned imm6 = (w >> 10) & 0x3fu;
        if (shift == 3u || (!sf && (imm6 & 0x20u))) return false;
        const bool s = ((w >> 29) & 1u) != 0;
        if (rn < 31u) op.read_mask |= 1u << rn;
        if (rm < 31u) op.read_mask |= 1u << rm;
        if (rd < 31u) op.write_mask = 1u << rd;
        op.writes_flags = s;
        op.foldable = !s;
        return true;
    }
    // Logical immediate: AND/ORR/EOR/ANDS (validate bitmask encoding).
    if ((w & 0x1f800000u) == 0x12000000u) {
        const bool n = ((w >> 22) & 1u) != 0;
        std::uint64_t dummy = 0;
        if ((!sf && n) || !decode_bitmask64(w, dummy)) return false;
        const unsigned opc = (w >> 29) & 3u;
        if (rn < 31u) op.read_mask = 1u << rn;
        if (rd < 31u) op.write_mask = 1u << rd;
        op.writes_flags = opc == 3u;
        return true;
    }
    // Logical shifted register: AND/BIC/ORR/ORN/EOR/EON/ANDS/BICS.
    if ((w & 0x1f000000u) == 0x0a000000u) {
        const unsigned imm6 = (w >> 10) & 0x3fu;
        if (!sf && (imm6 & 0x20u)) return false;
        const unsigned opc = (w >> 29) & 3u;
        if (rn < 31u) op.read_mask |= 1u << rn;
        if (rm < 31u) op.read_mask |= 1u << rm;
        if (rd < 31u) op.write_mask = 1u << rd;
        op.writes_flags = opc == 3u;
        return true;
    }
    // Data-processing 1-source: RBIT, REV16, REV32/REV, CLZ, CLS.
    if ((w & 0x7fff0000u) == 0x5ac00000u) {
        const unsigned opcode = (w >> 10) & 0x3fu;
        if (opcode > 5u || (opcode == 3u && !sf)) return false;
        if (rn < 31u) op.read_mask = 1u << rn;
        if (rd < 31u) op.write_mask = 1u << rd;
        return true;
    }
    // Scalar FP-to-GPR move: FMOV Wd, Sn / FMOV Xd, Dn.
    if ((w & 0xfffffc00u) == 0x1e260000u || (w & 0xfffffc00u) == 0x9e660000u) {
        if (rd < 31u) op.write_mask = 1u << rd;
        return true;
    }
    return false;
}

bool is_known_non_faulting_or_branch(std::uint32_t w) {
    PureGprOp next{};
    if (decode_pure_gpr(w, next)) return true;
    if ((w & 0xfc000000u) == 0x14000000u) return true;   // B #imm
    if ((w & 0xff000010u) == 0x54000000u) return true;   // B.cond #imm
    if ((w & 0x7e000000u) == 0x34000000u) return true;   // CBZ / CBNZ
    if ((w & 0x7e000000u) == 0x36000000u) return true;   // TBZ / TBNZ
    return false;
}

bool gpr_dead_in_block(std::span<const std::uint32_t> words, unsigned start, unsigned reg) {
    if (reg >= 31u || start >= words.size()) return false;
    const std::uint32_t bit = 1u << reg;
    const unsigned lim = static_cast<unsigned>(std::min<std::size_t>(words.size(), start + 16u));
    for (unsigned k = start; k < lim; ++k) {
        PureGprOp op{};
        if (!decode_pure_gpr(words[k], op)) return false;
        if (op.read_mask & bit) return false;
        if (op.write_mask & bit) {
            if (op.foldable && !(k + 1u < words.size() && is_known_non_faulting_or_branch(words[k + 1u])))
                return false;
            return true;
        }
    }
    return false;
}

bool flags_dead_in_block(std::span<const std::uint32_t> words, unsigned start) {
    if (start >= words.size()) return false;
    const unsigned lim = static_cast<unsigned>(std::min<std::size_t>(words.size(), start + 16u));
    for (unsigned k = start; k < lim; ++k) {
        PureGprOp op{};
        if (!decode_pure_gpr(words[k], op)) return false;
        if (op.reads_flags) return false;
        if (op.writes_flags) return true;
    }
    return false;
}

// True when NZCV produced on the hot zero path is overwritten before any read,
// fault, or exit: either directly in straight-line code, or after pure non-flag
// ops and a B.NE (which is never taken when ZF==1, falling straight through to
// a non-leader block that overwrites NZCV; the cold non-zero path sets exact CF).
bool flags_dead_or_zf_only(std::span<const std::uint32_t> words, unsigned start) {
    if (start >= words.size()) return false;
    const unsigned lim = static_cast<unsigned>(std::min<std::size_t>(words.size(), start + 16u));
    for (unsigned k = start; k < lim; ++k) {
        if (k + 1u < words.size() && (words[k] & 0xff00001fu) == 0x54000001u)
            return flags_dead_in_block(words, k + 1u);
        PureGprOp op{};
        if (!decode_pure_gpr(words[k], op)) return false;
        if (op.reads_flags) return false;
        if (op.writes_flags) return true;
    }
    return false;
}

// Rust memchr / packedpair / teddy NEON 4-bit-per-byte movemask idiom:
//   [CMEQ Vc1.16B, Va1, Vb1; CMEQ Vc2.16B, Va2, Vb2; (AND|ORR) Vc.16B, Vc1, Vc2 |
//    AND  Vc.16B, Va.16B, Vb.16B | CMEQ Vc.16B, Va.16B, Vb.16B]
//   SHRN  Vd.8B, Vn.8H, #4
//   FMOV  Xd, Dd                 (or UMOV Xd, Vd.D[0])
//   [TST  Xd, #imm64 | ANDS Xd2, Xd, #imm64 | AND Xd2, Xd, #imm64 |
//    TST  Xd, Xd     | CMP  Xd, #0          | peeked CBZ/CBNZ/TST on Xd]
//
// In search loops (ripgrep), the input vector is all-zero on 99.9% of
// iterations:
//  * For single or dual CMEQ.16B [+ AND/ORR] + SHRN + FMOV [+ tail], every
//    byte of Vc is 0x00 or 0xFF, so VPMOVMSKB out32, Vc; TEST out32, out32;
//    JNE cold leaves exact out = 0, exact Vd = 0 (when Vc aliases Vd), and
//    exact EFLAGS (ZF=1, SF=0, CF=0, OF=0) with zero dead zero-path clears.
//  * For AND.16B (with Vc dead or overwritten by Vd) + SHRN + FMOV [+ tail],
//    VPTEST Va, Vb; JNE cold skips VPAND, VPSRLW, VPSHUFB, VMOVQ and MOVABS
//    on the hot path for arbitrary 128-bit inputs (including Teddy masks).
//  * For standalone SHRN + FMOV [+ tail], VPTEST Vn, Vn; JNE cold short-circuits
//    all-zero chunks identically (skipping VPXOR when Vd == Vn, and skipping
//    dead GPR/flag clears when proven overwritten before any observation).
// Any non-zero input jumps to the exact cold path, preserving bit-exact Vd,
// Xd, Xd2 and NZCV for every possible 128-bit vector.
unsigned emit_shrn_movemask(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (!neon_on(neon_no_mask_fusion) || words.size() < 2) return 0;
    V v(ctx);
    if (!v.avx) return 0;

    enum class Prefix : std::uint8_t { none, and16, cmeq16, cmeq2_and16, cmeq2_orr16 };
    enum class Tail : std::uint8_t { none, tst_imm, ands_imm, and_imm, tst_self, cmp_zero, peek_test };

    struct Match {
        Prefix prefix{Prefix::none};
        Tail tail{Tail::none};
        unsigned p_vc{}, p_va{}, p_vb{};
        unsigned p_vc1{}, p_vc2{}, p_va2{}, p_vb2{};
        unsigned vd{}, vn{}, xd{}, xd2{31};
        unsigned consumed{};
        std::uint64_t imm64{};
    };

    const auto is_xd_test_or_cbz = [](std::uint32_t wt, unsigned xd) -> bool {
        if ((wt & 0xfe00001fu) == (0xb4000000u | xd)) return true;                     // CBZ / CBNZ Xd
        if ((wt & 0xff80001fu) == 0xf200001fu && ((wt >> 5) & 31u) == xd) return true; // TST Xd, #imm
        if ((wt & 0xffe0fc1fu) == 0xea00001fu && ((wt >> 5) & 31u) == xd && ((wt >> 16) & 31u) == xd) return true;
        if (wt == (0xf100001fu | (xd << 5))) return true;                              // CMP Xd, #0
        return false;
    };

    const auto try_match = [&](Prefix prefix, Match& m) -> bool {
        const bool is_cmeq2 = prefix == Prefix::cmeq2_and16 || prefix == Prefix::cmeq2_orr16;
        const unsigned shrn_idx = is_cmeq2 ? 3u : (prefix == Prefix::none ? 0u : 1u);
        if (words.size() < shrn_idx + 2u) return false;
        const auto ws = words[shrn_idx];
        if ((ws & 0xfffffc00u) != 0x0f0c8400u) return false;   // SHRN Vd.8B, Vn.8H, #4
        const unsigned vd = ws & 31u, vn = (ws >> 5) & 31u;
        m.p_vc1 = m.p_vc2 = m.p_va2 = m.p_vb2 = 0u;
        if (is_cmeq2) {
            const auto w0 = words[0], w1 = words[1], w2 = words[2];
            if ((w0 & 0xffe0fc00u) != 0x6e208c00u || (w1 & 0xffe0fc00u) != 0x6e208c00u) return false;
            const std::uint32_t comb = prefix == Prefix::cmeq2_and16 ? 0x4e201c00u : 0x4ea01c00u;
            if ((w2 & 0xffe0fc00u) != comb) return false;
            const unsigned vc1 = w0 & 31u, va1 = (w0 >> 5) & 31u, vb1 = (w0 >> 16) & 31u;
            const unsigned vc2 = w1 & 31u, va2 = (w1 >> 5) & 31u, vb2 = (w1 >> 16) & 31u;
            const unsigned vc = w2 & 31u, vca = (w2 >> 5) & 31u, vcb = (w2 >> 16) & 31u;
            if (vc1 == vc2 || va2 == vc1 || vb2 == vc1) return false;
            if (!((vca == vc1 && vcb == vc2) || (vca == vc2 && vcb == vc1))) return false;
            if (vn != vc) return false;
            m.p_vc = vc;
            m.p_vc1 = vc1;
            m.p_va = va1;
            m.p_vb = vb1;
            m.p_vc2 = vc2;
            m.p_va2 = va2;
            m.p_vb2 = vb2;
        } else if (prefix != Prefix::none) {
            const auto wp = words[0];
            if (prefix == Prefix::and16 && (wp & 0xffe0fc00u) != 0x4e201c00u) return false;
            if (prefix == Prefix::cmeq16 && (wp & 0xffe0fc00u) != 0x6e208c00u) return false;
            const unsigned vc = wp & 31u;
            if (vn != vc) return false;
            m.p_vc = vc;
            m.p_va = (wp >> 5) & 31u;
            m.p_vb = (wp >> 16) & 31u;
        }
        const auto wf = words[shrn_idx + 1u];
        const bool is_fmov = (wf & 0xfffffc00u) == 0x9e660000u;   // FMOV Xd, Dd
        const bool is_umov = (wf & 0xfffffc00u) == 0x4e083c00u;   // UMOV Xd, Vd.D[0]
        if ((!is_fmov && !is_umov) || ((wf >> 5) & 31u) != vd) return false;
        const unsigned xd = wf & 31u;
        if (xd >= 31u) return false;

        m.prefix = prefix;
        m.vd = vd;
        m.vn = vn;
        m.xd = xd;
        m.xd2 = 31u;
        m.tail = Tail::none;
        m.consumed = shrn_idx + 2u;
        m.imm64 = 0;

        const unsigned tail_idx = shrn_idx + 2u;
        const bool flags_live = ctx.host_flags_live();
        if (words.size() > tail_idx) {
            const auto wt = words[tail_idx];
            std::uint64_t mask = 0;
            if ((wt & 0xff80001fu) == 0xf200001fu && ((wt >> 5) & 31u) == xd && decode_bitmask64(wt, mask)) {
                m.tail = Tail::tst_imm;
                m.imm64 = mask;
                m.consumed = tail_idx + 1u;
            } else if ((wt & 0xff800000u) == 0xf2000000u && ((wt >> 5) & 31u) == xd && (wt & 31u) < 31u &&
                       decode_bitmask64(wt, mask)) {
                m.tail = Tail::ands_imm;
                m.xd2 = wt & 31u;
                m.imm64 = mask;
                m.consumed = tail_idx + 1u;
            } else if (!flags_live && (wt & 0xff800000u) == 0x92000000u && ((wt >> 5) & 31u) == xd &&
                       (wt & 31u) < 31u && decode_bitmask64(wt, mask)) {
                m.tail = Tail::and_imm;
                m.xd2 = wt & 31u;
                m.imm64 = mask;
                m.consumed = tail_idx + 1u;
            } else if ((wt & 0xffe0fc1fu) == 0xea00001fu && ((wt >> 5) & 31u) == xd && ((wt >> 16) & 31u) == xd) {
                m.tail = Tail::tst_self;
                m.consumed = tail_idx + 1u;
            } else if (wt == (0xf100001fu | (xd << 5))) {
                m.tail = Tail::cmp_zero;
                m.consumed = tail_idx + 1u;
            } else if (!flags_live) {
                // Peek up to 4 instructions ahead for CBZ/CBNZ/TST on Xd (LLVM
                // often schedules a pointer ADD between FMOV and CBNZ/TST).
                const unsigned lim = static_cast<unsigned>(std::min<std::size_t>(words.size(), tail_idx + 4u));
                for (unsigned k = tail_idx; k < lim; ++k) {
                    if (is_xd_test_or_cbz(words[k], xd)) {
                        m.tail = Tail::peek_test;
                        break;
                    }
                }
            }
        }
        if ((prefix == Prefix::and16 || is_cmeq2) && m.p_vc != vd && !ctx.vec_dead_after(m.consumed, m.p_vc))
            return false;
        if (m.tail == Tail::none && (prefix != Prefix::none || !ctx.vec_dead_after(m.consumed, vd))) return false;
        if (is_cmeq2) {
            // Ensure all unpinned operands + scratch temps fit without overflowing
            // the scratch XMM pool and forcing a region retry. Each commutative
            // CMEQ pair loads at most one unpinned source (the second stays in
            // memory via vsrc() unless a free register is spare).
            const bool pair1_need = !ctx.vec_pinned(m.p_va) && !ctx.vec_pinned(m.p_vb);
            const bool pair2_shared =
                m.p_va2 == m.p_va || m.p_va2 == m.p_vb || m.p_vb2 == m.p_va || m.p_vb2 == m.p_vb;
            const bool pair2_need = !pair2_shared && !ctx.vec_pinned(m.p_va2) && !ctx.vec_pinned(m.p_vb2);
            const bool drop_vd_chk = ctx.vec_dead_after(m.consumed, vd);
            const bool keep1_chk = m.p_vc != m.p_vc1 && vd != m.p_vc1 && !ctx.vec_dead_after(m.consumed, m.p_vc1);
            const bool keep2_chk = m.p_vc != m.p_vc2 && vd != m.p_vc2 && !ctx.vec_dead_after(m.consumed, m.p_vc2);
            unsigned need_xmm = (pair1_need ? 1u : 0u) + (pair2_need ? 1u : 0u);
            if (!drop_vd_chk && !ctx.vec_pinned(vd)) ++need_xmm;
            if (keep1_chk && !ctx.vec_pinned(m.p_vc1)) ++need_xmm;
            if (keep2_chk && !ctx.vec_pinned(m.p_vc2)) ++need_xmm;
            if (drop_vd_chk) need_xmm += (!keep1_chk && !keep2_chk) ? 2u : 1u;
            else if (!keep1_chk || !keep2_chk) ++need_xmm;
            if (need_xmm > ctx.vec_scratch_avail()) return false;
        }
        return true;
    };

    Match m;
    if (!try_match(Prefix::cmeq2_and16, m) && !try_match(Prefix::cmeq2_orr16, m) &&
        !try_match(Prefix::and16, m) && !try_match(Prefix::cmeq16, m) && !try_match(Prefix::none, m))
        return 0;

    static const Const128 kTruncate0 =
        bytes_const({0, 2, 4, 6, 8, 10, 12, 14, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80});
    auto& a = v.a;
    const bool drop_vd = ctx.vec_dead_after(m.consumed, m.vd);
    const bool is_cmeq2 = m.prefix == Prefix::cmeq2_and16 || m.prefix == Prefix::cmeq2_orr16;

    // 2-word SHRN.8B #4 + FMOV with dead Vd and no following test/branch:
    // flag-free narrowing extract directly into Xd without writing Vd.
    if (m.tail == Tail::none) {
        const Xmm n = ctx.read_vec(m.vn);
        const Xmm t = v.temp();
        const Gp out = ctx.write_gpr(m.xd);
        v.psrlw(t, n, 4);
        v.pshufb(t, t, kTruncate0);
        emit_vmovq_to_gpr(a, true, out, t);
        return m.consumed;
    }

    const bool sets_flags =
        m.tail == Tail::tst_imm || m.tail == Tail::ands_imm || m.tail == Tail::tst_self || m.tail == Tail::cmp_zero;
    if (!sets_flags) ctx.clobber_host_flags();

    const bool defer = ctx.can_defer_cold();
    const bool write_and = m.tail == Tail::ands_imm || m.tail == Tail::and_imm;
    const bool drop_xd = m.tail != Tail::peek_test && gpr_dead_in_block(words, m.consumed, m.xd);
    const bool drop_xd2 = write_and && (m.xd2 == m.xd ? drop_xd : gpr_dead_in_block(words, m.consumed, m.xd2));
    const bool effective_write_and = write_and && !drop_xd2;
    const bool need_tail_imm = m.tail == Tail::tst_imm || m.tail == Tail::ands_imm || effective_write_and;
    const bool imm_fits32 = !need_tail_imm || (static_cast<std::int64_t>(m.imm64) >= INT32_MIN &&
                                               static_cast<std::int64_t>(m.imm64) <= INT32_MAX);
    const bool need_imm_gpr = need_tail_imm && !imm_fits32;
    const bool drop_vc = m.prefix == Prefix::none || m.p_vc == m.vd || ctx.vec_dead_after(m.consumed, m.p_vc);
    const bool keep_vc1 =
        is_cmeq2 && m.p_vc != m.p_vc1 && m.vd != m.p_vc1 && !ctx.vec_dead_after(m.consumed, m.p_vc1);
    const bool keep_vc2 =
        is_cmeq2 && m.p_vc != m.p_vc2 && m.vd != m.p_vc2 && !ctx.vec_dead_after(m.consumed, m.p_vc2);

    // Rule 5: allocate every operand and temp before the first label.
    Xmm n_reg{}, a_reg{}, a2_reg{};
    Src b_src{}, b2_src{};
    if (m.prefix == Prefix::none) {
        n_reg = ctx.read_vec(m.vn);
    } else {
        const auto ops1 = bin_operands(ctx, source(ctx, m.p_va), source(ctx, m.p_vb), true);
        a_reg = ops1.first;
        b_src = ops1.second;
        if (is_cmeq2) {
            const auto ops2 = bin_operands(ctx, source(ctx, m.p_va2), source(ctx, m.p_vb2), true);
            a2_reg = ops2.first;
            b2_src = ops2.second;
        }
    }
    Xmm vc_reg{}, vc1_reg{}, vc2_reg{};
    if (m.prefix == Prefix::cmeq16) {
        if (!drop_vc) vc_reg = ctx.write_vec(m.p_vc);
        else if (drop_vd) vc_reg = ctx.temp_vec();
    }
    const Xmm dst = drop_vd ? Xmm{} : ctx.write_vec(m.vd);
    if (m.prefix == Prefix::cmeq16 && drop_vc && !drop_vd) {
        vc_reg = dst;
    } else if (is_cmeq2) {
        const auto aliases_cmeq2 = [&](Xmm r) { return r == a2_reg || (!b2_src.is_mem && r == b2_src.reg); };
        if (keep_vc1) vc1_reg = ctx.write_vec(m.p_vc1);
        else if (!drop_vd && !aliases_cmeq2(dst)) vc1_reg = dst;
        else vc1_reg = ctx.temp_vec();

        if (keep_vc2) vc2_reg = ctx.write_vec(m.p_vc2);
        else if (!drop_vd && vc1_reg != dst) vc2_reg = dst;
        else vc2_reg = ctx.temp_vec();

        if (!drop_vd) vc_reg = dst;
        else if (!keep_vc1) vc_reg = vc1_reg;
        else if (!keep_vc2) vc_reg = vc2_reg;
        else vc_reg = ctx.temp_vec();
    }

    const Gp out = drop_xd ? ctx.temp_gpr() : ctx.write_gpr(m.xd);
    const Gp out2 = effective_write_and ? (m.xd2 == m.xd ? out : ctx.write_gpr(m.xd2)) : Gp::none;

    // Pick cold scratch XMM (only needed when Vd is dead and no temp XMM is owned).
    const bool reuse_dst = !drop_vd;
    const bool reuse_temp_vc = !reuse_dst && ((m.prefix == Prefix::cmeq16 && drop_vc) || is_cmeq2);
    bool spill_ct0 = false;
    Xmm ct0{};
    if (reuse_dst) {
        ct0 = dst;
    } else if (reuse_temp_vc) {
        ct0 = vc_reg;
    } else if (!defer) {
        ct0 = ctx.temp_vec();
    } else {
        std::uint32_t used = 0;
        if (m.prefix == Prefix::none) {
            used |= 1u << x64::id(n_reg);
        } else {
            used |= 1u << x64::id(a_reg);
            if (!b_src.is_mem) used |= 1u << x64::id(b_src.reg);
            if (m.prefix == Prefix::cmeq16) used |= 1u << x64::id(vc_reg);
        }
        for (unsigned r = 0; r < 16; ++r) {
            if (!((used >> r) & 1u)) {
                ct0 = x64::xmm(r);
                break;
            }
        }
        spill_ct0 = true;
    }

    Gp cgpr = Gp::none;
    if (need_imm_gpr) {
        if (!defer) {
            cgpr = ctx.temp_gpr();
        } else {
            for (const Gp cand : {Gp::rax, Gp::rcx, Gp::rdx}) {
                if (cand != out && cand != out2) {
                    cgpr = cand;
                    break;
                }
            }
        }
    }

    const Mem k_trunc = v.k(kTruncate0);
    const auto cold = a.new_label(), done = a.new_label();

    // Hot path: short-circuit all-zero chunks without VPSRLW/VPSHUFB/VMOVQ/MOVABS.
    if (is_cmeq2) {
        v.op(op::pcmpeqb, vc1_reg, a_reg, b_src, true);
        v.op(op::pcmpeqb, vc2_reg, a2_reg, b2_src, true);
        v.op(m.prefix == Prefix::cmeq2_and16 ? op::pand : op::por, vc_reg, vc1_reg, vc2_reg, true);
        emit_vpmovmskb(a, true, out, vc_reg);
        a.test(32, out, out);
        if (defer) a.jcc(x64::Cond::ne, cold);
        else a.jcc_short(x64::Cond::ne, cold);
        if (effective_write_and && out2 != out) a.xor_(32, out2, out2);
    } else if (m.prefix == Prefix::cmeq16) {
        v.op(op::pcmpeqb, vc_reg, a_reg, b_src, true);
        emit_vpmovmskb(a, true, out, vc_reg);
        a.test(32, out, out);
        if (defer) a.jcc(x64::Cond::ne, cold);
        else a.jcc_short(x64::Cond::ne, cold);
        if (effective_write_and && out2 != out) a.xor_(32, out2, out2);
        if (!drop_vd && dst != vc_reg)
            a.vex_rr({1, 1, 0xef, false}, false, x64::id(dst), x64::id(dst), x64::id(dst));
    } else {
        if (m.prefix == Prefix::and16) {
            if (b_src.is_mem) a.vex_rm({1, 2, 0x17, false}, false, x64::id(a_reg), 0, b_src.mem);
            else a.vex_rr({1, 2, 0x17, false}, false, x64::id(a_reg), 0, x64::id(b_src.reg));
        } else {
            a.vex_rr({1, 2, 0x17, false}, false, x64::id(n_reg), 0, x64::id(n_reg));
        }
        if (defer) a.jcc(x64::Cond::ne, cold);
        else a.jcc_short(x64::Cond::ne, cold);
        bool flags_cleared = false;
        if (!drop_xd) {
            a.xor_(32, out, out);
            flags_cleared = true;
        }
        if (effective_write_and && out2 != out) {
            a.xor_(32, out2, out2);
            flags_cleared = true;
        }
        if (sets_flags && !flags_cleared && !flags_dead_or_zf_only(words, m.consumed))
            a.xor_(32, out, out);
        if (!drop_vd && (m.prefix != Prefix::none || dst != n_reg))
            a.vex_rr({1, 1, 0xef, false}, false, x64::id(dst), x64::id(dst), x64::id(dst));
    }

    auto* const as = &a;
    const Prefix prefix = m.prefix;
    const Tail tail = m.tail;
    const std::uint64_t imm64 = m.imm64;
    const Xmm shrn_src = (prefix == Prefix::cmeq16 || is_cmeq2) ? vc_reg : n_reg;
    const auto emit_cold = [=]() {
        const auto vspill = [](unsigned slot) {
            return x64::ptr(Gp::r15, ctx_disp(offsetof(GuestContext, vspill) + 16u * slot));
        };
        as->bind(cold);
        if (spill_ct0) emit_vmovups_store(*as, true, vspill(31), ct0);
        if (prefix == Prefix::and16) {
            if (b_src.is_mem) as->vex_rm({1, 1, 0xdb, false}, false, x64::id(ct0), x64::id(a_reg), b_src.mem);
            else as->vex_rr({1, 1, 0xdb, false}, false, x64::id(ct0), x64::id(a_reg), x64::id(b_src.reg));
            as->vex_rr({1, 1, 0x71, false}, false, 2, x64::id(ct0), x64::id(ct0));
            as->db(4);
        } else {
            as->vex_rr({1, 1, 0x71, false}, false, 2, x64::id(ct0), x64::id(shrn_src));
            as->db(4);
        }
        as->vex_rm({1, 2, 0x00, false}, false, x64::id(ct0), x64::id(ct0), k_trunc);
        emit_vmovq_to_gpr(*as, true, out, ct0);
        if (spill_ct0) emit_vmovups_load(*as, true, ct0, vspill(31));

        switch (tail) {
        case Tail::tst_self:
            as->test(64, out, out);
            break;
        case Tail::cmp_zero:
            as->cmp(64, out, 0);
            break;
        case Tail::tst_imm:
            if (imm_fits32) {
                as->test(64, out, static_cast<std::int32_t>(imm64));
            } else {
                if (defer) as->mov(64, vspill(30), cgpr);
                as->mov_imm64(cgpr, imm64);
                as->test(64, out, cgpr);
                if (defer) as->mov(64, cgpr, vspill(30));
            }
            break;
        case Tail::ands_imm:
        case Tail::and_imm:
            if (effective_write_and) {
                if (out2 != out) as->mov(64, out2, out);
                if (imm_fits32) {
                    as->and_(64, out2, static_cast<std::int32_t>(imm64));
                } else {
                    if (defer) as->mov(64, vspill(30), cgpr);
                    as->mov_imm64(cgpr, imm64);
                    as->and_(64, out2, cgpr);
                    if (defer) as->mov(64, cgpr, vspill(30));
                }
            } else if (tail == Tail::ands_imm) {
                if (imm_fits32) {
                    as->test(64, out, static_cast<std::int32_t>(imm64));
                } else {
                    if (defer) as->mov(64, vspill(30), cgpr);
                    as->mov_imm64(cgpr, imm64);
                    as->test(64, out, cgpr);
                    if (defer) as->mov(64, cgpr, vspill(30));
                }
            }
            break;
        default:
            break;
        }
    };

    if (defer) {
        a.bind(done);
        ctx.defer_cold([=]() {
            emit_cold();
            as->jmp(done);
        });
    } else {
        a.jmp_short(done);
        emit_cold();
        a.bind(done);
    }

    if (!drop_vd) ctx.note_vec_zero_above(m.vd, 64);
    if (sets_flags) ctx.set_flags(tail == Tail::cmp_zero ? FlagsProducer::sub : FlagsProducer::logic);
    return m.consumed;
}

// INS Vd.S[i], WZR and INS Vd.S[j], Vn.S[k] in either order. INSERTPS
// applies its zero mask after the insert, so the two writes must be to
// different lanes and the second must not read the just-cleared lane.
unsigned emit_insert_zero(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2) return 0;
    const auto zero = [](std::uint32_t w) { return (w & 0xffe7ffe0u) == 0x4e041fe0u; };
    const bool clear_first = zero(words[0]);
    const auto ins = words[clear_first ? 1 : 0];
    if ((ins & 0xffe79c00u) != 0x6e040400u) return 0;
    const auto clr = words[clear_first ? 0 : 1];
    if (!zero(clr) || ((clr ^ ins) & 31u)) return 0;
    const unsigned d = ins & 31u, n = bits(ins, 9, 5);
    const unsigned i = bits(clr, 20, 19), j = bits(ins, 20, 19), k = bits(ins, 14, 13);
    if (i == j || (clear_first && n == d && k == i)) return 0;
    V v(ctx);
    if (!v.avx) return 0;
    const Xmm old = ctx.read_vec(d);
    const auto imm = static_cast<std::uint8_t>((j << 4) | (1u << i));
    if (n == d) {
        v.op_imm(op::insertps, ctx.write_vec(d), old, old, static_cast<std::uint8_t>((k << 6) | imm));
    } else {
        const Src s = source(ctx, n);
        const Xmm out = ctx.write_vec(d);
        if (s.is_mem) v.op_imm(op::insertps, out, old, s.element(2, k), imm);
        else v.op_imm(op::insertps, out, old, s.reg, static_cast<std::uint8_t>((k << 6) | imm));
    }
    return 2;
}

// CMHI(a,b) = ~CMHS(b,a). If only the next select needs the mask,
// exchange its arms (or AND and BIC) instead of materializing the NOT.
unsigned emit_unsigned_select(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2 || (words[0] & 0xbf20f400u) != 0x2e203400u || !neon_on(neon_no_mask_fusion)) return 0;
    const auto cmp = words[0], use = words[1];
    const unsigned size = bits(cmp, 23, 22), mask = cmp & 31u;
    const unsigned d = use & 31u, n = bits(use, 9, 5), m = bits(use, 20, 16);
    if (size == 3 || bit(cmp, 30) != bit(use, 30)) return 0;
    unsigned yes = n, no = m;
    const auto kind = use & 0xbfe0fc00u;
    const bool bic = kind == 0x0e601c00u;
    const bool logical = kind == 0x0e201c00u || bic;
    if (logical) {
        if (!bic && n == mask) yes = m;
        else if (m != mask) return 0;
        if (yes == mask) return 0;
        // Don't split a longer reduction when its own guards are needed.
        MaskIdiom reduction;
        if (match_mask_idiom(words.subspan(1), reduction)) return 0;
    } else {
        if (kind == 0x2ea01c00u && m == mask) no = d;   // BIT
        else if (kind == 0x2ee01c00u && m == mask) { yes = d; no = n; }   // BIF
        else if (kind != 0x2e601c00u || d != mask) return 0;   // BSL
        if (yes == mask || no == mask) return 0;
    }
    if (d != mask && !ctx.vec_dead_after(2, mask)) return 0;
    const unsigned a = bits(cmp, 9, 5), b = bits(cmp, 20, 16);
    const bool hi = !bit(cmp, 11), q = bit(cmp, 30);
    V v(ctx);
    if (!logical && ((yes == a && no == b) || (yes == b && no == a))) {
        // Ties select identical bits for integer comparisons.
        const auto src = bin_operands(ctx, source(ctx, a), source(ctx, b), true);
        const Xmm out = ctx.write_vec(d);
        v.op(yes == a ? kMaxU[size] : kMinU[size], out, src.first, src.second, true);
        v.finish(out, q);
    } else {
        const Xmm lhs = ctx.read_vec(hi ? b : a);
        const Src rhs = source(ctx, hi ? a : b);
        const Xmm pred = v.temp();
        v.op(kMaxU[size], pred, lhs, rhs, true);
        v.op(kCmpEq[size], pred, pred, lhs, true);
        const Xmm x = ctx.read_vec(yes);
        const Xmm y = logical ? Xmm{} : ctx.read_vec(no);
        const Xmm out = ctx.write_vec(d);
        if (logical) v.op(bic != hi ? op::pandn : op::pand, out, pred, x, bic == hi);
        else v.blendv_lane(size, out, hi ? x : y, hi ? y : x, pred);
        v.finish(out, q);
    }
    if (!q) ctx.note_vec_zero_above(d, 64);
    return 2;
}

// Two CMHI operations against the same threshold can share its sign-bit
// bias. Toggling each lane's high bit maps unsigned order to signed order,
// so the two PCMPGT results are already in the desired polarity.
unsigned emit_cmhi_pair(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2 || (words[0] & 0xff20fc00u) != 0x6e203400u ||
        ((words[0] ^ words[1]) & 0xfffffc00u) || !neon_on(neon_no_mask_fusion)) return 0;
    const unsigned size = bits(words[0], 23, 22), m = bits(words[0], 20, 16);
    const unsigned a = bits(words[0], 9, 5), b = bits(words[1], 9, 5);
    const unsigned d = words[0] & 31u, e = words[1] & 31u;
    if (size == 3 || a == m || b == m || d == b || d == m || d == e) return 0;
    V v(ctx);
    if (!v.avx) return 0;
    const Xmm x = ctx.read_vec(a), y = ctx.read_vec(b), limit = ctx.read_vec(m);
    const Xmm t = v.temp(), first = ctx.write_vec(d), second = ctx.write_vec(e);
    const Mem sign = v.k(splat(size, 1ull << ((8u << size) - 1)));
    v.op(op::pxor, t, limit, sign);
    v.op(op::pxor, first, x, sign);
    v.op(op::pxor, second, y, sign);
    v.op(kCmpGt[size], first, first, t);
    v.op(kCmpGt[size], second, second, t);
    return 2;
}

// MOV Vd.16B, Vs.16B is ORR with identical sources. A destructive update
// of the copy can instead read Vs directly with a three-operand instruction.
unsigned emit_copy_update(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2 || (words[0] & 0xffe0fc00u) != 0x4ea01c00u) return 0;
    const unsigned d = words[0] & 31u, s = bits(words[0], 9, 5);
    if (s == d || s != bits(words[0], 20, 16)) return 0;
    const auto w = words[1];
    const unsigned n = bits(w, 9, 5), m = bits(w, 20, 16);
    if ((w & 0xffe0fc1fu) == (0x6e601c00u | d)) {   // BSL Vd.16B, Vn.16B, Vm.16B
        if (n == d || m == d || !neon_on(neon_no_mask_fusion) || !ctx.vec_lane_masks(s)) return 0;
        V v(ctx);
        if (!v.avx) return 0;
        if (ctx.can_defer_cold()) {
            bool max = false;
            if (const auto width = ctx.vec_compare_select(s, n, m, max)) {
                ctx.clobber_host_flags();
                const Xmm t = ctx.read_vec(n), f = ctx.read_vec(m), mask = ctx.read_vec(s);
                const Xmm out = ctx.write_vec(d);
                auto* as = &v.a;
                const auto slow = as->new_label(), done = as->new_label();
                as->test(8, x64::ptr(Gp::r15, ctx_disp(offsetof(GuestContext, fpcr)) + 3), 1);
                as->jcc(x64::Cond::ne, slow);
                const auto op = width == 32 ? (max ? x64::sse::maxps : x64::sse::minps)
                                            : (max ? x64::sse::maxpd : x64::sse::minpd);
                v.op(op, out, t, f);
                as->bind(done);
                ctx.defer_cold([=]() {
                    as->bind(slow);
                    as->vex_is4(vop::vblendvps, out, f, t, mask);
                    as->jmp(done);
                });
                return 2;
            }
        }
        const Xmm mask = ctx.read_vec(s), no = ctx.read_vec(m);
        const Src yes = source(ctx, n);
        const Xmm out = ctx.write_vec(d);
        if (yes.is_mem) v.a.vex_is4(vop::vblendvps, out, no, yes.mem, mask);
        else v.a.vex_is4(vop::vblendvps, out, no, yes.reg, mask);
        return 2;
    }
    // ZIP2 Vs.2D, Vs.2D, Vm.2D; INS Vd.D[1], Vm.D[0] produces both
    // halves of an interleave. Write the low half before replacing Vs.
    if (words.size() >= 3 && (w & 0xffe0fc1fu) == (0x4ec07800u | s) && n == s && m != s && m != d &&
        words[2] == (0x6e180400u | (m << 5) | d)) {
        V v(ctx);
        if (!v.avx) return 0;
        const Xmm a = ctx.read_vec(s), b = ctx.read_vec(m);
        const Xmm lo = ctx.write_vec(d), hi = ctx.write_vec(s);
        v.op(op::punpcklqdq, lo, a, b);
        v.op(op::punpckhqdq, hi, a, b);
        return 3;
    }
    return 0;
}

// SQXTN|SQXTUN Vd.4H, Vn.4S + SQXTN2|SQXTUN2 Vd.8H, Vm.4S (or .8B/.16B from
// .8H): one two-source pack. The second instruction overwrites the first
// result, which it must not read (Vm != Vd). FPSR.QC is not modelled
// (NOTES_NEON.md), for the pair as for each instruction.
unsigned emit_narrow_pair(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2 || !neon_on(neon_no_narrow_pair)) return 0;
    const auto w0 = words[0], w1 = words[1];
    const bool uns = (w0 & 0xff3ffc00u) == 0x2e212800u;   // SQXTUN (else SQXTN)
    if (!uns && (w0 & 0xff3ffc00u) != 0x0e214800u) return 0;
    const unsigned size = bits(w0, 23, 22), rd = w0 & 31u, rm = (w1 >> 5) & 31u;
    if (size > 1 || (w1 & 0xfffffc1fu) != ((w0 & 0xfffffc1fu) | (1u << 30)) || rm == rd) return 0;
    static constexpr SseOp kPack[2][2] = {{op::packsswb, op::packssdw}, {op::packuswb, op::packusdw}};
    V v(ctx);
    const auto [n, m] = bin_operands(ctx, source(ctx, (w0 >> 5) & 31u), source(ctx, rm), false);
    v.op(kPack[uns][size], ctx.write_vec(rd), n, m);
    return 2;
}

} // namespace

unsigned emit_mask_reduce(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (const auto n = emit_insert_zero(ctx, words)) return n;
    if (const auto n = emit_copy_update(ctx, words)) return n;
    if (const auto n = emit_movemask(ctx, words)) return n;
    if (const auto n = emit_unsigned_select(ctx, words)) return n;
    if (const auto n = emit_cmhi_pair(ctx, words)) return n;
    if (const auto n = emit_mask_count(ctx, words)) return n;
    if (const auto n = emit_addv_extract(ctx, words)) return n;
    if (const auto n = emit_shrn_movemask(ctx, words)) return n;
    return emit_narrow_pair(ctx, words);
}

// Pairs of 16-bit long multiplies by element into one accumulator (8-tap
// filters, IDCT rotations):
//   SMULL|SMLAL Vd.4S, Va.4H, Vm.H[i]    (SMULL2/SMLAL2 from .8H: Q = 1)
//   SMLAL       Vd.4S, Vb.4H, Vm.H[j]    (same Q)
// Vd = [Vd +] Va*e_i + Vb*e_j: PUNPCK{L,H}WD interleaves Va and Vb, PSHUFB puts
// (e_i, e_j) in every dword, and one PMADDWD sums both products. Exact mod 2^32
// like the two accumulations: PMADDWD's one wrapping case (all four words
// 0x8000) is 2^31, the wrapped sum. The second instruction must not read Vd
// (Vb, Vm != Vd), which the first one wrote. TRANSMUTE_FX_NEON=nomullpair
// keeps them separate. Elements a word apart (2k, 2k+1) may come precomputed
// (element_derived_kind).
unsigned emit_mull_pair(EmitContext& ctx, std::span<const std::uint32_t> words) {
    MullPair p;
    if (!match_mull_pair(words, p)) return 0;
    Mem slot{};
    const unsigned kind = mull_pair_derived_kind(words);
    const bool derived = kind && ctx.vec_derived(p.rm, kind, slot);

    V v(ctx);
    const Xmm a = ctx.read_vec(p.ra);
    const Xmm b = ctx.read_vec(p.rb);
    const Xmm m = derived ? Xmm{} : ctx.read_vec(p.rm);
    const Xmm dold = p.acc ? ctx.read_vec(p.rd) : Xmm{};
    const Xmm d = ctx.write_vec(p.rd);
    const Xmm t = v.temp();
    v.op(p.q ? op::punpckhwd : op::punpcklwd, t, a, b);
    const Xmm prod = p.acc ? t : d;
    if (derived) {
        v.op(op::pmaddwd, prod, t, slot);
    } else {
        const Xmm c = v.temp();
        const auto ei = static_cast<std::uint8_t>(2 * p.i), ej = static_cast<std::uint8_t>(2 * p.j);
        v.pshufb(c, m, splat32(ei | (ei + 1u) << 8 | static_cast<std::uint32_t>(ej) << 16 | (ej + 1u) << 24));
        v.op(op::pmaddwd, prod, t, c, true);
    }
    if (p.acc) v.op(op::paddd, d, dold, t, true);
    return 2;
}

// Broadcast-then-sqrt fusion (Cycles normalize/length):
//   DUP   Vd.4S, Vn.S[i]   (or .2D, Vn.D[i])
//   FSQRT Vd2.4S, Vd.4S    (or .2D)
// when Vd2 == Vd or Vd is dead after the pair. Because every lane holds the
// exact same element, scalar vsqrtss/vsqrtsd followed by vpbroadcastd/vmovddup
// is bit-exact and FPSR-exact (identical exceptions) and 2x higher throughput
// than packed vsqrtps/vsqrtpd on E-cores.
unsigned emit_dup_fsqrt(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2) return 0;
    const auto w0 = words[0], w1 = words[1];
    // DUP Vd.4S/.2D, Vn.S/D[i]: 0x4e000400 (Q=1, op=0, imm4=0)
    if ((w0 & 0xffe0fc00u) != 0x4e000400u) return 0;
    const unsigned imm5 = (w0 >> 16) & 31u;
    const bool is_s = (imm5 & 7u) == 4u;
    const bool is_d = (imm5 & 15u) == 8u;
    if (!is_s && !is_d) return 0;
    const unsigned idx = is_s ? (imm5 >> 3) : (imm5 >> 4);
    const unsigned rd0 = w0 & 31u, rn0 = (w0 >> 5) & 31u;
    // FSQRT Vd2.4S, Vd.4S (0x6ea1f800) or FSQRT Vd2.2D, Vd.2D (0x6ee1f800)
    const std::uint32_t want_sqrt = is_s ? 0x6ea1f800u : 0x6ee1f800u;
    if ((w1 & 0xfffffc00u) != want_sqrt) return 0;
    const unsigned rd1 = w1 & 31u, rn1 = (w1 >> 5) & 31u;
    if (rn1 != rd0) return 0;
    if (rd1 != rd0 && !ctx.vec_dead_after(2, rd0)) return 0;

    V v(ctx);
    if (!v.avx2) return 0;
    const Xmm n = ctx.read_vec(rn0);
    const Xmm t = idx != 0 ? v.temp() : Xmm{};
    const Xmm d = ctx.write_vec(rd1);
    auto& a = v.a;
    if (is_s) {
        Xmm sreg = n;
        if (idx != 0) {
            v.op_imm(op::insertps, t, n, n, static_cast<std::uint8_t>((idx << 6) | 0x0e));
            sreg = t;
        }
        // vsqrtss d, sreg, sreg (VEX.F3.0F 51)
        a.vex_rr(VexOp{2, 1, 0x51, false}, false, x64::id(d), x64::id(sreg), x64::id(sreg));
        v.vex2(vop::vpbroadcastd, d, d);
    } else {
        Xmm sreg = n;
        if (idx != 0) {
            v.psrldq(t, n, 8);
            sreg = t;
        }
        // vsqrtsd d, sreg, sreg (VEX.F2.0F 51)
        a.vex_rr(VexOp{3, 1, 0x51, false}, false, x64::id(d), x64::id(sreg), x64::id(sreg));
        // vmovddup d, d (VEX.F2.0F 12)
        a.vex_rr(VexOp{3, 1, 0x12, false}, false, x64::id(d), 0, x64::id(d));
    }
    ctx.note_vec_broadcast(rd1, is_s ? 32u : 64u);
    return 2;
}

// Constant-load + vector FP arithmetic fusion (Embree/Cycles):
//   MOVI/MVNI Vd.4S/.2D, #imm   (q=1, not ORR/BIC)
//   FADD/FSUB/FMUL/FDIV Vd2.4S/.2D, Vn, Vm
// when AVX is available, Vd is an operand (for FSUB/FDIV only Vm; for FADD/FMUL
// either operand when the constant contains no NaN), and Vd2 == Vd or Vd is dead
// after the pair. Folding the constant directly into the VEX memory operand
// eliminates the vmovdqa load and frees a scratch XMM register.
unsigned emit_movi_fparith(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (words.size() < 2) return 0;
    const auto w0 = words[0], w1 = words[1];
    if (!bit(w0, 30)) return 0;   // q == 1 (128-bit) only
    Value val{};
    if (!modified_immediate_value(w0, val)) return 0;
    const unsigned rd0 = w0 & 31u;

    // Also fold MOVI/MVNI + 128-bit bitwise AND/BIC/ORR/ORN/EOR (.16B) directly
    // into a single AVX memory-operand bitwise op (vpand/vpandn/vpor/vpxor).
    const std::uint32_t bitop = w1 & 0xffe0fc00u;
    if (bitop == 0x4e201c00u || bitop == 0x4e601c00u || bitop == 0x4ea01c00u || bitop == 0x4ee01c00u ||
        bitop == 0x6e201c00u) {
        const unsigned rd1 = w1 & 31u, rn1 = (w1 >> 5) & 31u, rm1 = (w1 >> 16) & 31u;
        if (rn1 == rm1) return 0;
        if (rd1 != rd0 && !ctx.vec_dead_after(2, rd0)) return 0;
        std::uint8_t opc = 0;
        unsigned src_g = 0;
        Const128 cval{val.lo, val.hi};
        if (bitop == 0x4e201c00u) {   // AND
            if (rm1 == rd0) src_g = rn1;
            else if (rn1 == rd0) src_g = rm1;
            else return 0;
            opc = 0xdb;   // vpand
        } else if (bitop == 0x4e601c00u) {   // BIC: Vn & ~Vm
            if (rm1 == rd0) {
                src_g = rn1;
                cval = {~val.lo, ~val.hi};
                opc = 0xdb;   // vpand(Vn, ~const)
            } else if (rn1 == rd0) {
                src_g = rm1;
                opc = 0xdf;   // vpandn(Vm, const) = ~Vm & const
            } else {
                return 0;
            }
        } else if (bitop == 0x4ea01c00u) {   // ORR
            if (rm1 == rd0) src_g = rn1;
            else if (rn1 == rd0) src_g = rm1;
            else return 0;
            opc = 0xeb;   // vpor
        } else if (bitop == 0x4ee01c00u) {   // ORN: Vn | ~Vm
            if (rm1 == rd0) {
                src_g = rn1;
                cval = {~val.lo, ~val.hi};
                opc = 0xeb;   // vpor(Vn, ~const)
            } else {
                return 0;
            }
        } else {   // EOR
            if (rm1 == rd0) src_g = rn1;
            else if (rn1 == rd0) src_g = rm1;
            else return 0;
            opc = 0xef;   // vpxor
        }
        V v(ctx);
        if (!v.avx) return 0;
        const Xmm src = ctx.read_vec(src_g);
        const Xmm d = ctx.write_vec(rd1);
        v.a.vex_rm(VexOp{1, 1, opc, false}, false, x64::id(d), x64::id(src), constant(ctx, cval));
        return 2;
    }

    // Decode 128-bit vector FADD/FSUB/FMUL/FDIV (.4S or .2D).
    const std::uint32_t base1 = w1 & 0xffa0fc00u;
    const bool dbl = ((w1 >> 22) & 1u) != 0;
    std::uint8_t opcode = 0;
    bool commutative = false;
    bool may_tiny = false;
    switch (base1) {
    case 0x4e20d400u: opcode = 0x58; commutative = true; break;                       // FADD
    case 0x4ea0d400u: opcode = 0x5c; break;                                           // FSUB
    case 0x6e20dc00u: opcode = 0x59; commutative = true; may_tiny = true; break;      // FMUL
    case 0x6e20fc00u: opcode = 0x5e; may_tiny = true; break;                          // FDIV
    default: return 0;
    }
    if (may_tiny) {
        static const bool tiny_before = [] {
            if (const char* v = std::getenv("TRANSMUTE_FX_FP")) {
                const std::string s = std::string(",") + v + ",";
                return s.find(",tinybefore,") != std::string::npos;
            }
            return false;
        }();
        if (tiny_before) return 0;
    }
    const unsigned rd1 = w1 & 31u, rn1 = (w1 >> 5) & 31u, rm1 = (w1 >> 16) & 31u;
    if (rn1 == rm1) return 0;   // both operands are the constant (rare)
    unsigned src_g = 0;
    if (rm1 == rd0) {
        src_g = rn1;
    } else if (commutative && rn1 == rd0) {
        // Swapping operands of FADD/FMUL is bit-exact when the constant has no NaN lanes.
        bool has_nan = false;
        if (!dbl) {
            for (const std::uint64_t half : {val.lo, val.hi}) {
                const auto lo32 = static_cast<std::uint32_t>(half);
                const auto hi32 = static_cast<std::uint32_t>(half >> 32);
                if ((lo32 & 0x7fffffffu) > 0x7f800000u || (hi32 & 0x7fffffffu) > 0x7f800000u) has_nan = true;
            }
        } else {
            if ((val.lo & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL ||
                (val.hi & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL)
                has_nan = true;
        }
        if (has_nan) return 0;
        src_g = rm1;
    } else {
        return 0;
    }
    if (rd1 != rd0 && !ctx.vec_dead_after(2, rd0)) return 0;

    V v(ctx);
    if (!v.avx) return 0;
    const Xmm src = ctx.read_vec(src_g);
    const Xmm d = ctx.write_vec(rd1);
    const Mem cm = constant(ctx, Const128{val.lo, val.hi});
    v.a.vex_rm(VexOp{static_cast<std::uint8_t>(dbl ? 1 : 0), 1, opcode, false}, false, x64::id(d), x64::id(src), cm);
    return 2;
}

} // namespace transmute::fx::neon

namespace transmute::fx {

const FamilyFacts* neon_family_facts() {
    static const FamilyFacts facts{&neon::mask_fact_want, &neon::mask_fact_def, &neon::mask_fact_check, &neon::tbl_derive};
    return &facts;
}

} // namespace transmute::fx
