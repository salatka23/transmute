// Integer load/store lowering (owner: translator core). Guest VA == host VA:
// every access is one plain x64 mov covered by a FaultSite.
#include "fx/translator/region_emitter.hpp"
#include "fx/common/cpu_features.hpp"

#include <bit>
#include <stdexcept>

namespace transmute::fx::core {

using x64::Gp;
using x64::Mem;
using x64::ptr;

// Code-byte hygiene for the persistent cache's relocation audit, which flags
// any 8-byte window of code whose value lies in the module: a disp32 such as
// 0x140 followed by a zero immediate reads as 0x00000001_40xxxxxx. Stores of
// XZR therefore check the displacement before using an immediate zero.
// ([modrm 0x4x][disp8 1][imm32 0] reads as 0x00000001_4xxxxxxx too.)
bool RegionEmitter::disp8(const Mem& m) { return m.disp >= -128 && m.disp <= 127 && m.disp != 1; }

Gp RegionEmitter::zero_reg() {
    const auto z = alloc();
    // Even if guest flags die at the next instruction, a fault at the
    // store still exposes the incoming EFLAGS through its fault map.
    if (is_host(flags_)) a_.mov_imm(z, 0);
    else zero(z);
    return z;
}

// Loads or stores `size` bytes between `value` and `m`.
void RegionEmitter::access(const Inst& d, Gp value, const Mem& m, unsigned size, MemOp op, bool sf) {
    (void)d;
    switch (op) {
    case MemOp::store:
        a_.mov(size * 8, m, value);
        return;
    case MemOp::load:
        if (size == 8) a_.mov(64, value, m);
        else if (size == 4) a_.mov(32, value, m);
        else a_.movzx(32, value, m, size * 8);
        return;
    case MemOp::load_signed64:
        a_.movsx(64, value, m, size * 8);
        return;
    case MemOp::load_signed32:
        a_.movsx(32, value, m, size * 8);
        return;
    case MemOp::prefetch: return;
    }
    (void)sf;
}

// A cached unpinned guest value as a register operand: borrowed (read-only,
// not handed out) for the rest of the instruction. TRANSMUTE_FX_CORE=nosrcreg:
// unchanged (the caller copies it as before).
RegionEmitter::Val RegionEmitter::resolve(const Val& v) {
    if (!v.is_mem() || !isel_on(isel_no_srcreg)) return v;
    const auto h = borrow_gpr(v.g);
    if (h == Gp::none) return v;
    Val r = v;
    r.k = Val::K::reg;
    r.r = h;
    return r;
}

// Register-offset address [base + extend(Xm) << amount + imm]. A UXTW/SXTW
// index whose producer already zero/sign-extended it (ext_facts) is used
// directly (TRANSMUTE_FX_CORE=nozext: always extended).
Mem RegionEmitter::reg_address(const Inst& d, Gp base) {
    return index_address(base, d.rm, d.shift, d.amount, static_cast<std::int32_t>(d.imm), index_);
}

// ---- guest address operands shared by the integer and SIMD&FP accesses ---------
// (neon; additive): EmitContext::address, the register-offset form above, and
// folded ADD/SUB producers of SIMD&FP access bases (fold_family_access).

Mem RegionEmitter::index_address(Gp base, unsigned rm, unsigned option, unsigned shift, std::int32_t disp,
                                 std::int32_t fact_index) {
    const auto iv = val(rm);
    if (iv.is_zero()) return ptr(base, disp);
    const unsigned base_opt = option & 7u;
    const unsigned mul_code = option >> 4;
    Gp index;
    bool index_is_temp = false;
    if (folded(rm)) {   // an access indexed by the folded register itself
        index = fold_value();
        index_is_temp = true;
        if (base_opt == 2) a_.mov(32, index, index);
        else if (base_opt == 6) a_.movsx(64, index, index, 32);
    } else {
        unsigned facts =
            (base_opt == 2 || base_opt == 6) && isel_on(isel_no_zext) ? ext_facts(plan_, fact_index, rm) : 0u;
        if (base_opt == 2 && !(facts & ext_zero32) && isel_on(isel_no_zext) && zero_extended(fact_index, rm, 32))
            facts |= ext_zero32;
        if (base_opt == 6 && !(facts & ext_sign32) && isel_on(isel_no_zext) && zero_extended(fact_index, rm, 65))
            facts |= ext_sign32;
        const Gp ir = iv.is_reg() ? iv.r : cached_gpr(iv.g);
        if (base_opt == 2 && !(facts & ext_zero32)) {   // UXTW
            index = alloc();
            index_is_temp = true;
            if (ir != Gp::none) a_.mov(32, index, ir);
            else a_.mov(32, index, gmem(iv.g));
        } else if (base_opt == 6 && !(facts & ext_sign32)) {   // SXTW
            index = alloc();
            index_is_temp = true;
            if (ir != Gp::none) a_.movsx(64, index, ir, 32);
            else a_.movsx(64, index, gmem(iv.g), 32);
        } else {   // LSL / SXTX, or an already extended W index
            index = in_reg(iv);
        }
    }
    if (mul_code != 0) {
        // Flag-free pre-scale for folded SMADDL/UMADDL (k = m * (1 << shift)):
        // mul_code 1 -> 3x, 2 -> 5x, 3 -> 9x, 4 -> 4x, 5 -> 8x.
        const Gp t = index_is_temp ? index : alloc();
        if (mul_code <= 3) {
            const unsigned mscale = mul_code == 1 ? 2u : (mul_code == 2 ? 4u : 8u);
            a_.lea(64, t, ptr(index, index, mscale));
        } else {
            a_.lea(64, t, x64::ptr_index(index, mul_code == 4 ? 4u : 8u));
        }
        return ptr(base, t, 1u << shift, disp);
    }
    if (shift <= 3) return ptr(base, index, 1u << shift, disp);
    // Q scales by 16. Double once and let the access scale by eight.
    const Gp t = index_is_temp ? index : alloc();
    a_.lea(64, t, ptr(index, index, 1));
    return ptr(base, t, 8, disp);
}

// Xd = Xn + (ext(Xm) << amount) + imm of the active fold, in a fresh temp.
Gp RegionEmitter::fold_value() {
    const auto f = afold_;
    afold_.active = false;   // Xn/Xm below are read as themselves
    const Gp base = in_reg(val(f.rn, true));
    const Mem m = f.rm >= 32 ? ptr(base, f.imm) : index_address(base, f.rm, f.option, f.amount, f.imm, f.index);
    const Gp t = alloc();
    a_.lea(64, t, m);
    afold_ = f;
    return t;
}

x64::Mem RegionEmitter::address(const GuestAddress& g) {
    if (folded(g.base) && !folded(g.index)) {
        const auto f = afold_;
        const std::int32_t disp = f.imm + g.disp;   // |imm| < 2^24, |disp| < 2^16
        if (f.rm >= 32 || g.index >= 32) {
            afold_.active = false;   // Xn, Xm are read as themselves
            const Gp base = in_reg(val(f.rn, true));
            const Mem m = f.rm < 32 ? index_address(base, f.rm, f.option, f.amount, disp, f.index)
                          : g.index < 32 ? index_address(base, g.index, g.option, g.shift, disp, index_)
                                         : ptr(base, disp);
            afold_ = f;
            return m;
        }
        // Both indexed: the folded value in a register, then the access's index.
    }
    const Gp base = folded(g.base) ? fold_value() : in_reg(val(g.base, true));
    if (g.index >= 32) return ptr(base, g.disp);
    return index_address(base, g.index, g.option, g.shift, g.disp, index_);
}

// See region_emitter.hpp. `d` is the ADD/SUB at index_.
unsigned RegionEmitter::fold_family_access(const Inst& d) {
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    if (index_ + 1 >= n || !isel_on(isel_no_fold)) return 0;
    const auto& pa = plan_.insts[static_cast<std::size_t>(index_)];
    const auto& pb = plan_.insts[static_cast<std::size_t>(index_) + 1];
    if (pb.leader || pb.pc != pa.pc + 4 || pa.flow != Flow::normal || pb.flow != Flow::normal ||
        pb.conservative_writes || pb.inst.kind != Kind::unknown || pb.family < 0)
        return 0;
    if (!d.sf || d.s || d.rd == 31) return 0;   // 64-bit, no flags, not SP
    const auto table = registered_families();
    if (static_cast<unsigned>(pb.family) >= table.count) return 0;
    const auto hook = table.families[pb.family].address_base;
    unsigned base = 0;
    bool indexed = false;
    if (hook == nullptr || !hook(pb.inst.word, base, indexed) || base != d.rd) return 0;
    AddrFold f;
    f.rd = static_cast<std::uint8_t>(d.rd);
    f.rn = static_cast<std::uint8_t>(d.rn);   // SP when 31 (imm, ext)
    switch (d.kind) {
    case Kind::add_sub_imm: f.imm = static_cast<std::int32_t>(d.op ? -d.imm : d.imm); break;
    case Kind::add_sub_shift:
        if (d.op != 0 || d.shift != 0 || d.amount > 4 || d.rn == 31) return 0;   // ADD Xn, Xm, LSL #0..4
        f.rm = static_cast<std::uint8_t>(d.rm);
        f.option = 3;
        f.amount = static_cast<std::uint8_t>(d.amount);
        break;
    case Kind::add_sub_ext:
        if (d.op != 0 || d.amount > 4 || (d.shift & 2) == 0) return 0;   // UXTW/UXTX/SXTW/SXTX #0..4
        f.rm = static_cast<std::uint8_t>(d.rm);
        f.option = static_cast<std::uint8_t>(d.shift);
        f.amount = static_cast<std::uint8_t>(d.amount);
        break;
    case Kind::dp3: {
        // SMADDL/UMADDL xD, wN, #k, xA with flag-free LEA+SIB scale k into a
        // SIMD/FP access (e.g. Cycles k = 0xc = 3 * 4).
        if ((d.op != dp3_smaddl && d.op != dp3_umaddl) || d.ra >= 31 || d.rn >= 31 || d.rm >= 31) return 0;
        const bool sign = d.op == dp3_smaddl;
        std::uint64_t nval = 0, mval = 0;
        const bool nc = known_constant(plan_, index_, d.rn, nval);
        const bool mc = known_constant(plan_, index_, d.rm, mval);
        if (nc == mc) return 0;
        const auto raw = mc ? mval : nval;
        const auto k = sign ? static_cast<std::uint64_t>(static_cast<std::int32_t>(raw))
                            : static_cast<std::uint32_t>(raw);
        unsigned mul_code = 0, sh = 0;
        switch (k) {
        case 1: mul_code = 0; sh = 0; break;
        case 2: mul_code = 0; sh = 1; break;
        case 4: mul_code = 0; sh = 2; break;
        case 8: mul_code = 0; sh = 3; break;
        case 16: mul_code = 0; sh = 4; break;
        case 3: mul_code = 1; sh = 0; break;
        case 6: mul_code = 1; sh = 1; break;
        case 12: mul_code = 1; sh = 2; break;
        case 24: mul_code = 1; sh = 3; break;
        case 5: mul_code = 2; sh = 0; break;
        case 10: mul_code = 2; sh = 1; break;
        case 20: mul_code = 2; sh = 2; break;
        case 40: mul_code = 2; sh = 3; break;
        case 9: mul_code = 3; sh = 0; break;
        case 18: mul_code = 3; sh = 1; break;
        case 36: mul_code = 3; sh = 2; break;
        case 72: mul_code = 3; sh = 3; break;
        case 32: mul_code = 4; sh = 3; break;
        case 64: mul_code = 5; sh = 3; break;
        default: return 0;
        }
        f.rn = static_cast<std::uint8_t>(d.ra);
        f.rm = static_cast<std::uint8_t>(mc ? d.rn : d.rm);
        f.option = static_cast<std::uint8_t>((mul_code << 4) | (sign ? 6u : 2u));
        f.amount = static_cast<std::uint8_t>(sh);
        break;
    }
    default: return 0;
    }
    if (indexed && f.rm < 32) return 0;   // three registers: no x64 form
    if ((pb.writes >> d.rd) & 1u) return 0;
    if (!gpr_dead_after(index_ + 1, d.rd)) return 0;
    // A folded structure store bypasses the normal access preamble.
    // Resolve its slot copies before the unpack needs all scratch XMMs.
    if (slot_alias_count_ && std::popcount(pb.vreads) >= 3) slot_aliases_all();
    const auto add_index = index_;
    const auto add_pc = pc_;
    f.index = add_index;
    f.active = true;
    begin_instruction(add_index + 1);   // the access is the current instruction...
    afold_ = f;
    fault_pc_ = add_pc;                 // ...whose faults report the ADD (Xd unchanged)
    const auto consumed = try_families(index_);
    afold_.active = false;
    if (consumed == 0) {   // declined (nothing emitted): the ADD on its own
        begin_instruction(add_index);
        return 0;
    }
    if (consumed != 1) throw std::logic_error("folded family access consumed several instructions");
    return 2;
}

namespace {
// [Xn|SP + imm] / [Xn|SP + ext(Xm) << amount + imm] of a non-writeback access,
// through EmitContext::address (shared with the SIMD&FP accesses).
EmitContext::GuestAddress guest_address_of(const Inst& d) {
    EmitContext::GuestAddress g;
    g.base = d.rn;
    g.disp = static_cast<std::int32_t>(d.imm);
    if (d.mode == AddrMode::reg) {   // imm: displacement of a folded ADD (else 0)
        g.index = d.rm;
        g.option = d.shift;
        g.shift = d.amount;
    }
    return g;
}

// True when NZCV produced by `alu_index` is only consumed by a single
// straight-line B.cond/CSEL-class instruction whose condition depends solely
// on Z and C (EQ/NE/CS/CC/HI/LS), with NZCV dead afterwards and no intervening
// faults, branches, or flag writes. Lets narrow LDRB/LDRH fuse with CMP/TST
// even when narrow SF/OF differ from 32/64-bit AArch64 N/V.
bool sole_zf_cf_consumer(const Plan& plan, std::int32_t alu_index, bool allow_signed_cmp = false) {
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    const auto& pa = plan.insts[static_cast<std::size_t>(alu_index)];
    if (!pa.flags_live_out) return true;
    for (std::int32_t j = alu_index + 1; j < n && j <= alu_index + 4; ++j) {
        const auto& pj = plan.insts[static_cast<std::size_t>(j)];
        if (pj.leader || pj.pc != plan.insts[static_cast<std::size_t>(j) - 1].pc + 4 ||
            pj.family >= 0 || pj.try_family || pj.inst.kind == Kind::unknown ||
            pj.conservative_writes || pj.inline_call || pj.inline_ret)
            return false;
        if (pj.reads_flags) {
            if (pj.flags_live_out || pj.writes_flags || pj.may_fault) return false;
            if (pj.inst.kind != Kind::branch_cond && pj.inst.kind != Kind::csel) return false;
            switch (pj.inst.cond) {
            case 0: case 1: case 2: case 3: case 8: case 9: return true;   // EQ NE HS LO HI LS
            case 10: case 11: case 12: case 13: return allow_signed_cmp;   // GE LT GT LE
            default: return false;
            }
        }
        if (pj.writes_flags || pj.may_fault || pj.flow != Flow::normal) return false;
    }
    return false;
}

// Writeback runs only after every faulting access has completed.
bool compact_writeback(x64::Assembler& a, Gp w, Gp base, std::int32_t imm) {
    if (w != base) return false;
    if (imm == 1 || imm == -1) a.emit_rr(0, true, {0xff}, imm < 0 ? 1u : 0u, x64::id(w));
    else if (imm == 128) a.sub(64, w, -128);
    else if ((x64::id(w) & 7u) == 4u) a.add(64, w, imm);   // avoid LEA's SIB
    else return false;
    return true;
}

constexpr bool safe_ls_imm32(std::int32_t i32, bool allow_zero) {
    const auto u = static_cast<std::uint32_t>(i32);
    if (u == 0) return allow_zero;
    return u != 1u && (u >> 8) != 1u && (u >> 16) != 1u && (u >> 24) != 1u;
}

bool ls_gpr_read_soon_after(const Plan& plan, std::int32_t at, unsigned g) {
    if (g >= 31) return false;
    const auto n = static_cast<std::int32_t>(plan.uses.size());
    const auto bit = 1u << g;
    for (std::int32_t j = at + 1; j < n && j <= at + 16; ++j) {
        const auto& u = plan.uses[static_cast<std::size_t>(j)];
        if (u.bits & (kUseLeader | kUseOpaque)) return false;
        if (u.reads & bit) return true;
        if (u.writes & bit) return false;
        if (u.bits & kUseStraight) continue;
        const auto& pj = plan.insts[static_cast<std::size_t>(j)];
        if (pj.flow == Flow::cond && pj.fall == j + 1 && j + 1 < n &&
            !plan.insts[static_cast<std::size_t>(j + 1)].leader)
            continue;
        return false;
    }
    return false;
}

bool ls_next_branch_match(const Plan& plan, std::int32_t index, std::uint64_t pc, unsigned rd, unsigned bits,
                          bool& is_sign_tbz) {
    is_sign_tbz = false;
    const auto n_inst = static_cast<std::int32_t>(plan.insts.size());
    if (index + 1 >= n_inst) return false;
    const auto& p = plan.insts[static_cast<std::size_t>(index) + 1];
    if (p.leader || p.pc != pc + 4) return false;
    if (p.inst.kind == Kind::compare_branch && p.inst.rd == rd && (p.inst.sf ? 64u : 32u) == bits) return true;
    if (p.inst.kind == Kind::test_branch && p.inst.rd == rd && p.inst.amount + 1u == bits) {
        is_sign_tbz = true;
        return true;
    }
    return false;
}

// True when `j` is an address/constant producer immediately before a faulting
// access that may fold it away and report `j`'s pc on a fault.
bool may_fold_into_fault(const Plan& plan, std::int32_t j, unsigned g) {
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    const auto& pj = plan.insts[static_cast<std::size_t>(j)];
    const auto k = pj.inst.kind;
    if (k != Kind::add_sub_imm && k != Kind::add_sub_shift && k != Kind::add_sub_ext &&
        k != Kind::bitfield && k != Kind::move_wide && k != Kind::adr && k != Kind::dp3)
        return false;
    std::uint32_t chain = 1u << g;
    for (std::int32_t off = 1; off <= 3 && j + off < n; ++off) {
        const auto& pk = plan.insts[static_cast<std::size_t>(j + off)];
        if (pk.leader || pk.pc != plan.insts[static_cast<std::size_t>(j + off - 1)].pc + 4) break;
        if (pk.flow != Flow::normal) break;
        if (pk.may_fault && (pk.reads & chain)) return true;
        if (pk.may_fault) break;
        if (pk.reads & chain) chain |= pk.writes;
    }
    return false;
}

// Local straight-line deadness starting at `start` (optionally falling into an
// already-proven-dead target `stop_dead`), so LDR+CBZ/CBNZ can also fuse in
// tier-1 / small non-loop regions where region-wide `dead_on_` is off.
bool dead_from(const Plan& plan, std::int32_t start, unsigned g, std::int32_t stop_dead = -1) {
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    if (start < 0 || start >= n) return false;
    const auto bit = 1u << g;
    for (std::int32_t j = start; j < n && j < start + 16; ++j) {
        if (j != start && j == stop_dead) return true;
        const auto& pj = plan.insts[static_cast<std::size_t>(j)];
        if (j != start && pj.leader) return false;
        if (pj.loop_header || pj.inline_call || pj.inline_ret) return false;
        if (pj.flow == Flow::interpret || pj.conservative_writes) return false;
        if (pj.reads & bit) return false;
        if (pj.writes & bit) return !pj.may_fault && pj.flow == Flow::normal && !may_fold_into_fault(plan, j, g);
        if (pj.may_fault || pj.flow != Flow::normal || pj.fall != j + 1) return false;
    }
    return false;
}
} // namespace

unsigned RegionEmitter::try_fuse_load_alu(const Inst& d, const Mem& m, std::int32_t load_index) {
    if (!isel_on(isel_no_fold) || d.mem == MemOp::store || d.mem == MemOp::prefetch || d.size > 3 || d.rd >= 31) return 0;
    if (bool_reader_ >= 0 || flags_saved_) return 0;
    const auto alu_index = load_index + 1;
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    if (alu_index >= n) return 0;
    const auto& pl = plan_.insts[static_cast<std::size_t>(load_index)];
    const auto& pb = plan_.insts[static_cast<std::size_t>(alu_index)];
    if (pb.leader || pb.pc != pl.pc + 4 || pb.flow != Flow::normal || lent_at(alu_index) != lent_) return 0;
    const auto& c = pb.inst;
    const unsigned bits = 8u << d.size;

    const auto load_dest_dead = [&](std::int32_t at, unsigned g) -> bool {
        if (gpr_dead_after(at, g)) return true;
        if (!dead_on_ && at + 1 < n) {
            const auto& pbr = plan_.insts[static_cast<std::size_t>(at) + 1];
            if (!pbr.leader && pbr.pc == plan_.insts[static_cast<std::size_t>(at)].pc + 4 &&
                pbr.flow == Flow::cond && !(pbr.reads & (1u << g)) &&
                dead_from(plan_, pbr.taken, g) && dead_from(plan_, pbr.fall, g, pbr.taken))
                return true;
        }
        return false;
    };

    // The consumer replaces the extension of a load, never its access width.
    // Likewise REV after a full-width load can byte-swap in the load itself.
    const bool extend = c.kind == Kind::bitfield && c.op != 1 && c.amount == 0 && c.imms + 1u == bits;
    const bool reverse = c.kind == Kind::dp1 && c.op == dp1_rev && bits == (c.sf ? 64u : 32u) && cpu_features().movbe;
    if ((extend || reverse) && c.rn == d.rd && c.rd < 31 && (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        const auto dest = dst(c.rd);
        mark_may_fault();
        if (reverse) a_.movbe(bits, dest, m);
        else if (c.op == 0 && bits < (c.sf ? 64u : 32u)) a_.movsx(c.sf ? 64 : 32, dest, m, bits);
        else access(d, dest, m, 1u << d.size, MemOp::load, c.sf);
        fault_close();
        if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        return 1;
    }

    // TST with a register mask. Narrow TEST has the same Z and C for a
    // zero-extended operand, but its sign bit is not the ARM result's N.
    const auto width = c.sf ? 64u : 32u;
    if (c.kind == Kind::logic_shift && c.op == 3 && !c.invert && !c.amount && c.rd == 31 &&
        (c.rn == d.rd) != (c.rm == d.rd) && load_dest_dead(alu_index, d.rd) &&
        (bits == width || (bits < width && d.mem == MemOp::load && sole_zf_cf_consumer(plan_, alu_index)))) {
        const auto other = c.rn == d.rd ? c.rm : c.rn;
        if (other == 31) return 0;
        std::uint64_t cval = 0;
        if (known_constant(plan_, alu_index, other, cval)) {
            const std::uint64_t mask = bits == 64 ? ~0ULL : ((1ULL << bits) - 1u);
            const auto kval = cval & mask;
            const bool fits = bits != 64 ||
                static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(kval))) == kval;
            const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
            const bool imm_ok = bits < 32 ? (i32 != 0 || disp8(m) || safe_ls_imm32(m.disp, true))
                                          : (safe_ls_imm32(i32, false) || (i32 == 1 && m.disp == 0 && m.index == Gp::none));
            if (fits && imm_ok) {
                note_write(d.rd);
                mark_may_fault();
                a_.test(bits, m, i32);
                fault_close();
                if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                set_flags(FlagsProducer::logic);
                return 1;
            }
        }
        const auto mask = in_reg(val(other));
        mark_may_fault();
        a_.emit_rm(bits == 16 ? 0x66 : 0, bits == 64, {static_cast<std::uint8_t>(bits == 8 ? 0x84 : 0x85)},
                   x64::id(mask), m, 0, bits == 8);
        fault_close();
        if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        set_flags(FlagsProducer::logic);
        return 1;
    }
    // Narrow sign-extending load (LDRSB/LDRSH) + CMP #imm (0 <= imm <= 127 / 32767)
    // feeding EQ/NE/HS/LO/HI/LS/GE/LT/GT/LE: 8/16-bit CMP matches 32/64-bit on
    // ZF, CF (unsigned), and SF^OF (signed) for all signed 8/16-bit values vs
    // non-negative signed 8/16-bit immediates.
    if ((d.size == 0 || d.size == 1) && (d.mem == MemOp::load_signed32 || d.mem == MemOp::load_signed64)) {
        const unsigned nbits = 8u << d.size;
        const std::int64_t smax = (1LL << (nbits - 1)) - 1;
        if (c.kind == Kind::add_sub_imm && c.op == 1 && c.s && c.rd == 31 && c.rn == d.rd &&
            c.imm >= 0 && c.imm <= smax && (c.imm != 0 || disp8(m) || safe_ls_imm32(m.disp, true)) &&
            load_dest_dead(alu_index, d.rd) &&
            // LDRSB/SH W zeroes the upper word of X. A subsequent X
            // comparison then agrees on Z and C, but not signed ordering.
            sole_zf_cf_consumer(plan_, alu_index, !c.sf || d.mem == MemOp::load_signed64)) {
            note_write(d.rd);
            mark_may_fault();
            a_.alu(x64::Alu::cmp, nbits, m, static_cast<std::int32_t>(c.imm));
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::sub);
            return 1;
        }
    }
    // Dead-temp LDR* Wt/Xt, [m]; LSL/LSR/ASR/AND/ORR/EOR/ANDS/ADD/SUB/ADDS/SUBS Wd/Xd, Wt/Xt, #imm
    // with distinct destination (c.rd != d.rd, d.rd dead after c): load directly into
    // dst(c.rd) and execute the unary/immediate op in-place, saving a mov + temp GPR
    // (100% VEH fault exact because the single x86 load commits dst(c.rd) only on success).
    if (c.rd < 31 && c.rd != d.rd && c.rn == d.rd &&
        (c.kind == Kind::bitfield || c.kind == Kind::logic_imm || c.kind == Kind::add_sub_imm) &&
        gpr_dead_after(alu_index, d.rd)) {
        const unsigned cbits = c.sf ? 64u : 32u;
        const bool width_ok = (d.mem == MemOp::load && bits <= cbits) ||
                              (d.mem == MemOp::load_signed64) ||
                              (d.mem == MemOp::load_signed32 && !c.sf);
        if (width_ok) {
            // (a) LDR* + pure LSL/LSR/ASR #imm into distinct destination
            if (c.kind == Kind::bitfield && c.op != 1) {
                const unsigned r = c.amount, s = c.imms;
                const bool is_rshift = s >= r && s + 1 == cbits && r > 0;
                const bool is_lshift = s < r && (cbits - r) + (s + 1) >= cbits && r > 0;
                const unsigned lamt = cbits - r;
                const bool lea_lshift = is_lshift && lamt <= 3;
                if ((is_rshift || is_lshift) && (lea_lshift || !keep_flags() || !flags_read_after())) {
                    bool is_sign_tbz = false;
                    const bool feeds_br = ls_next_branch_match(plan_, alu_index, pb.pc, c.rd, cbits, is_sign_tbz);
                    if (!lea_lshift && keep_flags()) materialize(true);
                    const auto dest = dst(c.rd);
                    mark_may_fault();
                    access(d, dest, m, 1u << d.size, d.mem, c.sf);
                    fault_close();
                    if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    if (is_lshift && lamt <= 3 && (keep_flags() || !feeds_br)) {
                        if (lamt == 1) a_.lea(cbits, dest, ptr(dest, dest, 1));
                        else a_.lea(cbits, dest, x64::ptr_index(dest, 1u << lamt));
                    } else {
                        const auto sop = is_rshift ? (c.op == 0 ? x64::Shift::sar : x64::Shift::shr) : x64::Shift::shl;
                        a_.shift(sop, cbits, dest, static_cast<std::uint8_t>(is_rshift ? r : lamt));
                        if (is_host(flags_)) flags_ = FlagsState::ctx;
                        zf_inst_ = alu_index;
                        if (feeds_br && is_sign_tbz) logic_flags_inst_ = alu_index;
                        zf_guest_ = static_cast<std::uint8_t>(c.rd);
                        zf_bits_ = static_cast<std::uint8_t>(cbits);
                    }
                    return 1;
                }
            }
            // (b) LDR* + AND/ORR/EOR/ANDS #imm into distinct destination
            if (c.kind == Kind::logic_imm) {
                const auto mask = cbits == 64 ? ~0ULL : 0xffffffffULL;
                const auto kval = static_cast<std::uint64_t>(c.imm) & mask;
                // Flag-free zero-extending AND masks (#0xff, #0xffff, #0xffffffff):
                // load directly into dst(c.rd) at the original memory width and
                // narrow in-place, eliminating the scratch temp and mov.
                if (!c.s && c.op == 0 && (kval == 0xff || kval == 0xffff || (c.sf && kval == 0xffffffffULL))) {
                    const auto dest = dst(c.rd);
                    mark_may_fault();
                    access(d, dest, m, 1u << d.size, d.mem, c.sf);
                    fault_close();
                    if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    const unsigned mask_bits = kval == 0xff ? 8u : (kval == 0xffff ? 16u : 32u);
                    if (!(d.mem == MemOp::load && bits <= mask_bits)) {
                        if (mask_bits == 32) a_.mov(32, dest, dest);
                        else a_.movzx(32, dest, dest, mask_bits);
                    }
                    return 1;
                }
                if (c.s || !keep_flags() || !flags_read_after()) {
                    const bool and_narrow32 = c.sf && (c.op == 0 || c.op == 3) && kval <= 0xffffffffULL &&
                                              (!c.s || kval <= 0x7fffffffULL);
                    const bool fits = !c.sf || and_narrow32 ||
                        static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(kval))) == kval;
                    if (fits) {
                        if (!c.s && keep_flags()) materialize(true);
                        const auto dest = dst(c.rd);
                        mark_may_fault();
                        access(d, dest, m, 1u << d.size, d.mem, c.sf);
                        fault_close();
                        if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                        static constexpr x64::Alu kLOps[4] = {x64::Alu::and_, x64::Alu::or_, x64::Alu::xor_, x64::Alu::and_};
                        const unsigned alu_bits = and_narrow32 ? 32u : cbits;
                        a_.alu(kLOps[c.op], alu_bits, dest, static_cast<std::int32_t>(static_cast<std::uint32_t>(kval)));
                        zf_inst_ = alu_index;
                        if (!and_narrow32 || kval <= 0x7fffffffULL) logic_flags_inst_ = alu_index;
                        zf_guest_ = static_cast<std::uint8_t>(c.rd);
                        zf_bits_ = static_cast<std::uint8_t>(cbits);
                        if (c.s) set_flags(FlagsProducer::logic);
                        else if (is_host(flags_)) flags_ = FlagsState::ctx;
                        return 1;
                    }
                }
            }
            // (c) LDR* + ADD/SUB/ADDS/SUBS #imm into distinct destination
            if (c.kind == Kind::add_sub_imm && c.imm != 0) {
                const auto imm = static_cast<std::int32_t>(c.imm);
                bool is_sign_tbz = false;
                const bool feeds_br = !c.s && ls_next_branch_match(plan_, alu_index, pb.pc, c.rd, cbits, is_sign_tbz);
                const bool use_flag_op = c.s || (feeds_br && (!keep_flags() || !flags_read_after()));
                if (use_flag_op && !c.s && keep_flags()) materialize(true);
                const auto dest = dst(c.rd, true);
                mark_may_fault();
                access(d, dest, m, 1u << d.size, d.mem, c.sf);
                fault_close();
                if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                const bool compact = !keep_flags() && !family_mode_ &&
                    (imm == 1 || (!c.op && imm == 128) || (x64::id(dest) & 7u) == 4u);
                if (use_flag_op || compact) {
                    if (!c.s && imm == 1) a_.emit_rr(0, cbits == 64, {0xff}, c.op ? 1u : 0u, x64::id(dest));
                    else if (!c.s && !c.op && imm == 128) a_.sub(cbits, dest, -128);
                    else if (c.op) a_.sub(cbits, dest, imm);
                    else a_.add(cbits, dest, imm);
                    zf_inst_ = alu_index;
                    if (feeds_br && is_sign_tbz) logic_flags_inst_ = alu_index;
                    zf_guest_ = static_cast<std::uint8_t>(c.rd);
                    zf_bits_ = static_cast<std::uint8_t>(cbits);
                    if (c.s) set_flags(c.op ? FlagsProducer::sub : FlagsProducer::add);
                    else if (is_host(flags_)) flags_ = FlagsState::ctx;
                } else {
                    a_.lea(cbits, dest, ptr(dest, c.op ? -imm : imm));
                }
                return 1;
            }
        }
    }
    // A W consumer of LDRSW also sees precisely the bits in memory.
    if (d.mem != MemOp::load && bits != width) return 0;

    // Narrow zero-extending load (LDRB/LDRH) + CMP/TST #imm (dead load dest):
    // bits above 8/16 are zero, so both W and X compares/tests match narrow
    // memory ops on ZF and CF. Full NZCV is exact for TST when the narrow sign
    // bit of the masked immediate is clear; CMP and sign-bit TST require a
    // sole ZF/CF-only consumer so N/V are never observed.
    if (d.size == 0 || d.size == 1) {
        const unsigned nbits = 8u << d.size;   // 8 or 16
        const std::uint64_t nmask = (1ULL << nbits) - 1u;
        if (c.kind == Kind::add_sub_imm && c.op == 1 && c.s && c.rd == 31 && c.rn == d.rd &&
            c.imm >= 0 && static_cast<std::uint64_t>(c.imm) <= nmask &&
            (c.imm != 0 || disp8(m) || safe_ls_imm32(m.disp, true)) && load_dest_dead(alu_index, d.rd) &&
            sole_zf_cf_consumer(plan_, alu_index)) {
            note_write(d.rd);
            mark_may_fault();
            a_.alu(x64::Alu::cmp, nbits, m, static_cast<std::int32_t>(c.imm));
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::sub);
            return 1;
        }
        if (c.kind == Kind::logic_imm && c.op == 3 && c.s && c.rd == 31 && c.rn == d.rd &&
            load_dest_dead(alu_index, d.rd)) {
            const auto kval = static_cast<std::uint64_t>(c.imm) & (c.sf ? ~0ULL : 0xffffffffULL);
            const auto nval = kval & nmask;
            const bool sign_bit = (nval & (1ULL << (nbits - 1))) != 0;
            if ((nval != 0 || disp8(m) || safe_ls_imm32(m.disp, true)) &&
                (!sign_bit || sole_zf_cf_consumer(plan_, alu_index))) {
                note_write(d.rd);
                mark_may_fault();
                a_.test(nbits, m, static_cast<std::int32_t>(nval));
                fault_close();
                if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                set_flags(FlagsProducer::logic);
                return 1;
            }
        }
        if (c.kind == Kind::add_sub_shift && c.op == 1 && c.s && c.rd == 31 && c.amount == 0 &&
            (c.rn == d.rd) != (c.rm == d.rd) && load_dest_dead(alu_index, d.rd) &&
            sole_zf_cf_consumer(plan_, alu_index)) {
            const unsigned other = c.rn == d.rd ? c.rm : c.rn;
            if (other < 31 && already_narrow(other, nbits)) {
                const auto or_reg = in_reg(val(other));
                note_write(d.rd);
                mark_may_fault();
                if (c.rm == d.rd) a_.alu(x64::Alu::cmp, nbits, or_reg, m);
                else a_.alu(x64::Alu::cmp, nbits, m, or_reg);
                fault_close();
                if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                set_flags(FlagsProducer::sub);
                return 1;
            }
        }
        return 0;
    }

    const bool is64 = d.size == 3;
    if (c.sf != is64) return 0;

    // 0a. LDR Wt/Xt, [mem]; ROR Wd/Xd, Wt/Xt, #lsb -> BMI2 rorx dest, [mem], #lsb (flag-free, fault-exact).
    if (c.kind == Kind::extr && c.rn == d.rd && c.rm == d.rd && c.rd < 31 && c.amount != 0 &&
        cpu_features().bmi2 && (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        const auto dest = dst(c.rd);
        mark_may_fault();
        a_.vex_rm({3, 3, 0xf0, is64}, false, x64::id(dest), 0, m, 1);
        a_.db(static_cast<std::uint8_t>(c.amount));
        fault_close();
        if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        return 1;
    }
    // 0a2. LDR Wt/Xt, [mem]; LSLV/LSRV/ASRV Wd/Xd, Wt/Xt, Wm/Xm -> BMI2 shlx/shrx/sarx dest, [mem], mr.
    if (c.kind == Kind::dp2 && (c.op == dp2_lslv || c.op == dp2_lsrv || c.op == dp2_asrv) &&
        c.rn == d.rd && c.rm != d.rd && c.rm < 31 && c.rd < 31 && cpu_features().bmi2 &&
        (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        const auto mr = in_reg(val(c.rm));
        const auto dest = dst(c.rd);
        const std::uint8_t pp = c.op == dp2_lslv ? 1u : (c.op == dp2_lsrv ? 3u : 2u);
        mark_may_fault();
        a_.vex_rm({pp, 2, 0xf7, is64}, false, x64::id(dest), x64::id(mr), m);
        fault_close();
        if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        return 1;
    }
    // 0a3. LDR Wt/Xt, [mem]; UBFX/SBFX Wd/Xd, Wt/Xt, #lsb, #len -> BMI2 rorx [mem] + ext, or BMI1 bextr [mem].
    if (c.kind == Kind::bitfield && c.op != 1 && c.imms >= c.amount && c.rn == d.rd && c.rd < 31 &&
        c.amount > 0 && (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        const unsigned lsb = c.amount, len = c.imms - c.amount + 1u;
        const bool sign = c.op == 0;
        if ((len == 8 || len == 16 || len == 32) && cpu_features().bmi2) {
            const auto dest = dst(c.rd);
            mark_may_fault();
            a_.vex_rm({3, 3, 0xf0, is64}, false, x64::id(dest), 0, m, 1);
            a_.db(static_cast<std::uint8_t>(lsb));
            fault_close();
            if (len == 32) {
                if (sign) a_.movsx(64, dest, dest, 32);
                else a_.mov(32, dest, dest);
            } else if (sign) {
                a_.movsx(bits, dest, dest, len);
            } else {
                a_.movzx(32, dest, dest, len);
            }
            if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            return 1;
        }
        if (!sign && lsb + len < bits && cpu_features().bmi1 && !keep_flags()) {
            const auto ctrl = alloc();
            const auto dest = dst(c.rd);
            a_.mov_imm(ctrl, (len << 8) | lsb);
            mark_may_fault();
            a_.vex_rm({0, 2, 0xf7, is64}, false, x64::id(dest), x64::id(ctrl), m);
            fault_close();
            if (is_host(flags_)) flags_ = FlagsState::ctx;
            if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            zf_inst_ = alu_index;
            zf_guest_ = static_cast<std::uint8_t>(c.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
            return 1;
        }
    }
    // 0b. LDR Wt/Xt, [mem]; CLZ Wd/Xd, Wt/Xt -> lzcnt dest, [mem] (single faulting x86 insn).
    if (c.kind == Kind::dp1 && c.op == dp1_clz && c.rn == d.rd && c.rd < 31 &&
        cpu_features().lzcnt && (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        if (keep_flags()) materialize(!flags_read_after());
        const auto dest = dst(c.rd);
        mark_may_fault();
        a_.emit_rm(0xf3, is64, {0x0f, 0xbd}, x64::id(dest), m);
        fault_close();
        if (is_host(flags_)) flags_ = FlagsState::ctx;
        if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        return 1;
    }
    // 0c. LDR Wt/Xt, [mem]; BIC/BICS Wd/Xd, Wt/Xt, Wm/Xm -> BMI1 andn dest, Wm/Xm, [mem] (fault-exact).
    if (c.kind == Kind::logic_shift && (c.op == 0 || c.op == 3) && c.invert && c.amount == 0 &&
        c.rn == d.rd && c.rm != d.rd && c.rm < 31 && cpu_features().bmi1 &&
        (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        if (!c.s && keep_flags()) materialize(!flags_read_after());
        const auto mr = in_reg(val(c.rm));
        const auto dest = c.rd == 31 ? alloc() : dst(c.rd);
        mark_may_fault();
        a_.vex_rm({0, 2, 0xf2, is64}, false, x64::id(dest), x64::id(mr), m);
        fault_close();
        if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        if (c.rd < 31 && !flags_saved_) {
            zf_inst_ = alu_index;
            logic_flags_inst_ = alu_index;
            zf_guest_ = static_cast<std::uint8_t>(c.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
        }
        if (c.s) set_flags(FlagsProducer::logic);
        else if (is_host(flags_)) flags_ = FlagsState::ctx;
        return 1;
    }
    // 0d. LDR Wt/Xt, [mem]; MUL Wd/Xd, Wt/Xt, Wm/Xm -> 3-op imul dest, [mem], imm or 2-op imul dd, [mem].
    if (c.kind == Kind::dp3 && c.op == dp3_madd && c.ra == 31 && c.rd < 31 &&
        (c.rn == d.rd) != (c.rm == d.rd) && (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        const unsigned other = c.rn == d.rd ? c.rm : c.rn;
        if (other < 31) {
            std::uint64_t cval = 0;
            if (known_constant(plan_, alu_index, other, cval)) {
                const auto kval = cval & (is64 ? ~0ULL : 0xffffffffULL);
                const bool fits = !is64 ||
                    static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(kval))) == kval;
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
                // Avoid imm 0/1 to stay relocation-audit clean with disp32.
                if (fits && i32 != 0 && i32 != 1) {
                    if (keep_flags()) materialize(!flags_read_after());
                    const auto dest = dst(c.rd);
                    mark_may_fault();
                    if (i32 >= -128 && i32 <= 127) {
                        a_.emit_rm(0, is64, {0x6b}, x64::id(dest), m, 1);
                        a_.db(static_cast<std::uint8_t>(i32));
                    } else {
                        a_.emit_rm(0, is64, {0x69}, x64::id(dest), m, 4);
                        a_.dd(static_cast<std::uint32_t>(i32));
                    }
                    fault_close();
                    if (is_host(flags_)) flags_ = FlagsState::ctx;
                    if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    return 1;
                }
            }
            if ((c.rd == other || !pinned(c.rd)) && (pinned(c.rd) || pending_gpr_count_ < std::size(pending_gpr_))) {
                if (keep_flags()) materialize(!flags_read_after());
                Gp dd = Gp::none;
                if (c.rd == other && pinned(c.rd)) {
                    note_write(c.rd);
                    dd = pin(c.rd);
                } else if (c.rd == other && gc_.host[c.rd] >= 0 &&
                           is_free(x64::gp(static_cast<unsigned>(gc_.host[c.rd]))) &&
                           galias_of_[static_cast<unsigned>(gc_.host[c.rd])] == 0) {
                    const auto h = static_cast<unsigned>(gc_.host[c.rd]);
                    free_gpr_ &= ~(1u << h);
                    note_write(c.rd);
                    dd = x64::gp(h);
                    pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(c.rd), dd};
                } else {
                    dd = alloc();
                    load(bits, dd, val(other));
                    note_write(c.rd);
                    pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(c.rd), dd};
                }
                mark_may_fault();
                a_.imul(bits, dd, m);
                fault_close();
                if (is_host(flags_)) flags_ = FlagsState::ctx;
                if (d.rd != c.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                return 1;
            }
        }
    }

    // 1. CMP #imm or CMN #imm. As in e_add_sub_imm, substituting CMP #-imm
    // for CMN is exact except for zero (carry) and INT_MIN (overflow).
    if (c.kind == Kind::add_sub_imm && (c.op || c.imm != 0) && c.s && c.rd == 31 && c.rn == d.rd &&
        load_dest_dead(alu_index, d.rd)) {
        const auto imm = c.op ? c.imm : -c.imm;   // ARM immediates are at most 24 bits
        if (imm == static_cast<std::int32_t>(imm) && (imm != 0 || disp8(m) || safe_ls_imm32(m.disp, true))) {
            mark_may_fault();
            a_.alu(x64::Alu::cmp, bits, m, static_cast<std::int32_t>(imm));
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::sub);
            return 1;
        }
    }
    // 2. LDR Wt/Xt, [mem]; TST Wt/Xt, #imm (dead load destination; avoid imm32 0/1 AOT pattern
    // unless [base] has no disp/SIB).
    if (c.kind == Kind::logic_imm && c.op == 3 && c.s && c.rd == 31 && c.rn == d.rd &&
        load_dest_dead(alu_index, d.rd)) {
        const auto kval = static_cast<std::uint64_t>(c.imm) & (is64 ? ~0ULL : 0xffffffffULL);
        const bool fits = is64 ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(kval))) == kval
                               : true;
        const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
        if (fits && i32 != 0 && (safe_ls_imm32(i32, false) || (i32 == 1 && m.disp == 0 && m.index == Gp::none))) {
            mark_may_fault();
            a_.test(bits, m, i32);
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::logic);
            return 1;
        }
    }
    // 3. LDR Wt/Xt, [mem]; CMP Wn/Xn, Wt/Xt (or CMP Wt/Xt, Wm/Xm[, shift #amt]).
    if (c.kind == Kind::add_sub_shift && c.op == 1 && c.s && c.rd == 31 &&
        load_dest_dead(alu_index, d.rd)) {
        if (c.amount == 0 && c.rm == d.rd && c.rn != d.rd) {
            const auto nv = val(c.rn);
            const Gp nr = nv.is_zero() ? zero_reg() : in_reg(nv);
            mark_may_fault();
            a_.alu(x64::Alu::cmp, bits, nr, m);
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::sub);
            return 1;
        }
        if (c.rn == d.rd && c.rm != d.rd) {
            const auto mv = c.amount == 0 ? val(c.rm) : shifted(c.rm, c.shift, c.amount, bits);
            const Gp mr = mv.is_zero() ? zero_reg() : in_reg(mv);
            mark_may_fault();
            a_.alu(x64::Alu::cmp, bits, m, mr);
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::sub);
            return 1;
        }
    }
    // 3b. LDR Wt/Xt, [mem]; CMP (extended register), including Go's `CMP SP, Xt`.
    if (c.kind == Kind::add_sub_ext && c.op == 1 && c.s && c.rd == 31 && c.amount == 0 &&
        load_dest_dead(alu_index, d.rd)) {
        if (c.rm == d.rd && c.rn != d.rd && (c.shift & 3u) >= (is64 ? 3u : 2u)) {
            const auto nr = in_reg(val(c.rn, true));
            mark_may_fault();
            a_.alu(x64::Alu::cmp, bits, nr, m);
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::sub);
            return 1;
        }
        if (c.rn == d.rd && c.rm != d.rd) {
            const auto mv = extended(c.rm, c.shift, bits);
            const Gp mr = mv.is_zero() ? zero_reg() : in_reg(mv);
            mark_may_fault();
            a_.alu(x64::Alu::cmp, bits, m, mr);
            fault_close();
            if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            set_flags(FlagsProducer::sub);
            return 1;
        }
    }
    // CMN register has no result. Only the scratch holding the other
    // operand changes, and only after the load succeeds.
    if (c.kind == Kind::add_sub_shift && !c.op && c.s && c.rd == 31 && !c.amount && c.rn < 31 && c.rm < 31 &&
        (c.rn == d.rd) != (c.rm == d.rd) && load_dest_dead(alu_index, d.rd)) {
        const auto tmp = copy_of(val(c.rn == d.rd ? c.rm : c.rn));
        mark_may_fault();
        a_.alu(x64::Alu::add, bits, tmp, m);
        fault_close();
        if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        set_flags(FlagsProducer::add);
        return 1;
    }
    // 3c. LDR Wt/Xt, [mem]; CSEL Wd/Xd, Xn, Xm, cond -> cmovcc dd, [mem].
    // x86 CMOVcc with a memory operand always reads [mem] unconditionally
    // (preserving ARM64 LDR fault semantics), never modifies flags, and in
    // 32-bit form unconditionally zeroes the upper 32 bits of dd.
    if (c.kind == Kind::csel && c.op == 0 && c.cond < 14 && c.rd < 31 && (c.rn == d.rd) != (c.rm == d.rd) &&
        !delayed_cmp_ && !branch_compare_ &&
        !(is_fcmp(flags_) && fcmp_cond(c.cond).k != FcmpCond::K::single) &&
        (c.rd == d.rd || gpr_dead_after(alu_index, d.rd))) {
        const bool load_is_rn = c.rn == d.rd;
        const unsigned other = load_is_rn ? c.rm : c.rn;
        const bool in_place = other < 31 && c.rd == other;
        const bool can_emit = (in_place && pinned(c.rd)) ||
                              (!pinned(c.rd) && pending_gpr_count_ < std::size(pending_gpr_));
        if (can_emit) {
            const auto cond = load_is_rn ? condition(c.cond) : x64::invert(condition(c.cond));
            const auto ov = val(other);
            Gp dd = Gp::none;
            if (in_place && pinned(c.rd)) {
                note_write(c.rd);
                dd = pin(c.rd);
            } else if (in_place && codegen_on(knob_no_gpr_reuse) && may_cache() && gc_.host[c.rd] >= 0 &&
                       is_free(x64::gp(static_cast<unsigned>(gc_.host[c.rd]))) &&
                       galias_of_[static_cast<unsigned>(gc_.host[c.rd])] == 0) {
                const auto h = static_cast<unsigned>(gc_.host[c.rd]);
                free_gpr_ &= ~(1u << h);
                note_write(c.rd);
                dd = x64::gp(h);
                pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(c.rd), dd};
            } else {
                dd = alloc();
                if (ov.is_zero()) a_.mov_imm(dd, 0);
                else load(bits, dd, ov);
                note_write(c.rd);
                pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(c.rd), dd};
            }
            mark_may_fault();
            a_.cmov(cond, bits, dd, m);
            fault_close();
            if (d.rd != c.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            return 1;
        }
    }
    // 4. LDR Wt/Xt, [mem]; EOR/ORR/AND/ANDS/ADD/ADDS/SUB/SUBS Wd/Xd, Wn, Wm (unshifted,
    // including extended-register ADD/SUB such as MSVC's `LDR Xt; SUB Xt, SP, Xt`).
    x64::Alu alu_op = x64::Alu::xor_;
    FlagsProducer prod = FlagsProducer::logic;
    bool is_logic = false;
    bool other_is_sp = false;
    bool load_is_lhs_sub = false;
    unsigned other = 31;
    if (c.kind == Kind::logic_shift && !c.invert && c.amount == 0 && c.rd < 31) {
        static constexpr x64::Alu kOps[4] = {x64::Alu::and_, x64::Alu::or_, x64::Alu::xor_, x64::Alu::and_};
        if (c.rm == d.rd && c.rn != d.rd) other = c.rn;
        else if (c.rn == d.rd && c.rm != d.rd) other = c.rm;
        alu_op = kOps[c.op];
        prod = FlagsProducer::logic;
        is_logic = true;
    } else if (c.kind == Kind::add_sub_shift && c.amount == 0 && c.rd < 31) {
        if (c.op == 0) {
            if (c.rm == d.rd && c.rn != d.rd) other = c.rn;
            else if (c.rn == d.rd && c.rm != d.rd) other = c.rm;
            alu_op = x64::Alu::add;
            prod = FlagsProducer::add;
        } else if (c.rm == d.rd && c.rn != d.rd) {
            other = c.rn;
            alu_op = x64::Alu::sub;
            prod = FlagsProducer::sub;
        } else if (c.rn == d.rd && c.rm != d.rd && c.rd != d.rd && c.rd != c.rm) {
            other = c.rm;
            alu_op = x64::Alu::sub;
            prod = FlagsProducer::sub;
            load_is_lhs_sub = true;
        }
    } else if (c.kind == Kind::add_sub_ext && c.amount == 0 && c.rd < 31 &&
               (c.shift & 3u) >= (is64 ? 3u : 2u)) {
        if (c.op == 0) {
            if (c.rm == d.rd && c.rn != d.rd) { other = c.rn; other_is_sp = true; }
            else if (c.rn == d.rd && c.rm != d.rd && c.rm < 31) other = c.rm;
            alu_op = x64::Alu::add;
            prod = FlagsProducer::add;
        } else if (c.rm == d.rd && c.rn != d.rd) {
            other = c.rn;
            other_is_sp = true;
            alu_op = x64::Alu::sub;
            prod = FlagsProducer::sub;
        }
    }
    if (other >= 31 && !other_is_sp) return 0;
    if (c.rd != d.rd && !gpr_dead_after(alu_index, d.rd)) return 0;
    // A pinned destination must retain its old value at a fault. Load into it
    // first, then apply the ALU operand. This also handles [m] - other.
    if (load_is_lhs_sub || (c.rd != other && pinned(c.rd))) {
        if (!load_is_lhs_sub && alu_op == x64::Alu::sub) return 0;   // other - [m]: non-commutative
        const auto ov = val(other, other_is_sp);
        // Non-flag ADD with live flags: `mov dd, [m]; lea dd, [dd + or_reg]` stays flag-free.
        const bool lea_add = !c.s && alu_op == x64::Alu::add && keep_flags();
        if (lea_add) {
            const Gp oh = ov.is_reg() ? ov.r : (ov.is_mem() ? cached_gpr(ov.g) : Gp::none);
            if (oh == Gp::none && (free_gpr_ & ~gc_.dirty) == 0) return 0;
            const Gp or_reg = oh != Gp::none ? oh : in_reg(ov);
            const auto dd = dst(c.rd);
            mark_may_fault();
            access(d, dd, m, 1u << d.size, d.mem, c.sf);
            fault_close();
            if (d.rd != c.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
            a_.lea(bits, dd, ptr(dd, or_reg, 1));
            return 1;
        }
        if (!c.s && keep_flags()) materialize(!flags_read_after());
        const auto dd = dst(c.rd);
        mark_may_fault();
        access(d, dd, m, 1u << d.size, d.mem, c.sf);
        fault_close();
        if (d.rd != c.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
        alu(alu_op, bits, dd, resolve(ov));
        if (!flags_saved_) {
            zf_inst_ = alu_index;
            if (is_logic) logic_flags_inst_ = alu_index;
            zf_guest_ = static_cast<std::uint8_t>(c.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
        }
        if (c.s) set_flags(prod);
        else if (is_host(flags_)) flags_ = FlagsState::ctx;
        return 1;
    }
    if (!pinned(c.rd) && pending_gpr_count_ >= std::size(pending_gpr_)) return 0;

    // Materialize live host flags to ctx->nzcv before mark_may_fault() (never
    // save_flags_around into rax, which would desync fault_flags() on a fault).
    if (!c.s && keep_flags()) materialize(!flags_read_after());
    Gp dd = Gp::none;
    if (c.rd == other && pinned(c.rd)) {
        note_write(c.rd);
        dd = pin(c.rd);
    } else if (c.rd == other && gc_.host[c.rd] >= 0 &&
               is_free(x64::gp(static_cast<unsigned>(gc_.host[c.rd]))) &&
               galias_of_[static_cast<unsigned>(gc_.host[c.rd])] == 0) {
        const auto h = static_cast<unsigned>(gc_.host[c.rd]);
        free_gpr_ &= ~(1u << h);
        note_write(c.rd);
        dd = x64::gp(h);
        pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(c.rd), dd};
    } else {
        dd = alloc();
        load(bits, dd, val(other, other_is_sp));
        note_write(c.rd);
        pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(c.rd), dd};
    }
    mark_may_fault();
    a_.alu(alu_op, bits, dd, m);
    fault_close();
    if (d.rd != c.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
    if (!flags_saved_) {
        zf_inst_ = alu_index;
        if (is_logic) logic_flags_inst_ = alu_index;
        zf_guest_ = static_cast<std::uint8_t>(c.rd);
        zf_bits_ = static_cast<std::uint8_t>(bits);
    }
    if (c.s) set_flags(prod);
    else if (is_host(flags_)) flags_ = FlagsState::ctx;
    return 1;
}

// LDRB [a],#1; LDRB [b],#1; CMP; B.NE; SUBS n,n,#1; B.NE header.
// Only skip iterations proved equal. The original CMP and SUBS produce
// the exact exit flags and the back edge still polls for interrupts.
bool RegionEmitter::try_byte_compare_loop(const Inst& d) {
    if (index_ + 5 >= static_cast<int>(plan_.insts.size())) return false;
    const auto* p = &plan_.insts[index_];
    for (int j = 1; j <= 5; ++j)
        if (p[j].pc != p->pc + 4 * j || p[j - 1].fall != index_ + j || lent_at(index_ + j) != lent_ ||
            (j != 4 && (p[j].leader || p[j].entry))) return false;
    const auto& e = p[1].inst;
    const auto& cmp = p[2].inst;
    const auto& dec = p[4].inst;
    const auto byte = [](const Inst& i) {
        return i.kind == Kind::load_store && i.mem == MemOp::load && i.size == 0 &&
               i.mode == AddrMode::post && i.imm == 1;
    };
    const auto ne = [](const Inst& i) { return i.kind == Kind::branch_cond && i.cond == 1; };
    if (!byte(d) || !byte(e) || cmp.kind != Kind::add_sub_shift || cmp.sf || !cmp.op || !cmp.s ||
        cmp.rd != 31 || cmp.amount || !((cmp.rn == d.rd && cmp.rm == e.rd) || (cmp.rm == d.rd && cmp.rn == e.rd)) ||
        !ne(p[3].inst) || dec.kind != Kind::add_sub_imm || !dec.sf || !dec.op || !dec.s || dec.imm != 1 ||
        dec.rn != dec.rd || !ne(p[5].inst) || p[5].taken != index_) return false;
    std::uint32_t used = 0;
    for (auto g : {d.rn, d.rd, e.rn, e.rd, dec.rd}) {
        if (g == 31 || !pinned(g) || (used & (1u << g))) return false;
        used |= 1u << g;
    }

    const auto a = dst(d.rn), b = dst(e.rn), x = dst(d.rd), y = dst(e.rd), n = pin(dec.rd);
    const auto tmp = alloc();
    const auto lhs = alloc_vec(), rhs = alloc_vec();
    const auto scalar = a_.new_label(), mismatch = a_.new_label(), done = a_.new_label();
    a_.cmp(64, n, 16);
    a_.jcc(Cond::b, scalar);
    // When b is just ahead of a, reading a whole block first would
    // reverse two reads of the same address. Keep their guest order.
    a_.mov(64, tmp, b);
    a_.sub(64, tmp, a);
    a_.cmp(64, tmp, 16);
    a_.jcc(Cond::b, scalar);
    // Conservative joint page check. Neither load can fault on a byte
    // beyond the first difference, even when the next page is guarded.
    a_.mov(32, tmp, a);
    a_.or_(32, tmp, b);
    a_.and_(32, tmp, 4095);
    a_.cmp(32, tmp, 4080);
    a_.jcc(Cond::a, scalar);
    const auto load_pair = [&](bool wide) {
        mark_may_fault();
        if (wide) vmove(lhs, ptr(a));
        else a_.movzx(32, x, ptr(a), 8);
        fault_close();
        // Commit precisely one byte before the second potentially faulting
        // access. Its fault map must see the first LDRB's dirty pins.
        if (wide) a_.pextr(8, x, lhs, 0);
        a_.lea(64, a, ptr(a, 1));
        cur_ = p + 1;
        fault_pc_ = cur_->pc;
        mark_may_fault();
        if (wide) vmove(rhs, ptr(b));
        else a_.movzx(32, y, ptr(b), 8);
        fault_close();
        cur_ = p;
        fault_pc_ = p->pc;
    };
    load_pair(true);
    a_.sse(x64::sse::pcmpeqb, lhs, rhs);
    a_.pmovmskb(tmp, lhs);
    a_.cmp(32, tmp, 0xffff);
    a_.jcc_short(Cond::ne, mismatch);
    a_.pextr(8, x, rhs, 15);
    a_.mov(32, y, x);
    a_.lea(64, a, ptr(a, 15));
    a_.lea(64, b, ptr(b, 16));
    a_.lea(64, n, ptr(n, -15));
    a_.jmp_short(done);
    a_.bind(mismatch);
    a_.pextr(8, y, rhs, 0);
    a_.lea(64, b, ptr(b, 1));
    a_.jmp_short(done);
    a_.bind(scalar);
    load_pair(false);
    a_.lea(64, b, ptr(b, 1));
    a_.bind(done);
    return true;
}

// LDRB wT,[xB,xI]; ADD xI,xI,#1; CBNZ wT,header. Keep the final byte
// and the post-incremented index observable at every back edge.
bool RegionEmitter::try_byte_scan_loop(const Inst& d) {
    if (!cpu_features().bmi1 || d.shift != 3 || d.amount || d.imm || d.rn == 31 || d.rm == 31 || d.rd == 31 ||
        d.rn == d.rm || d.rd == d.rn || d.rd == d.rm || !pinned(d.rn) || !pinned(d.rm) || !pinned(d.rd) ||
        index_ + 2 >= static_cast<int>(plan_.insts.size())) return false;
    const auto* p = &plan_.insts[index_];
    for (int j = 1; j <= 2; ++j)
        if (p[j].leader || p[j].entry || p[j].pc != p->pc + 4 * j || p[j - 1].fall != index_ + j ||
            lent_at(index_ + j) != lent_) return false;
    const auto& inc = p[1].inst;
    const auto& back = p[2].inst;
    if (inc.kind != Kind::add_sub_imm || !inc.sf || inc.op || inc.s || inc.rd != d.rm || inc.rn != d.rm ||
        inc.imm != 1 || back.kind != Kind::compare_branch || back.sf || !back.op || back.rd != d.rd ||
        p[2].taken != index_) return false;

    const auto i = dst(d.rm), byte = dst(d.rd), mask = alloc();
    const auto m = ptr(pin(d.rn), i, 1);
    const auto data = alloc_vec(), zeros = alloc_vec();
    const auto scalar = a_.new_label(), found = a_.new_label(), done = a_.new_label();
    a_.lea(32, mask, m);
    a_.and_(32, mask, 4095);
    a_.cmp(32, mask, 4080);
    a_.jcc_short(Cond::a, scalar);
    mark_may_fault();
    vmove(data, m);
    fault_close();
    a_.pxor(zeros, zeros);
    a_.sse(x64::sse::pcmpeqb, zeros, data);
    a_.pmovmskb(mask, zeros);
    a_.test(32, mask, mask);
    a_.jcc_short(Cond::ne, found);
    a_.pextr(8, byte, data, 15);
    a_.lea(64, i, ptr(i, 16));
    a_.jmp_short(done);
    a_.bind(found);
    a_.tzcnt(32, mask, mask);
    a_.lea(64, i, ptr(i, mask, 1, 1));
    a_.xor_(32, byte, byte);
    a_.jmp_short(done);
    a_.bind(scalar);
    mark_may_fault();
    a_.movzx(32, byte, m, 8);
    fault_close();
    a_.lea(64, i, ptr(i, 1));
    a_.bind(done);
    return true;
}

unsigned RegionEmitter::e_load_store(const Inst& d, unsigned index_mask_bits, std::int32_t load_index) {
    if (load_index < 0) load_index = index_;
    if (cur_->loop_header && load_index == index_ && !index_mask_bits && d.size == 0 && d.mem == MemOp::load &&
        plan_.optimize && isel_on(isel_no_fold) && cpu_features().sse41 && fault_maps_ && fault_flush_ &&
        flags_ == FlagsState::ctx && !flags_saved_ && bool_reader_ < 0 && free_gpr_ && std::popcount(free_xmm_) >= 2) {
        if (d.mode == AddrMode::post && try_byte_compare_loop(d)) return 1;
        if (d.mode == AddrMode::reg && try_byte_scan_loop(d)) return 1;
    }
    const unsigned size = 1u << d.size;
    const bool writeback = d.mode == AddrMode::pre || d.mode == AddrMode::post;
    // Pinned, cached or loaded (read-only); writeback forms keep the register.
    const Gp base = writeback ? in_reg(val(d.rn, true)) : Gp::none;
    const auto imm = static_cast<std::int32_t>(d.imm);
    Mem m;
    if (index_mask_bits != 0) {
        const Gp b = in_reg(val(d.rn, true));
        const auto iv = val(d.rm);
        const Gp ir = iv.is_reg() ? iv.r : borrow_gpr(iv.g);
        const Gp idx = alloc();
        if (index_mask_bits == 8 || index_mask_bits == 16) {
            if (ir != Gp::none) a_.movzx(32, idx, ir, index_mask_bits);
            else a_.movzx(32, idx, gmem(iv.g), index_mask_bits);
        } else {
            prepare_clobber();
            if (ir != Gp::none) a_.mov(32, idx, ir);
            else a_.mov(32, idx, gmem(iv.g));
            a_.and_(32, idx, static_cast<std::int32_t>((1u << index_mask_bits) - 1u));
        }
        m = ptr(b, idx, 1u << d.amount, imm);
    } else {
        switch (d.mode) {
        case AddrMode::offset:
        case AddrMode::reg: m = address(guest_address_of(d)); break;
        case AddrMode::pre: m = ptr(base, imm); break;
        case AddrMode::post: m = ptr(base, 0); break;
        }
    }
    if (!writeback) {
        if (const auto extra = try_fuse_load_alu(d, m, load_index); extra != 0) return extra;
        // Dead-dest LDR + CBZ/CBNZ or TBZ/TBNZ. Never narrow the guest read
        // to the byte containing the tested bit, even at a page boundary.
        if (isel_on(isel_no_fold) && d.mem != MemOp::store && d.mem != MemOp::prefetch &&
            d.rd < 31 && bool_reader_ < 0 && !flags_saved_ &&
            load_index + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
            const std::int32_t br_index = load_index + 1;
            const auto& pl = plan_.insts[static_cast<std::size_t>(load_index)];
            const auto& pb = plan_.insts[static_cast<std::size_t>(br_index)];
            const auto& c = pb.inst;
            const unsigned lbits = 8u << d.size;
            const unsigned bbits = c.sf ? 64u : 32u;
            // CMP [m], 0 encodes as 80/83 /7 00 (1-byte imm8 = 0). A disp32
            // with (disp >> 8) == 1 (e.g. 0x140/0x182) followed by 0x00 can
            // form an unrecorded 0x140xxxxxx / 0x182xxxxxx module-VA window;
            // require disp8 or safe_ls_imm32(m.disp, true).
            const bool compare = c.kind == Kind::compare_branch && lbits <= bbits &&
                                 (disp8(m) || safe_ls_imm32(m.disp, true));
            // TEST r/m64 sign-extends imm32. Bit 31 would also test the high half.
            // Before an imm32 of 1, a disp8 of 0x40 or a SIB can resemble
            // a module VA to the relocation audit. Allow a plain [base] only.
            const bool test = c.kind == Kind::test_branch && c.amount < lbits && (lbits != 64 || c.amount < 31) &&
                              (lbits < 32 || c.amount != 0 || (m.disp == 0 && m.index == Gp::none));
            if ((compare || test) && c.rd == d.rd && !pb.leader && pb.pc == pl.pc + 4 && pb.flow == Flow::cond &&
                (gpr_dead_after(br_index, d.rd) ||
                 (dead_from(plan_, pb.taken, d.rd) && dead_from(plan_, pb.fall, d.rd, pb.taken)))) {
                if (keep_flags()) materialize(!flags_read_after());
                note_write(d.rd);
                mark_may_fault();
                if (test) a_.test(lbits, m, static_cast<std::int32_t>(1u << c.amount));
                else a_.alu(x64::Alu::cmp, lbits, m, 0);
                fault_close();
                if (is_host(flags_)) flags_ = FlagsState::ctx;
                if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                zf_inst_ = load_index;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(test ? 1 : bbits);
                return 0;
            }
        }
    }
    // A single x86 load commits its destination only on success. Its old
    // cached value can therefore stay in the fault map, even for [Xt] -> Xt.
    // A writeback also runs after the access, when its base is no longer
    // borrowed. Never update a host shared with a live copy.
    const auto result = [&](unsigned g) {
        if (codegen_on(knob_no_gpr_reuse) && may_cache() && !pinned(g) && gc_.host[g] >= 0 &&
            pending_gpr_count_ < std::size(pending_gpr_)) {
            const auto h = static_cast<unsigned>(gc_.host[g]);
            const auto r = x64::gp(h);
            if (!galias_of_[h] && (is_free(r) || r == m.base || r == m.index)) {
                free_gpr_ &= ~(1u << h);
                note_write(g);
                pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(g), r};
                return r;
            }
        }
        return dst(g, true);
    };
    if (d.mem == MemOp::store) {
        const auto v = val(d.rd);
        Gp value = Gp::none;
        bool clobbered_flags = index_mask_bits != 0 && index_mask_bits != 8 && index_mask_bits != 16;
        const bool can_coalesce_zero = !writeback && v.is_zero() && load_index == index_ && !folded_access_ &&
                                       !index_mask_bits && cur_->flow == Flow::normal && isel_on(isel_no_fold);
        bool next_is_zero_store = false;
        if (can_coalesce_zero && !is_host(flags_) && bool_reader_ < 0 && !flags_saved_ &&
            index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
            const auto& pn = plan_.insts[static_cast<std::size_t>(index_) + 1];
            if (!pn.leader && !pn.entry && pn.pc == cur_->pc + 4 && pn.flow == Flow::normal &&
                lent_at(index_ + 1) == lent_) {
                const auto& dn = pn.inst;
                const bool is_str_z = dn.kind == Kind::load_store && dn.mem == MemOp::store &&
                                      dn.mode == AddrMode::offset && dn.rd == 31;
                const bool is_stp_z = dn.kind == Kind::load_store_pair && dn.mem == MemOp::store &&
                                      dn.mode == AddrMode::offset && dn.rd == 31 && dn.ra == 31;
                const bool base_ok = (is_str_z || is_stp_z) &&
                    ((dn.rn == d.rn && d.mode == AddrMode::offset) || pinned(dn.rn) ||
                     (dn.rn < 31 && cached_gpr(dn.rn) != Gp::none) || std::popcount(free_gpr_) >= 2);
                // Coalescing via a shared `xor z, z` beats repeated `mov [m], 0` whenever
                // either store is >= 32-bit, an STP, or disp32.
                const bool worth = size >= 4 || is_stp_z || (is_str_z && ((1u << dn.size) >= 4 ||
                                   dn.imm < -128 || dn.imm > 127 || dn.imm == 1));
                next_is_zero_store = base_ok && worth;
            }
        }
        if (!v.is_zero()) value = in_reg(v);
        if (value == Gp::none) {
            const bool direct_imm0 = !next_is_zero_store &&
                                     (disp8(m) || (safe_ls_imm32(m.disp, true) &&
                                                   (size <= 2 || keep_flags() || (free_gpr_ & ~gc_.dirty) == 0)));
            if (!direct_imm0) {
                value = zero_reg();   // shorter for runs / 64b disp32, or avoids [disp32][imm 0] hazard
                clobbered_flags = true;
            }
        }
        mark_may_fault();
        if (value == Gp::none) a_.mov(size * 8, m, 0);
        else access(d, value, m, size, d.mem, d.sf);
        fault_close();
        // Coalesce immediately following straight-line zero stores (STR/STP WZR/XZR)
        // when we materialized a zeroed scratch register, avoiding repeated
        // `xor z, z` / `mov [m], 0` across struct-zeroing runs while giving every
        // store its exact architectural fault PC and fault map.
        if (can_coalesce_zero && value != Gp::none) {
            const auto n_inst = static_cast<std::int32_t>(plan_.insts.size());
            unsigned extra = 0;
            const auto* orig_cur = cur_;
            const auto orig_fault_pc = fault_pc_;
            while (extra < 15 && index_ + 1 + static_cast<std::int32_t>(extra) < n_inst) {
                const auto next_i = index_ + 1 + static_cast<std::int32_t>(extra);
                const auto& pn = plan_.insts[static_cast<std::size_t>(next_i)];
                if (pn.leader || pn.entry || pn.pc != cur_->pc + 4 || pn.flow != Flow::normal ||
                    lent_at(next_i) != lent_)
                    break;
                const auto& dn = pn.inst;
                const bool is_str_z = dn.kind == Kind::load_store && dn.mem == MemOp::store &&
                                      dn.mode == AddrMode::offset && dn.rd == 31;
                const bool is_stp_z = dn.kind == Kind::load_store_pair && dn.mem == MemOp::store &&
                                      dn.mode == AddrMode::offset && dn.rd == 31 && dn.ra == 31;
                if (!is_str_z && !is_stp_z) break;
                Gp nb = Gp::none;
                if (dn.rn == d.rn && d.mode == AddrMode::offset) {
                    nb = m.base;
                } else if (pinned(dn.rn)) {
                    nb = pin(dn.rn);
                } else if (dn.rn < 31 && cached_gpr(dn.rn) != Gp::none) {
                    nb = borrow_gpr(dn.rn);
                } else if (std::popcount(free_gpr_) >= 2) {
                    nb = in_reg(val(dn.rn, true));
                } else {
                    break;
                }
                const unsigned nsz = 1u << dn.size;
                const Mem mn = ptr(nb, static_cast<std::int32_t>(dn.imm));
                cur_ = &pn;
                fault_pc_ = pn.pc;
                mark_may_fault();
                a_.mov(nsz * 8, mn, value);
                if (is_stp_z) {
                    auto mn2 = mn;
                    mn2.disp += static_cast<std::int32_t>(nsz);
                    a_.mov(nsz * 8, mn2, value);
                }
                fault_close();
                ++extra;
            }
            cur_ = orig_cur;
            fault_pc_ = orig_fault_pc;
            if (extra != 0) return extra;
        }
        // A plain non-writeback store does not modify EFLAGS or any guest GPR:
        // forward adjacent ALU->CBZ/CBNZ ZF tracking across the store (e.g.
        // CPython Py_DECREF: sub x8, x8, #1; str x8, [x0]; cbnz x8, ...).
        if (!writeback && !clobbered_flags && !cur_->leader && zf_inst_ == index_ - 1 && !flags_saved_ &&
            bool_reader_ < 0) {
            zf_inst_ = load_index;
            if (logic_flags_inst_ == index_ - 1) logic_flags_inst_ = load_index;
        }
    } else {
        // A load whose destination is also the written-back base keeps the
        // writeback (as the reference interpreter does).
        const bool discard = d.rd == 31 || (writeback && d.rd == d.rn);
        const auto value = discard ? alloc() : result(d.rd);
        mark_may_fault();
        access(d, value, m, size, d.mem, d.sf);
        fault_close();
    }
    if (writeback) {
        const auto w = result(d.rn);
        if (!keep_flags() && bool_reader_ < 0 && !family_mode_ && compact_writeback(a_, w, base, imm)) {
            if (is_host(flags_)) flags_ = FlagsState::ctx;
        } else {
            a_.lea(64, w, ptr(base, imm));
        }
    }
    return 0;
}

void RegionEmitter::e_load_store_pair(const Inst& d) {
    const unsigned size = 1u << d.size;
    const bool writeback = d.mode == AddrMode::pre || d.mode == AddrMode::post;
    const Gp base = writeback ? in_reg(val(d.rn, true)) : Gp::none;   // pinned, cached or loaded (read-only)
    const auto imm = static_cast<std::int32_t>(d.imm);
    const auto first = d.mode == AddrMode::post ? 0 : imm;
    // AddrMode::reg: only a folded ADD (core_isel.hpp) produces it for pairs.
    const auto m1 = writeback ? ptr(base, first) : address(guest_address_of(d));
    auto m2 = m1;
    m2.disp += static_cast<std::int32_t>(size);
    const auto result_pair = [&](unsigned g, bool allow_addr_regs, Gp forbid) -> Gp {
        if (codegen_on(knob_no_gpr_reuse) && may_cache() && !pinned(g) && gc_.host[g] >= 0 &&
            pending_gpr_count_ < std::size(pending_gpr_)) {
            const auto h = static_cast<unsigned>(gc_.host[g]);
            const auto r = x64::gp(h);
            const bool addr_ok = allow_addr_regs && (r == m1.base || r == m1.index);
            if (r != forbid && !galias_of_[h] && (is_free(r) || addr_ok)) {
                free_gpr_ &= ~(1u << h);
                note_write(g);
                pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(g), r};
                return r;
            }
        }
        return dst(g, true);
    };
    const auto emit_wb = [&](Gp forbid) {
        const auto w = result_pair(d.rn, true, forbid);
        if (!keep_flags() && bool_reader_ < 0 && !family_mode_ && compact_writeback(a_, w, base, imm)) {
            if (is_host(flags_)) flags_ = FlagsState::ctx;
        } else {
            a_.lea(64, w, ptr(base, imm));
        }
    };
    if (d.mem == MemOp::store) {
        const auto v1 = val(d.rd), v2 = val(d.ra);
        // Paired 128-bit STP XZR, XZR via spare uncached XMM: 2 flag-free
        // instructions, 0 scratch GPRs, half the code bytes of two mov [m], 0.
        if (d.size == 3 && v1.is_zero() && v2.is_zero() && isel_on(isel_no_srcreg) &&
            (free_xmm_ & ~vc_.mask) != 0) {
            const auto z = alloc_vec();
            if (vex_moves_) a_.vex_rr({0, 1, 0x57, false}, false, x64::id(z), x64::id(z), x64::id(z));
            else a_.pxor(z, z);
            mark_may_fault();
            vmove(m1, z);
            fault_close();
            if (!writeback && !cur_->leader && zf_inst_ == index_ - 1 && !flags_saved_ && bool_reader_ < 0) {
                zf_inst_ = index_;
                if (logic_flags_inst_ == index_ - 1) logic_flags_inst_ = index_;
            }
            if (writeback) emit_wb(Gp::none);
            return;
        }
        // Paired 128-bit STP of adjacent unpinned 64-bit guest GPRs (x[g], x[g+1],
        // contiguous in GuestContext::x[]): 2 XMM instructions instead of 4 GPR
        // load+store instructions, with 0 GPR allocations/evictions (prologues!).
        if (d.size == 3 && d.rd < 30 && d.ra == d.rd + 1 && isel_on(isel_no_srcreg) &&
            !pinned(d.rd) && !pinned(d.ra) && (free_xmm_ & ~vc_.mask) != 0 &&
            ((galias_dirty_ >> d.rd) & 1u) == 0 && ((galias_dirty_ >> d.ra) & 1u) == 0 &&
            (gc_.host[d.rd] < 0 || ((gc_.dirty >> static_cast<unsigned>(gc_.host[d.rd])) & 1u) == 0) &&
            (gc_.host[d.ra] < 0 || ((gc_.dirty >> static_cast<unsigned>(gc_.host[d.ra])) & 1u) == 0)) {
            const bool c1 = cached_gpr(d.rd) != Gp::none;
            const bool c2 = cached_gpr(d.ra) != Gp::none;
            const bool worth = (!c1 && !c2 && !(gpr_read_soon(d.rd) && gpr_read_soon(d.ra))) ||
                               (!c1 && c2 && !gpr_read_soon(d.rd)) ||
                               (c1 && !c2 && !gpr_read_soon(d.ra));
            if (worth) {
                const auto tmp = alloc_vec();
                vmove(tmp, gmem(d.rd));
                mark_may_fault();
                vmove(m1, tmp);
                fault_close();
                if (!writeback && !cur_->leader && zf_inst_ == index_ - 1 && !flags_saved_ && bool_reader_ < 0) {
                    zf_inst_ = index_;
                    if (logic_flags_inst_ == index_ - 1) logic_flags_inst_ = index_;
                }
                if (writeback) emit_wb(Gp::none);
                return;
            }
        }
        const auto reg_of = [&](const Val& v) { return v.is_zero() ? Gp::none : in_reg(v); };
        auto r1 = reg_of(v1), r2 = reg_of(v2);
        const bool z1_direct = r1 == Gp::none &&
                               (disp8(m1) || (safe_ls_imm32(m1.disp, true) &&
                                              (keep_flags() || (free_gpr_ & ~gc_.dirty) == 0)));
        const bool z2_direct = r2 == Gp::none &&
                               (disp8(m2) || (safe_ls_imm32(m2.disp, true) &&
                                              (keep_flags() || (free_gpr_ & ~gc_.dirty) == 0)));
        bool clobbered_flags = false;
        if ((r1 == Gp::none && !z1_direct) || (r2 == Gp::none && !z2_direct)) {   // see e_load_store
            const auto z = zero_reg();
            clobbered_flags = true;
            if (r1 == Gp::none) r1 = z;
            if (r2 == Gp::none) r2 = z;
        }
        mark_may_fault();
        if (r1 == Gp::none) a_.mov(size * 8, m1, 0);
        else a_.mov(size * 8, m1, r1);
        if (r2 == Gp::none) a_.mov(size * 8, m2, 0);
        else a_.mov(size * 8, m2, r2);
        fault_close();
        if (!writeback && !clobbered_flags && !cur_->leader && zf_inst_ == index_ - 1 && !flags_saved_ &&
            bool_reader_ < 0) {
            zf_inst_ = index_;
            if (logic_flags_inst_ == index_ - 1) logic_flags_inst_ = index_;
        }
    } else {
        const bool keep1 = d.rd != 31 && !(writeback && d.rd == d.rn) && d.rd != d.ra;
        const bool keep2 = d.ra != 31 && !(writeback && d.ra == d.rn);
        // Paired 128-bit LDP into adjacent unpinned 64-bit guest GPR slots
        // (x[g], x[g+1], contiguous in GuestContext::x[]) when neither register
        // is read soon or expected in a merge host (epilogue callee-save restores!):
        // 2 XMM instructions instead of 4 GPR load+flush instructions, 0 GPR spills,
        // single atomic faulting 16-byte read (100% VEH fault exact).
        if (d.size == 3 && d.rd < 30 && d.ra == d.rd + 1 && keep1 && keep2 && isel_on(isel_no_srcreg) &&
            !family_mode_ && !pinned(d.rd) && !pinned(d.ra) && (free_xmm_ & ~vc_.mask) != 0 &&
            galias_host_[d.rd] < 0 && galias_host_[d.ra] < 0 &&
            !(branch_alias_pin_ != Gp::none && (branch_alias_guest_ == d.rd || branch_alias_guest_ == d.ra)) &&
            (gc_.host[d.rd] < 0 || galias_of_[static_cast<unsigned>(gc_.host[d.rd])] == 0) &&
            (gc_.host[d.ra] < 0 || galias_of_[static_cast<unsigned>(gc_.host[d.ra])] == 0) &&
            !(dead_on_ && write_back_ && index_ >= 0 && static_cast<std::size_t>(index_) < s_.olive_out.size() &&
              ((s_.olive_out[static_cast<std::size_t>(index_)] >> d.rd) & 3u) == 0) &&
            !ls_gpr_read_soon_after(plan_, index_, d.rd) && !ls_gpr_read_soon_after(plan_, index_, d.ra) &&
            merge_host(d.rd, false) < 0 && merge_host(d.ra, false) < 0) {
            const auto tmp = alloc_vec();
            mark_may_fault();
            vmove(tmp, m1);
            fault_close();
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            if (gc_.host[d.ra] >= 0) cache_drop_guest(gc_, d.ra);
            note_write(d.rd);
            note_write(d.ra);
            vmove(gmem(d.rd), tmp);
            if (writeback) emit_wb(Gp::none);
            return;
        }
        // A pinned first destination with an unpinned (pending) or discarded
        // second one: access the second word first and load the pin last,
        // so no pinned register changes before the last access without a
        // scratch and a move (the two accesses of a pair are unordered).
        if (keep1 && pinned(d.rd) && !(keep2 && pinned(d.ra)) && isel_on(isel_no_srcreg)) {
            const auto t2 = keep2 ? result_pair(d.ra, false, Gp::none) : alloc();
            const auto t1 = dst(d.rd);
            mark_may_fault();
            access(d, t2, m2, size, d.mem, d.sf);
            access(d, t1, m1, size, d.mem, d.sf);
            fault_close();
            if (writeback) emit_wb(t2);
            return;
        }
        // The first value goes to a scratch unless its destination is one:
        // no pinned guest register changes before the last access. A 16-byte
        // slot at the (16-byte aligned) SP lies in one page: its second word
        // cannot fault after the first was read, so both load directly.
        const bool one_page = d.rn == 31 && d.mode != AddrMode::reg && (first & 15) + 2 * size <= 16 &&
                              isel_on(isel_no_srcreg);
        Gp t1;
        if (keep1 && (!pinned(d.rd) || one_page))
            t1 = pinned(d.rd) ? dst(d.rd) : result_pair(d.rd, false, Gp::none);
        else t1 = alloc();
        const auto t2 = keep2 ? (pinned(d.ra) ? dst(d.ra) : result_pair(d.ra, !writeback, t1)) : alloc();
        mark_may_fault();
        access(d, t1, m1, size, d.mem, d.sf);
        access(d, t2, m2, size, d.mem, d.sf);
        fault_close();
        if (keep1 && pinned(d.rd) && !one_page) a_.mov(64, dst(d.rd), t1);
    }
    if (writeback) emit_wb(Gp::none);
}

unsigned RegionEmitter::e_load_literal(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto target = static_cast<std::uint64_t>(d.imm);
    auto lit_mem = [&]() -> Mem {
        // Reuse a free uncached scratch GPR already holding a nearby literal
        // pool address in the same basic block: avoids repeated 10-byte movabs
        // on consecutive V8 TurboFan map/constant pool loads while keeping
        // AOT relocations invariant (relative offset within the same block).
        if (lit_base_reg_ != Gp::none && is_free(lit_base_reg_) &&
            !((gc_.mask >> x64::id(lit_base_reg_)) & 1u)) {
            const auto delta = static_cast<std::int64_t>(target) - static_cast<std::int64_t>(lit_base_pc_);
            if (delta >= -1048576 && delta <= 1048576) {
                free_gpr_ &= ~(1u << x64::id(lit_base_reg_));
                return ptr(lit_base_reg_, static_cast<std::int32_t>(delta));
            }
        }
        const auto address = alloc();
        fixup_imm64(address, target);
        lit_base_reg_ = address;
        lit_base_pc_ = target;
        return ptr(address, 0);
    };
    const Mem m = lit_mem();
    if (try_fuse_load_alu(d, m, index_)) return 2;
    const auto value = d.rd == 31 ? alloc() : dst(d.rd);
    mark_may_fault();
    access(d, value, m, 1u << d.size, d.mem, d.sf);
    fault_close();
    return 1;
}

} // namespace transmute::fx::core
