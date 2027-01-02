// Integer data-processing lowering (owner: translator core).
#include "fx/translator/region_emitter.hpp"

#include "fx/common/cpu_features.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <string>
#include <utility>

namespace transmute::fx::core {

using x64::Alu;
using x64::Cond;
using x64::Gp;
using x64::Label;
using x64::Mem;
using x64::Shift;
using x64::ptr;

namespace {

constexpr std::uint64_t ones(unsigned n) { return n >= 64 ? ~0ULL : (1ULL << n) - 1; }

bool fits_imm32(std::uint64_t v, unsigned bits) {
    return bits == 32 || static_cast<std::int64_t>(v) == static_cast<std::int64_t>(static_cast<std::int32_t>(v));
}

// True when a 4-byte immediate following a ModRM+disp8 byte cannot form an
// unrecorded 8-byte module-VA window (0x140xxxxxx / 0x180xxxxxx) under any
// byte alignment. GuestContext::x[0..31] uses disp8 in [-128..+120] step 8
// (never 1), so imm32 == 0 is safe there when `allow_zero` is true.
constexpr bool safe_mem_imm32(std::int32_t i32, bool allow_zero) {
    const auto u = static_cast<std::uint32_t>(i32);
    if (u == 0) return allow_zero;
    return u != 1u && (u >> 8) != 1u && (u >> 16) != 1u && (u >> 24) != 1u;
}

void emit_imul_mem_imm(x64::Assembler& a, unsigned bits, Gp dst, const Mem& m, std::int32_t imm) {
    if (imm >= -128 && imm <= 127) {
        a.emit_rm(0, bits == 64, {0x6b}, x64::id(dst), m, 1);
        a.db(static_cast<std::uint8_t>(imm));
        return;
    }
    a.emit_rm(0, bits == 64, {0x69}, x64::id(dst), m, 4);
    a.dd(static_cast<std::uint32_t>(imm));
}

// Non-flag-setting guest ADD/SUB only. INC/DEC preserve CF and SUB -128
// computes a different carry from ADD 128. Both retain the result's ZF/SF.
void emit_delta(x64::Assembler& a, unsigned bits, Gp r, std::int32_t delta) {
    if (delta == 1 || delta == -1) a.emit_rr(0, bits == 64, {0xff}, delta < 0 ? 1u : 0u, x64::id(r));
    else if (delta == 128) a.sub(bits, r, -128);
    else a.add(bits, r, delta);
}

void emit_inc_dec_mem(x64::Assembler& a, unsigned bits, const Mem& m, bool dec) {
    a.emit_rm(0, bits == 64, {0xff}, dec ? 1u : 0u, m);
}

void emit_shift_mem(x64::Assembler& a, Shift op, unsigned bits, const Mem& m, std::uint8_t amt) {
    if (amt == 1) {
        a.emit_rm(0, bits == 64, {0xd1}, static_cast<unsigned>(op), m);
        return;
    }
    a.emit_rm(0, bits == 64, {0xc1}, static_cast<unsigned>(op), m, 1);
    a.db(amt);
}

// True when writing/updating unpinned guest GPR `g` directly in GuestContext
// `[r15 + x_disp(g)]` avoids a wasted register allocation: `g` is live-out (not
// dead), not read soon along straight-line execution, and either straight-line
// execution reaches a guaranteed cache-flush boundary (without an intervening
// read/overwrite, and remaining live past any intervening `may_fault` so we
// never defeat dead-store elimination) OR all scratch GPRs are currently dirty
// (`pressure`).
bool direct_ctx_plan_ok(const Plan& plan, const std::vector<std::uint64_t>& olive_out, bool dead_on, bool write_back,
                        std::int32_t at, unsigned g, bool pressure) {
    if (g >= 31) return false;
    const bool check_live = dead_on && write_back && !olive_out.empty();
    const auto live_after = [&](std::int32_t idx) {
        return !check_live || idx < 0 || static_cast<std::size_t>(idx) >= olive_out.size() ||
               ((olive_out[static_cast<std::size_t>(idx)] >> g) & 1u) != 0;
    };
    if (!live_after(at)) return false;
    const auto n = static_cast<std::int32_t>(plan.uses.size());
    const auto bit = 1u << g;
    const auto limit = std::min<std::int32_t>(n, at + 17);
    bool reached_flush = false;
    bool saw_fault = false;
    std::int32_t flush_live_idx = at;
    for (std::int32_t j = at + 1; j < limit; ++j) {
        const auto& u = plan.uses[static_cast<std::size_t>(j)];
        if (u.bits & kUseLeader) {
            reached_flush = true;
            flush_live_idx = j - 1;
            break;
        }
        if (u.reads & bit) return false;
        if (u.writes & bit) return pressure;
        if (u.bits & kUseOpaque) {
            if (!pressure && plan.insts[static_cast<std::size_t>(j)].may_fault) return false;
            reached_flush = true;
            flush_live_idx = j - 1;
            break;
        }
        if (u.bits & kUseNormal) {
            if (plan.insts[static_cast<std::size_t>(j)].may_fault) {
                saw_fault = true;
                if (!pressure && !live_after(j)) return false;
            }
            continue;
        }
        const auto& pj = plan.insts[static_cast<std::size_t>(j)];
        if (pj.may_fault) {
            saw_fault = true;
            if (!pressure && !live_after(j)) return false;
        }
        if (pj.flow == Flow::call || pj.flow == Flow::indirect || pj.flow == Flow::jump) {
            reached_flush = true;
            flush_live_idx = j;
            break;
        }
        if (pj.flow == Flow::cond) {
            if (pj.fall == j + 1 && j + 1 < n && !(plan.uses[static_cast<std::size_t>(j + 1)].bits & kUseLeader))
                continue;
            reached_flush = true;
            flush_live_idx = j;
            break;
        }
        return pressure;
    }
    if (pressure) return true;
    if (!reached_flush) return false;
    return !saw_fault || live_after(flush_live_idx);
}

Shift shift_op(unsigned type) {
    switch (type & 3) {
    case 0: return Shift::shl;
    case 1: return Shift::shr;
    case 2: return Shift::sar;
    default: return Shift::ror;
    }
}

// mov r8, imm8 (keeps bits 8..63).
void mov8_imm(x64::Assembler& a, Gp r, std::uint8_t imm) {
    const unsigned id = x64::id(r);
    if (id >= 4) a.db(static_cast<std::uint8_t>(0x40 | (id >= 8 ? 1 : 0)));
    a.db(static_cast<std::uint8_t>(0xb0 + (id & 7)));
    a.db(imm);
}

// mov r16, imm16 (keeps bits 16..63).
void mov16_imm(x64::Assembler& a, Gp r, std::uint16_t imm) {
    a.db(0x66);
    if (x64::id(r) >= 8) a.db(0x41);
    a.db(static_cast<std::uint8_t>(0xb8 + (x64::id(r) & 7)));
    a.dw(imm);
}

void bsr(x64::Assembler& a, unsigned bits, Gp dst, Gp src) {
    a.emit_rr(0, bits == 64, {0x0f, 0xbd}, x64::id(dst), x64::id(src));
}

constexpr std::int32_t kScanBack = 64;    // instructions scanned back for a register's writer
constexpr std::int32_t kScanAhead = 24;   // instructions scanned ahead for an overwrite

unsigned value_facts(std::uint64_t v) {
    unsigned f = 0;
    if ((v >> 32) == 0) f |= ext_zero32;
    if (static_cast<std::int64_t>(v) == static_cast<std::int64_t>(static_cast<std::int32_t>(v))) f |= ext_sign32;
    return f;
}

// Facts about a result of `bits` significant low bits that is zero- or
// sign-extended to 64 bits.
unsigned narrow_facts(unsigned bits, bool sign) {
    if (sign) return bits <= 32 ? ext_sign32 : 0u;
    return (bits <= 32 ? ext_zero32 : 0u) | (bits <= 31 ? ext_sign32 : 0u);
}

// Walks backward from before `index` across straight-line instructions and
// proven acyclic single-predecessor block edges. Returns the writer instruction
// index (>= 0) if found; otherwise returns -1 and, if the walk stopped at an
// acyclic multi-predecessor merge leader, sets `merge_leader` to it.
std::int32_t find_writer_or_merge(const Plan& plan, std::int32_t index, unsigned g, std::int32_t& merge_leader) {
    merge_leader = -1;
    const auto bit = 1u << g;
    std::int32_t cur = index;
    for (std::int32_t steps = 0; cur > 0 && steps < kScanBack; ++steps) {
        const auto& pc = plan.insts[static_cast<std::size_t>(cur)];
        std::int32_t prev = cur - 1;
        if (pc.leader) {
            if (pc.entry) return -1;
            if (pc.preds != 1) {
                if (!pc.back_target && pc.preds >= 2 && pc.first_pred >= 0 && pc.first_pred < cur)
                    merge_leader = cur;
                return -1;
            }
            if (pc.first_pred < 0 || pc.first_pred >= cur) return -1;
            prev = pc.first_pred;
        }
        const auto& pj = plan.insts[static_cast<std::size_t>(prev)];
        if (pj.flow == Flow::interpret || pj.flow == Flow::call || pj.flow == Flow::svc || pj.conservative_writes)
            return -1;
        if (pj.writes & bit) return prev;
        cur = prev;
    }
    return -1;
}

bool collect_acyclic_preds(const Plan& plan, std::int32_t leader, std::int32_t (&preds)[4], unsigned& count) {
    count = 0;
    if (leader <= 0) return false;
    const auto& pl = plan.insts[static_cast<std::size_t>(leader)];
    if (!pl.leader || pl.entry || pl.back_target || pl.preds < 2 || pl.first_pred < 0 || pl.first_pred >= leader)
        return false;
    if (leader - pl.first_pred > kScanBack) return false;
    for (std::int32_t p = pl.first_pred; p < leader; ++p) {
        const auto& pp = plan.insts[static_cast<std::size_t>(p)];
        if (pp.table >= 0) return false;
        if (pp.fall == leader || pp.taken == leader) {
            if (count >= 4) return false;
            preds[count++] = p;
        }
    }
    return count >= 2;
}

bool known_constant_at(const Plan& plan, std::int32_t index, unsigned g, std::uint64_t& value, unsigned depth);

bool known_constant_from_writer(const Plan& plan, std::int32_t j, unsigned g, std::uint64_t& value, unsigned depth) {
    if (j < 0 || g >= 31 || depth > 4) return false;
    const auto& d = plan.insts[static_cast<std::size_t>(j)].inst;
    const auto mask = ones(d.sf ? 64 : 32);
    if (d.kind == Kind::move_wide) {
        const unsigned shift = d.amount;
        const auto imm = static_cast<std::uint64_t>(d.imm) & 0xffffu;
        if (d.op == 3) {   // MOVK: the rest comes from the previous value
            std::uint64_t prev = 0;
            if (!known_constant_at(plan, j, g, prev, depth + 1)) return false;
            value = ((prev & ~(0xffffULL << shift)) | (imm << shift)) & mask;
            return true;
        }
        value = imm << shift;
        if (d.op == 0) value = ~value;
        value &= mask;
        return true;
    }
    if (d.kind == Kind::logic_imm && d.op == 1 && d.rn == 31) {   // MOV (bitmask immediate)
        value = static_cast<std::uint64_t>(d.imm) & mask;
        return true;
    }
    if (d.kind == Kind::logic_shift && d.op == 1 && d.rn == 31 && !d.invert && d.amount == 0) {
        if (d.rm == 31) {
            value = 0;   // MOV Wd, WZR or MOV Xd, XZR
            return true;
        }
        std::uint64_t prev = 0;
        if (known_constant_at(plan, j, d.rm, prev, depth + 1)) {
            value = prev & mask;
            return true;
        }
    }
    if (d.kind == Kind::add_sub_imm && d.rn < 31) {   // ADD/SUB Xd, Xn, #imm (never SP)
        std::uint64_t prev = 0;
        if (known_constant_at(plan, j, d.rn, prev, depth + 1)) {
            const auto imm = static_cast<std::uint64_t>(d.imm);
            value = (d.op ? (prev - imm) : (prev + imm)) & mask;
            return true;
        }
    }
    return false;
}

bool known_constant_after(const Plan& plan, std::int32_t pred, unsigned g, std::uint64_t& value, unsigned depth) {
    const auto& pp = plan.insts[static_cast<std::size_t>(pred)];
    if (pp.flow == Flow::interpret || pp.flow == Flow::call || pp.flow == Flow::svc || pp.conservative_writes)
        return false;
    if (pp.writes & (1u << g)) return known_constant_from_writer(plan, pred, g, value, depth);
    return known_constant_at(plan, pred, g, value, depth);
}

bool known_constant_at(const Plan& plan, std::int32_t index, unsigned g, std::uint64_t& value, unsigned depth) {
    if (g >= 31 || depth > 4) return false;
    std::int32_t merge_leader = -1;
    const auto j = find_writer_or_merge(plan, index, g, merge_leader);
    if (j >= 0) return known_constant_from_writer(plan, j, g, value, depth);
    if (merge_leader > 0 && depth < 3) {
        std::int32_t preds[4]{};
        unsigned count = 0;
        if (!collect_acyclic_preds(plan, merge_leader, preds, count)) return false;
        std::uint64_t common = 0;
        if (!known_constant_after(plan, preds[0], g, common, depth + 1)) return false;
        for (unsigned k = 1; k < count; ++k) {
            std::uint64_t other = 0;
            if (!known_constant_after(plan, preds[k], g, other, depth + 1) || other != common) return false;
        }
        value = common;
        return true;
    }
    return false;
}

// True when `j` is an ADR/ADRP or ADD/SUB #imm into `g` whose write may be
// folded away into `j + 1` (ADRP+ADD into another register, ADD/SUB+LDR/STR/LDP/STP
// via fold_address_impl, ADD/SUB+SIMD/FP access via fold_family_access, or an
// adjacent ADD/SUB chain into another register). Queries strictly after `j + 1`
// must never assume `g` physically holds `j`'s result in its host register.
template <class DeadFn>
bool adr_writer_folded_away(const Plan& plan, std::int32_t j, std::int32_t query_index, unsigned g, DeadFn&& is_dead) {
    if (query_index <= j + 1 || !isel_on(isel_no_fold)) return false;
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    if (j + 1 >= n) return false;
    const auto& pj = plan.insts[static_cast<std::size_t>(j)];
    const auto& nxt = plan.insts[static_cast<std::size_t>(j) + 1];
    if (nxt.leader || nxt.pc != pj.pc + 4) return false;
    const auto& a = pj.inst;
    const auto& b = nxt.inst;
    if (a.kind == Kind::adr) {
        if (b.kind == Kind::add_sub_imm && b.op == 0 && !b.s && b.sf && b.rn == g && b.rd != 31 && b.rd != g &&
            is_dead(j + 1, g))
            return true;
        if ((b.kind == Kind::load_store || b.kind == Kind::load_store_pair) && b.rn == g && is_dead(j + 1, g))
            return true;
        if (b.kind == Kind::unknown || nxt.family >= 0 || nxt.try_family) return true;
        return false;
    }
    if (a.kind == Kind::add_sub_imm && a.sf && !a.s) {
        // fold_address_impl (core load/store/pair), fold_family_access (SIMD/FP
        // load/store), or adjacent ADD/SUB #imm chain can all elide writing `g`
        // whenever `g` is dead after `j + 1` (conservatively reject even if
        // `is_dead` differs between tier-1 local deadness and tier-2 olive_in).
        if (b.kind == Kind::load_store || b.kind == Kind::load_store_pair) return true;
        if (b.kind == Kind::unknown || nxt.family >= 0 || nxt.try_family) return true;
        if (b.kind == Kind::add_sub_imm && !b.s && b.sf == a.sf && b.rn == g && b.rd != g) return true;
    }
    return false;
}

template <class DeadFn>
bool known_adr_at(const Plan& plan, std::int32_t index, unsigned g, std::uint64_t& value, unsigned depth,
                  bool allow_merge, DeadFn&& is_dead);

// Tracks pure relocatable ADR/ADRP (+ ADD/SUB #imm / register MOV) values
// across a block, proven single-predecessor edges, and (when `allow_merge` is
// true) unanimous acyclic merges. Never tracks loads (so mutable GOT loads are
// never cached) and never assumes a folded-away ADR/ADD materialized into `g`.
template <class DeadFn>
bool known_adr_from_writer(const Plan& plan, std::int32_t j, std::int32_t query_index, unsigned g,
                           std::uint64_t& value, unsigned depth, bool allow_merge, DeadFn&& is_dead) {
    if (j < 0 || g >= 31 || depth > 4) return false;
    const auto& d = plan.insts[static_cast<std::size_t>(j)].inst;
    if (d.kind == Kind::adr && d.rd == g) {
        if (adr_writer_folded_away(plan, j, query_index, g, is_dead)) return false;
        value = static_cast<std::uint64_t>(d.imm);
        return true;
    }
    if (d.kind == Kind::add_sub_imm && d.sf && !d.s && d.rd == g && d.rn < 31) {
        if (adr_writer_folded_away(plan, j, query_index, g, is_dead)) return false;
        std::uint64_t base = 0;
        if (!known_adr_at(plan, j, d.rn, base, depth + 1, allow_merge, is_dead)) return false;
        const auto imm = static_cast<std::uint64_t>(d.imm);
        value = d.op ? (base - imm) : (base + imm);
        return true;
    }
    if (d.kind == Kind::logic_shift && d.sf && d.op == 1 && !d.invert && d.amount == 0 &&
        d.rd == g && d.rn == 31 && d.rm < 31) {
        return known_adr_at(plan, j, d.rm, value, depth + 1, allow_merge, is_dead);
    }
    return false;
}

template <class DeadFn>
bool known_adr_after(const Plan& plan, std::int32_t pred, std::int32_t query_index, unsigned g,
                     std::uint64_t& value, unsigned depth, bool allow_merge, DeadFn&& is_dead) {
    const auto& pp = plan.insts[static_cast<std::size_t>(pred)];
    if (pp.flow == Flow::interpret || pp.flow == Flow::call || pp.flow == Flow::svc || pp.conservative_writes)
        return false;
    if (pp.writes & (1u << g))
        return known_adr_from_writer(plan, pred, query_index, g, value, depth, allow_merge, is_dead);
    return known_adr_at(plan, pred, g, value, depth, allow_merge, is_dead);
}

template <class DeadFn>
bool known_adr_at(const Plan& plan, std::int32_t index, unsigned g, std::uint64_t& value, unsigned depth,
                  bool allow_merge, DeadFn&& is_dead) {
    if (g >= 31 || depth > 4) return false;
    std::int32_t merge_leader = -1;
    const auto j = find_writer_or_merge(plan, index, g, merge_leader);
    if (j >= 0) return known_adr_from_writer(plan, j, index, g, value, depth, allow_merge, is_dead);
    if (allow_merge && merge_leader > 0 && depth < 3) {
        std::int32_t preds[4]{};
        unsigned count = 0;
        if (!collect_acyclic_preds(plan, merge_leader, preds, count)) return false;
        std::uint64_t common = 0;
        if (!known_adr_after(plan, preds[0], index, g, common, depth + 1, allow_merge, is_dead)) return false;
        for (unsigned k = 1; k < count; ++k) {
            std::uint64_t other = 0;
            if (!known_adr_after(plan, preds[k], index, g, other, depth + 1, allow_merge, is_dead) || other != common)
                return false;
        }
        value = common;
        return true;
    }
    return false;
}

// True when `j` is an address/constant producer immediately before a faulting
// access that may fold it away and report `j`'s pc on a fault (observing the
// guest state *before* `j`).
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

bool dead_from_local(const Plan& plan, std::int32_t start, unsigned g, unsigned depth, std::int32_t stop_dead = -1) {
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    if (start < 0 || start >= n) return false;
    const auto bit = 1u << g;
    for (std::int32_t j = start; j < n && j < start + kScanAhead; ++j) {
        if (j != start && j == stop_dead) return true;
        const auto& pj = plan.insts[static_cast<std::size_t>(j)];
        if (j != start && pj.leader) return false;
        if (pj.loop_header || pj.inline_call || pj.inline_ret) return false;
        if (pj.flow == Flow::interpret || pj.conservative_writes) return false;
        if (pj.reads & bit) return false;
        // Overwritten: dead unless this instruction (or a fault folded into it) may observe the state first.
        if (pj.writes & bit) return !pj.may_fault && pj.flow == Flow::normal && !may_fold_into_fault(plan, j, g);
        if (pj.may_fault) return false;
        if (pj.flow == Flow::normal) {
            if (pj.fall != j + 1) return false;
            continue;
        }
        if (depth == 0) {
            if (pj.flow == Flow::jump && pj.taken >= 0 && pj.taken < n &&
                !plan.insts[static_cast<std::size_t>(pj.taken)].loop_header)
                return dead_from_local(plan, pj.taken, g, 1, stop_dead);
            if (pj.flow == Flow::cond && pj.taken >= 0 && pj.taken < n && pj.fall >= 0 && pj.fall < n &&
                !plan.insts[static_cast<std::size_t>(pj.taken)].loop_header &&
                !plan.insts[static_cast<std::size_t>(pj.fall)].loop_header)
                return dead_from_local(plan, pj.taken, g, 1, stop_dead) &&
                       dead_from_local(plan, pj.fall, g, 1, pj.taken);
        }
        return false;
    }
    return false;
}

template <class DeadFn>
bool fold_address_impl(const Plan& plan, std::int32_t index, Inst& access, DeadFn&& is_dead) {
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    if (index + 1 >= n) return false;
    const auto& pa = plan.insts[static_cast<std::size_t>(index)];
    const auto& pb = plan.insts[static_cast<std::size_t>(index) + 1];
    if (pb.leader || pb.pc != pa.pc + 4 || pa.flow != Flow::normal) return false;
    const auto& a = pa.inst;
    const auto& m = pb.inst;
    if (!a.sf || a.s || a.rd == 31) return false;   // 64-bit, no flags, not SP
    if (m.kind != Kind::load_store && m.kind != Kind::load_store_pair) return false;
    if (m.mem == MemOp::prefetch) return false;
    const bool pair = m.kind == Kind::load_store_pair;
    const bool uses = m.rd == a.rd || (pair && m.ra == a.rd);
    if (m.mem == MemOp::store && uses) return false;   // the stored value is the address itself
    const bool self = m.mem != MemOp::store && uses;   // the load rewrites Xd
    // Distribute the displacement into either side of a SIB address. On the
    // index side it scales too, but cannot cross a truncating W extension.
    if (!pair && m.mode == AddrMode::reg && a.kind == Kind::add_sub_imm && m.rn != m.rm) {
        const auto imm = a.op ? -a.imm : a.imm;
        access = m;
        if (m.rn == a.rd) {
            access.rn = a.rn;
            access.imm += imm;
        } else if (m.rm == a.rd && (m.shift == 3 || m.shift == 7) && a.rn != 31) {
            access.rm = a.rn;
            access.imm += imm * (1LL << m.amount);
        } else return false;
        if (access.imm != static_cast<std::int32_t>(access.imm)) return false;
        return self || is_dead(index + 1, a.rd);
    }
    if (m.mode != AddrMode::offset || m.rn != a.rd) return false;
    access = m;
    switch (a.kind) {
    case Kind::add_sub_imm: {
        const auto imm = a.op ? -a.imm : a.imm;
        const auto disp = imm + m.imm + (pair ? (1 << m.size) : 0);
        if (disp != static_cast<std::int32_t>(disp) || imm + m.imm != static_cast<std::int32_t>(imm + m.imm)) return false;
        access.rn = a.rn;   // SP when 31, as for the access
        access.imm = imm + m.imm;
        break;
    }
    case Kind::add_sub_shift:
        if (a.op != 0 || a.shift != 0 || a.amount > 4 || a.rn == 31) return false;   // ADD Xn, Xm, LSL #0..4
        access.mode = AddrMode::reg;
        access.rn = a.rn;
        access.rm = a.rm;
        access.shift = 3;   // LSL
        access.amount = a.amount;
        break;
    case Kind::add_sub_ext:
        if (a.op != 0 || a.amount > 4 || (a.shift & 2) == 0) return false;   // UXTW/UXTX/SXTW/SXTX #0..4
        access.mode = AddrMode::reg;
        access.rn = a.rn;   // SP when 31
        access.rm = a.rm;
        access.shift = a.shift;
        access.amount = a.amount;
        break;
    default: return false;
    }
    return self || is_dead(index + 1, a.rd);
}

template <class DeadFn>
unsigned fold_indexed_address_impl(const Plan& plan, std::int32_t index, Inst& access, unsigned& index_mask_bits,
                                   bool allow_flag_clobber, DeadFn&& is_dead) {
    index_mask_bits = 0;
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    if (index + 1 >= n) return 0;
    const auto& pa = plan.insts[static_cast<std::size_t>(index)];
    const auto& pb = plan.insts[static_cast<std::size_t>(index) + 1];
    if (pb.leader || pb.pc != pa.pc + 4 || pa.flow != Flow::normal || pb.flow != Flow::normal) return 0;
    const auto& a = pa.inst;
    // UBFM 64-bit: UBFIZ Xd, Xn, #pos, #len (imms < 32, len = imms + 1) or LSL Xd, Xn, #pos (imms == 63 - pos),
    // with pos in 1..3.
    if (a.kind != Kind::bitfield || !a.sf || a.op != 2 || a.rd == 31 || a.rn == 31) return 0;
    if (a.amount < 61 || a.amount > 63) return 0;
    const unsigned pos = 64u - a.amount;
    unsigned option = 3;
    unsigned mask_bits = 0;
    if (a.imms == 31) {
        option = 2;   // UXTW << pos
    } else if (a.imms == 63u - pos) {
        option = 3;   // LSL << pos
    } else if (a.imms < 31) {
        mask_bits = a.imms + 1u;   // 1..31-bit zero-extended mask
        if (mask_bits != 8u && mask_bits != 16u && !allow_flag_clobber) return 0;
    } else {
        return 0;
    }
    const auto try_access = [&](const Inst& m, std::int32_t access_index, std::int64_t imm) -> bool {
        if (m.kind != Kind::load_store || m.mode != AddrMode::reg || m.mem == MemOp::prefetch) return false;
        if (m.rm != a.rd || m.rn == a.rd || m.shift != 3 || m.amount != 0 || m.imm != 0) return false;
        if (m.mem == MemOp::store && m.rd == a.rd) return false;
        const bool self = m.mem != MemOp::store && m.rd == a.rd;
        if (!self && !is_dead(access_index, a.rd)) return false;
        access = m;
        access.rm = a.rn;
        access.shift = static_cast<std::uint8_t>(option);
        access.amount = static_cast<std::uint8_t>(pos);
        access.imm = imm;
        index_mask_bits = mask_bits;
        return true;
    };
    // 3-instruction form: UBFIZ/LSL + ADD/SUB Xd, Xd, #imm + LDR/STR [xBase, Xd].
    const auto& b = pb.inst;
    if (index + 2 < n && b.kind == Kind::add_sub_imm && b.sf && !b.s && b.rd == a.rd && b.rn == a.rd) {
        const auto& pc = plan.insts[static_cast<std::size_t>(index) + 2];
        const auto imm = b.op ? -b.imm : b.imm;
        if (!pc.leader && pc.pc == pb.pc + 4 && pc.flow == Flow::normal && imm == static_cast<std::int32_t>(imm) &&
            try_access(pc.inst, index + 2, imm))
            return 3;
    }
    // 2-instruction form: UBFIZ/LSL + LDR/STR [xBase, Xd].
    if (try_access(b, index + 1, 0)) return 2;
    return 0;
}

} // namespace

// ---- instruction-selection analyses (core_isel.hpp) ------------------------------

std::uint32_t isel_knob_bits() {
    static const std::uint32_t bits = [] {
        std::uint32_t b = 0;
        if (const char* v = std::getenv("TRANSMUTE_FX_CORE")) {
            const std::string s(v);
            const bool all = s.find("oldisel") != std::string::npos;
            if (all || s.find("nofold") != std::string::npos) b |= isel_no_fold;
            if (all || s.find("nozext") != std::string::npos) b |= isel_no_zext;
            if (all || s.find("nosrcreg") != std::string::npos) b |= isel_no_srcreg;
            if (all || s.find("nomovk") != std::string::npos) b |= isel_no_movk;
        }
        return b;
    }();
    return bits;
}

namespace {
std::atomic<std::uint32_t> g_p2_test_knobs{~0u};
}

void set_p2_knobs_for_testing(std::uint32_t bits) { g_p2_test_knobs.store(bits, std::memory_order_relaxed); }

std::uint32_t codegen_p2_knob_bits() {
    if (const auto t = g_p2_test_knobs.load(std::memory_order_relaxed); t != ~0u) return t;
    static const std::uint32_t bits = [] {
        std::uint32_t b = 0;
        if (const char* v = std::getenv("TRANSMUTE_FX_CORE")) {
            const std::string s(v);
            if (s.find("nobranchdirty") != std::string::npos) b |= knob_no_branch_dirty;
            if (s.find("brdeadflags") != std::string::npos) b |= knob_br_flags_dead;
            if (s.find("nodeadpinloads") != std::string::npos) b |= knob_no_dead_pin_loads;
            if (s.find("noflagsave") != std::string::npos) b |= knob_no_flag_save;
            if (s.find("noccmpfusion") != std::string::npos) b |= knob_no_ccmp_fusion;
            if (s.find("nogprreuse") != std::string::npos) b |= knob_no_gpr_reuse;
            if (s.find("nomergedirty") != std::string::npos) b |= knob_no_merge_dirty;
            if (s.find("noaliastarget") != std::string::npos) b |= knob_no_alias_target;
            if (s.find("norawflags") != std::string::npos) b |= knob_no_raw_flags;
            if (s.find("abiflags") != std::string::npos) b |= knob_abi_flags;
            if (s.find("nodeadtargets") != std::string::npos) b |= knob_no_dead_targets;
            if (s.find("hwrsb") != std::string::npos && s.find("nohwrsb") == std::string::npos) b |= knob_hw_rsb;
        }
        return b;
    }();
    return bits;
}

std::int32_t last_writer(const Plan& plan, std::int32_t index, unsigned g) {
    std::int32_t merge_leader = -1;
    return find_writer_or_merge(plan, index, g, merge_leader);
}

namespace {
// Sentinel `bits` argument to RegionEmitter::zero_extended() to query CFG-wide
// 32-bit sign-extension (int64_t(Xg) == int64_t(int32_t(Xg))) without altering
// the RegionEmitter header interface.
constexpr unsigned kQuerySign32 = 65u;

// Decomposes a positive scale factor `k` into flag-free LEA + SIB components:
//   mul_code 0 -> 1x (shift 0..4: k in {1, 2, 4, 8, 16})
//   mul_code 1 -> 3x (shift 0..3: k in {3, 6, 12, 24})
//   mul_code 2 -> 5x (shift 0..3: k in {5, 10, 20, 40})
//   mul_code 3 -> 9x (shift 0..3: k in {9, 18, 36, 72})
//   mul_code 4 -> 4x (shift 3:    k == 32)
//   mul_code 5 -> 8x (shift 3:    k == 64)
bool decompose_lea_scale(std::uint64_t k, unsigned& mul_code, unsigned& shift) {
    switch (k) {
    case 1: mul_code = 0; shift = 0; return true;
    case 2: mul_code = 0; shift = 1; return true;
    case 4: mul_code = 0; shift = 2; return true;
    case 8: mul_code = 0; shift = 3; return true;
    case 16: mul_code = 0; shift = 4; return true;
    case 3: mul_code = 1; shift = 0; return true;
    case 6: mul_code = 1; shift = 1; return true;
    case 12: mul_code = 1; shift = 2; return true;
    case 24: mul_code = 1; shift = 3; return true;
    case 5: mul_code = 2; shift = 0; return true;
    case 10: mul_code = 2; shift = 1; return true;
    case 20: mul_code = 2; shift = 2; return true;
    case 40: mul_code = 2; shift = 3; return true;
    case 9: mul_code = 3; shift = 0; return true;
    case 18: mul_code = 3; shift = 1; return true;
    case 36: mul_code = 3; shift = 2; return true;
    case 72: mul_code = 3; shift = 3; return true;
    case 32: mul_code = 4; shift = 3; return true;
    case 64: mul_code = 5; shift = 3; return true;
    default: return false;
    }
}

unsigned ext_facts_at(const Plan& plan, std::int32_t index, unsigned g, unsigned depth);

unsigned ext_facts_from_writer(const Plan& plan, std::int32_t j, unsigned g, unsigned depth) {
    if (j < 0 || g >= 31 || depth > 3) return 0u;
    const auto& pj = plan.insts[static_cast<std::size_t>(j)];
    const auto& d = pj.inst;
    switch (d.kind) {
    case Kind::add_sub_imm:
    case Kind::add_sub_shift:
    case Kind::add_sub_ext:
    case Kind::adc:
    case Kind::dp2:
    case Kind::extr:
        return d.sf ? 0u : ext_zero32;   // a W result zeroes bits 63..32
    case Kind::logic_shift:
        if (!d.sf) return ext_zero32;
        if (d.op == 1 && !d.invert && d.amount == 0 && d.rn == 31) {   // MOV Xd, Xm / XZR
            if (d.rm == 31) return ext_zero32 | ext_sign32;
            return ext_facts_at(plan, j, d.rm, depth + 1);
        }
        return 0u;
    case Kind::csel:
        if (d.op == 1 && d.rn == 31 && d.rm == 31) return ext_zero32 | ext_sign32;   // CSET: 0 or 1
        if (d.op == 2 && d.rn == 31 && d.rm == 31 && d.sf) return ext_sign32;        // CSETM X: 0 or -1
        return d.sf ? 0u : ext_zero32;
    case Kind::dp1:
        if (d.op == dp1_clz || d.op == dp1_cls) return ext_zero32 | ext_sign32;      // 0..64
        return d.sf ? 0u : ext_zero32;
    case Kind::dp3:
        return d.op <= dp3_msub && !d.sf ? ext_zero32 : 0u;
    case Kind::logic_imm: {
        const auto imm = static_cast<std::uint64_t>(d.imm) & ones(d.sf ? 64 : 32);
        if (d.op == 0 || d.op == 3) {   // AND: no bit above the mask's highest
            const unsigned top = imm == 0 ? 0u : 64u - static_cast<unsigned>(std::countl_zero(imm));
            return narrow_facts(top, false);
        }
        std::uint64_t v = 0;
        if (known_constant_from_writer(plan, j, g, v, 0)) return value_facts(v);
        return d.sf ? 0u : ext_zero32;
    }
    case Kind::move_wide: {
        std::uint64_t v = 0;
        if (known_constant_from_writer(plan, j, g, v, 0)) return value_facts(v);
        return d.sf ? 0u : ext_zero32;
    }
    case Kind::bitfield: {
        const unsigned bits = d.sf ? 64u : 32u;
        const unsigned r = d.amount, s = d.imms;
        if (d.op == 1) return d.sf ? 0u : ext_zero32;   // BFM keeps the other bits
        const bool sign = d.op == 0;
        const unsigned top = s >= r ? s - r + 1 : bits - r + s + 1;
        if (!d.sf) return sign ? ext_zero32 : narrow_facts(top, false);
        return narrow_facts(top, sign);
    }
    case Kind::load_store:
    case Kind::load_store_pair:
    case Kind::load_literal: {
        const bool writeback = d.kind != Kind::load_literal && (d.mode == AddrMode::pre || d.mode == AddrMode::post);
        if (writeback && d.rn == g) return 0u;   // the written-back base (wins over a load into it)
        if (d.mem == MemOp::load) return d.sf ? 0u : narrow_facts(8u << d.size, false);
        if (d.mem == MemOp::load_signed32) return ext_zero32;
        if (d.mem == MemOp::load_signed64) return ext_sign32;
        return 0u;
    }
    default: return 0u;
    }
}

unsigned ext_facts_after(const Plan& plan, std::int32_t pred, unsigned g, unsigned depth) {
    const auto& pp = plan.insts[static_cast<std::size_t>(pred)];
    if (pp.flow == Flow::interpret || pp.flow == Flow::call || pp.flow == Flow::svc || pp.conservative_writes)
        return 0u;
    if (pp.writes & (1u << g)) return ext_facts_from_writer(plan, pred, g, depth);
    return ext_facts_at(plan, pred, g, depth);
}

unsigned ext_facts_at(const Plan& plan, std::int32_t index, unsigned g, unsigned depth) {
    if (g >= 31 || depth > 3) return 0u;
    std::int32_t merge_leader = -1;
    const auto j = find_writer_or_merge(plan, index, g, merge_leader);
    if (j >= 0) return ext_facts_from_writer(plan, j, g, depth);
    if (merge_leader > 0 && depth < 2) {
        std::int32_t preds[4]{};
        unsigned count = 0;
        if (!collect_acyclic_preds(plan, merge_leader, preds, count)) return 0u;
        unsigned common = ext_facts_after(plan, preds[0], g, depth + 1);
        for (unsigned k = 1; k < count && common != 0u; ++k)
            common &= ext_facts_after(plan, preds[k], g, depth + 1);
        return common;
    }
    return 0u;
}

// True when Xg is guaranteed to be sign-extended from 32 bits (bits 63..31 all
// equal) immediately after plan.insts[index] writes g.
bool written_sign32(const Plan& plan, std::int32_t index, unsigned g) {
    std::uint64_t v = 0;
    if (known_constant_from_writer(plan, index, g, v, 0))
        return static_cast<std::int64_t>(v) == static_cast<std::int64_t>(static_cast<std::int32_t>(v));
    const auto& d = plan.insts[static_cast<std::size_t>(index)].inst;
    switch (d.kind) {
    case Kind::load_store:
    case Kind::load_store_pair:
    case Kind::load_literal: {
        const bool writeback = d.kind != Kind::load_literal && (d.mode == AddrMode::pre || d.mode == AddrMode::post);
        if (writeback && d.rn == g) return false;
        if (d.mem == MemOp::load_signed64) return true;
        return d.mem == MemOp::load && d.size <= 1;   // LDRB/LDRH: value in 0..65535 (bit 31 == 0)
    }
    case Kind::bitfield: {
        const unsigned r = d.amount, s = d.imms;
        if (d.op == 0 && d.sf) return (s >= r ? s - r + 1 : 64u - r + s + 1) <= 32u;
        if (d.op == 2) {
            const unsigned bits = d.sf ? 64u : 32u;
            return (s >= r ? s - r + 1 : bits - r + s + 1) <= 31u;
        }
        return false;
    }
    case Kind::logic_imm: {
        if (d.op != 0 && d.op != 3) return false;
        const auto imm = static_cast<std::uint64_t>(d.imm) & ones(d.sf ? 64 : 32);
        return (imm >> 31) == 0;
    }
    case Kind::csel:
        if (d.op == 1 && d.rn == 31 && d.rm == 31) return true;            // CSET: 0 or 1
        return d.op == 2 && d.rn == 31 && d.rm == 31 && d.sf;              // CSETM X: 0 or -1
    case Kind::dp1:
        return d.op == dp1_clz || d.op == dp1_cls;                         // 0..64
    case Kind::logic_shift:
        return d.op == 1 && !d.invert && d.amount == 0 && d.rn == 31 && d.rm == 31;   // MOV Xd, XZR
    default: return false;
    }
}
} // namespace

unsigned ext_facts(const Plan& plan, std::int32_t index, unsigned g) {
    return ext_facts_at(plan, index, g, 0);
}

// The number of low bits that may be nonzero after insts[index] wrote Xg.
static unsigned written_width(const Plan& plan, std::int32_t index, unsigned g) {
    const auto& pi = plan.insts[static_cast<std::size_t>(index)];
    const auto& d = pi.inst;
    std::uint64_t v = 0;
    if (known_constant_from_writer(plan, index, g, v, 0)) return 64u - static_cast<unsigned>(std::countl_zero(v));
    const unsigned bits = d.sf ? 64 : 32;
    switch (d.kind) {
    case Kind::add_sub_imm:
    case Kind::add_sub_shift:
    case Kind::add_sub_ext:
    case Kind::adc:
    case Kind::logic_shift:
    case Kind::dp2:
    case Kind::extr: return bits;
    case Kind::csel:
        if (d.op == 1 && d.rn == 31 && d.rm == 31) return 1;
        return bits;
    case Kind::dp1:
        if (d.op == dp1_clz || d.op == dp1_cls) return 7;
        return bits;
    case Kind::dp3: return d.op <= dp3_msub ? bits : 64;
    case Kind::logic_imm:   // AND: no bit above the mask's highest
        if (d.op != 0 && d.op != 3) return bits;
        return 64u - static_cast<unsigned>(std::countl_zero(static_cast<std::uint64_t>(d.imm) & ones(bits)));
    case Kind::bitfield: {
        if (d.op != 2) return bits;
        const unsigned r = d.amount, s = d.imms;
        return s >= r ? s - r + 1 : bits - r + s + 1;
    }
    case Kind::load_store:
    case Kind::load_store_pair:
    case Kind::load_literal: {
        const bool writeback = d.kind != Kind::load_literal && (d.mode == AddrMode::pre || d.mode == AddrMode::post);
        if (writeback && d.rn == g) return 64;   // the written-back base (wins over a load into it)
        return d.mem == MemOp::load ? 8u << d.size : d.mem == MemOp::load_signed32 ? 32 : 64;
    }
    default: return 64;
    }
}

bool RegionEmitter::zero_extended(std::int32_t index, unsigned g, unsigned bits) {
    if (g >= 31 || plan_.insts[static_cast<std::size_t>(index)].entry) return false;
    const bool want_sign32 = bits == kQuerySign32;
    build_preds();
    if (++s_.visit_stamp == 0) {
        std::fill(s_.visit.begin(), s_.visit.end(), 0u);
        s_.visit_stamp = 1;
    }
    thread_local std::vector<std::int32_t> stack;
    stack.assign(1, index);
    bool found = false;
    while (!stack.empty()) {
        const auto j = stack.back();
        stack.pop_back();
        for (auto e = s_.pred_head[static_cast<std::size_t>(j)]; e >= 0; e = s_.pred_next[static_cast<std::size_t>(e)]) {
            const auto p = s_.pred_from[static_cast<std::size_t>(e)];
            auto& seen = s_.visit[static_cast<std::size_t>(p)];
            if (seen == s_.visit_stamp) continue;
            seen = s_.visit_stamp;
            if (--zero_extended_budget_ < 0) return false;
            const auto& pp = plan_.insts[static_cast<std::size_t>(p)];
            if (pp.conservative_writes || pp.flow == Flow::interpret || pp.flow == Flow::call || pp.flow == Flow::svc)
                return false;
            if ((pp.writes >> g) & 1u) {
                if (want_sign32 ? !written_sign32(plan_, p, g) : (written_width(plan_, p, g) > bits)) return false;
                found = true;
                continue;
            }
            if (pp.entry) return false;
            stack.push_back(p);
        }
    }
    return found;
}

bool known_constant(const Plan& plan, std::int32_t index, unsigned g, std::uint64_t& value) {
    return known_constant_at(plan, index, g, value, 0);
}

bool dead_after(const Plan& plan, std::int32_t index, unsigned g) {
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    if (index < 0 || index >= n) return false;
    const auto& pi = plan.insts[static_cast<std::size_t>(index)];
    if ((pi.flow != Flow::normal && !pi.inline_call) || pi.fall != index + 1) return false;
    if (index + 1 >= n || plan.insts[static_cast<std::size_t>(index) + 1].leader) return false;
    return dead_from_local(plan, index + 1, g, 0);
}

bool fold_address(const Plan& plan, std::int32_t index, Inst& access) {
    return fold_address_impl(plan, index, access, [&](std::int32_t at, unsigned g) { return dead_after(plan, at, g); });
}

unsigned fold_indexed_address(const Plan& plan, std::int32_t index, Inst& access, unsigned& index_mask_bits,
                              bool allow_flag_clobber) {
    return fold_indexed_address_impl(plan, index, access, index_mask_bits, allow_flag_clobber,
                                     [&](std::int32_t at, unsigned g) { return dead_after(plan, at, g); });
}

namespace {

// A masked row offset often feeds multiple texture addresses. Follow
// one register copy back to its source at the time of the copy.
bool field_already_clear(const Plan& plan, std::int32_t index, unsigned g, std::uint64_t field) {
    auto j = last_writer(plan, index, g);
    if (j < 0) return false;
    const auto& d = plan.insts[j].inst;
    if (d.kind == Kind::logic_shift && d.op == 1 && d.rn == 31 && !d.invert && d.amount == 0) {
        if (d.rm == 31) return true;
        if (!d.sf) field &= 0xffffffffu;
        j = last_writer(plan, j, d.rm);
        if (j < 0) return false;
    }
    const auto& mask = plan.insts[j].inst;
    return mask.kind == Kind::logic_imm && (mask.op == 0 || mask.op == 3) &&
           (static_cast<std::uint64_t>(mask.imm) & field) == 0;
}

// Straight-line runs of BFXIL (and MOV copies of their destinations) that
// insert the same field of one register more than once: the four texel
// addresses of a bilinear lookup,
//   MOV w3, w2;  BFXIL w2, w1, #0, #6;  MOV w4, w17;  BFXIL w3, w10, #16, #6;
//   BFXIL w17, w1, #0, #6;  BFXIL w4, w10, #16, #6
// Every source and base is the register's value from before the run, so each
// field is extracted once and each destination computed as base | field. No
// instruction of the run can fault, branch or be entered in the middle: the
// intermediate states are not observable.
struct FieldInserts {
    static constexpr unsigned kMax = 4;
    struct Field { std::uint8_t rn, lsb, len; };
    struct Dest {
        std::uint8_t rd, base, field;   // rd = base with fields[field] inserted
        bool clear;                     // base is known zero in the field
    };
    Field fields[kMax];
    Dest dests[kMax];                   // copies (rd != base) in program order
    unsigned n_fields{}, n_dests{};
    std::uint8_t consumed{};            // 0: no run with a shared field
};

FieldInserts match_field_inserts(const Plan& plan, std::int32_t index) {
    constexpr std::uint8_t kPending = 0xff;   // copied, field not inserted yet
    FieldInserts f, best;
    std::uint32_t defined = 0;
    unsigned pending = 0;
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    for (std::int32_t k = index; k < n; ++k) {
        const auto& pk = plan.insts[static_cast<std::size_t>(k)];
        const auto& d = pk.inst;
        if (k != index && (pk.leader || pk.pc != plan.insts[static_cast<std::size_t>(k) - 1].pc + 4)) break;
        if (pk.flow != Flow::normal || d.sf != plan.insts[static_cast<std::size_t>(index)].inst.sf || d.rd == 31) break;
        const auto written = [&](unsigned g) { return ((defined >> g) & 1u) != 0; };
        if (d.kind == Kind::logic_shift && d.op == 1 && d.rn == 31 && !d.invert && !d.s && d.amount == 0) {   // MOV
            if (d.rm == 31 || d.rm == d.rd || written(d.rm) || written(d.rd) || f.n_dests == FieldInserts::kMax) break;
            f.dests[f.n_dests++] = {d.rd, d.rm, kPending, false};
            ++pending;
        } else if (d.kind == Kind::bitfield && d.op == 1 && d.imms >= d.amount) {   // BFXIL
            const auto lsb = d.amount;
            const auto len = static_cast<std::uint8_t>(d.imms - lsb + 1);
            // e_bitfield inserts a low byte or halfword with one partial register write.
            if (d.rn == 31 || written(d.rn) || len >= 32 || (lsb == 0 && (len == 8 || len == 16))) break;
            unsigned di = 0, fi = 0;
            while (di < f.n_dests && f.dests[di].rd != d.rd) ++di;
            if (di == FieldInserts::kMax || (di < f.n_dests && f.dests[di].field != kPending)) break;
            while (fi < f.n_fields &&
                   !(f.fields[fi].rn == d.rn && f.fields[fi].lsb == lsb && f.fields[fi].len == len))
                ++fi;
            if (fi == f.n_fields) f.fields[f.n_fields++] = {d.rn, lsb, len};   // at most one per destination
            if (di == f.n_dests) f.dests[f.n_dests++] = {d.rd, d.rd, 0, false};
            else --pending;
            f.dests[di].field = static_cast<std::uint8_t>(fi);
            f.dests[di].clear = isel_on(isel_no_zext) && field_already_clear(plan, k, d.rd, ones(len));
        } else {
            break;
        }
        defined |= 1u << d.rd;
        if (pending == 0 && f.n_dests > f.n_fields) {
            best = f;
            best.consumed = static_cast<std::uint8_t>(k - index + 1);
        }
    }
    return best;
}

} // namespace

unsigned RegionEmitter::emit_core(const PlanInst& pi) {
    const auto& d = pi.inst;
    // A run of BFXILs sharing extracted fields (match_field_inserts).
    const auto share_fields = [&]() -> unsigned {
        if (!isel_on(isel_no_fold) || galias_count_ != 0) return 0;
        const auto f = match_field_inserts(plan_, index_);
        if (f.consumed == 0) return 0;
        // Scratch registers: the fields, unpinned sources and destinations,
        // and rax for flags saved around the run.
        unsigned need = f.n_fields + 1;
        for (unsigned i = 0; i < f.n_fields; ++i) need += pinned(f.fields[i].rn) ? 0u : 1u;
        for (unsigned i = 0; i < f.n_dests; ++i) need += pinned(f.dests[i].rd) ? 0u : 1u;
        if (need > static_cast<unsigned>(std::popcount(free_gpr_))) return 0;
        const unsigned bits = d.sf ? 64 : 32;
        prepare_clobber();
        Gp field[FieldInserts::kMax];
        for (unsigned i = 0; i < f.n_fields; ++i) {
            const auto nr = in_reg(f.fields[i].rn);
            field[i] = alloc();
            field_extract(bits, field[i], nr, f.fields[i].lsb, f.fields[i].len, false);
        }
        // Copies first: their bases may be destinations themselves.
        for (const bool copies : {true, false}) {
            for (unsigned i = 0; i < f.n_dests; ++i) {
                const auto& e = f.dests[i];
                if ((e.rd != e.base) != copies) continue;
                const auto dd = dst(e.rd);
                const auto bv = val(e.base);
                const Gp h = bv.is_reg() ? bv.r : cached_gpr(e.base);
                if (e.clear && h != Gp::none && h != dd) {
                    a_.lea(bits, dd, ptr(h, field[e.field], 1));   // no common bits: the sum is the OR
                    continue;
                }
                if (h != dd) load(bits, dd, bv);
                if (!e.clear) alu_imm(Alu::and_, bits, dd, ~ones(f.fields[e.field].len) & ones(bits));
                a_.or_(bits, dd, field[e.field]);
            }
        }
        return f.consumed;
    };
    switch (d.kind) {
    case Kind::unknown: break;
    case Kind::nop: return 1;
    case Kind::add_sub_imm:
    case Kind::add_sub_shift:
    case Kind::add_sub_ext:
        // ADD/SUB feeding only the address of the next load/store: one access
        // (core_isel.hpp, fold_address). Its fault site reports this pc.
        if (isel_on(isel_no_fold)) {
            Inst access;
            if (fold_address_impl(plan_, index_, access,
                                  [this](std::int32_t at, unsigned g) { return gpr_dead_after(at, g); })) {
                folded_access_ = true;
                unsigned extra = 0;
                if (access.kind == Kind::load_store) extra = e_load_store(access, 0, index_ + 1);
                else e_load_store_pair(access);
                folded_access_ = false;
                return 2u + extra;
            }
            // neon (additive): the same for a SIMD&FP access (emit_load_store.cpp).
            if (const auto consumed = fold_family_access(d); consumed != 0) return consumed;
        }
        // Adjacent non-flag ADD/SUB #imm chain (e.g. SUB SP, SP, #0x2000;
        // SUB SP, SP, #0x3b0 or ADD Xd, SP, #hi; ADD Xd, Xd, #lo): one lea.
        if (d.kind == Kind::add_sub_imm && !d.s && isel_on(isel_no_fold) &&
            index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
            const auto& pb = plan_.insts[static_cast<std::size_t>(index_) + 1];
            const auto& b = pb.inst;
            if (!pb.leader && pb.pc == pi.pc + 4 && pb.flow == Flow::normal && b.kind == Kind::add_sub_imm && !b.s &&
                b.sf == d.sf && b.rn == d.rd && (b.rd == d.rd || (d.rd != 31 && gpr_dead_after(index_ + 1, d.rd)))) {
                const std::int64_t a_imm = d.op ? -d.imm : d.imm;
                const std::int64_t b_imm = b.op ? -b.imm : b.imm;
                const unsigned bits = d.sf ? 64 : 32;
                const std::uint64_t eff = static_cast<std::uint64_t>(a_imm + b_imm) & ones(bits);
                if (fits_imm32(eff, bits)) {
                    const auto disp = static_cast<std::int32_t>(static_cast<std::uint32_t>(eff));
                    const auto n = val(d.rn, true);
                    const auto t = dst(b.rd, true);
                    if (disp == 0) {
                        load(bits, t, n);
                    } else {
                        const auto nv = resolve(n);
                        Gp nr = nv.r;
                        if (!nv.is_reg()) {
                            if (nv.is_mem() && may_cache() && std::popcount(free_gpr_) >= 2 && gpr_read_soon(nv.g)) {
                                nr = read_unpinned(nv.g);
                            } else {
                                load(64, t, nv);
                                nr = t;
                            }
                        }
                        a_.lea(bits, t, ptr(nr, disp));
                    }
                    return 2;
                }
            }
        }
        if (d.kind == Kind::add_sub_imm) {
            if (!delay_compare(d)) e_add_sub_imm(d);
        } else if (d.kind == Kind::add_sub_shift) e_add_sub_shift(d);
        else e_add_sub_ext(d);
        return 1;
    case Kind::logic_imm:
    case Kind::logic_shift: {
        if (const auto consumed = share_fields(); consumed != 0) return consumed;
        const auto emit = [&](const Inst& op) {
            if (op.kind == Kind::logic_imm) e_logic_imm(op);
            else e_logic_shift(op);
        };
        if (d.s && delay_compare(d)) {
            auto plain = d;
            plain.s = false;
            plain.op = 0;    // AND/BIC, including masks that fold to a move
            emit(plain);
        } else {
            emit(d);
        }
        return 1;
    }
    case Kind::move_wide: return e_move_wide(pi);
    case Kind::adr: return e_adr(pi);
    case Kind::bitfield:
        if (const auto consumed = share_fields(); consumed != 0) return consumed;
        if (isel_on(isel_no_fold)) {
            Inst access;
            unsigned mask_bits = 0;
            const bool allow_clobber = !keep_flags() && !flags_saved_ && bool_reader_ < 0;
            if (const auto consumed = fold_indexed_address_impl(
                    plan_, index_, access, mask_bits, allow_clobber,
                    [this](std::int32_t at, unsigned g) { return gpr_dead_after(at, g); });
                consumed != 0) {
                folded_access_ = true;
                const auto extra = e_load_store(access, mask_bits, index_ + static_cast<std::int32_t>(consumed) - 1);
                folded_access_ = false;
                return consumed + extra;
            }
        }
        e_bitfield(d);
        return 1;
    case Kind::extr: e_extr(d); return 1;
    case Kind::adc: e_adc(d); return 1;
    case Kind::ccmp: e_ccmp(d); return 1;
    case Kind::csel: return e_csel(d);
    case Kind::dp1: return e_dp1(pi);
    case Kind::dp2:
        // SDIV/UDIV q, n, d ; MSUB r, q, d, n  ->  single IDIV/DIV (rax = q, rdx = r).
        if (isel_on(isel_no_fold) && (d.op == dp2_sdiv || d.op == dp2_udiv) && d.rd < 31 && d.rn < 31 && d.rm < 31 &&
            d.rd != d.rn && d.rd != d.rm && index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
            const auto& pb = plan_.insts[static_cast<std::size_t>(index_) + 1];
            const auto& b = pb.inst;
            if (!pb.leader && pb.pc == pi.pc + 4 && pi.flow == Flow::normal && pb.flow == Flow::normal &&
                !pb.may_fault && !pb.conservative_writes && lent_at(index_ + 1) == lent_ &&
                b.kind == Kind::dp3 && b.op == dp3_msub && b.sf == d.sf && b.rd < 31 && b.ra == d.rn &&
                ((b.rn == d.rd && b.rm == d.rm) || (b.rm == d.rd && b.rn == d.rm))) {
                const unsigned bits = d.sf ? 64 : 32;
                const bool sdiv = d.op == dp2_sdiv;
                const bool q_live = b.rd != d.rd && !gpr_dead_after(index_ + 1, d.rd);
                const auto nv = val(d.rn), mv = val(d.rm);
                std::uint64_t dval = 0;
                const bool has_const = known_constant(plan_, index_, d.rm, dval);
                const auto dk = dval & ones(bits);
                const auto sd = bits == 64 ? static_cast<std::int64_t>(dk)
                                           : static_cast<std::int64_t>(static_cast<std::int32_t>(dk));
                if (has_const && (dk == 0 || dk == 1 || (sdiv && sd == -1))) {
                    if (dk == 0) {
                        if (q_live) a_.mov_imm(dst(d.rd), 0);
                        else if (b.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                        load(bits, dst(b.rd), nv);
                        return 2;
                    }
                    if (dk == 1) {
                        if (q_live) load(bits, dst(d.rd), nv);
                        else if (b.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                        a_.mov_imm(dst(b.rd), 0);
                        return 2;
                    }
                    if (q_live) {
                        const auto qd = dst(d.rd);
                        if (!keep_flags()) {
                            prepare_clobber();
                            const Gp nr = nv.is_reg() ? nv.r : (nv.is_mem() ? cached_gpr(nv.g) : Gp::none);
                            if (nr != qd) load(bits, qd, nv);
                            a_.neg(bits, qd);
                        } else {
                            sub_value(bits, qd, Val{}, nv);
                        }
                    } else if (b.rd != d.rd && !pinned(d.rd)) {
                        cache_drop_guest(gc_, d.rd);
                    }
                    a_.mov_imm(dst(b.rd), 0);
                    return 2;
                }
                if (has_const && !sdiv && std::has_single_bit(dk) && fits_imm32(dk - 1, bits)) {
                    const unsigned sh = static_cast<unsigned>(std::countr_zero(dk));
                    const auto mask = dk - 1;
                    const bool byte_or_half = mask == 0xff || mask == 0xffff;
                    if (!byte_or_half) prepare_clobber();
                    if (q_live) {
                        const auto nr = in_reg(nv);
                        const auto qd = dst(d.rd);
                        const auto rd_r = dst(b.rd);
                        shift_imm(Shift::shr, bits, qd, nr, sh);
                        if (byte_or_half) {
                            a_.movzx(32, rd_r, nr, mask == 0xff ? 8u : 16u);
                        } else {
                            if (rd_r != nr) a_.mov(bits, rd_r, nr);
                            a_.and_(bits, rd_r, static_cast<std::int32_t>(static_cast<std::uint32_t>(mask)));
                        }
                    } else {
                        if (b.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                        const auto rd_r = dst(b.rd);
                        const Gp nh = nv.is_reg() ? nv.r : cached_gpr(nv.g);
                        if (byte_or_half) {
                            if (nh != Gp::none) a_.movzx(32, rd_r, nh, mask == 0xff ? 8u : 16u);
                            else a_.movzx(32, rd_r, gmem(nv.g), mask == 0xff ? 8u : 16u);
                        } else {
                            if (nh != rd_r) load(bits, rd_r, nv);
                            a_.and_(bits, rd_r, static_cast<std::int32_t>(static_cast<std::uint32_t>(mask)));
                        }
                    }
                    return 2;
                }
                take(Gp::rax);
                take(Gp::rdx);
                prepare_clobber();
                const auto dv = in_reg(mv);
                const bool safe_const = has_const && dk != 0 && (!sdiv || sd != -1);
                if (safe_const) {
                    load(bits, Gp::rax, nv);
                    if (sdiv) {
                        if (bits == 64) a_.cqo();
                        else a_.cdq();
                        a_.idiv(bits, dv);
                    } else {
                        a_.xor_(32, Gp::rdx, Gp::rdx);
                        a_.div(bits, dv);
                    }
                } else if (sdiv) {
                    const auto done = a_.new_label();
                    load(bits, Gp::rax, nv);
                    a_.lea(bits, Gp::rdx, ptr(dv, 1));
                    a_.cmp(bits, Gp::rdx, 1);
                    if (can_defer_cold()) {
                        const auto cold_div = a_.new_label();
                        a_.jcc(Cond::be, cold_div);
                        if (bits == 64) a_.cqo();
                        else a_.cdq();
                        a_.idiv(bits, dv);
                        a_.bind(done);
                        const bool bmi1 = cpu_features().bmi1;
                        defer_cold([this, cold_div, done, bits, dv, q_live, bmi1]() {
                            a_.bind(cold_div);
                            if (bmi1) {
                                a_.andn(bits, Gp::rdx, dv, Gp::rax);   // dv==0 -> n, dv==-1 -> 0
                            } else {
                                a_.mov(bits, Gp::rdx, dv);
                                a_.not_(bits, Gp::rdx);
                                a_.and_(bits, Gp::rdx, Gp::rax);
                            }
                            if (q_live) {
                                a_.neg(bits, Gp::rax);
                                a_.and_(bits, Gp::rax, dv);   // dv==0 -> 0, dv==-1 -> -n
                            }
                            a_.jmp(done);
                        });
                    } else {
                        const auto do_div = a_.new_label();
                        a_.jcc_short(Cond::a, do_div);
                        if (cpu_features().bmi1) {
                            a_.andn(bits, Gp::rdx, dv, Gp::rax);   // dv==0 -> n, dv==-1 -> 0
                        } else {
                            a_.mov(bits, Gp::rdx, dv);
                            a_.not_(bits, Gp::rdx);
                            a_.and_(bits, Gp::rdx, Gp::rax);
                        }
                        if (q_live) {
                            a_.neg(bits, Gp::rax);
                            a_.and_(bits, Gp::rax, dv);   // dv==0 -> 0, dv==-1 -> -n
                        }
                        a_.jmp_short(done);
                        a_.bind(do_div);
                        if (bits == 64) a_.cqo();
                        else a_.cdq();
                        a_.idiv(bits, dv);
                        a_.bind(done);
                    }
                } else {
                    const auto done = a_.new_label();
                    load(bits, Gp::rax, nv);
                    if (can_defer_cold()) {
                        const auto cold_div = a_.new_label();
                        a_.test(bits, dv, dv);
                        a_.jcc(Cond::e, cold_div);
                        a_.xor_(32, Gp::rdx, Gp::rdx);
                        a_.div(bits, dv);
                        a_.bind(done);
                        defer_cold([this, cold_div, done, bits, q_live]() {
                            a_.bind(cold_div);
                            a_.mov(bits, Gp::rdx, Gp::rax);
                            if (q_live) a_.xor_(32, Gp::rax, Gp::rax);
                            a_.jmp(done);
                        });
                    } else {
                        a_.mov(bits, Gp::rdx, Gp::rax);
                        a_.test(bits, dv, dv);
                        if (q_live) {
                            const auto do_div = a_.new_label();
                            a_.jcc_short(Cond::ne, do_div);
                            a_.xor_(32, Gp::rax, Gp::rax);
                            a_.jmp_short(done);
                            a_.bind(do_div);
                            a_.xor_(32, Gp::rdx, Gp::rdx);
                            a_.div(bits, dv);
                        } else {
                            a_.jcc_short(Cond::e, done);
                            a_.xor_(32, Gp::rdx, Gp::rdx);
                            a_.div(bits, dv);
                        }
                        a_.bind(done);
                    }
                }
                const auto bind_result = [&](unsigned g, Gp src_r) {
                    if (pinned(g)) {
                        a_.mov(bits, dst(g), src_r);
                    } else if (pending_gpr_count_ < std::size(pending_gpr_)) {
                        note_write(g);
                        pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(g), src_r};
                    } else {
                        a_.mov(bits, dst(g), src_r);
                    }
                };
                if (q_live) bind_result(d.rd, Gp::rax);
                else if (b.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                bind_result(b.rd, Gp::rdx);
                return 2;
            }
        }
        // Interleaved 3- or 4-instruction SDIV/UDIV + MSUB schedule
        // (e.g. LLVM/Cycles 2D modulo: sdiv1; sdiv2; msub1 [; msub2]):
        // when pair 1 and d2 use disjoint registers, emit div1+rem1 then
        // div2 [+ rem2], eliminating one or both MSUBs.
        if (isel_on(isel_no_fold) && (d.op == dp2_sdiv || d.op == dp2_udiv) && d.rd < 31 && d.rn < 31 && d.rm < 31 &&
            d.rd != d.rn && d.rd != d.rm && pi.flow == Flow::normal &&
            index_ + 2 < static_cast<std::int32_t>(plan_.insts.size()) && std::popcount(free_gpr_) >= 4) {
            const auto is_div_pair = [](const Inst& dv, const Inst& ms) {
                return (dv.op == dp2_sdiv || dv.op == dp2_udiv) && dv.rd < 31 && dv.rn < 31 && dv.rm < 31 &&
                       dv.rd != dv.rn && dv.rd != dv.rm && ms.kind == Kind::dp3 && ms.op == dp3_msub &&
                       ms.sf == dv.sf && ms.rd < 31 && ms.ra == dv.rn &&
                       ((ms.rn == dv.rd && ms.rm == dv.rm) || (ms.rm == dv.rd && ms.rn == dv.rm));
            };
            const auto step_ok = [&](std::int32_t k) {
                const auto& pk = plan_.insts[static_cast<std::size_t>(k)];
                return !pk.leader && pk.pc == pi.pc + 4ull * static_cast<unsigned>(k - index_) &&
                       pk.flow == Flow::normal && !pk.may_fault && !pk.conservative_writes && lent_at(k) == lent_;
            };
            const auto& d2 = plan_.insts[static_cast<std::size_t>(index_) + 1].inst;
            const auto& b1 = plan_.insts[static_cast<std::size_t>(index_) + 2].inst;
            if (step_ok(index_ + 1) && step_ok(index_ + 2) && d2.kind == Kind::dp2 &&
                (d2.op == dp2_sdiv || d2.op == dp2_udiv) && d2.rd < 31 && d2.rn < 31 && d2.rm < 31 &&
                is_div_pair(d, b1)) {
                const std::uint32_t p1_writes = (1u << d.rd) | (1u << b1.rd);
                const std::uint32_t p1_reads = (1u << d.rn) | (1u << d.rm);
                const std::uint32_t d2_reads = (1u << d2.rn) | (1u << d2.rm);
                const std::uint32_t d2_writes = 1u << d2.rd;
                if ((p1_writes & (d2_reads | d2_writes)) == 0 && (d2_writes & p1_reads) == 0) {
                    bool pair2 = false;
                    Inst b2{};
                    if (index_ + 3 < static_cast<std::int32_t>(plan_.insts.size()) && step_ok(index_ + 3)) {
                        const auto& p3 = plan_.insts[static_cast<std::size_t>(index_) + 3];
                        if (is_div_pair(d2, p3.inst) && ((1u << p3.inst.rd) & p1_writes) == 0) {
                            pair2 = true;
                            b2 = p3.inst;
                        }
                    }
                    const std::int32_t end_idx = index_ + (pair2 ? 3 : 2);
                    const bool q1_live = b1.rd != d.rd && !gpr_dead_after(end_idx, d.rd);
                    const bool q2_live = !pair2 || (b2.rd != d2.rd && !gpr_dead_after(end_idx, d2.rd));
                    const unsigned need_regs =
                        2u + (q1_live && !pinned(d.rd) ? 1u : 0u) + (!pinned(b1.rd) ? 1u : 0u) +
                        (!pinned(d.rm) && cached_gpr(d.rm) == Gp::none ? 1u : 0u) +
                        (d2.rm != d.rm && !pinned(d2.rm) && cached_gpr(d2.rm) == Gp::none ? 1u : 0u);
                    if (need_regs <= static_cast<unsigned>(std::popcount(free_gpr_))) {
                        take(Gp::rax);
                        take(Gp::rdx);
                        prepare_clobber();
                        const auto nv1 = val(d.rn), mv1 = val(d.rm);
                        const auto nv2 = val(d2.rn), mv2 = val(d2.rm);
                        const auto dv1 = in_reg(mv1);
                        const auto dv2 = d2.rm == d.rm ? dv1 : in_reg(mv2);
                        const Gp q1_dst = q1_live ? dst(d.rd) : Gp::none;
                        const Gp r1_dst = dst(b1.rd);
                        const auto emit_div = [&](const Inst& dv, const Val& nv, Gp dreg, bool want_q, bool want_r) {
                            const unsigned bits = dv.sf ? 64 : 32;
                            const bool sdiv = dv.op == dp2_sdiv;
                            std::uint64_t dval = 0;
                            const bool has_const = known_constant(plan_, index_, dv.rm, dval);
                            const auto dk = dval & ones(bits);
                            const auto sd = bits == 64 ? static_cast<std::int64_t>(dk)
                                                       : static_cast<std::int64_t>(static_cast<std::int32_t>(dk));
                            if (has_const && dk != 0 && (!sdiv || sd != -1)) {
                                load(bits, Gp::rax, nv);
                                if (sdiv) {
                                    if (bits == 64) a_.cqo();
                                    else a_.cdq();
                                    a_.idiv(bits, dreg);
                                } else {
                                    a_.xor_(32, Gp::rdx, Gp::rdx);
                                    a_.div(bits, dreg);
                                }
                            } else if (sdiv) {
                                const auto done = a_.new_label();
                                load(bits, Gp::rax, nv);
                                a_.lea(bits, Gp::rdx, ptr(dreg, 1));
                                a_.cmp(bits, Gp::rdx, 1);
                                if (can_defer_cold()) {
                                    const auto cold_div = a_.new_label();
                                    a_.jcc(Cond::be, cold_div);
                                    if (bits == 64) a_.cqo();
                                    else a_.cdq();
                                    a_.idiv(bits, dreg);
                                    a_.bind(done);
                                    const bool bmi1 = cpu_features().bmi1;
                                    defer_cold([this, cold_div, done, bits, dreg, want_q, want_r, bmi1]() {
                                        a_.bind(cold_div);
                                        if (want_r) {
                                            if (bmi1) {
                                                a_.andn(bits, Gp::rdx, dreg, Gp::rax);
                                            } else {
                                                a_.mov(bits, Gp::rdx, dreg);
                                                a_.not_(bits, Gp::rdx);
                                                a_.and_(bits, Gp::rdx, Gp::rax);
                                            }
                                        }
                                        if (want_q) {
                                            a_.neg(bits, Gp::rax);
                                            a_.and_(bits, Gp::rax, dreg);
                                        }
                                        a_.jmp(done);
                                    });
                                } else {
                                    const auto do_div = a_.new_label();
                                    a_.jcc_short(Cond::a, do_div);
                                    if (want_r) {
                                        if (cpu_features().bmi1) {
                                            a_.andn(bits, Gp::rdx, dreg, Gp::rax);
                                        } else {
                                            a_.mov(bits, Gp::rdx, dreg);
                                            a_.not_(bits, Gp::rdx);
                                            a_.and_(bits, Gp::rdx, Gp::rax);
                                        }
                                    }
                                    if (want_q) {
                                        a_.neg(bits, Gp::rax);
                                        a_.and_(bits, Gp::rax, dreg);
                                    }
                                    a_.jmp_short(done);
                                    a_.bind(do_div);
                                    if (bits == 64) a_.cqo();
                                    else a_.cdq();
                                    a_.idiv(bits, dreg);
                                    a_.bind(done);
                                }
                            } else {
                                const auto done = a_.new_label();
                                load(bits, Gp::rax, nv);
                                if (can_defer_cold()) {
                                    const auto cold_div = a_.new_label();
                                    a_.test(bits, dreg, dreg);
                                    a_.jcc(Cond::e, cold_div);
                                    a_.xor_(32, Gp::rdx, Gp::rdx);
                                    a_.div(bits, dreg);
                                    a_.bind(done);
                                    defer_cold([this, cold_div, done, bits, want_q, want_r]() {
                                        a_.bind(cold_div);
                                        if (want_r) a_.mov(bits, Gp::rdx, Gp::rax);
                                        if (want_q) a_.xor_(32, Gp::rax, Gp::rax);
                                        a_.jmp(done);
                                    });
                                } else {
                                    if (want_r) a_.mov(bits, Gp::rdx, Gp::rax);
                                    a_.test(bits, dreg, dreg);
                                    if (want_q) {
                                        const auto do_div = a_.new_label();
                                        a_.jcc_short(Cond::ne, do_div);
                                        a_.xor_(32, Gp::rax, Gp::rax);
                                        a_.jmp_short(done);
                                        a_.bind(do_div);
                                        a_.xor_(32, Gp::rdx, Gp::rdx);
                                        a_.div(bits, dreg);
                                    } else {
                                        a_.jcc_short(Cond::e, done);
                                        a_.xor_(32, Gp::rdx, Gp::rdx);
                                        a_.div(bits, dreg);
                                    }
                                    a_.bind(done);
                                }
                            }
                        };
                        const unsigned bits1 = d.sf ? 64 : 32;
                        emit_div(d, nv1, dv1, q1_live, true);
                        if (q1_live) a_.mov(bits1, q1_dst, Gp::rax);
                        else if (b1.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                        a_.mov(bits1, r1_dst, Gp::rdx);

                        const unsigned bits2 = d2.sf ? 64 : 32;
                        emit_div(d2, nv2, dv2, q2_live, pair2);
                        const auto bind_result = [&](unsigned g, Gp src_r) {
                            if (pinned(g)) {
                                a_.mov(bits2, dst(g), src_r);
                            } else if (pending_gpr_count_ < std::size(pending_gpr_)) {
                                note_write(g);
                                pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(g), src_r};
                            } else {
                                a_.mov(bits2, dst(g), src_r);
                            }
                        };
                        if (q2_live) bind_result(d2.rd, Gp::rax);
                        else if (pair2 && b2.rd != d2.rd && !pinned(d2.rd)) cache_drop_guest(gc_, d2.rd);
                        if (pair2) bind_result(b2.rd, Gp::rdx);
                        return pair2 ? 4u : 3u;
                    }
                }
            }
        }
        e_dp2(d);
        return 1;
    case Kind::dp3:
        if (isel_on(isel_no_fold) && (d.op == dp3_smaddl || d.op == dp3_umaddl) && d.rd < 31 && d.ra < 31 &&
            d.rn < 31 && d.rm < 31 && pi.flow == Flow::normal &&
            index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
            const auto& pb = plan_.insts[static_cast<std::size_t>(index_) + 1];
            const auto& m = pb.inst;
            const bool is_ls = m.kind == Kind::load_store || m.kind == Kind::load_store_pair;
            if (is_ls && !pb.leader && pb.pc == pi.pc + 4 && pb.flow == Flow::normal &&
                lent_at(index_ + 1) == lent_ && m.mode == AddrMode::offset && m.mem != MemOp::prefetch &&
                m.rn == d.rd) {
                const bool pair = m.kind == Kind::load_store_pair;
                const bool uses = m.rd == d.rd || (pair && m.ra == d.rd);
                const bool self = m.mem != MemOp::store && uses;
                const auto size = 1u << m.size;
                const auto end_disp = m.imm + (pair ? static_cast<std::int64_t>(size) : 0);
                if (!(m.mem == MemOp::store && uses) && (self || gpr_dead_after(index_ + 1, d.rd)) &&
                    m.imm == static_cast<std::int32_t>(m.imm) && end_disp == static_cast<std::int32_t>(end_disp)) {
                    const bool sign = d.op == dp3_smaddl;
                    const auto widen_c = [&](std::uint64_t x) -> std::uint64_t {
                        return sign ? static_cast<std::uint64_t>(static_cast<std::int32_t>(x))
                                    : static_cast<std::uint32_t>(x);
                    };
                    std::uint64_t nval = 0, mval = 0;
                    const bool nc = known_constant(plan_, index_, d.rn, nval);
                    const bool mc = known_constant(plan_, index_, d.rm, mval);
                    // 1. Flag-free LEA/SIB scale k in {1,2,3,4,5,6,8,9,10,12,16,18,20,24,32,36,40,64,72}:
                    // delegate straight to e_load_store / e_load_store_pair via encoded option.
                    if (nc != mc) {
                        const auto k = widen_c(mc ? mval : nval);
                        unsigned mul_code = 0, sh = 0;
                        if (decompose_lea_scale(k, mul_code, sh)) {
                            Inst access = m;
                            access.mode = AddrMode::reg;
                            access.rn = d.ra;
                            access.rm = mc ? d.rn : d.rm;
                            access.shift = static_cast<std::uint8_t>((mul_code << 4) | (sign ? 6u : 2u));
                            access.amount = static_cast<std::uint8_t>(sh);
                            folded_access_ = true;
                            unsigned extra = 0;
                            if (pair) e_load_store_pair(access);
                            else extra = e_load_store(access, 0, index_ + 1);
                            folded_access_ = false;
                            if (!self && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                            return 2u + extra;
                        }
                    }
                    // 2. General IMUL product (k = 0xf0, 0x88, 0x70, ... or variable wN*wM) folded
                    // into [xA + prod + imm] to eliminate `lea dst, [xA + prod]` and register spills.
                    if (!keep_flags() && !is_host(flags_) && !flags_saved_ && bool_reader_ < 0 && (!nc || !mc) &&
                        std::popcount(free_gpr_) >= (pair ? 4 : 3)) {
                        const unsigned want = sign ? ext_sign32 : ext_zero32;
                        const bool zext_on = isel_on(isel_no_zext);
                        const bool known_n = zext_on && ((ext_facts(plan_, index_, d.rn) & want) != 0 ||
                                                         zero_extended(index_, d.rn, sign ? kQuerySign32 : 32u));
                        const bool known_m = zext_on && ((ext_facts(plan_, index_, d.rm) & want) != 0 ||
                                                         zero_extended(index_, d.rm, sign ? kQuerySign32 : 32u));
                        const auto widen_to = [&](const Val& v) {
                            const Gp vr = v.is_reg() ? v.r : cached_gpr(v.g);
                            const auto t = alloc();
                            if (vr != Gp::none) {
                                if (sign) a_.movsx(64, t, vr, 32);
                                else a_.mov(32, t, vr);
                            } else {
                                if (sign) a_.movsx(64, t, gmem(v.g), 32);
                                else a_.mov(32, t, gmem(v.g));
                            }
                            return t;
                        };
                        Gp prod = Gp::none;
                        bool prod_ok = true;
                        if (nc || mc) {
                            const auto k = widen_c(mc ? mval : nval);
                            if (k == 0 || !fits_imm32(k, 64)) {
                                prod_ok = false;
                            } else {
                                const auto v = val(mc ? d.rn : d.rm);
                                const bool known_v = mc ? known_n : known_m;
                                if (known_v) {
                                    prod = alloc();
                                    a_.imul(64, prod, in_reg(v), static_cast<std::int32_t>(k));
                                } else {
                                    prod = widen_to(v);
                                    a_.imul(64, prod, prod, static_cast<std::int32_t>(k));
                                }
                            }
                        } else if (known_n || known_m) {
                            const bool swap = known_n && !known_m;
                            prod = widen_to(val(swap ? d.rm : d.rn));
                            const auto q = resolve(val(swap ? d.rn : d.rm));
                            const Gp qh = q.is_reg() ? q.r : cached_gpr(q.g);
                            if (qh != Gp::none) a_.imul(64, prod, qh);
                            else a_.imul(64, prod, gmem(q.g));
                        } else {
                            prod = widen_to(val(d.rn));
                            const auto q = widen_to(val(d.rm));
                            a_.imul(64, prod, q);
                        }
                        if (prod_ok) {
                            if (is_host(flags_)) flags_ = FlagsState::ctx;
                            const Gp base = in_reg(val(d.ra));
                            const Mem m1 = ptr(base, prod, 1, static_cast<std::int32_t>(m.imm));
                            folded_access_ = true;
                            unsigned extra = 0;
                            if (!pair) {
                                extra = try_fuse_load_alu(m, m1, index_ + 1);
                                if (extra == 0) {
                                    if (m.mem == MemOp::store) {
                                        const auto v = val(m.rd);
                                        Gp value = v.is_zero() ? Gp::none : in_reg(v);
                                        if (value == Gp::none && !disp8(m1)) value = zero_reg();
                                        mark_may_fault();
                                        if (value == Gp::none) a_.mov(size * 8, m1, 0);
                                        else access(m, value, m1, size, m.mem, m.sf);
                                        fault_close();
                                    } else {
                                        const auto value = m.rd == 31 ? alloc() : dst(m.rd, true);
                                        mark_may_fault();
                                        access(m, value, m1, size, m.mem, m.sf);
                                        fault_close();
                                    }
                                }
                            } else {
                                auto m2 = m1;
                                m2.disp += static_cast<std::int32_t>(size);
                                if (m.mem == MemOp::store) {
                                    const auto v1 = val(m.rd), v2 = val(m.ra);
                                    auto r1 = v1.is_zero() ? Gp::none : in_reg(v1);
                                    auto r2 = v2.is_zero() ? Gp::none : in_reg(v2);
                                    if ((r1 == Gp::none && !disp8(m1)) || (r2 == Gp::none && !disp8(m2))) {
                                        const auto z = zero_reg();
                                        if (r1 == Gp::none) r1 = z;
                                        if (r2 == Gp::none) r2 = z;
                                    }
                                    mark_may_fault();
                                    if (r1 == Gp::none) a_.mov(size * 8, m1, 0);
                                    else a_.mov(size * 8, m1, r1);
                                    if (r2 == Gp::none) a_.mov(size * 8, m2, 0);
                                    else a_.mov(size * 8, m2, r2);
                                    fault_close();
                                } else {
                                    const bool keep1 = m.rd != 31 && m.rd != m.ra;
                                    const bool keep2 = m.ra != 31;
                                    if (keep1 && pinned(m.rd) && !(keep2 && pinned(m.ra)) && isel_on(isel_no_srcreg)) {
                                        const auto t2 = keep2 ? dst(m.ra, true) : alloc();
                                        const auto t1 = dst(m.rd);
                                        mark_may_fault();
                                        access(m, t2, m2, size, m.mem, m.sf);
                                        access(m, t1, m1, size, m.mem, m.sf);
                                        fault_close();
                                    } else {
                                        const Gp t1 = (keep1 && !pinned(m.rd)) ? dst(m.rd, true) : alloc();
                                        const Gp t2 = keep2 ? dst(m.ra, true) : alloc();
                                        mark_may_fault();
                                        access(m, t1, m1, size, m.mem, m.sf);
                                        access(m, t2, m2, size, m.mem, m.sf);
                                        fault_close();
                                        if (keep1 && pinned(m.rd)) a_.mov(64, dst(m.rd), t1);
                                    }
                                }
                            }
                            folded_access_ = false;
                            if (!self && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                            return 2u + extra;
                        }
                    }
                }
            }
            if (const auto consumed = fold_family_access(d); consumed != 0) return consumed;
        }
        e_dp3(d);
        return 1;
    case Kind::load_store: return 1u + e_load_store(d, 0, index_);
    case Kind::load_store_pair: e_load_store_pair(d); return 1;
    case Kind::load_literal: return e_load_literal(pi);
    case Kind::branch: e_branch(pi); return 1;
    case Kind::branch_link:
    case Kind::branch_link_reg: e_call(pi); return 1;
    case Kind::branch_cond: finish_compare(); e_branch_cond(pi); return 1;
    case Kind::compare_branch: e_compare_branch(pi); return 1;
    case Kind::test_branch:
        // A folded load tested just this bit at the original memory width.
        // Keep the branch separate so its normal cache/edge handling runs.
        if (!pi.leader && zf_inst_ == index_ - 1 && zf_guest_ == d.rd && zf_bits_ == 1) {
            cond_branch(d.op ? Cond::ne : Cond::e, pi.taken, static_cast<std::uint64_t>(d.imm), pi.fall, pi.pc + 4);
        } else e_test_branch(pi);
        return 1;
    case Kind::branch_reg:
    case Kind::ret: e_indirect(pi); return 1;
    case Kind::brk:
    case Kind::hlt:
    case Kind::svc: e_trap(pi); return 1;
    case Kind::udf: emit_interpret_exit(index_); return 1;
    }
    return 1;
}

// ---- operand helpers ----------------------------------------------------------

void RegionEmitter::shift_imm(Shift op, unsigned bits, Gp d, Gp s, unsigned amount) {
    amount &= bits - 1;
    if (amount == 0) {
        if (d != s || bits == 32) a_.mov(bits, d, s);
        return;
    }
    const auto& cpu = cpu_features();
    if (op == Shift::ror) {
        if (cpu.bmi2) {
            a_.rorx(bits, d, s, static_cast<std::uint8_t>(amount));
            return;
        }
        prepare_clobber();
        if (d != s) a_.mov(bits, d, s);
        a_.ror(bits, d, static_cast<std::uint8_t>(amount));
        return;
    }
    // LSL #1..3 into another register: one lea instead of mov + shl.
    if (keep_flags() || (d != s && isel_on(isel_no_srcreg))) {
        if (op == Shift::shl && amount == 1) { a_.lea(bits, d, ptr(s, s, 1)); return; }
        if (op == Shift::shl && amount <= 3) { a_.lea(bits, d, x64::ptr_index(s, 1u << amount)); return; }
    }
    if (keep_flags()) {
        if (cpu.bmi2) {
            const auto c = alloc();
            a_.mov_imm(c, amount);
            if (op == Shift::shl) a_.shlx(bits, d, s, c);
            else if (op == Shift::shr) a_.shrx(bits, d, s, c);
            else a_.sarx(bits, d, s, c);
            return;
        }
        prepare_clobber();
    }
    if (d != s) a_.mov(bits, d, s);
    a_.shift(op, bits, d, static_cast<std::uint8_t>(amount));
}

RegionEmitter::Val RegionEmitter::shifted(unsigned rm, unsigned type, unsigned amount, unsigned bits) {
    const auto mv = val(rm);
    if (amount == 0 || mv.is_zero()) return mv;
    const auto m = resolve(mv);   // a cached source needs no copy
    const auto t = alloc();
    Gp src = m.r;
    if (!m.is_reg()) {
        load(64, t, m);
        src = t;
    }
    shift_imm(shift_op(type), bits, t, src, amount);
    Val r;
    r.k = Val::K::reg;
    r.r = t;
    return r;
}

// Extended register operand (UXTB..SXTX) without the shift.
RegionEmitter::Val RegionEmitter::extended(unsigned rm, unsigned option, unsigned bits) {
    const auto m = val(rm);
    const unsigned src_bits = 8u << (option & 3);
    if (m.is_zero() || src_bits >= bits) return m;
    const bool sign = (option & 4) != 0;
    // UXTW/SXTW of a value its producer already extended: the register itself.
    if (src_bits == 32 && isel_on(isel_no_zext) &&
        ((ext_facts(plan_, index_, rm) & (sign ? ext_sign32 : ext_zero32)) ||
         zero_extended(index_, rm, sign ? kQuerySign32 : 32u)))
        return m;
    if (src_bits < 32 && already_narrow(rm, src_bits - (sign ? 1u : 0u))) return m;
    const Gp mr = m.is_reg() ? m.r : cached_gpr(m.g);
    const auto t = alloc();
    if (mr != Gp::none) {
        if (src_bits == 32) {
            if (sign) a_.movsx(64, t, mr, 32);
            else a_.mov(32, t, mr);
        } else if (sign) {
            a_.movsx(64, t, mr, src_bits);
        } else {
            a_.movzx(32, t, mr, src_bits);
        }
    } else {
        const auto mm = gmem(m.g);
        if (src_bits == 32) {
            if (sign) a_.movsx(64, t, mm, 32);
            else a_.mov(32, t, mm);
        } else if (sign) {
            a_.movsx(64, t, mm, src_bits);
        } else {
            a_.movzx(32, t, mm, src_bits);
        }
    }
    Val r;
    r.k = Val::K::reg;
    r.r = t;
    return r;
}

RegionEmitter::Val RegionEmitter::shl_val(const Val& vv, unsigned amount, unsigned bits) {
    if (amount == 0 || vv.is_zero()) return vv;
    const auto v = resolve(vv);
    const auto t = alloc();
    Gp src = v.r;
    if (!v.is_reg()) {
        load(64, t, v);
        src = t;
    }
    shift_imm(Shift::shl, bits, t, src, amount);
    Val r;
    r.k = Val::K::reg;
    r.r = t;
    return r;
}

// d = n + (m << scale) (scale <= 3); flag-free when the flags must survive.
void RegionEmitter::add_value(unsigned bits, Gp d, const Val& n0, const Val& m0, unsigned scale) {
    if (m0.is_zero()) {
        load(bits, d, n0);
        return;
    }
    // Cached sources count as registers: lea d, [n + m] instead of mov + add.
    const auto n = resolve(n0), m = resolve(m0);
    if (n.is_zero()) {
        if (scale == 0) {
            load(bits, d, m);
            return;
        }
        const auto mr = in_reg(m);
        if (scale == 1) a_.lea(bits, d, ptr(mr, mr, 1));
        else a_.lea(bits, d, x64::ptr_index(mr, 1u << scale));
        return;
    }
    if (scale == 0 && !keep_flags() &&
        (!n.is_reg() || !m.is_reg() || n.r == d || m.r == d)) {   // two-operand form; lea otherwise
        binop(Alu::add, bits, d, n, m, true);
        return;
    }
    const auto use_ctx_mem = [&](unsigned g) {
        return g < 31 && !pinned(g) && cached_gpr(g) == Gp::none &&
               (!may_cache() || !gpr_read_soon(g) || (free_gpr_ & ~gc_.mask) == 0);
    };
    if (n.is_mem() && !(m.is_reg() && m.r == d) && use_ctx_mem(n.g)) {
        const auto mr = in_reg(m);
        load(64, d, n);
        a_.lea(bits, d, ptr(d, mr, 1u << scale));
        return;
    }
    if (scale == 0 && m.is_mem() && !(n.is_reg() && n.r == d) && use_ctx_mem(m.g)) {
        const auto nr = in_reg(n);
        load(64, d, m);
        a_.lea(bits, d, ptr(nr, d, 1));
        return;
    }
    const auto nr = in_reg(n);
    const auto mr = in_reg(m);
    a_.lea(bits, d, ptr(nr, mr, 1u << scale));
}

// d = n - m; flag-free (n + ~m + 1) when the flags must survive.
void RegionEmitter::sub_value(unsigned bits, Gp d, const Val& n, const Val& m, bool m_is_temp) {
    if (m.is_zero()) {
        load(bits, d, n);
        return;
    }
    const Gp nr_cur = n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none);
    if (!keep_flags()) {
        // d = n - d (d != n): `neg d; add d, n` (2 insns, 0 scratch regs vs
        // `mov t, n; sub t, d; mov d, t`).
        const Gp mr_cur = m.is_reg() ? m.r : (m.is_mem() ? cached_gpr(m.g) : Gp::none);
        if (mr_cur == d && nr_cur != d && !n.is_zero() && bool_reader_ < 0) {
            prepare_clobber();
            a_.neg(bits, d);
            alu(Alu::add, bits, d, resolve(n));
            return;
        }
        binop(Alu::sub, bits, d, n, m, false);
        return;
    }
    // Compute ~m directly in d when d does not alias n (saves a scratch
    // register, and a mov when d already holds m).
    Gp t;
    if (m_is_temp) {
        t = m.r;
    } else if (nr_cur != d) {
        const Gp mr = m.is_reg() ? m.r : (m.is_mem() ? cached_gpr(m.g) : Gp::none);
        if (mr != d) load(bits, d, m);
        t = d;
    } else {
        t = copy_of(m);
    }
    a_.not_(bits, t);
    if (n.is_zero()) {
        a_.lea(bits, d, ptr(t, 1));
    } else {
        const auto nr = in_reg(resolve(n));
        a_.lea(bits, d, ptr(nr, t, 1, 1));
    }
}

void RegionEmitter::compare(unsigned bits, const Val& n, const Val& m) {
    if (n.is_zero()) {
        const auto t = alloc();
        zero(t);
        alu(Alu::cmp, bits, t, m);
        return;
    }
    if (n.is_reg()) {
        if (m.is_zero()) a_.test(bits, n.r, n.r);
        else alu(Alu::cmp, bits, n.r, m);
        return;
    }
    if (const auto h = cached_gpr(n.g); h != Gp::none) {
        if (m.is_zero()) a_.test(bits, h, h);
        else alu(Alu::cmp, bits, h, m);
        return;
    }
    if (m.is_reg()) a_.alu(Alu::cmp, bits, gmem(n.g), m.r);
    else if (m.is_zero()) a_.cmp(bits, gmem(n.g), 0);
    else a_.alu(Alu::cmp, bits, gmem(n.g), in_reg(m));
}

void RegionEmitter::alu_imm(Alu op, unsigned bits, Gp d, std::uint64_t imm) {
    if (fits_imm32(imm, bits)) {
        a_.alu(op, bits, d, static_cast<std::int32_t>(static_cast<std::uint32_t>(imm)));
        return;
    }
    const auto t = alloc();
    mov_literal(t, imm);
    a_.alu(op, bits, d, t);
}

// d = sign/zero-extended n[lsb + len - 1 : lsb].
void RegionEmitter::field_extract(unsigned bits, Gp d, Gp n, unsigned lsb, unsigned len, bool sign) {
    if (lsb == 0) {
        if (len >= bits) {
            if (d != n || bits == 32) a_.mov(bits, d, n);
            return;
        }
        if (len == 8 || len == 16) {
            if (sign) a_.movsx(bits, d, n, len);
            else a_.movzx(32, d, n, len);
            return;
        }
        if (len == 32) {
            if (sign) a_.movsx(64, d, n, 32);
            else a_.mov(32, d, n);
            return;
        }
    }
    const bool bmi2 = cpu_features().bmi2 && isel_on(isel_no_srcreg);
    if (lsb + len == bits && !(keep_flags() && bmi2 && (len == 8 || len == 16 || len == 32))) {
        shift_imm(sign ? Shift::sar : Shift::shr, bits, d, n, lsb);
        return;
    }
    // SBFX Xd, Xn, #lsb, #(32 - lsb) (e.g. V8 SmiUntag SBFX xD, xN, #1, #31):
    // sign-extend low 32 bits then arithmetic-shift right (2 insns instead of 3,
    // or 3 flag-free insns with BMI2 sarx instead of 4).
    if (sign && bits == 64 && lsb > 0 && lsb + len == 32) {
        if (!keep_flags()) {
            prepare_clobber();
            a_.movsx(64, d, n, 32);
            a_.sar(64, d, static_cast<std::uint8_t>(lsb));
            return;
        }
        if (cpu_features().bmi2) {
            const auto c = alloc();
            a_.movsx(64, d, n, 32);
            a_.mov_imm(c, lsb);
            a_.sarx(64, d, d, c);
            return;
        }
    }
    if (bmi2 && (len == 8 || len == 16 || len == 32)) {
        // Rotate the field to the bottom (copying n), then extend it: two
        // flag-free instructions.
        a_.rorx(bits, d, n, static_cast<std::uint8_t>(lsb));
        if (len == 32) {
            if (sign) a_.movsx(64, d, d, 32);
            else a_.mov(32, d, d);
        } else if (sign) {
            a_.movsx(bits, d, d, len);
        } else {
            a_.movzx(32, d, d, len);
        }
        return;
    }
    if (bmi2 && !sign && len <= 31 && !keep_flags() && d != n) {
        prepare_clobber();
        if (lsb == 0) a_.mov(32, d, n);
        else a_.rorx(bits, d, n, static_cast<std::uint8_t>(lsb));   // copy + move the field down
        a_.and_(32, d, static_cast<std::int32_t>(ones(len)));
        return;
    }
    if (!sign && len <= 31 && !keep_flags()) {
        shift_imm(Shift::shr, bits, d, n, lsb);
        a_.and_(32, d, static_cast<std::int32_t>(ones(len)));
        return;
    }
    const unsigned left = bits - lsb - len, right = bits - len;
    if (keep_flags() && cpu_features().bmi2) {
        const auto c = alloc();
        if (left == 1) {
            a_.lea(bits, d, ptr(n, n, 1));
        } else {
            a_.mov_imm(c, left);
            a_.shlx(bits, d, n, c);
        }
        a_.mov_imm(c, right);
        if (sign) a_.sarx(bits, d, d, c);
        else a_.shrx(bits, d, d, c);
        return;
    }
    prepare_clobber();
    if (d != n) a_.mov(bits, d, n);
    if (left) a_.shl(bits, d, static_cast<std::uint8_t>(left));
    a_.shift(sign ? Shift::sar : Shift::shr, bits, d, static_cast<std::uint8_t>(right));
}

// d = extend(n[len - 1 : 0]) << pos.
void RegionEmitter::field_insert_zero(unsigned bits, Gp d, Gp n, unsigned pos, unsigned len, bool sign) {
    if (pos + len >= bits) {
        shift_imm(Shift::shl, bits, d, n, pos);
        return;
    }
    if (pos == 0) {
        field_extract(bits, d, n, 0, len, sign);
        return;
    }
    if (len == 8 || len == 16 || len == 32) {
        field_extract(bits, d, n, 0, len, sign);
        shift_imm(Shift::shl, bits, d, d, pos);
        return;
    }
    if (!sign && pos + len <= 31 && !keep_flags() && d != n && cpu_features().bmi2 && isel_on(isel_no_srcreg)) {
        prepare_clobber();
        a_.rorx(bits, d, n, static_cast<std::uint8_t>(bits - pos));   // copy + move the field up
        a_.and_(32, d, static_cast<std::int32_t>(ones(len) << pos));
        return;
    }
    const unsigned left = bits - len, right = bits - len - pos;
    if (keep_flags() && cpu_features().bmi2) {
        const auto c = alloc();
        if (left == 1) {
            a_.lea(bits, d, ptr(n, n, 1));
        } else {
            a_.mov_imm(c, left);
            a_.shlx(bits, d, n, c);
        }
        a_.mov_imm(c, right);
        if (sign) a_.sarx(bits, d, d, c);
        else a_.shrx(bits, d, d, c);
        return;
    }
    prepare_clobber();
    if (d != n) a_.mov(bits, d, n);
    a_.shl(bits, d, static_cast<std::uint8_t>(left));
    a_.shift(sign ? Shift::sar : Shift::shr, bits, d, static_cast<std::uint8_t>(right));
}

// ---- data processing (immediate) ----------------------------------------------

// Emit a pinned CMP immediately before its branch. ANDS/BICS still write
// their result in place, but TEST can reproduce all four flags from it.
// Intervening work may use EFLAGS freely, including non-flag-setting MUL.
bool RegionEmitter::delay_compare(const Inst& d) {
    if (!d.s || !plan_.optimize || bool_reader_ >= 0 || flags_saved_ || !isel_on(isel_no_fold))
        return false;
    const bool cmp = d.kind == Kind::add_sub_imm;
    if (cmp ? (!d.op || d.rd != 31) : d.rd == 31) return false;
    const auto source = cmp ? d.rn : d.rd;
    if (!pinned(source)) return false;
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    for (auto i = index_ + 1; i < n && i <= index_ + 16; ++i) {
        const auto& p = plan_.insts[i];
        if (p.leader || p.entry || p.pc != pc_ + 4ull * (i - index_) || p.conservative_writes ||
            lent_at(i) != lent_) break;
        if (p.inst.kind == Kind::branch_cond && p.flow == Flow::cond && i > index_ + 1) {
            delayed_cmp_ = &d;
            flags_ = FlagsState::ctx; // previous NZCV is dead
            return true;
        }
        if (p.flow != Flow::normal || p.may_fault || p.writes_flags || p.reads_flags ||
            p.inline_call || (p.writes & (1u << source))) break;
    }
    return false;
}

void RegionEmitter::finish_compare() {
    if (!delayed_cmp_) return;
    if (delayed_cmp_->kind == Kind::add_sub_imm) {
        e_add_sub_imm(*delayed_cmp_);
    } else {
        const auto result = pin(delayed_cmp_->rd);
        a_.test(delayed_cmp_->sf ? 64 : 32, result, result);
        set_flags(FlagsProducer::logic);
    }
    delayed_cmp_ = nullptr;
}

// True when `index` feeds an adjacent CBZ/CBNZ (matching `bits`) or sign-bit
// TBZ/TBNZ (`bit == bits - 1`) on `rd`, either directly or across a single plain
// non-writeback STR/STP (which forwards host EFLAGS without clobbering them).
bool next_branch_match(const Plan& plan, std::int32_t index, std::uint64_t pc, unsigned rd, unsigned bits,
                       bool& is_sign_tbz) {
    is_sign_tbz = false;
    const auto n_inst = static_cast<std::int32_t>(plan.insts.size());
    const auto check = [&](std::int32_t idx) -> bool {
        if (idx >= n_inst) return false;
        const auto& p = plan.insts[static_cast<std::size_t>(idx)];
        if (p.leader || p.pc != pc + 4ull * static_cast<unsigned>(idx - index)) return false;
        if (p.inst.kind == Kind::compare_branch && p.inst.rd == rd && (p.inst.sf ? 64u : 32u) == bits) {
            is_sign_tbz = false;
            return true;
        }
        if (p.inst.kind == Kind::test_branch && p.inst.rd == rd && p.inst.amount + 1u == bits) {
            is_sign_tbz = true;
            return true;
        }
        return false;
    };
    if (check(index + 1)) return true;
    if (index + 2 < n_inst) {
        const auto& p1 = plan.insts[static_cast<std::size_t>(index) + 1];
        const auto& s1 = p1.inst;
        const bool plain_str =
            !p1.leader && p1.pc == pc + 4 && p1.flow == Flow::normal &&
            ((s1.kind == Kind::load_store && s1.mem == MemOp::store &&
              (s1.mode == AddrMode::offset || s1.mode == AddrMode::reg) && s1.rd < 31) ||
             (s1.kind == Kind::load_store_pair && s1.mem == MemOp::store &&
              s1.mode == AddrMode::offset && s1.rd < 31 && s1.ra < 31));
        if (plain_str && check(index + 2)) return true;
    }
    return false;
}

void RegionEmitter::e_add_sub_imm(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const bool sub = d.op != 0;
    const auto imm = static_cast<std::int32_t>(d.imm);
    const auto n = val(d.rn, true);
    const auto already_z32 = [&](unsigned g) {
        return g < 31 && isel_on(isel_no_zext) &&
               ((ext_facts(plan_, index_, g) & ext_zero32) || zero_extended(index_, g, 32));
    };
    const auto can_direct_ctx = [&](unsigned g, bool need_clean_slot) {
        if (g >= 31 || pinned(g) || family_mode_ || !cur_ || !isel_on(isel_no_srcreg)) return false;
        if (galias_host_[g] >= 0 || (branch_alias_pin_ != Gp::none && branch_alias_guest_ == g)) return false;
        const auto h = gc_.host[g];
        if (h >= 0) {
            const auto uh = static_cast<unsigned>(h);
            if (galias_of_[uh] != 0 || !is_free(x64::gp(uh))) return false;
            if (need_clean_slot && ((gc_.dirty >> uh) & 1u) != 0) return false;
        }
        if (!direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, g,
                                (free_gpr_ & ~gc_.dirty) == 0))
            return false;
        return merge_host(g, false) < 0;
    };
    if (!d.s) {
        if (imm == 0) {
            if (d.rd == d.rn && (d.sf || already_z32(d.rd))) return;
            if (d.rd < 31 && (d.sf || (d.rn < 31 && already_z32(d.rn))) && can_direct_ctx(d.rd, false)) {
                const Gp nr = n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none);
                if (nr != Gp::none) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.mov(64, gmem(d.rd), nr);
                    return;
                }
            }
            load(bits, dst(d.rd, true), n);
            return;
        }
        // In-place ADD/SUB #imm directly on GuestContext::x[rd] when unpinned,
        // uncached/clean, not read soon, and flags need not survive (1 insn, 0 GPRs).
        if (d.rd < 31 && d.rd == d.rn && !keep_flags() && bool_reader_ < 0 && (d.sf || already_z32(d.rd)) &&
            ((imm >= -128 && imm <= 127) || imm == 128 || safe_mem_imm32(imm, true)) && can_direct_ctx(d.rd, true)) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            if (imm == 1) emit_inc_dec_mem(a_, bits, gmem(d.rd), sub);
            else if (!sub && imm == 128) a_.alu(Alu::sub, bits, gmem(d.rd), -128);
            else a_.alu(sub ? Alu::sub : Alu::add, bits, gmem(d.rd), imm);
            if (is_host(flags_)) flags_ = FlagsState::ctx;
            if (!flags_saved_) {
                zf_inst_ = index_;
                bool is_sign_tbz = false;
                if (next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) && is_sign_tbz)
                    logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            return;
        }
        // Non-flag ADD/SUB #imm feeding CBZ/CBNZ or sign-bit TBZ/TBNZ directly
        // or across a plain non-writeback store (e.g. CPython Py_DECREF and
        // `sub w, w, #1; tbnz w, #31`): emit x86 INC/DEC/ADD/SUB when in-place
        // (or loading from memory) so host ZF/SF drives the branch without TEST.
        if (isel_on(isel_no_fold) && !flags_saved_ && bool_reader_ < 0 && d.rd < 31 && cur_->flow == Flow::normal &&
            (!keep_flags() || !flags_read_after())) {
            bool is_sign_tbz = false;
            if (next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz)) {
                Gp t = d.rn < 31 && d.rd != d.rn ? handoff_dead_src(d.rd, d.rn) : Gp::none;
                const bool handed = t != Gp::none;
                const bool in_place_or_mem =
                    handed || d.rd == d.rn || (!n.is_reg() && cached_gpr(n.g) == Gp::none);
                if (in_place_or_mem) {
                    if (keep_flags()) materialize(true);
                    if (!handed) t = dst(d.rd, true);
                    const Gp nr = handed ? t : (n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none));
                    if (nr != t) load(bits, t, n);
                    emit_delta(a_, bits, t, sub ? -imm : imm);
                    if (is_host(flags_)) flags_ = FlagsState::ctx;
                    zf_inst_ = index_;
                    if (is_sign_tbz) logic_flags_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                    return;
                }
            }
        }
        const auto t = dst(d.rd, true);
        const auto nv = resolve(n);   // a cached source needs no copy
        Gp nr = nv.r;
        if (!nv.is_reg()) {
            if (nv.is_mem() && may_cache() && std::popcount(free_gpr_) >= 2 && gpr_read_soon(nv.g)) {
                nr = read_unpinned(nv.g);
            } else {
                load(64, t, nv);
                nr = t;
            }
        }
        // INC/DEC save the immediate byte. SUB -128 avoids a disp32, and
        // ALU operations on r12 avoid the SIB byte required by LEA.
        if (t == nr && !keep_flags() && bool_reader_ < 0 && !family_mode_ &&
            (imm == 1 || (!sub && imm == 128) || (x64::id(t) & 7u) == 4u)) {
            emit_delta(a_, bits, t, sub ? -imm : imm);
            if (is_host(flags_)) flags_ = FlagsState::ctx;
            return;
        }
        a_.lea(bits, t, ptr(nr, sub ? -imm : imm));
        return;
    }
    // CMP #imm; CMN #imm (imm != 0) is CMP #-imm: same result, N Z V, and
    // C = carry of n + imm = !borrow of n - (-imm) -- the sub producer.
    const bool cmn_as_cmp = d.rd == 31 && !sub && imm != 0 && isel_on(isel_no_srcreg);
    if (d.rd == 31 && (sub || cmn_as_cmp)) {
        const auto k = sub ? imm : -imm;
        const Gp h = n.is_mem() ? cached_gpr(n.g) : n.r;
        if (h == Gp::none) a_.cmp(bits, gmem(n.g), k);
        else if (k == 0) a_.test(bits, h, h);  // same SF/ZF, both CF and OF clear
        else a_.cmp(bits, h, k);
        set_flags(FlagsProducer::sub);
        return;
    } else {
        // In-place ADDS/SUBS #imm directly on GuestContext::x[rd] (1 insn, 0 GPRs).
        if (d.rd < 31 && d.rd == d.rn && (d.sf || already_z32(d.rd)) &&
            ((imm >= -128 && imm <= 127) || safe_mem_imm32(imm, true)) && can_direct_ctx(d.rd, true)) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            a_.alu(sub ? Alu::sub : Alu::add, bits, gmem(d.rd), imm);
            if (!flags_saved_) {
                zf_inst_ = index_;
                bool is_sign_tbz = false;
                if (bool_reader_ < 0 && next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) &&
                    is_sign_tbz)
                    logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            set_flags(sub ? FlagsProducer::sub : FlagsProducer::add);
            return;
        }
        Gp t = d.rd < 31 && d.rd != d.rn ? handoff_dead_src(d.rd, d.rn) : Gp::none;
        const bool handed = t != Gp::none;
        if (!handed) t = d.rd == 31 ? alloc() : dst(d.rd);
        const Gp nr = handed ? t : (n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none));
        if (nr != t) load(bits, t, n);
        if (sub) a_.sub(bits, t, imm);
        else a_.add(bits, t, imm);
        if (d.rd != 31 && !flags_saved_) {
            zf_inst_ = index_;
            bool is_sign_tbz = false;
            if (bool_reader_ < 0 && next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) &&
                is_sign_tbz)
                logic_flags_inst_ = index_;
            zf_guest_ = static_cast<std::uint8_t>(d.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
        }
    }
    set_flags(sub ? FlagsProducer::sub : FlagsProducer::add);
}

// A common interpreter dispatch joins an initial opcode constant and a
// byte load from the loop. A narrowing mask there can be redundant even
// when the defining load isn't in this block.
bool RegionEmitter::already_narrow(unsigned g, unsigned bits) const {
    if (g >= 31 || !plan_.optimize || !isel_on(isel_no_zext)) return false;
    const auto scan = [&](int j, int* join) {
        for (int n = 0; j >= 0 && n < kScanBack; --j, ++n) {
            const auto& p = plan_.insts[j];
            if (p.conservative_writes || (p.flow != Flow::normal && p.flow != Flow::jump && p.flow != Flow::cond))
                return false;
            if ((p.writes >> g) & 1u) {
                const auto& i = p.inst;
                if (i.rd != g) return false;
                if (i.kind == Kind::move_wide && i.op == 2)
                    return ((static_cast<std::uint64_t>(i.imm) & 0xffffu) << i.amount) <= ones(bits);
                return i.kind == Kind::load_store && i.mem == MemOp::load && (8u << i.size) <= bits &&
                       (i.rn != g || (i.mode != AddrMode::post && i.mode != AddrMode::pre));
            }
            if (p.leader) {
                if (join) *join = j;   // no local definition
                break;
            }
        }
        return false;
    };
    int start = cur_->leader ? index_ : -1;
    if (start < 0 && scan(index_ - 1, &start)) return true;
    // Reuse the full predecessor list prepared for upper-lane facts.
    // External entries can arrive with any value, even at a loop header.
    if (start < 0 || !plan_.vzero_join || static_cast<std::size_t>(start) >= s_.vz_pred_head.size() ||
        plan_.insts[static_cast<std::size_t>(start)].entry || s_.vz_pred_head[static_cast<std::size_t>(start)] < 0)
        return false;
    for (auto e = s_.vz_pred_head[start]; e >= 0; e = s_.vz_pred_next[e])
        if (!scan(s_.vz_pred_from[e], nullptr)) return false;
    return true;
}

void RegionEmitter::e_logic_imm(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const auto imm = static_cast<std::uint64_t>(d.imm) & ones(bits);
    const auto n = val(d.rn);
    static constexpr Alu ops[4] = {Alu::and_, Alu::or_, Alu::xor_, Alu::and_};
    const auto already_z32 = [&](unsigned g) {
        return g < 31 && isel_on(isel_no_zext) &&
               ((ext_facts(plan_, index_, g) & ext_zero32) || zero_extended(index_, g, 32));
    };
    const auto can_direct_ctx = [&](unsigned g, bool need_clean_slot) {
        if (g >= 31 || pinned(g) || family_mode_ || !cur_ || !isel_on(isel_no_srcreg)) return false;
        if (galias_host_[g] >= 0 || (branch_alias_pin_ != Gp::none && branch_alias_guest_ == g)) return false;
        const auto h = gc_.host[g];
        if (h >= 0) {
            const auto uh = static_cast<unsigned>(h);
            if (galias_of_[uh] != 0 || !is_free(x64::gp(uh))) return false;
            if (need_clean_slot && ((gc_.dirty >> uh) & 1u) != 0) return false;
        }
        if (!direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, g,
                                (free_gpr_ & ~gc_.dirty) == 0))
            return false;
        return merge_host(g, false) < 0;
    };
    if (d.op == 3) {   // ANDS / TST
        if (d.rd == 31) {
            const bool mem = n.is_mem() && cached_gpr(n.g) == Gp::none;
            // Delayed TST is emitted at its B.cond. Its live-out describes flags
            // *after* the branch, which may itself read N. A byte TEST sets N
            // correctly only if bit 7 is clear or is the guest sign bit.
            const auto byte = static_cast<unsigned>(std::countr_zero(imm)) / 8;
            const auto shift = byte * 8;
            const bool byte_test = imm && (imm >> shift) <= 0xff &&
                                   ((imm >> shift) < 0x80 || shift + 8 == bits);
            if (byte_test && (mem || !byte)) {
                if (mem) {
                    auto slot = gmem(n.g);
                    slot.disp += static_cast<std::int32_t>(byte);
                    a_.test(8, slot, static_cast<std::int32_t>(imm >> shift));
                } else {
                    a_.test(8, in_reg(n), static_cast<std::int32_t>(imm));
                }
            } else if (fits_imm32(imm, bits)) {
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(imm));
                const unsigned width = imm < 0x80000000ULL ? 32u : bits;
                if (mem && safe_mem_imm32(i32, true)) a_.test(width, gmem(n.g), i32);
                else a_.test(width, in_reg(n), i32);
            } else {
                const auto t = alloc();
                mov_literal(t, imm);
                if (mem && (!may_cache() || !gpr_read_soon(n.g) || (free_gpr_ & ~gc_.mask) == 0))
                    a_.emit_rm(0, bits == 64, {0x85}, x64::id(t), gmem(n.g));
                else a_.test(bits, in_reg(n), t);
            }
        } else {
            if (d.rd < 31 && d.rd == d.rn && (d.sf || already_z32(d.rd)) && fits_imm32(imm, bits)) {
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(imm));
                if (((i32 >= -128 && i32 <= 127) || safe_mem_imm32(i32, true)) && can_direct_ctx(d.rd, true)) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.alu(Alu::and_, bits, gmem(d.rd), i32);
                    if (!flags_saved_) {
                        zf_inst_ = index_;
                        logic_flags_inst_ = index_;
                        zf_guest_ = static_cast<std::uint8_t>(d.rd);
                        zf_bits_ = static_cast<std::uint8_t>(bits);
                    }
                    set_flags(FlagsProducer::logic);
                    return;
                }
            }
            Gp t = d.rd != d.rn ? handoff_dead_src(d.rd, d.rn) : Gp::none;
            const bool handed = t != Gp::none;
            if (!handed) t = dst(d.rd);
            const Gp nr = handed ? t : (n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none));
            const bool narrow32 = d.sf && imm <= 0x7fffffffULL;
            const unsigned op_bits = narrow32 ? 32u : bits;
            if (nr != t) load(op_bits, t, n);
            alu_imm(Alu::and_, op_bits, t, imm);
            if (!flags_saved_) {
                zf_inst_ = index_;
                logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
        }
        set_flags(FlagsProducer::logic);
        return;
    }
    if (n.is_zero()) {
        const std::uint64_t kval = d.op == 0 ? 0ULL : imm;
        const bool ok64 = d.sf ? fits_imm32(kval, 64) : (kval <= 0x7fffffffULL);
        const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
        if (ok64 && safe_mem_imm32(i32, true) && can_direct_ctx(d.rd, false)) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            a_.mov(64, gmem(d.rd), i32);
            return;
        }
        const auto t = dst(d.rd, true);
        if (d.op == 0) zero(t);
        else mov_literal(t, imm);
        return;
    }
    if (d.op == 0) {
        if (imm == 0xff || imm == 0xffff) {
            const unsigned width = imm == 0xff ? 8 : 16;
            if (d.rd == d.rn && already_narrow(d.rn, width)) return;
            const auto t = dst(d.rd, true);
            const Gp h = n.is_reg() ? n.r : cached_gpr(n.g);
            if (h != Gp::none) a_.movzx(32, t, h, width);
            else a_.movzx(32, t, gmem(n.g), width);
            return;
        }
        if (imm == 0xffffffffULL) {
            if (d.rd == d.rn && already_z32(d.rd)) return;
            load(32, dst(d.rd, true), n);
            return;
        }
    }
    // In-place AND/ORR/EOR #imm directly on GuestContext::x[rd] (1 insn, 0 GPRs).
    if (d.rd < 31 && d.rd == d.rn && !keep_flags() && bool_reader_ < 0 && (d.sf || already_z32(d.rd)) &&
        can_direct_ctx(d.rd, true)) {
        // Single-byte ORR/EOR directly on `[r15 + x_disp(rd) + b]` (5B vs 8B/14B):
        // handles both 0x80..0xff/0x100..0xff00 and 64-bit high-byte bit sets/toggles.
        if ((d.op == 1 || d.op == 2) && imm != 0) {
            const unsigned b = static_cast<unsigned>(std::countr_zero(imm)) / 8u;
            const bool single_byte = (imm & ~(0xffULL << (b * 8u))) == 0;
            bool is_sign_tbz = false;
            if (single_byte && (b > 0 || imm >= 0x80ULL) &&
                !next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz)) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                auto m = gmem(d.rd);
                m.disp += static_cast<std::int32_t>(b);
                a_.alu(ops[d.op], 8, m, static_cast<std::int32_t>(static_cast<std::int8_t>(imm >> (b * 8u))));
                if (is_host(flags_)) flags_ = FlagsState::ctx;
                return;
            }
        }
        if (fits_imm32(imm, bits)) {
            const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(imm));
            if ((i32 >= -128 && i32 <= 127) || safe_mem_imm32(i32, true)) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                a_.alu(ops[d.op], bits, gmem(d.rd), i32);
                if (is_host(flags_)) flags_ = FlagsState::ctx;
                if (!flags_saved_) {
                    zf_inst_ = index_;
                    logic_flags_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
                return;
            }
        }
    }
    prepare_clobber();
    Gp t = d.rd < 31 && d.rd != d.rn ? handoff_dead_src(d.rd, d.rn) : Gp::none;
    const bool handed = t != Gp::none;
    if (!handed) t = dst(d.rd, true);
    const Gp nr = handed ? t : (n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none));
    // Distinct-dest AND with 0x80..0xfe or 0xff80..0xfffe: `movzx t32, src8/16;
    // and t32, int8_t(imm)` is 2 bytes shorter than `mov t32, src32; and t32, imm32`.
    if (d.op == 0 && nr != t && ((imm >= 0x80ULL && imm <= 0xfeULL) || (imm >= 0xff80ULL && imm <= 0xfffeULL))) {
        const unsigned mw = imm <= 0xfeULL ? 8u : 16u;
        if (nr != Gp::none) a_.movzx(32, t, nr, mw);
        else a_.movzx(32, t, gmem(n.g), mw);
        a_.alu(Alu::and_, 32, t, static_cast<std::int32_t>(static_cast<std::int8_t>(imm & 0xffu)));
        if (d.rd != 31 && !flags_saved_) {
            zf_inst_ = index_;
            logic_flags_inst_ = index_;
            zf_guest_ = static_cast<std::uint8_t>(d.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
        }
        return;
    }
    // A word ALU op clears the high half. Only reuse its SF as the X
    // result's sign when the mask and operation prove bit 31 is clear.
    const bool narrow32 = d.sf && imm <= 0xffffffffULL &&
                          (d.op == 0 || (d.rn < 31 && already_z32(d.rn)));
    const unsigned op_bits = narrow32 ? 32u : bits;
    if (nr != t) load(op_bits, t, n);
    alu_imm(ops[d.op], op_bits, t, imm);
    if (d.rd != 31 && !flags_saved_) {
        zf_inst_ = index_;
        if (!narrow32 || (d.op == 0 && imm <= 0x7fffffffULL)) logic_flags_inst_ = index_;
        zf_guest_ = static_cast<std::uint8_t>(d.rd);
        zf_bits_ = static_cast<std::uint8_t>(bits);
    }
}

unsigned RegionEmitter::e_move_wide(const PlanInst& pi) {
    const auto& d = pi.inst;
    const unsigned bits = d.sf ? 64 : 32;
    const unsigned shift = d.amount;
    if (d.op == 3) {   // MOVK
        const auto imm16 = static_cast<std::uint16_t>(d.imm);
        if (d.rd == 31) return 1;
        // MOVK of a register holding a known constant (MOVZ/MOVN earlier in
        // the block, not adjacent): the whole new constant in one mov.
        if (std::uint64_t prev = 0; isel_on(isel_no_movk) && known_constant(plan_, index_, d.rd, prev)) {
            const auto value = ((prev & ~(0xffffULL << shift)) | (static_cast<std::uint64_t>(imm16) << shift)) & ones(bits);
            const bool ok64 = d.sf ? fits_imm32(value, 64) : (value <= 0x7fffffffULL);
            const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(value));
            if (ok64 && safe_mem_imm32(i32, true) && !pinned(d.rd) && !family_mode_ && cur_ && isel_on(isel_no_srcreg) &&
                galias_host_[d.rd] < 0 && !(branch_alias_pin_ != Gp::none && branch_alias_guest_ == d.rd) &&
                (gc_.host[d.rd] < 0 ||
                 (galias_of_[static_cast<unsigned>(gc_.host[d.rd])] == 0 &&
                  is_free(x64::gp(static_cast<unsigned>(gc_.host[d.rd]))))) &&
                direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, d.rd,
                                   (free_gpr_ & ~gc_.dirty) == 0) &&
                merge_host(d.rd, false) < 0) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                a_.mov(64, gmem(d.rd), i32);
                return 1;
            }
            const auto t = dst(d.rd);
            if (value == 0) zero(t);
            else mov_literal(t, value);
            return 1;
        }
        note_write(d.rd);
        if (!pinned(d.rd)) {
            if (gc_.host[d.rd] >= 0) evict_gpr(static_cast<unsigned>(gc_.host[d.rd]));   // slot changes in place
            a_.mov(16, ptr(Gp::r15, x_disp(d.rd) + static_cast<std::int32_t>(shift / 8)), imm16);
            if (!d.sf) a_.mov(32, ptr(Gp::r15, x_disp(d.rd) + 4), 0);
            return 1;
        }
        const auto r = pin(d.rd);
        if (shift == 0) {
            mov16_imm(a_, r, imm16);
            if (!d.sf) a_.mov(32, r, r);
            return 1;
        }
        if (cpu_features().bmi2) {
            a_.rorx(bits, r, r, static_cast<std::uint8_t>(shift));
            mov16_imm(a_, r, imm16);
            a_.rorx(bits, r, r, static_cast<std::uint8_t>(bits - shift));
            return 1;
        }
        prepare_clobber();
        const auto t = alloc();
        mov_literal(t, ~(0xffffULL << shift) & ones(bits));
        a_.and_(bits, r, t);
        mov_literal(t, static_cast<std::uint64_t>(imm16) << shift);
        a_.or_(bits, r, t);
        return 1;
    }
    std::uint64_t value = static_cast<std::uint64_t>(d.imm) << shift;
    if (d.op == 0) value = ~value;
    value &= ones(bits);
    // Fuse the MOVKs that complete the constant.
    unsigned consumed = 1;
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    for (auto j = index_ + 1; j < n; ++j) {
        const auto& pj = plan_.insts[j];
        if (pj.leader || pj.pc != pi.pc + 4ull * consumed || pj.inst.kind != Kind::move_wide || pj.inst.op != 3 ||
            pj.inst.rd != d.rd || pj.inst.sf != d.sf)
            break;
        const unsigned s = pj.inst.amount;
        value = (value & ~(0xffffULL << s)) | (static_cast<std::uint64_t>(pj.inst.imm) << s);
        ++consumed;
    }
    if (d.rd == 31) return consumed;
    // Fuse a dead-temp constant chain (MOVZ/MOVN [+ MOVK...]) directly into
    // an immediately following CMP, non-flag ADD/SUB, or disp8 STR.
    const auto next_idx = index_ + static_cast<std::int32_t>(consumed);
    if (isel_on(isel_no_fold) && consumed <= 3 && next_idx < n) {
        const auto& pb = plan_.insts[static_cast<std::size_t>(next_idx)];
        const auto& c = pb.inst;
        if (!pb.leader && pb.pc == pi.pc + 4ull * consumed && pb.flow == Flow::normal) {
            // MOVZ/MOVN[+MOVK] Xt, #imm; CMP/CMN Xn, Xt (Xt dead after) -> cmp Xn, imm32/-imm32.
            if (c.kind == Kind::add_sub_shift && c.s && c.rd == 31 && c.amount == 0 &&
                ((c.op == 1 && c.rm == d.rd && c.rn != d.rd && c.rn < 31) ||
                 (c.op == 0 && ((c.rm == d.rd && c.rn != d.rd && c.rn < 31) ||
                                (c.rn == d.rd && c.rm != d.rd && c.rm < 31)))) &&
                bool_reader_ < 0 && !flags_saved_) {
                const unsigned cbits = c.sf ? 64 : 32;
                const auto kval = value & ones(cbits);
                if (fits_imm32(kval, cbits) && gpr_dead_after(next_idx, d.rd)) {
                    const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
                    const bool ok = c.op == 1 || (i32 != 0 && i32 != INT32_MIN && isel_on(isel_no_srcreg));
                    if (ok) {
                        const auto k = c.op == 1 ? i32 : -i32;
                        const unsigned base_g = c.rm == d.rd ? c.rn : c.rm;
                        const auto nv = val(base_g);
                        const Gp h = nv.is_mem() ? cached_gpr(nv.g) : nv.r;
                        if (h == Gp::none) a_.cmp(cbits, gmem(nv.g), k);
                        else if (k == 0) a_.test(cbits, h, h);
                        else a_.cmp(cbits, h, k);
                        set_flags(FlagsProducer::sub);
                        return consumed + 1;
                    }
                }
            }
            // MOVZ/MOVN[+MOVK] Xt, #imm; ADD/SUB Xd, Xn, Xt (or ADD Xd, Xt, Xm) -> lea.
            if (c.kind == Kind::add_sub_shift && !c.s && c.amount == 0 &&
                ((c.rm == d.rd && c.rn != d.rd) || (!c.op && c.rn == d.rd && c.rm != d.rd)) &&
                (c.rd == d.rd || gpr_dead_after(next_idx, d.rd))) {
                const unsigned cbits = c.sf ? 64 : 32;
                const auto kval = value & ones(cbits);
                const auto eff = (c.op ? (0ULL - kval) : kval) & ones(cbits);
                if (fits_imm32(eff, cbits)) {
                    const unsigned base_g = c.rm == d.rd ? c.rn : c.rm;
                    const auto base_v = val(base_g);
                    const auto dd = dst(c.rd);
                    if (base_v.is_zero()) {
                        if (eff == 0) zero(dd);
                        else mov_literal(dd, eff);
                    } else if (eff == 0) {
                        load(cbits, dd, base_v);
                    } else {
                        const auto disp = static_cast<std::int32_t>(static_cast<std::uint32_t>(eff));
                        const auto bv = resolve(base_v);
                        Gp br = bv.r;
                        if (!bv.is_reg()) {
                            if (bv.is_mem() && may_cache() && std::popcount(free_gpr_) >= 2 && gpr_read_soon(bv.g)) {
                                br = read_unpinned(bv.g);
                            } else {
                                load(64, dd, bv);
                                br = dd;
                            }
                        }
                        if (dd == br && !keep_flags() && bool_reader_ < 0 && !family_mode_ &&
                            (disp == 1 || disp == -1 || disp == 128 || (x64::id(dd) & 7u) == 4u)) {
                            emit_delta(a_, cbits, dd, disp);
                            if (is_host(flags_)) flags_ = FlagsState::ctx;
                        } else {
                            a_.lea(cbits, dd, ptr(br, disp));
                        }
                    }
                    return consumed + 1;
                }
            }
            // MOVZ/MOVN[+MOVK] Xt, #imm; AND/ORR/EOR/ANDS/TST Xd, Xn, Xt (Xt dead after) -> imm ALU/TEST.
            if (c.kind == Kind::logic_shift && !c.invert && c.amount == 0 &&
                ((c.rm == d.rd && c.rn != d.rd) || (c.rn == d.rd && c.rm != d.rd)) &&
                (!c.s || (bool_reader_ < 0 && !flags_saved_)) &&
                (c.rd == d.rd || gpr_dead_after(next_idx, d.rd))) {
                const unsigned cbits = c.sf ? 64 : 32;
                const auto kval = value & ones(cbits);
                const unsigned base_g = c.rm == d.rd ? c.rn : c.rm;
                const auto base_v = val(base_g);
                const bool and_narrow32 = c.sf && (c.op == 0 || c.op == 3) && kval <= 0xffffffffULL &&
                                          (!c.s || kval <= 0x7fffffffULL);
                if (!base_v.is_zero() && (and_narrow32 || fits_imm32(kval, cbits))) {
                    static constexpr Alu lops[4] = {Alu::and_, Alu::or_, Alu::xor_, Alu::and_};
                    const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
                    if (c.s && c.rd == 31) {
                        const unsigned twidth = kval < 0x80 ? 8u : (kval < 0x80000000ULL ? 32u : cbits);
                        if (base_v.is_mem() && cached_gpr(base_v.g) == Gp::none &&
                            (twidth == 8 || safe_mem_imm32(i32, true)))
                            a_.test(twidth, gmem(base_v.g), i32);
                        else
                            a_.test(twidth, in_reg(base_v), i32);
                        set_flags(FlagsProducer::logic);
                        return consumed + 1;
                    }
                    if (!c.s && c.rd == 31) return consumed + 1;
                    if (!c.s && c.op == 0) {
                        if (kval == 0xff || kval == 0xffff) {
                            const auto dd = dst(c.rd);
                            const unsigned width = kval == 0xff ? 8 : 16;
                            const Gp h = base_v.is_reg() ? base_v.r : cached_gpr(base_v.g);
                            if (h != Gp::none) a_.movzx(32, dd, h, width);
                            else a_.movzx(32, dd, gmem(base_v.g), width);
                            return consumed + 1;
                        }
                        if (kval == 0xffffffffULL) {
                            load(32, dst(c.rd), base_v);
                            return consumed + 1;
                        }
                    }
                    if (!c.s) prepare_clobber();
                    const auto dd = dst(c.rd);
                    const Gp br = base_v.is_reg() ? base_v.r : (base_v.is_mem() ? cached_gpr(base_v.g) : Gp::none);
                    const unsigned op_bits = and_narrow32 ? 32u : cbits;
                    if (br != dd) load(op_bits, dd, base_v);
                    a_.alu(lops[c.op], op_bits, dd, i32);
                    if (c.rd != 31 && !flags_saved_) {
                        zf_inst_ = next_idx;
                        if (!and_narrow32 || kval <= 0x7fffffffULL) logic_flags_inst_ = next_idx;
                        zf_guest_ = static_cast<std::uint8_t>(c.rd);
                        zf_bits_ = static_cast<std::uint8_t>(cbits);
                    }
                    if (c.s) set_flags(FlagsProducer::logic);
                    return consumed + 1;
                }
            }
            // MOVZ/MOVN[+MOVK] Xt, #imm; MUL/MADD/MSUB/SMADDL/UMADDL/SMSUBL/UMSUBL Xd, Xn, Xt[, Xa]
            // (Xt dead after) -> LEA scale / 2-LEA / imul imm32 without materializing Xt.
            if (c.kind == Kind::dp3 && c.op <= dp3_umsubl && c.ra != d.rd &&
                ((c.rm == d.rd && c.rn != d.rd) || (c.rn == d.rd && c.rm != d.rd)) &&
                (c.rd == d.rd || gpr_dead_after(next_idx, d.rd))) {
                const bool widen = c.op >= dp3_smaddl;
                const bool sign = c.op == dp3_smaddl || c.op == dp3_smsubl;
                const bool sub = c.op == dp3_msub || c.op == dp3_smsubl || c.op == dp3_umsubl;
                const unsigned mbits = widen ? 64u : (c.sf ? 64u : 32u);
                const std::uint64_t factor =
                    !widen ? (value & ones(mbits))
                           : (sign ? static_cast<std::uint64_t>(static_cast<std::int32_t>(value))
                                   : static_cast<std::uint32_t>(value));
                const auto k = (sub ? (0ULL - factor) : factor) & ones(mbits);
                const unsigned base_g = c.rm == d.rd ? c.rn : c.rm;
                const auto base_v = val(base_g);
                const auto av = val(c.ra);
                if (c.rd == 31) {
                    if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    return consumed + 1;
                }
                if (base_v.is_zero() || k == 0) {
                    load(mbits, dst(c.rd), av);
                    if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    return consumed + 1;
                }
                if (fits_imm32(k, mbits)) {
                    const bool scale = k == 1 || k == 2 || k == 4 || k == 8;
                    const bool self_add = k == 3 || k == 5 || k == 9;
                    unsigned mul_code = 0, lea_sh = 0;
                    const bool two_lea = !scale && !self_add && (!av.is_zero() || keep_flags()) &&
                                         decompose_lea_scale(k, mul_code, lea_sh);
                    if (scale || self_add || two_lea || !keep_flags()) {
                        if (!scale && !self_add && !two_lea) prepare_clobber();
                        const unsigned want = sign ? ext_sign32 : ext_zero32;
                        const bool known_v =
                            widen && isel_on(isel_no_zext) &&
                            ((ext_facts(plan_, index_, base_g) & want) != 0 ||
                             zero_extended(index_, base_g, sign ? kQuerySign32 : 32u));
                        const bool src_is_temp = widen && !known_v;
                        const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(k));
                        if (!scale && !self_add && !two_lea && !src_is_temp && base_v.is_mem() &&
                            cached_gpr(base_v.g) == Gp::none &&
                            ((i32 >= -128 && i32 <= 127) || safe_mem_imm32(i32, true)) &&
                            (!may_cache() || !gpr_read_soon(base_v.g) || (free_gpr_ & ~gc_.mask) == 0)) {
                            const auto prod = av.is_zero() ? dst(c.rd) : alloc();
                            emit_imul_mem_imm(a_, mbits, prod, gmem(base_v.g), i32);
                            if (!av.is_zero()) add_value(mbits, dst(c.rd), av, Val{Val::K::reg, prod, 0}, 0);
                            if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                            return consumed + 1;
                        }
                        Gp src = Gp::none;
                        if (src_is_temp) {
                            const Gp vr = base_v.is_reg() ? base_v.r : cached_gpr(base_v.g);
                            src = alloc();
                            if (vr != Gp::none) {
                                if (sign) a_.movsx(64, src, vr, 32);
                                else a_.mov(32, src, vr);
                            } else {
                                if (sign) a_.movsx(64, src, gmem(base_v.g), 32);
                                else a_.mov(32, src, gmem(base_v.g));
                            }
                        } else {
                            src = in_reg(base_v);
                        }
                        if (scale) {
                            add_value(mbits, dst(c.rd), av, Val{Val::K::reg, src, 0}, std::countr_zero(k));
                            if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                            return consumed + 1;
                        }
                        const auto prod = (av.is_zero() && !two_lea) ? dst(c.rd) : (src_is_temp ? src : alloc());
                        if (self_add) {
                            a_.lea(mbits, prod, ptr(src, src, static_cast<unsigned>(k - 1)));
                        } else if (two_lea) {
                            if (mul_code == 0) {
                                a_.lea(mbits, prod, ptr(src, src, 1));
                                add_value(mbits, dst(c.rd), av, Val{Val::K::reg, prod, 0}, 3);
                            } else {
                                if (mul_code <= 3) {
                                    const unsigned mscale = mul_code == 1 ? 2u : (mul_code == 2 ? 4u : 8u);
                                    a_.lea(mbits, prod, ptr(src, src, mscale));
                                } else {
                                    a_.lea(mbits, prod, x64::ptr_index(src, mul_code == 4 ? 4u : 8u));
                                }
                                add_value(mbits, dst(c.rd), av, Val{Val::K::reg, prod, 0}, lea_sh);
                            }
                            if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                            return consumed + 1;
                        } else {
                            a_.imul(mbits, prod, src, i32);
                        }
                        if (!av.is_zero()) add_value(mbits, dst(c.rd), av, Val{Val::K::reg, prod, 0}, 0);
                        if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                        return consumed + 1;
                    }
                }
            }
            // MOVZ/MOVN[+MOVK] Xt, #imm; BFI/BFXIL Xd, Xt, ... (Xt dead after) -> imm bitfield insert.
            if (c.kind == Kind::bitfield && c.op == 1 && c.rn == d.rd && c.rd < 31 && c.rd != d.rd &&
                gpr_dead_after(next_idx, d.rd)) {
                const unsigned cbits = c.sf ? 64 : 32;
                const unsigned cr = c.amount, cs = c.imms;
                const unsigned pos = cs >= cr ? 0 : cbits - cr;
                const unsigned len = cs >= cr ? cs - cr + 1 : cs + 1;
                const unsigned src_lsb = cs >= cr ? cr : 0;
                const auto fmask = ones(len) << pos;
                const auto ins = (((value >> src_lsb) & ones(len)) << pos) & ones(cbits);
                if (len == cbits) {
                    mov_literal(dst(c.rd), ins);
                    return consumed + 1;
                }
                const auto dd = dst_rmw(c.rd);
                const auto clear_bits = (fmask & ~ins) & ones(cbits);
                const bool rd_z32 = isel_on(isel_no_zext) &&
                                    ((ext_facts(plan_, next_idx, c.rd) & ext_zero32) || zero_extended(next_idx, c.rd, 32));
                const bool skip_clear =
                    clear_bits == 0 ||
                    (isel_on(isel_no_zext) &&
                     ((cbits == 64 && pos >= 32 && rd_z32) ||
                      ((cbits == 64 || ins != 0) &&
                       ((pos > 0 && pos <= 32 && already_narrow(c.rd, pos)) ||
                        field_already_clear(plan_, next_idx, c.rd, clear_bits)))));
                prepare_clobber();
                if (!skip_clear) {
                    const auto inv = ~clear_bits & ones(cbits);
                    if (inv == 0xff) a_.movzx(32, dd, dd, 8);
                    else if (inv == 0xffff) a_.movzx(32, dd, dd, 16);
                    else if (cbits == 64 && inv == 0xffffffffULL) a_.mov(32, dd, dd);
                    else alu_imm(Alu::and_, cbits, dd, inv);
                }
                if (ins != 0) alu_imm(Alu::or_, cbits, dd, ins);
                else if (skip_clear && cbits == 32 && !rd_z32) a_.mov(32, dd, dd);
                return consumed + 1;
            }
            // MOVZ/MOVN[+MOVK] Xt, #imm; CSEL/CSINC/CSINV/CSNEG Xd, Xn, Xm, cond (Xt dead after):
            // materialize compile-time constant f(imm) straight into Xd, then one cmov from the
            // other operand (2 insns instead of 3-4, flag-free, zero spill of Xt).
            if (c.kind == Kind::csel && c.cond < 14 && c.rd < 31 && c.rn != c.rm &&
                !flags_saved_ && bool_reader_ < 0 && !delayed_cmp_ && !branch_compare_ &&
                !(is_fcmp(flags_) && fcmp_cond(c.cond).k != FcmpCond::K::single) &&
                (c.rd == d.rd || gpr_dead_after(next_idx, d.rd))) {
                const unsigned cbits = c.sf ? 64 : 32;
                const auto k = value & ones(cbits);
                const bool is_rm = c.rm == d.rd && c.rd != c.rn;
                const bool is_rn = c.rn == d.rd && c.op == 0 && c.rd != c.rm;
                if (is_rm || is_rn) {
                    const std::uint64_t imm_val =
                        is_rn ? k
                              : (c.op == 0 ? k : c.op == 1 ? (k + 1ULL) : c.op == 2 ? ~k : (0ULL - k)) & ones(cbits);
                    const unsigned other = is_rm ? c.rn : c.rm;
                    const auto cond = is_rm ? condition(c.cond) : x64::invert(condition(c.cond));
                    const auto ov = val(other);
                    const auto dd = dst(c.rd);
                    if (ov.is_zero() && imm_val == 0) {
                        a_.mov_imm(dd, 0);
                    } else {
                        mov_literal(dd, imm_val);
                        if (ov.is_zero()) {
                            const auto zr = alloc();
                            a_.mov_imm(zr, 0);
                            a_.cmov(cond, cbits, dd, zr);
                        } else if (ov.is_reg()) {
                            a_.cmov(cond, cbits, dd, ov.r);
                        } else if (const auto h = cached_gpr(ov.g); h != Gp::none) {
                            a_.cmov(cond, cbits, dd, h);
                        } else {
                            a_.cmov(cond, cbits, dd, gmem(ov.g));
                        }
                    }
                    if (c.rd != d.rd && !pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    return consumed + 1;
                }
            }
            // MOVZ/MOVN[+MOVK] Xt, #imm; STP ..., [SP, #disp8] within a single 16-byte SP slot
            // (one_page guarantees the second store cannot fault after the first, keeping
            // fault_pc_ at MOVZ/MOVN 100% architectural).
            if (c.kind == Kind::load_store_pair && c.mem == MemOp::store && c.mode == AddrMode::offset &&
                c.rn == 31 && (c.rd == d.rd || c.ra == d.rd)) {
                const unsigned psz = 1u << c.size;
                const unsigned sbits = psz * 8;
                const bool one_page = (c.imm & 15) + 2 * static_cast<std::int64_t>(psz) <= 16;
                const auto disp1 = static_cast<std::int32_t>(c.imm);
                const auto disp2 = disp1 + static_cast<std::int32_t>(psz);
                const bool d1_ok = disp1 >= -128 && disp1 <= 127 && disp1 != 1;
                const bool d2_ok = disp2 >= -128 && disp2 <= 127 && disp2 != 1;
                const auto sval = value & ones(sbits);
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(sval));
                const bool h1 = c.rd == d.rd, h2 = c.ra == d.rd;
                const bool imm1_ok = !h1 ? (c.rd != 31 || d1_ok) : d1_ok;
                const bool imm2_ok = !h2 ? (c.ra != 31 || d2_ok) : d2_ok;
                if (one_page && imm1_ok && imm2_ok && fits_imm32(sval, sbits) && (sbits < 32 || i32 != 1) &&
                    gpr_dead_after(next_idx, d.rd)) {
                    const Gp sp = in_reg(val(31, true));
                    const Gp r1 = (!h1 && c.rd < 31) ? in_reg(val(c.rd)) : Gp::none;
                    const Gp r2 = (!h2 && c.ra < 31) ? in_reg(val(c.ra)) : Gp::none;
                    folded_access_ = true;
                    mark_may_fault();
                    if (h1) a_.mov(sbits, ptr(sp, disp1), i32);
                    else if (r1 == Gp::none) a_.mov(sbits, ptr(sp, disp1), 0);
                    else a_.mov(sbits, ptr(sp, disp1), r1);
                    if (h2) a_.mov(sbits, ptr(sp, disp2), i32);
                    else if (r2 == Gp::none) a_.mov(sbits, ptr(sp, disp2), 0);
                    else a_.mov(sbits, ptr(sp, disp2), r2);
                    fault_close();
                    folded_access_ = false;
                    if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    return consumed + 1;
                }
            }
            // MOVZ/MOVN[+MOVK] Xt, #imm; STR Xt, [base, #disp] (Xt dead after) -> mov [m], imm.
            // Relocation hygiene: disp8(m) with safe imm, or disp32 with both disp32 and non-zero imm
            // avoiding 0x01xxxxxx/0x0001xxxx/0x000001xx/1 module-window byte patterns.
            // Fault sites report the MOVZ/MOVN pc with Xt unchanged so re-execution is exact.
            if (c.kind == Kind::load_store && c.mem == MemOp::store &&
                (c.mode == AddrMode::offset || c.mode == AddrMode::reg) && c.rd == d.rd && c.rn != d.rd &&
                (c.mode == AddrMode::offset || c.rm != d.rd) && c.imm == static_cast<std::int32_t>(c.imm)) {
                const unsigned sbits = 8u << c.size;
                const auto sval = value & ones(sbits);
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(sval));
                const bool d8 = c.imm >= -128 && c.imm <= 127 && c.imm != 1;
                const bool imm_ok = d8 ? (sbits < 32 || safe_mem_imm32(i32, true))
                                       : (safe_mem_imm32(static_cast<std::int32_t>(c.imm), false) &&
                                          (sbits < 32 ? (i32 != 0) : safe_mem_imm32(i32, false)));
                if (fits_imm32(sval, sbits) && imm_ok && gpr_dead_after(next_idx, d.rd)) {
                    folded_access_ = true;
                    EmitContext::GuestAddress ga;
                    ga.base = c.rn;
                    ga.disp = static_cast<std::int32_t>(c.imm);
                    if (c.mode == AddrMode::reg) {
                        ga.index = c.rm;
                        ga.option = c.shift;
                        ga.shift = c.amount;
                    }
                    const Mem m = address(ga);
                    mark_may_fault();
                    a_.mov(sbits, m, i32);
                    fault_close();
                    folded_access_ = false;
                    if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                    return consumed + 1;
                }
            }
        }
    }
    // Direct context-slot immediate store for unpinned constants not read soon
    // (e.g. call arguments x0..x7 before BL or return value before RET):
    // 1 flag-free instruction, 0 scratch GPRs, 0 dirty flushes.
    {
        const std::int32_t end_idx = index_ + static_cast<std::int32_t>(consumed) - 1;
        const bool ok64 = d.sf ? fits_imm32(value, 64) : (value <= 0x7fffffffULL);
        const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(value));
        if (ok64 && safe_mem_imm32(i32, true) && !pinned(d.rd) && !family_mode_ && cur_ && isel_on(isel_no_srcreg) &&
            galias_host_[d.rd] < 0 && !(branch_alias_pin_ != Gp::none && branch_alias_guest_ == d.rd) &&
            (gc_.host[d.rd] < 0 ||
             (galias_of_[static_cast<unsigned>(gc_.host[d.rd])] == 0 &&
              is_free(x64::gp(static_cast<unsigned>(gc_.host[d.rd]))))) &&
            direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, end_idx, d.rd,
                               (free_gpr_ & ~gc_.dirty) == 0) &&
            merge_host(d.rd, false) < 0) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            a_.mov(64, gmem(d.rd), i32);
            return consumed;
        }
    }
    const auto t = dst(d.rd);
    if (value == 0) zero(t);
    else mov_literal(t, value);
    return consumed;
}

unsigned RegionEmitter::e_adr(const PlanInst& pi) {
    const auto& d = pi.inst;
    auto value = static_cast<std::uint64_t>(d.imm);
    unsigned consumed = 1, rd = d.rd;
    const auto is_dead = [this](std::int32_t at, unsigned g) { return gpr_dead_after(at, g); };
    // ADRP xt; ADD xd, xt, #lo12  ->  one relocatable constant, when xd is xt
    // or xt is overwritten before anything can observe it.
    if (index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
        const auto& next = plan_.insts[static_cast<std::size_t>(index_) + 1];
        const auto& b = next.inst;
        if (!next.leader && next.pc == pi.pc + 4 && b.kind == Kind::add_sub_imm && b.op == 0 && !b.s && b.sf &&
            b.rn == d.rd && d.rd != 31 && b.rd != 31 &&
            (b.rd == d.rd || (isel_on(isel_no_fold) && gpr_dead_after(index_ + 1, d.rd)))) {
            value += static_cast<std::uint64_t>(b.imm);
            rd = b.rd;
            consumed = 2;
        }
    }
    // Reuse a proven relocatable ADR/ADRP value across the block, single-pred
    // edges, or unanimous acyclic merges (never GOT loads). Module-relative
    // deltas are AOT relocation-invariant, so mov/lea avoids 10-byte movabs
    // and fixup entries without sacrificing relocatability.
    // Safety against write-back dead-store elimination and pin lending:
    //  - Never elide writing `rd` unless `rd` physically holds `value` right now
    //    in a live host register (and for unpinned `rd`, always route through
    //    `dst(rd)` so `gc_.dirty` / write-through memory is updated!).
    //  - For any dead register (not in `s_.olive_in[index_]`, including `rd`
    //    itself), never cross a merge (reconcile_cache may reload from stale
    //    memory) and never read a pinned register that is lent in any block.
    if (rd < 31 && isel_on(isel_no_fold)) {
        std::uint64_t ever_lent = 0;
        for (const auto l : s_.lent) ever_lent |= l;
        const std::uint64_t live_in =
            dead_on_ && index_ >= 0 && static_cast<std::size_t>(index_) < s_.olive_in.size()
                ? s_.olive_in[static_cast<std::size_t>(index_)]
                : ~0ULL;
        constexpr std::int64_t kMaxAdrDelta = 0x0fffffffLL;
        const auto find_nearby_adr = [&](std::uint64_t target, unsigned pref_rd, std::int64_t& out_delta) -> unsigned {
            unsigned best_g = 31;
            std::int64_t best_delta = 0;
            int best_rank = 4;   // 0: delta==0, 1: |delta|<=127, 2: in-place pref_rd, 3: disp32
            for (unsigned g = 0; g < 31; ++g) {
                const bool is_pin = pinned(g);
                if (!is_pin && cached_gpr(g) == Gp::none) continue;
                const bool is_live = ((live_in >> g) & 1u) != 0;
                if (is_pin && !is_live && ((ever_lent >> g) & 1u) != 0) continue;
                std::uint64_t src_val = 0;
                if (!known_adr_at(plan_, index_, g, src_val, 0, is_live, is_dead)) continue;
                const std::int64_t delta = static_cast<std::int64_t>(target - src_val);
                if (delta < -kMaxAdrDelta || delta > kMaxAdrDelta) continue;
                const int rank = delta == 0 ? 0 : (delta >= -128 && delta <= 127 ? 1 : (g == pref_rd ? 2 : 3));
                if (rank < best_rank || (rank == best_rank && g == pref_rd)) {
                    best_rank = rank;
                    best_g = g;
                    best_delta = delta;
                    if (rank == 0 && g == pref_rd) break;
                }
            }
            out_delta = best_delta;
            return best_g;
        };
        // ADRP [+ ADD] xD, #addr; LDR/LDP xD, [xD, #off] -> direct access
        // [sr + delta] when a live nearby relocatable base exists, the load
        // overwrites xD itself (so known_adr_at stays exact), and pre-ADRP
        // fault state of xD is guaranteed exact.
        const auto mem_idx = index_ + static_cast<std::int32_t>(consumed);
        if ((consumed == 1 || d.rd == rd) && mem_idx < static_cast<std::int32_t>(plan_.insts.size()) &&
            pi.flow == Flow::normal && slot_alias_count_ == 0 && remat_.use < 0 && !delayed_cmp_ && !branch_compare_) {
            const auto& pm = plan_.insts[static_cast<std::size_t>(mem_idx)];
            const auto& m = pm.inst;
            const bool is_ls = m.kind == Kind::load_store || m.kind == Kind::load_store_pair;
            if (is_ls && !pm.leader && pm.pc == pi.pc + 4ull * consumed && pm.flow == Flow::normal &&
                lent_at(mem_idx) == lent_ && m.mode == AddrMode::offset && m.mem != MemOp::prefetch &&
                m.rn == rd) {
                const bool pair = m.kind == Kind::load_store_pair;
                const bool uses_rd = m.rd == rd || (pair && m.ra == rd);
                const bool self = m.mem != MemOp::store && uses_rd;
                const bool dead_rd = !(m.mem == MemOp::store && uses_rd) && (self || gpr_dead_after(mem_idx, rd));
                const auto pre_adr_exact = [&](unsigned g) -> bool {
                    if (g >= 31) return false;
                    const bool dirty = ((pi.dirty_in >> g) & 1u) != 0;
                    if (!pinned(g)) return !dead_on_ || !dirty || observed(g, false);
                    if (global(g)) return true;
                    if (s_.pin_need_in.empty()) return false;
                    const bool unloaded = ((pin_unloaded_any_ >> g) & 1u) != 0;
                    if (!dirty && unloaded) return true;
                    if (unloaded) return false;
                    if (dead_on_) {
                        for (const auto& e : plan_.entries) {
                            if (e.index >= 0 && static_cast<std::size_t>(e.index) < s_.olive_in.size() &&
                                ((s_.olive_in[static_cast<std::size_t>(e.index)] >> g) & 1u) == 0)
                                return false;
                        }
                    }
                    return true;
                };
                if (dead_rd && pre_adr_exact(rd)) {
                    const auto target = value + static_cast<std::uint64_t>(m.imm);
                    std::int64_t mem_delta = 0;
                    const unsigned mem_base_g = find_nearby_adr(target, 31, mem_delta);
                    if (mem_base_g < 31) {
                        Inst access = m;
                        access.rn = static_cast<std::uint8_t>(mem_base_g);
                        access.imm = mem_delta;
                        folded_access_ = true;
                        unsigned extra = 0;
                        if (pair) e_load_store_pair(access);
                        else extra = e_load_store(access, 0, mem_idx);
                        folded_access_ = false;
                        if (!self && !pinned(rd)) cache_drop_guest(gc_, rd);
                        return consumed + 1u + extra;
                    }
                    // Fold the displacement into the relocatable address. Keep the
                    // address in its own scratch so the fault map still describes
                    // the state before ADR, including a pinned load destination.
                    // Inlined import veneers rely on their original fixup layout.
                    if (!pair && !pi.segment && std::popcount(free_gpr_) >= 2 &&
                        (m.imm != 0 || lit_base_reg_ != Gp::none)) {
                        const auto delta = static_cast<std::int64_t>(target - lit_base_pc_);
                        const bool reuse = lit_base_reg_ != Gp::none && is_free(lit_base_reg_) &&
                            !(gc_.mask & (1u << x64::id(lit_base_reg_))) &&
                            delta >= -kMaxAdrDelta && delta <= kMaxAdrDelta;
                        const Gp base = reuse ? lit_base_reg_ : alloc();
                        if (reuse) free_gpr_ &= ~(1u << x64::id(base));
                        else fixup_imm64(base, target);
                        const auto addr = ptr(base, reuse ? static_cast<std::int32_t>(delta) : 0);
                        folded_access_ = true;
                        const auto extra = try_fuse_load_alu(m, addr, mem_idx);
                        if (!extra) {
                            const Gp data = m.mem == MemOp::store ? (m.rd == 31 ? zero_reg() : in_reg(val(m.rd)))
                                                                  : (m.rd == 31 ? alloc() : dst(m.rd, true));
                            mark_may_fault();
                            access(m, data, addr, 1u << m.size, m.mem, m.sf);
                            fault_close();
                        }
                        folded_access_ = false;
                        if (!reuse) {
                            lit_base_reg_ = base;
                            lit_base_pc_ = target;
                        }
                        if (!self && !pinned(rd)) cache_drop_guest(gc_, rd);
                        return consumed + 1u + extra;
                    }
                }
            }
        }
        std::int64_t best_delta = 0;
        const unsigned best_g = find_nearby_adr(value, rd, best_delta);
        if (best_g < 31) {
            const Gp src_h = pinned(best_g) ? pin(best_g) : cached_gpr(best_g);
            if (best_g == rd && (pinned(rd) || reusable_gpr(rd) == src_h)) {
                // Calling dst(rd) for unpinned rd re-marks `src_h` dirty (or
                // writes through) with zero instructions emitted when delta == 0.
                const Gp t = dst(rd);
                if (best_delta != 0) a_.lea(64, t, ptr(t, static_cast<std::int32_t>(best_delta)));
                return consumed;
            }
            const Gp sr = pinned(best_g) ? pin(best_g) : borrow_gpr(best_g);
            if (sr != Gp::none) {
                const Gp t = dst(rd);
                if (best_delta == 0) {
                    if (t != sr) a_.mov(64, t, sr);
                } else {
                    a_.lea(64, t, ptr(sr, static_cast<std::int32_t>(best_delta)));
                }
                return consumed;
            }
        }
        // Bare ADRP [+ ADD] with a free uncached `lit_base_reg_` within +-256 MiB:
        // emit `lea t, [lit_base_reg_ + delta]` (4-7B, 0 fixups) instead of 10B movabs.
        if (lit_base_reg_ != Gp::none && is_free(lit_base_reg_) &&
            !((gc_.mask >> x64::id(lit_base_reg_)) & 1u) &&
            (pinned(rd) || std::popcount(free_gpr_) >= 2)) {
            const auto delta = static_cast<std::int64_t>(value - lit_base_pc_);
            if (delta >= -kMaxAdrDelta && delta <= kMaxAdrDelta) {
                const Gp lr = lit_base_reg_;
                free_gpr_ &= ~(1u << x64::id(lr));
                const Gp t = dst(rd);
                if (delta == 0) a_.mov(64, t, lr);
                else a_.lea(64, t, ptr(lr, static_cast<std::int32_t>(delta)));
                return consumed;
            }
        }
    }
    const auto t = dst(rd);
    fixup_imm64(t, value);
    return consumed;
}

void RegionEmitter::e_bitfield(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const unsigned r = d.amount, s = d.imms;
    if (d.op == 1) {   // BFM: BFI / BFXIL
        if (d.rd == 31) return;
        const auto nv = val(d.rn);
        const unsigned pos = s >= r ? 0 : bits - r;
        const unsigned len = s >= r ? s - r + 1 : s + 1;
        const unsigned src_lsb = s >= r ? r : 0;
        if (len == bits) {
            load(bits, dst(d.rd), nv);
            return;
        }
        const auto dd = dst_rmw(d.rd);
        const bool rd_z32 = isel_on(isel_no_zext) &&
                            ((ext_facts(plan_, index_, d.rd) & ext_zero32) || zero_extended(index_, d.rd, 32));
        // Known constant BFI/BFXIL source: fold straight to AND/OR immediates
        // without extracting/shifting a scratch copy of Rn.
        if (std::uint64_t cval = 0; isel_on(isel_no_fold) && !nv.is_zero() && known_constant(plan_, index_, d.rn, cval)) {
            const auto fmask = ones(len) << pos;
            const auto ins = (((cval >> src_lsb) & ones(len)) << pos) & ones(bits);
            const auto clear_bits = (fmask & ~ins) & ones(bits);
            const bool skip_clear =
                clear_bits == 0 ||
                (isel_on(isel_no_zext) &&
                 ((bits == 64 && pos >= 32 && rd_z32) ||
                  ((bits == 64 || ins != 0) &&
                   ((pos > 0 && pos <= 32 && already_narrow(d.rd, pos)) ||
                    field_already_clear(plan_, index_, d.rd, clear_bits)))));
            prepare_clobber();
            if (!skip_clear) {
                const auto inv = ~clear_bits & ones(bits);
                if (inv == 0xff) a_.movzx(32, dd, dd, 8);
                else if (inv == 0xffff) a_.movzx(32, dd, dd, 16);
                else if (bits == 64 && inv == 0xffffffffULL) a_.mov(32, dd, dd);
                else alu_imm(Alu::and_, bits, dd, inv);
            }
            if (ins != 0) alu_imm(Alu::or_, bits, dd, ins);
            else if (skip_clear && bits == 32 && !rd_z32) a_.mov(32, dd, dd);
            return;
        }
        const bool slot = nv.is_mem() && !(src_lsb & 7) && isel_on(isel_no_srcreg) && cached_gpr(d.rn) == Gp::none;
        if (pos == 0 && (len == 8 || len == 16)) {
            if (nv.is_zero() && (bits == 64 || keep_flags() || rd_z32)) {
                if (len == 8) mov8_imm(a_, dd, 0);
                else mov16_imm(a_, dd, 0);
                if (bits == 32 && !rd_z32) a_.mov(32, dd, dd);
                return;
            }
            if (!nv.is_zero() && (src_lsb == 0 || slot)) {
                // Partial write keeps the other bits. A byte-aligned BFXIL
                // source in a context slot needs no shift or temporary.
                if (slot) {
                    auto m = gmem(d.rn);
                    m.disp += static_cast<std::int32_t>(src_lsb / 8);
                    a_.mov(len, dd, m);
                } else a_.mov(len, dd, in_reg(nv));
                if (bits == 32 && !rd_z32) a_.mov(32, dd, dd);
                return;
            }
            if (!nv.is_zero() && src_lsb > 0 && cpu_features().bmi2) {
                const auto t = alloc();
                if (nv.is_mem() && cached_gpr(d.rn) == Gp::none &&
                    (!may_cache() || !gpr_read_soon(d.rn) || (free_gpr_ & ~gc_.mask) == 0)) {
                    a_.vex_rm({3, 3, 0xf0, bits == 64}, false, x64::id(t), 0, gmem(d.rn), 1);
                    a_.db(static_cast<std::uint8_t>(src_lsb));
                } else {
                    a_.rorx(bits, t, in_reg(nv), static_cast<std::uint8_t>(src_lsb));
                }
                a_.mov(len, dd, t);
                if (bits == 32 && !rd_z32) a_.mov(32, dd, dd);
                return;
            }
        }
        // BMI2 BFI (8- or 16-bit insert at pos > 0): rotate field down, do
        // partial register write (or imm 0 for BFC), rotate back. Flag-free,
        // zero scratch regs when rn != rd, and avoids 64-bit movabs masks.
        if (s < r && pos > 0 && (len == 8 || len == 16) && cpu_features().bmi2) {
            if (nv.is_zero()) {
                a_.rorx(bits, dd, dd, static_cast<std::uint8_t>(pos));
                if (len == 8) mov8_imm(a_, dd, 0);
                else mov16_imm(a_, dd, 0);
                a_.rorx(bits, dd, dd, static_cast<std::uint8_t>(bits - pos));
                return;
            }
            if (d.rn != d.rd && nv.is_mem() && isel_on(isel_no_srcreg) && cached_gpr(d.rn) == Gp::none) {
                a_.rorx(bits, dd, dd, static_cast<std::uint8_t>(pos));
                a_.mov(len, dd, gmem(d.rn));
                a_.rorx(bits, dd, dd, static_cast<std::uint8_t>(bits - pos));
                return;
            }
            const auto nr = d.rn == d.rd ? copy_of(nv) : in_reg(nv);
            a_.rorx(bits, dd, dd, static_cast<std::uint8_t>(pos));
            a_.mov(len, dd, nr);
            a_.rorx(bits, dd, dd, static_cast<std::uint8_t>(bits - pos));
            return;
        }
        // BFI replacing the top bits at pos in 1..3 (pos + len == bits):
        // mask low `pos` bits of dd and add `nr << pos` via LEA (2 insns instead of 4, 0 temps).
        if (s < r && pos >= 1 && pos <= 3 && pos + len == bits && !nv.is_zero()) {
            const bool skip_mask = isel_on(isel_no_zext) &&
                (already_narrow(d.rd, pos) || field_already_clear(plan_, index_, d.rd, ones(len) << pos));
            if (!skip_mask) prepare_clobber();
            const auto nr = d.rn == d.rd ? copy_of(nv) : in_reg(nv);
            if (!skip_mask) a_.and_(bits, dd, static_cast<std::int32_t>((1u << pos) - 1u));
            a_.lea(bits, dd, ptr(dd, nr, 1u << pos));
            return;
        }
        prepare_clobber();
        Gp t = Gp::none;
        if (!nv.is_zero()) {
            t = alloc();
            const auto nr = in_reg(nv);
            if (s >= r) field_extract(bits, t, nr, src_lsb, len, false);
            else field_insert_zero(bits, t, nr, pos, len, false);
        }
        const auto inv = ~(ones(len) << pos) & ones(bits);
        // A W-form insert must still clear the high half. With a nonzero
        // source register the OR below performs that write even for zero data.
        const bool skip_mask = isel_on(isel_no_zext) &&
            ((bits == 64 && pos >= 32 && rd_z32) ||
             ((bits == 64 || t != Gp::none) &&
              ((pos > 0 && pos <= 32 && already_narrow(d.rd, pos)) ||
               field_already_clear(plan_, index_, d.rd, ones(len) << pos))));
        if (!skip_mask) {
            if (inv == 0xff) a_.movzx(32, dd, dd, 8);
            else if (inv == 0xffff) a_.movzx(32, dd, dd, 16);
            else if (bits == 64 && inv == 0xffffffffULL) a_.mov(32, dd, dd);
            else alu_imm(Alu::and_, bits, dd, inv);
        }
        if (t != Gp::none) a_.or_(bits, dd, t);
        return;
    }
    const bool sign = d.op == 0;
    // UXTB/H/W and SXTW of an already extended value, including in-place
    // aliases. Only omit a W write when the high half is also known zero.
    if (r == 0 && d.rn < 31 && isel_on(isel_no_zext) &&
        ((s == 31 && ((ext_facts(plan_, index_, d.rn) & (sign && d.sf ? ext_sign32 : ext_zero32)) ||
                      zero_extended(index_, d.rn, sign && d.sf ? kQuerySign32 : 32u))) ||
         (!sign && (s == 7 || s == 15) && already_narrow(d.rn, s + 1)))) {
        if (d.rd != d.rn && d.rd < 31) {
            const auto nv = val(d.rn);
            const Gp nr = nv.is_reg() ? nv.r : (nv.is_mem() ? cached_gpr(nv.g) : Gp::none);
            if (nr != Gp::none && !pinned(d.rd) && !family_mode_ && cur_ && isel_on(isel_no_srcreg) &&
                galias_host_[d.rd] < 0 && !(branch_alias_pin_ != Gp::none && branch_alias_guest_ == d.rd) &&
                (gc_.host[d.rd] < 0 ||
                 (galias_of_[static_cast<unsigned>(gc_.host[d.rd])] == 0 &&
                  is_free(x64::gp(static_cast<unsigned>(gc_.host[d.rd]))))) &&
                direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, d.rd,
                                   (free_gpr_ & ~gc_.dirty) == 0) &&
                merge_host(d.rd, false) < 0) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                a_.mov(64, gmem(d.rd), nr);
                return;
            }
            load(bits, dst(d.rd), nv);
        }
        return;
    }
    // In-place LSL/LSR/ASR directly on GuestContext::x[rd] (1 insn, 0 GPRs).
    if (d.rd < 31 && d.rd == d.rn && !keep_flags() && bool_reader_ < 0 &&
        (d.sf || (isel_on(isel_no_zext) &&
                  ((ext_facts(plan_, index_, d.rd) & ext_zero32) || zero_extended(index_, d.rd, 32)))) &&
        !pinned(d.rd) && !family_mode_ && cur_ && isel_on(isel_no_srcreg) && galias_host_[d.rd] < 0 &&
        !(branch_alias_pin_ != Gp::none && branch_alias_guest_ == d.rd) &&
        (gc_.host[d.rd] < 0 ||
         (galias_of_[static_cast<unsigned>(gc_.host[d.rd])] == 0 &&
          is_free(x64::gp(static_cast<unsigned>(gc_.host[d.rd]))) &&
          ((gc_.dirty >> static_cast<unsigned>(gc_.host[d.rd])) & 1u) == 0)) &&
        direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, d.rd,
                           (free_gpr_ & ~gc_.dirty) == 0) &&
        merge_host(d.rd, false) < 0) {
        const bool is_rshift = s >= r && s + 1 == bits && r > 0;
        const bool is_lshift = s < r && (bits - r) + (s + 1) >= bits && r > 0;
        if (is_rshift || is_lshift) {
            const Shift sop = is_rshift ? (sign ? Shift::sar : Shift::shr) : Shift::shl;
            const auto amt = static_cast<std::uint8_t>(is_rshift ? r : (bits - r));
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            emit_shift_mem(a_, sop, bits, gmem(d.rd), amt);
            if (is_host(flags_)) flags_ = FlagsState::ctx;
            if (!flags_saved_) {
                zf_inst_ = index_;
                bool is_sign_tbz = false;
                if (next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) && is_sign_tbz)
                    logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            return;
        }
    }
    const auto dd = dst(d.rd);
    const auto nv = resolve(val(d.rn));   // a cached source needs no copy
    if (nv.is_zero()) {
        zero(dd);
        return;
    }
    Gp n = nv.r;
    if (!nv.is_reg()) {
        // A byte-aligned field in a context slot is already addressable.
        // Never bypass a dirty cache entry (including with nosrcreg).
        if (s >= r && isel_on(isel_no_srcreg) && cached_gpr(d.rn) == Gp::none) {
            const auto len = s - r + 1;
            if ((r & 7) == 0 && (len == 8 || len == 16 || len == 32)) {
                auto m = gmem(d.rn);
                m.disp += static_cast<std::int32_t>(r / 8);
                if (sign && len < bits) a_.movsx(bits, dd, m, len);
                else if (len == 32) a_.mov(32, dd, m);
                else a_.movzx(32, dd, m, len);
                return;
            }
            if (cpu_features().bmi2 && (len == 8 || len == 16 || len == 32) && r > 0 &&
                (!may_cache() || !gpr_read_soon(d.rn) || (free_gpr_ & ~gc_.mask) == 0)) {
                a_.vex_rm({3, 3, 0xf0, d.sf}, false, x64::id(dd), 0, gmem(d.rn), 1);
                a_.db(static_cast<std::uint8_t>(r));
                if (len == 32) {
                    if (sign) a_.movsx(64, dd, dd, 32);
                    else a_.mov(32, dd, dd);
                } else if (sign) {
                    a_.movsx(bits, dd, dd, len);
                } else {
                    a_.movzx(32, dd, dd, len);
                }
                return;
            }
            if (s + 1 == bits && r > 0 && keep_flags() && cpu_features().bmi2 &&
                (!may_cache() || !gpr_read_soon(d.rn) || (free_gpr_ & ~gc_.mask) == 0)) {
                const auto c = alloc();
                a_.mov_imm(c, r);
                a_.vex_rm({static_cast<std::uint8_t>(sign ? 2u : 3u), 2, 0xf7, d.sf}, false,
                          x64::id(dd), x64::id(c), gmem(d.rn));
                return;
            }
            if (!sign && r && s + 1 < bits && cpu_features().bmi1 && !keep_flags()) {
                prepare_clobber();
                a_.mov_imm(dd, (len << 8) | r);
                // BEXTR dd, [slot], dd: copy, shift and mask in two instructions.
                a_.vex_rm({0, 2, 0xf7, d.sf}, false, x64::id(dd), x64::id(dd), gmem(d.rn));
                return;
            }
        }
        // UBFIZ/SBFIZ with 8/16/32-bit source field in a context slot: load
        // and extend directly from `[r15+disp]` before shifting (saves 1 insn).
        if (s < r && isel_on(isel_no_srcreg) && cached_gpr(d.rn) == Gp::none) {
            const unsigned pos = bits - r, len = s + 1;
            if (pos + len < bits && (len == 8 || len == 16 || len == 32)) {
                const auto m = gmem(d.rn);
                if (len == 32) {
                    if (sign) a_.movsx(64, dd, m, 32);
                    else a_.mov(32, dd, m);
                } else if (sign) {
                    a_.movsx(bits, dd, m, len);
                } else {
                    a_.movzx(32, dd, m, len);
                }
                bool is_sign_tbz = false;
                const bool feeds_br = d.rd < 31 && isel_on(isel_no_fold) && !flags_saved_ && bool_reader_ < 0 &&
                                      cur_->flow == Flow::normal &&
                                      next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz);
                if (keep_flags() && !flags_read_after() && feeds_br) materialize(true);
                const bool had_keep = keep_flags();
                shift_imm(Shift::shl, bits, dd, dd, pos);
                if (d.rd != 31 && !had_keep && !flags_saved_) {
                    if (is_host(flags_)) flags_ = FlagsState::ctx;
                    zf_inst_ = index_;
                    if (feeds_br && is_sign_tbz) logic_flags_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
                return;
            }
            if (pos + len >= bits && pos > 3 && keep_flags() && cpu_features().bmi2 &&
                (!may_cache() || !gpr_read_soon(d.rn) || (free_gpr_ & ~gc_.mask) == 0)) {
                const auto c = alloc();
                a_.mov_imm(c, pos);
                a_.vex_rm({1, 2, 0xf7, d.sf}, false, x64::id(dd), x64::id(c), gmem(d.rn));
                return;
            }
        }
        load(64, dd, nv);
        n = dd;
    }
    const bool already_ext32 =
        s < r && d.sf && s == 31 && d.rn < 31 && isel_on(isel_no_zext) &&
        ((ext_facts(plan_, index_, d.rn) & (sign ? ext_sign32 : ext_zero32)) ||
         zero_extended(index_, d.rn, sign ? kQuerySign32 : 32u));
    // Check whether the non-flag-preserving bitfield path produces host ZF
    // (and possibly SF / full logic flags) for an adjacent branch.
    const auto compute_bf_flags = [&](bool& sets_zf, bool& full_logic) {
        sets_zf = false;
        full_logic = false;
        const bool bmi2 = cpu_features().bmi2 && isel_on(isel_no_srcreg);
        if (s >= r) {
            const unsigned len = s - r + 1;
            if (r == 0 && (len >= bits || len == 8 || len == 16 || len == 32)) return;
            if (r + len == bits) { sets_zf = true; return; }
            if (sign && bits == 64 && r > 0 && r + len == 32) { sets_zf = true; return; }
            if (bmi2 && (len == 8 || len == 16 || len == 32)) return;
            if (!sign && len <= 31) { sets_zf = true; full_logic = true; return; }
            sets_zf = true;   // shl + shr/sar with right = bits - len > 0
        } else {
            const unsigned pos = bits - r, len = s + 1;
            if (already_ext32 || (!sign && s < 32 && already_narrow(d.rn, s + 1))) {
                sets_zf = !(dd != n && pos <= 3 && isel_on(isel_no_srcreg));
                return;
            }
            if (pos + len >= bits) {
                sets_zf = !(dd != n && pos <= 3 && isel_on(isel_no_srcreg));
                return;
            }
            if (len == 8 || len == 16 || len == 32) { sets_zf = true; return; }   // shift_imm(dd, dd, pos): in-place shl
            if (!sign && pos + len <= 31 && dd != n && bmi2) { sets_zf = true; full_logic = true; return; }
            sets_zf = true;   // shl + shr/sar with right = bits - len - pos > 0
        }
    };
    bool is_sign_tbz = false;
    const bool feeds_br = d.rd < 31 && isel_on(isel_no_fold) && !flags_saved_ && bool_reader_ < 0 &&
                          cur_->flow == Flow::normal &&
                          next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz);
    bool will_set_zf = false, full_logic = false;
    compute_bf_flags(will_set_zf, full_logic);
    // If live host flags would force flag-free BMI2 shrx/sarx/shlx only for an
    // immediately following CBZ/CBNZ/TBZ(sign) to materialize them before TEST,
    // materialize now so the shift/and itself drives the branch without TEST.
    if (keep_flags() && !flags_read_after() && feeds_br && will_set_zf) materialize(true);
    const bool had_keep = keep_flags();
    if (s >= r) field_extract(bits, dd, n, r, s - r + 1, sign);
    else if (already_ext32 || (!sign && s < 32 && already_narrow(d.rn, s + 1)))
        shift_imm(Shift::shl, bits, dd, n, bits - r);
    else field_insert_zero(bits, dd, n, bits - r, s + 1, sign);
    if (d.rd != 31 && !had_keep && !flags_saved_ && will_set_zf) {
        if (is_host(flags_)) flags_ = FlagsState::ctx;   // dead host flags were clobbered by the shift/and
        zf_inst_ = index_;
        if (full_logic || (feeds_br && is_sign_tbz)) logic_flags_inst_ = index_;
        zf_guest_ = static_cast<std::uint8_t>(d.rd);
        zf_bits_ = static_cast<std::uint8_t>(bits);
    }
}

void RegionEmitter::e_extr(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32, lsb = d.amount;
    if (d.rn == d.rm) {   // ROR (immediate)
        const unsigned amt = lsb & (bits - 1);
        if (amt != 0 && d.rd < 31 && d.rd == d.rn && !keep_flags() && bool_reader_ < 0 &&
            (d.sf || (isel_on(isel_no_zext) &&
                      ((ext_facts(plan_, index_, d.rd) & ext_zero32) || zero_extended(index_, d.rd, 32)))) &&
            !pinned(d.rd) && !family_mode_ && cur_ && isel_on(isel_no_srcreg) && galias_host_[d.rd] < 0 &&
            !(branch_alias_pin_ != Gp::none && branch_alias_guest_ == d.rd) &&
            (gc_.host[d.rd] < 0 ||
             (galias_of_[static_cast<unsigned>(gc_.host[d.rd])] == 0 &&
              is_free(x64::gp(static_cast<unsigned>(gc_.host[d.rd]))) &&
              ((gc_.dirty >> static_cast<unsigned>(gc_.host[d.rd])) & 1u) == 0)) &&
            direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, d.rd,
                               (free_gpr_ & ~gc_.dirty) == 0) &&
            merge_host(d.rd, false) < 0) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            emit_shift_mem(a_, Shift::ror, bits, gmem(d.rd), static_cast<std::uint8_t>(amt));
            if (is_host(flags_)) flags_ = FlagsState::ctx;
            return;
        }
        const auto dd = dst(d.rd);
        const auto v = resolve(val(d.rn));   // a cached source needs no copy (rorx)
        if (v.is_zero()) {
            zero(dd);
            return;
        }
        if (!v.is_reg() && amt != 0 && cpu_features().bmi2 && cached_gpr(v.g) == Gp::none &&
            (!may_cache() || !gpr_read_soon(v.g) || (free_gpr_ & ~gc_.mask) == 0)) {
            a_.vex_rm({3, 3, 0xf0, bits == 64}, false, x64::id(dd), 0, gmem(v.g), 1);
            a_.db(static_cast<std::uint8_t>(amt));
            return;
        }
        Gp n = v.r;
        if (!v.is_reg()) {
            load(64, dd, v);
            n = dd;
        }
        shift_imm(Shift::ror, bits, dd, n, lsb);
        return;
    }
    const auto nv = val(d.rn), mv = val(d.rm);
    const auto dd = dst(d.rd);
    if (lsb == 0) {
        load(bits, dd, mv);
        return;
    }
    const auto m = in_reg(mv);
    const auto n = in_reg(nv);
    if (keep_flags() && cpu_features().bmi2) {
        // (m >> lsb) and (n << (width - lsb)) have disjoint bits: combine with lea.
        const auto c = alloc();
        const auto t1 = dd != n ? dd : alloc();
        const auto t2 = alloc();
        a_.mov_imm(c, lsb);
        a_.shrx(bits, t1, m, c);
        a_.mov_imm(c, bits - lsb);
        a_.shlx(bits, t2, n, c);
        a_.lea(bits, dd, ptr(t1, t2, 1));
        return;
    }
    prepare_clobber();
    if (dd != n) {
        if (dd != m) a_.mov(bits, dd, m);
        a_.shrd(bits, dd, n, static_cast<std::uint8_t>(lsb));
        return;
    }
    // Xd is the high half. Shift it left and fill from the low half.
    a_.shld(bits, dd, m, static_cast<std::uint8_t>(bits - lsb));
}

// ---- data processing (register) -----------------------------------------------

void RegionEmitter::e_add_sub_shift(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const bool sub = d.op != 0;
    const auto n = val(d.rn);
    const auto already_z32 = [&](unsigned g) {
        return g < 31 && isel_on(isel_no_zext) &&
               ((ext_facts(plan_, index_, g) & ext_zero32) || zero_extended(index_, g, 32));
    };
    const auto can_direct_ctx = [&](unsigned g, bool need_clean_slot) {
        if (g >= 31 || pinned(g) || family_mode_ || !cur_ || !isel_on(isel_no_srcreg)) return false;
        if (galias_host_[g] >= 0 || (branch_alias_pin_ != Gp::none && branch_alias_guest_ == g)) return false;
        const auto h = gc_.host[g];
        if (h >= 0) {
            const auto uh = static_cast<unsigned>(h);
            if (galias_of_[uh] != 0 || !is_free(x64::gp(uh))) return false;
            if (need_clean_slot && ((gc_.dirty >> uh) & 1u) != 0) return false;
        }
        if (!direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, g,
                                (free_gpr_ & ~gc_.dirty) == 0))
            return false;
        return merge_host(g, false) < 0;
    };
    // Known constant operand (unshifted): fold to lea / cmp / add / sub imm32.
    if (d.amount == 0 && isel_on(isel_no_fold)) {
        std::uint64_t cval = 0;
        unsigned base_g = d.rn;
        bool have_const = known_constant(plan_, index_, d.rm, cval);
        if (!have_const && !sub && known_constant(plan_, index_, d.rn, cval)) {
            have_const = true;
            base_g = d.rm;
        }
        if (have_const) {
            const auto base_v = val(base_g);
            const auto kval = cval & ones(bits);
            if (!d.s) {
                const auto eff = (sub ? (0ULL - kval) : kval) & ones(bits);
                if (fits_imm32(eff, bits)) {
                    const auto dd = dst(d.rd);
                    if (base_v.is_zero()) {
                        if (eff == 0) zero(dd);
                        else mov_literal(dd, eff);
                    } else if (eff == 0) {
                        load(bits, dd, base_v);
                    } else {
                        const auto disp = static_cast<std::int32_t>(static_cast<std::uint32_t>(eff));
                        const auto bv = resolve(base_v);
                        Gp br = bv.r;
                        if (!bv.is_reg()) {
                            if (bv.is_mem() && may_cache() && std::popcount(free_gpr_) >= 2 && gpr_read_soon(bv.g)) {
                                br = read_unpinned(bv.g);
                            } else {
                                load(64, dd, bv);
                                br = dd;
                            }
                        }
                        a_.lea(bits, dd, ptr(br, disp));
                    }
                    return;
                }
            } else if (!base_v.is_zero() && fits_imm32(kval, bits)) {
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
                const bool cmn_as_cmp = d.rd == 31 && !sub && i32 != 0 && i32 != INT32_MIN && isel_on(isel_no_srcreg);
                if (d.rd == 31 && (sub || cmn_as_cmp)) {
                    const auto k = sub ? i32 : -i32;
                    const Gp h = base_v.is_mem() ? cached_gpr(base_v.g) : base_v.r;
                    if (h == Gp::none) a_.cmp(bits, gmem(base_v.g), k);
                    else a_.cmp(bits, h, k);
                    set_flags(FlagsProducer::sub);
                    return;
                }
                if (d.rd != 31) {
                    const auto t = dst(d.rd);
                    const Gp br = base_v.is_reg() ? base_v.r : (base_v.is_mem() ? cached_gpr(base_v.g) : Gp::none);
                    if (br != t) load(bits, t, base_v);
                    if (sub) a_.sub(bits, t, i32);
                    else a_.add(bits, t, i32);
                    if (!flags_saved_) {
                        zf_inst_ = index_;
                        zf_guest_ = static_cast<std::uint8_t>(d.rd);
                        zf_bits_ = static_cast<std::uint8_t>(bits);
                    }
                    set_flags(sub ? FlagsProducer::sub : FlagsProducer::add);
                    return;
                }
            }
        }
    }
    if (!d.s) {
        // NEG Rd, Rm[, shift #amt] (SUB Rd, XZR, Rm): use x86 NEG when flags
        // need not survive, or in-place NOT + LEA when preserving flags.
        if (sub && n.is_zero()) {
            if (d.rd == 31) return;
            const auto mv = val(d.rm);
            if (mv.is_zero()) {
                zero(dst(d.rd));
                return;
            }
            if (!keep_flags() && bool_reader_ < 0) {
                if (d.amount == 0 && d.rd == d.rm && (d.sf || already_z32(d.rd)) && can_direct_ctx(d.rd, true)) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.unary(3, bits, gmem(d.rd));
                    if (is_host(flags_)) flags_ = FlagsState::ctx;
                    if (!flags_saved_) {
                        zf_inst_ = index_;
                        zf_guest_ = static_cast<std::uint8_t>(d.rd);
                        zf_bits_ = static_cast<std::uint8_t>(bits);
                    }
                    return;
                }
                prepare_clobber();
                Gp dd = Gp::none;
                if (d.amount == 0) {
                    dd = d.rd != d.rm ? handoff_dead_src(d.rd, d.rm) : Gp::none;
                    const bool handed = dd != Gp::none;
                    if (!handed) dd = dst(d.rd);
                    const Gp mr = handed ? dd : (mv.is_reg() ? mv.r : (mv.is_mem() ? cached_gpr(mv.g) : Gp::none));
                    if (mr != dd) load(bits, dd, mv);
                } else {
                    dd = dst(d.rd);
                    const auto mr = resolve(mv);
                    Gp src = mr.r;
                    if (!mr.is_reg()) {
                        load(64, dd, mr);
                        src = dd;
                    }
                    shift_imm(shift_op(d.shift), bits, dd, src, d.amount);
                }
                a_.neg(bits, dd);
                if (!flags_saved_) {
                    zf_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
                return;
            }
            const auto dd = dst(d.rd);
            if (d.amount == 0) {
                const Gp mr = mv.is_reg() ? mv.r : (mv.is_mem() ? cached_gpr(mv.g) : Gp::none);
                if (mr != dd) load(bits, dd, mv);
            } else {
                const auto mr = resolve(mv);
                Gp src = mr.r;
                if (!mr.is_reg()) {
                    load(64, dd, mr);
                    src = dd;
                }
                shift_imm(shift_op(d.shift), bits, dd, src, d.amount);
            }
            a_.not_(bits, dd);
            a_.lea(bits, dd, ptr(dd, 1));
            return;
        }
        if (!sub && d.shift == 0 && d.amount == 0 && d.rd < 31 && d.rn < 31 && d.rm < 31 &&
            isel_on(isel_no_fold) && !flags_saved_ && bool_reader_ < 0 && cur_->flow == Flow::normal &&
            (!keep_flags() || !flags_read_after())) {
            bool is_sign_tbz = false;
            if (next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz)) {
                const auto mv = val(d.rm);
                Gp dd = Gp::none;
                const Val* other = nullptr;
                if (d.rd == d.rn) {
                    if (keep_flags()) materialize(true);
                    dd = dst(d.rd);
                    other = &mv;
                } else if (d.rd == d.rm) {
                    if (keep_flags()) materialize(true);
                    dd = dst(d.rd);
                    other = &n;
                } else if ((dd = handoff_dead_src(d.rd, d.rn)) != Gp::none) {
                    if (keep_flags()) materialize(true);
                    other = &mv;
                } else if (d.rn != d.rm && (dd = handoff_dead_src(d.rd, d.rm)) != Gp::none) {
                    if (keep_flags()) materialize(true);
                    other = &n;
                }
                if (dd != Gp::none) {
                    if (d.rd == d.rn || d.rd == d.rm) {
                        const auto& self_v = d.rd == d.rn ? n : mv;
                        const Gp sr = self_v.is_reg() ? self_v.r : (self_v.is_mem() ? cached_gpr(self_v.g) : Gp::none);
                        if (sr != dd) load(bits, dd, self_v);
                    }
                    alu(Alu::add, bits, dd, resolve(*other));
                    if (is_host(flags_)) flags_ = FlagsState::ctx;
                    zf_inst_ = index_;
                    if (is_sign_tbz) logic_flags_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                    return;
                }
            }
        }
        // In-place ADD/SUB register directly on GuestContext::x[rd] (1 insn, 0 GPRs).
        if (d.amount == 0 && d.rd < 31 && !keep_flags() && bool_reader_ < 0 && d.rn != d.rm &&
            (d.rd == d.rn || (!sub && d.rd == d.rm)) && (d.sf || already_z32(d.rd)) && can_direct_ctx(d.rd, true)) {
            const unsigned other = d.rd == d.rn ? d.rm : d.rn;
            const auto ov = val(other);
            const Gp oh = ov.is_reg() ? ov.r : (ov.is_mem() ? cached_gpr(ov.g) : Gp::none);
            if (oh != Gp::none) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                a_.alu(sub ? Alu::sub : Alu::add, bits, gmem(d.rd), oh);
                if (is_host(flags_)) flags_ = FlagsState::ctx;
                if (!flags_saved_) {
                    zf_inst_ = index_;
                    bool is_sign_tbz = false;
                    if (next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) && is_sign_tbz)
                        logic_flags_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
                return;
            }
        }
        if (!sub && d.shift == 0 && d.amount <= 3) {
            add_value(bits, dst(d.rd), n, val(d.rm), d.amount);
            return;
        }
        // ADD Rd, Rn, Rm, LSL #4 -> two flag-free LEAs (`lea t, [mr+mr]; lea dd, [nr + t*8]`)
        // when Rm is in a register (2 insns instead of mov + shl + add, and flag-free).
        if (!sub && d.shift == 0 && d.amount == 4 && !n.is_zero() && d.rd < 31) {
            const auto mr_val = resolve(val(d.rm));
            if (mr_val.is_reg()) {
                const auto dd = dst(d.rd);
                const auto nr = in_reg(resolve(n));
                const Gp doubled = dd != nr ? dd : alloc();
                a_.lea(bits, doubled, ptr(mr_val.r, mr_val.r, 1));
                a_.lea(bits, dd, ptr(nr, doubled, 8));
                return;
            }
        }
        // A self-add shifted beyond LEA's scale (e.g. x * 33) needs
        // neither a shift temporary nor a second read of the source.
        if (d.shift == 0 && d.amount > 3 && d.rn == d.rm && d.rn < 31 && d.rd < 31 &&
            isel_on(isel_no_fold) && !keep_flags()) {
            const auto scale = 1ull << d.amount;
            const auto factor = (sub ? 1 - scale : 1 + scale) & ones(bits);
            if (fits_imm32(factor, bits)) {
                prepare_clobber();
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(factor));
                if (n.is_mem() && cached_gpr(n.g) == Gp::none &&
                    ((i32 >= -128 && i32 <= 127) || safe_mem_imm32(i32, true)) &&
                    (!may_cache() || !gpr_read_soon(n.g) || (free_gpr_ & ~gc_.mask) == 0)) {
                    emit_imul_mem_imm(a_, bits, dst(d.rd), gmem(n.g), i32);
                } else {
                    const auto src = in_reg(n);
                    a_.imul(bits, dst(d.rd), src, i32);
                }
                return;
            }
        }
        if (sub && !keep_flags() && bool_reader_ < 0 && d.amount == 0 && d.rd < 31 && d.rn != d.rm && d.rd != d.rn &&
            !n.is_zero()) {
            if (const auto dd = handoff_dead_src(d.rd, d.rn); dd != Gp::none) {
                prepare_clobber();
                alu(Alu::sub, bits, dd, resolve(val(d.rm)));
                if (!flags_saved_) {
                    zf_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
                return;
            }
        }
        const auto mv = val(d.rm);
        // Shifted ADD/SUB into a destination distinct from Rn: shift Rm
        // directly into dd to eliminate the shift temporary (and spills).
        if (d.amount != 0 && !mv.is_zero() && d.rd < 31 && d.rd != d.rn) {
            const auto dd = dst(d.rd);
            const auto mr = resolve(mv);
            Gp src = mr.r;
            if (!mr.is_reg()) {
                load(64, dd, mr);
                src = dd;
            }
            shift_imm(shift_op(d.shift), bits, dd, src, d.amount);
            if (!sub) {
                add_value(bits, dd, n, Val{Val::K::reg, dd, 0}, 0);
            } else if (keep_flags()) {
                a_.not_(bits, dd);
                const auto nr = in_reg(resolve(n));
                a_.lea(bits, dd, ptr(nr, dd, 1, 1));
            } else {
                prepare_clobber();
                a_.neg(bits, dd);
                alu(Alu::add, bits, dd, resolve(n));
                if (!flags_saved_) {
                    zf_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
            }
            return;
        }
        const auto dd = dst(d.rd);
        const bool m_is_temp = d.amount != 0 && !mv.is_zero();
        const auto m = shifted(d.rm, d.shift, d.amount, bits);
        if (sub) {
            bool is_sign_tbz = false;
            const bool feeds_br = !m.is_zero() && d.rd < 31 && isel_on(isel_no_fold) && !flags_saved_ &&
                                  bool_reader_ < 0 && cur_->flow == Flow::normal &&
                                  next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz);
            if (keep_flags() && !flags_read_after() && feeds_br) materialize(true);
            const bool sets_zf = !m.is_zero() && !keep_flags();
            sub_value(bits, dd, n, m, m_is_temp);
            if (sets_zf && d.rd < 31 && !flags_saved_ && bool_reader_ < 0) {
                zf_inst_ = index_;
                if (feeds_br && is_sign_tbz) logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
        } else {
            add_value(bits, dd, n, m, 0);
        }
        return;
    }
    // NEGS Rd, Rm[, shift #amt] (SUBS Rd, XZR, Rm): x86 NEG produces identical
    // N/Z/V and CF = !C (FlagsProducer::sub) for all inputs including 0 and INT_MIN.
    if (sub && n.is_zero() && d.rd < 31) {
        const auto mv = val(d.rm);
        if (mv.is_zero()) {
            const auto dd = dst(d.rd);
            a_.xor_(32, dd, dd);
            set_flags(FlagsProducer::sub);
            if (!flags_saved_) {
                zf_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            return;
        }
        if (d.amount == 0 && d.rd == d.rm && (d.sf || already_z32(d.rd)) && can_direct_ctx(d.rd, true)) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            a_.unary(3, bits, gmem(d.rd));
            set_flags(FlagsProducer::sub);
            if (!flags_saved_) {
                zf_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            return;
        }
        Gp dd = Gp::none;
        if (d.amount == 0) {
            dd = d.rd != d.rm ? handoff_dead_src(d.rd, d.rm) : Gp::none;
            const bool handed = dd != Gp::none;
            if (!handed) dd = dst(d.rd);
            const Gp mr = handed ? dd : (mv.is_reg() ? mv.r : (mv.is_mem() ? cached_gpr(mv.g) : Gp::none));
            if (mr != dd) load(bits, dd, mv);
        } else {
            dd = dst(d.rd);
            const auto mr = resolve(mv);
            Gp src = mr.r;
            if (!mr.is_reg()) {
                load(64, dd, mr);
                src = dd;
            }
            shift_imm(shift_op(d.shift), bits, dd, src, d.amount);
        }
        a_.neg(bits, dd);
        set_flags(FlagsProducer::sub);
        if (!flags_saved_) {
            zf_inst_ = index_;
            zf_guest_ = static_cast<std::uint8_t>(d.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
        }
        return;
    }
    if (d.amount == 0 && d.rd < 31 && d.rn != d.rm && !n.is_zero()) {
        const auto mv = val(d.rm);
        if (!mv.is_zero()) {
            if ((d.rd == d.rn || (!sub && d.rd == d.rm)) && (d.sf || already_z32(d.rd)) &&
                can_direct_ctx(d.rd, true)) {
                const auto& ov = d.rd == d.rn ? mv : n;
                const Gp oh = ov.is_reg() ? ov.r : (ov.is_mem() ? cached_gpr(ov.g) : Gp::none);
                if (oh != Gp::none) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.alu(sub ? Alu::sub : Alu::add, bits, gmem(d.rd), oh);
                    set_flags(sub ? FlagsProducer::sub : FlagsProducer::add);
                    if (!flags_saved_) {
                        zf_inst_ = index_;
                        bool is_sign_tbz = false;
                        if (bool_reader_ < 0 && next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) &&
                            is_sign_tbz)
                            logic_flags_inst_ = index_;
                        zf_guest_ = static_cast<std::uint8_t>(d.rd);
                        zf_bits_ = static_cast<std::uint8_t>(bits);
                    }
                    return;
                }
            }
            Gp dd = Gp::none;
            const Val* other = nullptr;
            if (d.rd != d.rn && (dd = handoff_dead_src(d.rd, d.rn)) != Gp::none) {
                other = &mv;
            } else if (!sub && d.rd != d.rm && (dd = handoff_dead_src(d.rd, d.rm)) != Gp::none) {
                other = &n;
            }
            if (dd != Gp::none) {
                alu(sub ? Alu::sub : Alu::add, bits, dd, resolve(*other));
                set_flags(sub ? FlagsProducer::sub : FlagsProducer::add);
                if (!flags_saved_) {
                    zf_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
                return;
            }
        }
    }
    const auto m = shifted(d.rm, d.shift, d.amount, bits);
    if (sub) {
        if (d.rd == 31) {
            compare(bits, n, m);
        } else if (d.amount == 0 && !pinned(d.rd) && d.rd == d.rm && d.rd != d.rn &&
                   pending_gpr_count_ < std::size(pending_gpr_)) {
            // Unpinned SUBS r, n, r: borrow m first and allocate a fresh host
            // for r instead of reusing m's host (which forces `mov t, n; sub t, r; mov r, t`).
            const auto mr = resolve(m);
            const auto dd = alloc_for(d.rd);
            load(bits, dd, n);
            alu(Alu::sub, bits, dd, mr);
            note_write(d.rd);
            pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(d.rd), dd};
        } else {
            binop(Alu::sub, bits, dst(d.rd), n, m, false);
        }
        set_flags(FlagsProducer::sub);
    } else {
        if (d.rd == 31) {
            const auto t = alloc();
            load(bits, t, n);
            alu(Alu::add, bits, t, m);
        } else {
            binop(Alu::add, bits, dst(d.rd), n, m, true);
        }
        set_flags(FlagsProducer::add);
    }
    if (d.rd != 31 && !flags_saved_) {
        zf_inst_ = index_;
        bool is_sign_tbz = false;
        if (bool_reader_ < 0 && next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) && is_sign_tbz)
            logic_flags_inst_ = index_;
        zf_guest_ = static_cast<std::uint8_t>(d.rd);
        zf_bits_ = static_cast<std::uint8_t>(bits);
    }
}

void RegionEmitter::e_add_sub_ext(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const bool sub = d.op != 0;
    const auto n = val(d.rn, true);
    const auto m_orig = val(d.rm);
    unsigned sh = d.amount;
    // Non-flag ADD/SUB with a distinct destination (Rd != Rn, Rd < 31): widen
    // Rm directly into dd when widening is needed, avoiding a second scratch
    // register (and register-cache spills).
    if (!d.s && d.rd < 31 && d.rd != d.rn && !m_orig.is_zero()) {
        const unsigned src_bits = 8u << (d.shift & 3);
        const bool sign = (d.shift & 4) != 0;
        const bool already = src_bits >= bits ||
                             (src_bits == 32 && isel_on(isel_no_zext) &&
                              ((ext_facts(plan_, index_, d.rm) & (sign ? ext_sign32 : ext_zero32)) ||
                               zero_extended(index_, d.rm, sign ? kQuerySign32 : 32u))) ||
                             (src_bits < 32 && already_narrow(d.rm, src_bits - (sign ? 1u : 0u)));
        if (!already) {
            const auto dd = dst(d.rd, true);
            const Gp mr = m_orig.is_reg() ? m_orig.r : cached_gpr(m_orig.g);
            if (mr != Gp::none) {
                if (src_bits == 32) {
                    if (sign) a_.movsx(64, dd, mr, 32);
                    else a_.mov(32, dd, mr);
                } else if (sign) {
                    a_.movsx(64, dd, mr, src_bits);
                } else {
                    a_.movzx(32, dd, mr, src_bits);
                }
            } else {
                const auto mm = gmem(m_orig.g);
                if (src_bits == 32) {
                    if (sign) a_.movsx(64, dd, mm, 32);
                    else a_.mov(32, dd, mm);
                } else if (sign) {
                    a_.movsx(64, dd, mm, src_bits);
                } else {
                    a_.movzx(32, dd, mm, src_bits);
                }
            }
            if (!sub && sh <= 3) {
                add_value(bits, dd, n, Val{Val::K::reg, dd, 0}, sh);
                return;
            }
            if (!sub && sh == 4 && !n.is_zero() && keep_flags()) {
                const auto nr = in_reg(resolve(n));
                a_.lea(bits, dd, ptr(dd, dd, 1));
                a_.lea(bits, dd, ptr(nr, dd, 8));
                return;
            }
            if (sh != 0) shift_imm(Shift::shl, bits, dd, dd, sh);
            if (!sub) {
                add_value(bits, dd, n, Val{Val::K::reg, dd, 0}, 0);
            } else if (keep_flags() || bool_reader_ >= 0) {
                a_.not_(bits, dd);
                const auto nr = in_reg(resolve(n));
                a_.lea(bits, dd, ptr(nr, dd, 1, 1));
            } else {
                prepare_clobber();
                a_.neg(bits, dd);
                alu(Alu::add, bits, dd, resolve(n));
                if (!flags_saved_) {
                    zf_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
            }
            return;
        }
    }
    auto m = extended(d.rm, d.shift, bits);
    bool m_is_temp = m.is_reg() && !(m_orig.is_reg() && m.r == m_orig.r);
    if (!d.s) {
        const auto dd = dst(d.rd, true);
        if (!sub && sh <= 3) {
            add_value(bits, dd, n, m, sh);
            return;
        }
        if (!sub && sh == 4 && !n.is_zero() && !m.is_zero()) {
            const auto mr = resolve(m);
            if (mr.is_reg()) {
                const auto nr = in_reg(resolve(n));
                const Gp doubled = m_is_temp ? mr.r : (dd != nr ? dd : alloc());
                a_.lea(bits, doubled, ptr(mr.r, mr.r, 1));
                a_.lea(bits, dd, ptr(nr, doubled, 8));
                return;
            }
        }
        if (sh != 0 && !m.is_zero()) {
            if (m_is_temp) {
                shift_imm(Shift::shl, bits, m.r, m.r, sh);
            } else {
                m = shl_val(m, sh, bits);
                m_is_temp = true;
            }
        }
        if (sub) {
            bool is_sign_tbz = false;
            const bool feeds_br = !m.is_zero() && d.rd < 31 && isel_on(isel_no_fold) && !flags_saved_ &&
                                  bool_reader_ < 0 && cur_->flow == Flow::normal &&
                                  next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz);
            if (keep_flags() && !flags_read_after() && feeds_br) materialize(true);
            const bool sets_zf = !m.is_zero() && !keep_flags();
            sub_value(bits, dd, n, m, m_is_temp);
            if (sets_zf && d.rd < 31 && !flags_saved_ && bool_reader_ < 0) {
                zf_inst_ = index_;
                if (feeds_br && is_sign_tbz) logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
        } else {
            add_value(bits, dd, n, m, 0);
        }
        return;
    }
    if (sh != 0 && !m.is_zero()) {
        if (m_is_temp) shift_imm(Shift::shl, bits, m.r, m.r, sh);
        else m = shl_val(m, sh, bits);
    }
    if (sub) {
        if (d.rd == 31) compare(bits, n, m);
        else binop(Alu::sub, bits, dst(d.rd), n, m, false);
        set_flags(FlagsProducer::sub);
    } else {
        if (d.rd == 31) {
            const auto t = alloc();
            load(bits, t, n);
            alu(Alu::add, bits, t, m);
        } else {
            binop(Alu::add, bits, dst(d.rd), n, m, true);
        }
        set_flags(FlagsProducer::add);
    }
    if (d.rd != 31 && !flags_saved_) {
        zf_inst_ = index_;
        bool is_sign_tbz = false;
        if (bool_reader_ < 0 && next_branch_match(plan_, index_, cur_->pc, d.rd, bits, is_sign_tbz) && is_sign_tbz)
            logic_flags_inst_ = index_;
        zf_guest_ = static_cast<std::uint8_t>(d.rd);
        zf_bits_ = static_cast<std::uint8_t>(bits);
    }
}

void RegionEmitter::e_adc(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const bool sbc = d.op != 0;
    if (is_fcmp(flags_)) materialize();   // the carry-in comes from ctx->nzcv below
    if (!d.s && is_host(flags_) && live_out_) materialize();
    auto n = val(d.rn), m = val(d.rm);
    const auto dd = d.rd == 31 ? alloc() : dst(d.rd);
    if (!sbc && m.is_reg() && m.r == dd && !(n.is_reg() && n.r == dd)) std::swap(n, m);
    Gp acc = dd;
    if (m.is_reg() && m.r == dd && !(n.is_reg() && n.r == dd)) acc = alloc();
    if (!(n.is_reg() && n.r == acc)) {
        // Flag-free: the carry-in still lives in the current flags.
        if (n.is_zero()) a_.mov_imm(acc, 0);
        else load(bits, acc, n);
    }
    bool want_c = !sbc;   // ADC wants CF = C, SBC wants CF = !C
    switch (flags_) {
    case FlagsState::host_sub_borrow:
    case FlagsState::host_sub_zero:
    case FlagsState::host_sub:
        if (want_c) a_.cmc();
        break;
    case FlagsState::host_add:
    case FlagsState::host_logic_zero:
    case FlagsState::host_logic:
        if (!want_c) a_.cmc();
        break;
    default:   // ctx (fused FCMP flags were materialized above)
        a_.emit_rm(0, false, {0x0f, 0xba}, 4, ptr(Gp::r15, ctx_disp(offsetof(GuestContext, nzcv))), 1);
        a_.db(29);   // bt dword [nzcv], 29 -> CF = C
        if (!want_c) a_.cmc();
        break;
    }
    alu(sbc ? Alu::sbb : Alu::adc, bits, acc, m);
    if (acc != dd) a_.mov(bits, dd, acc);
    if (d.s) set_flags(sbc ? FlagsProducer::sub : FlagsProducer::add);
    else flags_ = FlagsState::ctx;
}

void RegionEmitter::e_logic_shift(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const auto n = val(d.rn);
    const auto mraw = val(d.rm);
    const auto already_z32 = [&](unsigned g) {
        return g < 31 && isel_on(isel_no_zext) &&
               ((ext_facts(plan_, index_, g) & ext_zero32) || zero_extended(index_, g, 32));
    };
    const auto can_direct_ctx = [&](unsigned g, bool need_clean_slot) {
        if (g >= 31 || pinned(g) || family_mode_ || !cur_ || !isel_on(isel_no_srcreg)) return false;
        if (galias_host_[g] >= 0 || (branch_alias_pin_ != Gp::none && branch_alias_guest_ == g)) return false;
        const auto h = gc_.host[g];
        if (h >= 0) {
            const auto uh = static_cast<unsigned>(h);
            if (galias_of_[uh] != 0 || !is_free(x64::gp(uh))) return false;
            if (need_clean_slot && ((gc_.dirty >> uh) & 1u) != 0) return false;
        }
        if (!direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, g,
                                (free_gpr_ & ~gc_.dirty) == 0))
            return false;
        return merge_host(g, false) < 0;
    };
    if (!d.s) {
        if (n.is_zero()) {   // MOV / MVN / zero
            if (d.op == 0) {   // AND/BIC with XZR
                if (can_direct_ctx(d.rd, false)) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.mov(64, gmem(d.rd), 0);
                    return;
                }
                zero(dst(d.rd));
                return;
            }
            if (!d.invert && d.amount == 0 && d.rd == d.rm && d.rd < 31 && (d.sf || already_z32(d.rd))) return;
            if (!d.invert && d.amount == 0 && !mraw.is_zero() && d.rd != d.rm &&
                (d.sf || already_z32(d.rm)) && can_direct_ctx(d.rd, false)) {
                const Gp mr = mraw.is_reg() ? mraw.r : (mraw.is_mem() ? cached_gpr(mraw.g) : Gp::none);
                if (mr != Gp::none) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.mov(64, gmem(d.rd), mr);
                    return;
                }
            }
            if (d.invert && d.amount == 0 && d.rd == d.rm && d.sf && can_direct_ctx(d.rd, true)) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                a_.unary(2, 64, gmem(d.rd));
                return;
            }
            const auto dd = dst(d.rd);
            if (d.invert && d.amount == 0 && !mraw.is_zero()) {
                const Gp mr = mraw.is_reg() ? mraw.r : (mraw.is_mem() ? cached_gpr(mraw.g) : Gp::none);
                if (mr != dd) load(bits, dd, mraw);
                a_.not_(bits, dd);
                return;
            }
            const auto ms = shifted(d.rm, d.shift, d.amount, bits);
            load(bits, dd, ms);
            if (d.invert) a_.not_(bits, dd);
            return;
        }
        if (mraw.is_zero()) {
            if (((!d.invert && d.op != 0) || (d.invert && d.op == 0)) && d.rd == d.rn && d.rd < 31 &&
                (d.sf || already_z32(d.rd)))
                return;
            if (!d.invert && d.op == 0 && can_direct_ctx(d.rd, false)) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                a_.mov(64, gmem(d.rd), 0);
                return;
            }
            if (((!d.invert && d.op != 0) || (d.invert && d.op == 0)) && d.rd != d.rn &&
                (d.sf || already_z32(d.rn)) && can_direct_ctx(d.rd, false)) {
                const Gp nr = n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none);
                if (nr != Gp::none) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.mov(64, gmem(d.rd), nr);
                    return;
                }
            }
            if (d.invert && d.op != 0 && d.op != 1 && d.rd == d.rn && d.sf && can_direct_ctx(d.rd, true)) {
                if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                note_write(d.rd);
                a_.unary(2, 64, gmem(d.rd));
                return;
            }
            const auto dd = dst(d.rd);
            if (!d.invert) {
                if (d.op == 0) zero(dd);
                else load(bits, dd, n);
            } else if (d.op == 0) {
                load(bits, dd, n);
            } else if (d.op == 1) {
                mov_literal(dd, ones(bits));
            } else {
                const Gp nr = n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none);
                if (nr != dd) load(bits, dd, n);
                a_.not_(bits, dd);
            }
            return;
        }
    }
    static constexpr Alu ops[4] = {Alu::and_, Alu::or_, Alu::xor_, Alu::and_};
    // Known constant operand (unshifted, non-inverted): fold to immediate ALU/TEST.
    if (!d.invert && d.amount == 0 && isel_on(isel_no_fold)) {
        std::uint64_t cval = 0;
        unsigned base_g = d.rn;
        bool have_const = known_constant(plan_, index_, d.rm, cval);
        if (!have_const && known_constant(plan_, index_, d.rn, cval)) {
            have_const = true;
            base_g = d.rm;
        }
        if (have_const) {
            const auto base_v = val(base_g);
            const auto kval = cval & ones(bits);
            const bool and_narrow32 = d.sf && (d.op == 0 || d.op == 3) && kval <= 0xffffffffULL &&
                                      (!d.s || kval <= 0x7fffffffULL);
            const bool logic_narrow32 = and_narrow32 || (!d.s && d.sf && kval <= 0xffffffffULL &&
                                                         base_g < 31 && already_z32(base_g));
            if (!base_v.is_zero() && (logic_narrow32 || fits_imm32(kval, bits))) {
                const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(kval));
                if (d.s && d.rd == 31) {
                    const unsigned twidth = kval < 0x80 ? 8u : (kval < 0x80000000ULL ? 32u : bits);
                    if (base_v.is_mem() && cached_gpr(base_v.g) == Gp::none &&
                        (twidth == 8 || safe_mem_imm32(i32, true)))
                        a_.test(twidth, gmem(base_v.g), i32);
                    else a_.test(twidth, in_reg(base_v), i32);
                    set_flags(FlagsProducer::logic);
                    return;
                }
                if (!d.s && d.rd == 31) return;
                if (!d.s && d.op == 0) {
                    if (kval == 0xff || kval == 0xffff) {
                        const auto dd = dst(d.rd);
                        const unsigned width = kval == 0xff ? 8 : 16;
                        const Gp h = base_v.is_reg() ? base_v.r : cached_gpr(base_v.g);
                        if (h != Gp::none) a_.movzx(32, dd, h, width);
                        else a_.movzx(32, dd, gmem(base_v.g), width);
                        return;
                    }
                    if (kval == 0xffffffffULL) {
                        load(32, dst(d.rd), base_v);
                        return;
                    }
                }
                if (d.rd == base_g && (d.s || (!keep_flags() && bool_reader_ < 0)) && (d.sf || already_z32(d.rd)) &&
                    fits_imm32(kval, bits) &&
                    ((i32 >= -128 && i32 <= 127) || safe_mem_imm32(i32, true)) && can_direct_ctx(d.rd, true)) {
                    if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
                    note_write(d.rd);
                    a_.alu(ops[d.op], bits, gmem(d.rd), i32);
                    if (!flags_saved_) {
                        zf_inst_ = index_;
                        logic_flags_inst_ = index_;
                        zf_guest_ = static_cast<std::uint8_t>(d.rd);
                        zf_bits_ = static_cast<std::uint8_t>(bits);
                    }
                    if (d.s) set_flags(FlagsProducer::logic);
                    else if (is_host(flags_)) flags_ = FlagsState::ctx;
                    return;
                }
                if (!d.s) prepare_clobber();
                const auto dd = dst(d.rd);
                const Gp br = base_v.is_reg() ? base_v.r : (base_v.is_mem() ? cached_gpr(base_v.g) : Gp::none);
                const unsigned op_bits = logic_narrow32 ? 32u : bits;
                if (br != dd) load(op_bits, dd, base_v);
                a_.alu(ops[d.op], op_bits, dd, i32);
                if (d.rd != 31 && !flags_saved_) {
                    zf_inst_ = index_;
                    if (!logic_narrow32 || (and_narrow32 && kval <= 0x7fffffffULL)) logic_flags_inst_ = index_;
                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                    zf_bits_ = static_cast<std::uint8_t>(bits);
                }
                if (d.s) set_flags(FlagsProducer::logic);
                return;
            }
        }
    }
    // In-place unshifted non-inverted AND/ORR/EOR/ANDS directly on GuestContext::x[rd].
    if (!d.invert && d.amount == 0 && d.rd < 31 && (d.rd == d.rn || d.rd == d.rm) && d.rn != d.rm &&
        !n.is_zero() && !mraw.is_zero() && (d.s || (!keep_flags() && bool_reader_ < 0)) &&
        (d.sf || already_z32(d.rd)) && can_direct_ctx(d.rd, true)) {
        const auto& ov = d.rd == d.rn ? mraw : n;
        const Gp oh = ov.is_reg() ? ov.r : (ov.is_mem() ? cached_gpr(ov.g) : Gp::none);
        if (oh != Gp::none) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            a_.alu(ops[d.op], bits, gmem(d.rd), oh);
            if (!flags_saved_) {
                zf_inst_ = index_;
                logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            if (d.s) set_flags(FlagsProducer::logic);
            else if (is_host(flags_)) flags_ = FlagsState::ctx;
            return;
        }
    }
    if (!d.s) prepare_clobber();
    // Dead-source host handoff for unshifted non-inverted AND/ORR/EOR/ANDS:
    // avoids `mov dst, rn; or dst, rm` when an unpinned cached source is dead
    // (notably V8 compressed-pointer `LDR wTmp, [obj]; ORR xDst, x28, xTmp`).
    if (!d.invert && d.amount == 0 && d.rd < 31 && d.rn != d.rm && d.rd != d.rn && d.rd != d.rm &&
        !n.is_zero() && !mraw.is_zero()) {
        Gp dd = Gp::none;
        const Val* other = nullptr;
        if ((dd = handoff_dead_src(d.rd, d.rn)) != Gp::none) other = &mraw;
        else if ((dd = handoff_dead_src(d.rd, d.rm)) != Gp::none) other = &n;
        if (dd != Gp::none) {
            alu(ops[d.op], bits, dd, resolve(*other));
            if (!flags_saved_) {
                zf_inst_ = index_;
                logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            if (d.s) set_flags(FlagsProducer::logic);
            return;
        }
    }
    // Commutative shifted AND/ORR/EOR/ANDS: shift rm directly into dd when dd
    // will not alias rn, saving a scratch temp and a mov (e.g. V8 LoadIC hash).
    if (!d.invert && d.amount != 0 && !mraw.is_zero() && !(d.s && d.rd == 31) &&
        !(n.is_reg() && d.rd == d.rn) &&
        !(n.is_mem() && d.rd == d.rn && reusable_gpr(d.rd) != Gp::none)) {
        const auto dd = dst(d.rd);
        const auto mv = resolve(mraw);
        Gp src = mv.r;
        if (!mv.is_reg()) {
            load(64, dd, mv);
            src = dd;
        }
        shift_imm(shift_op(d.shift), bits, dd, src, d.amount);
        alu(ops[d.op], bits, dd, n);
        if (d.rd != 31 && !flags_saved_) {
            zf_inst_ = index_;
            logic_flags_inst_ = index_;
            zf_guest_ = static_cast<std::uint8_t>(d.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
        }
        if (d.s) set_flags(FlagsProducer::logic);
        return;
    }
    auto ms = shifted(d.rm, d.shift, d.amount, bits);
    const auto use_ctx_mem = [&](unsigned g) {
        return g < 31 && !pinned(g) && cached_gpr(g) == Gp::none &&
               (!may_cache() || !gpr_read_soon(g) || (free_gpr_ & ~gc_.mask) == 0);
    };
    if (d.invert) {
        if ((d.op == 0 || d.op == 3) && cpu_features().bmi1) {   // BIC / BICS: andn
            const auto mr = in_reg(ms);
            const auto dd = d.rd == 31 ? alloc() : dst(d.rd);
            if (n.is_mem() && use_ctx_mem(n.g))
                a_.vex_rm({0, 2, 0xf2, bits == 64}, false, x64::id(dd), x64::id(mr), gmem(n.g));
            else
                a_.andn(bits, dd, mr, in_reg(n));
            if (d.rd != 31 && !flags_saved_) {
                zf_inst_ = index_;
                logic_flags_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            if (d.s) set_flags(FlagsProducer::logic);
            return;
        }
        const auto t = alloc();
        load(bits, t, ms);
        a_.not_(bits, t);
        ms = Val{Val::K::reg, t, 0};
    }
    if (d.s && d.rd == 31) {   // TST
        // Redundant TST Xd, Xd right after an x64 AND/OR/XOR/ANDN writing Xd
        // at the same width: host EFLAGS already hold exact SF/ZF/CF=0/OF=0.
        if (!d.invert && d.op == 3 && d.amount == 0 && d.rn == d.rm && d.rn < 31 &&
            logic_flags_inst_ == index_ - 1 && !cur_->leader && zf_guest_ == d.rn && zf_bits_ == bits &&
            !flags_saved_ && bool_reader_ < 0) {
            set_flags(FlagsProducer::logic);
            return;
        }
        const Gp nh = n.is_reg() ? n.r : (n.is_mem() ? cached_gpr(n.g) : Gp::none);
        const Gp mh = ms.is_reg() ? ms.r : (ms.is_mem() ? cached_gpr(ms.g) : Gp::none);
        if (nh != Gp::none && ms.is_mem() && use_ctx_mem(ms.g)) {
            a_.emit_rm(0, bits == 64, {0x85}, x64::id(nh), gmem(ms.g));
        } else if (mh != Gp::none && n.is_mem() && use_ctx_mem(n.g)) {
            a_.emit_rm(0, bits == 64, {0x85}, x64::id(mh), gmem(n.g));
        } else if (n.is_mem() && ms.is_mem() && use_ctx_mem(n.g)) {
            const auto mr = in_reg(ms);
            a_.emit_rm(0, bits == 64, {0x85}, x64::id(mr), gmem(n.g));
        } else {
            const auto mr = in_reg(ms);
            const auto nr = in_reg(n);
            a_.test(bits, nr, mr);
        }
        set_flags(FlagsProducer::logic);
        return;
    }
    binop(ops[d.op], bits, dst(d.rd), n, ms, true);
    if (d.rd != 31 && !flags_saved_) {
        zf_inst_ = index_;
        logic_flags_inst_ = index_;
        zf_guest_ = static_cast<std::uint8_t>(d.rd);
        zf_bits_ = static_cast<std::uint8_t>(bits);
    }
    if (d.s) set_flags(FlagsProducer::logic);
}

void RegionEmitter::e_ccmp(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const bool ccmn = d.op == 0;
    const auto reader = d.cond < 14 ? ccmp_bool_reader() : -1;
    // CCMN #imm (imm in 1..31): CMP #-imm has identical N, Z, V and C = !borrow
    // (FlagsProducer::sub), avoiding a scratch copy of Rn when the producer
    // state is consumed locally (or dead) rather than entering a flags join.
    const bool ccmn_as_cmp = ccmn && d.imm_form && d.imm != 0 && isel_on(isel_no_srcreg) && (reader >= 0 || !live_out_);
    const bool emit_add = ccmn && !ccmn_as_cmp;
    const auto cmp_imm = ccmn_as_cmp ? -static_cast<std::int32_t>(d.imm) : static_cast<std::int32_t>(d.imm);
    // Only the branchy fallback needs AL/AH to synthesize NZCV.
    if (reader < 0 && d.cond < 14) take(Gp::rax);
    const auto nv = val(d.rn);
    Val mv;
    if (!d.imm_form) mv = val(d.rm);
    // Operands for the compare, prepared without touching the flags.
    Gp nr = Gp::none;
    if (emit_add || nv.is_zero()) {
        nr = alloc();
        if (nv.is_zero()) a_.mov_imm(nr, 0);
        else load(64, nr, nv);
    }
    Gp mr = Gp::none;
    if (!d.imm_form && mv.is_mem() && (nv.is_mem() && nr == Gp::none)) mr = in_reg(mv);
    const auto do_compare = [&] {
        if (emit_add) {
            if (d.imm_form) a_.add(bits, nr, static_cast<std::int32_t>(d.imm));
            else if (mv.is_zero()) a_.add(bits, nr, 0);
            else alu(Alu::add, bits, nr, mv);
            return;
        }
        if (d.imm_form) {
            if (nr != Gp::none) a_.cmp(bits, nr, cmp_imm);
            else if (nv.is_mem() && cached_gpr(nv.g) != Gp::none) a_.cmp(bits, cached_gpr(nv.g), cmp_imm);
            else if (nv.is_mem()) a_.cmp(bits, gmem(nv.g), cmp_imm);
            else a_.cmp(bits, nv.r, cmp_imm);
            return;
        }
        if (nr != Gp::none) { alu(Alu::cmp, bits, nr, mv); return; }
        if (nv.is_reg()) { alu(Alu::cmp, bits, nv.r, mv); return; }
        if (const auto h = cached_gpr(nv.g); h != Gp::none) { alu(Alu::cmp, bits, h, mv); return; }
        if (mv.is_zero()) a_.cmp(bits, gmem(nv.g), 0);
        else if (mv.is_reg()) a_.alu(Alu::cmp, bits, gmem(nv.g), mv.r);
        else a_.alu(Alu::cmp, bits, gmem(nv.g), mr);
    };
    const auto producer = emit_add ? FlagsProducer::add : FlagsProducer::sub;
    if (d.cond >= 14) {
        do_compare();
        set_flags(producer);
        return;
    }
    // The next instruction is the only reader of the result (B.cond/CSEL
    // family, NZCV dead after it): no branch. With c1 the condition, c2 the
    // reader's and K = c2 on the immediate NZCV (known here), the reader is
    // taken iff c1 ? c2(compare) : K, i.e. (c1 & c2) or (!c1 | c2): two
    // setcc and one test/or, read as NE (bool_reader_).
    if (reader >= 0) {
        const unsigned c2 = plan_.insts[static_cast<std::size_t>(reader)].inst.cond;
        const bool k = condition_holds(c2, static_cast<std::uint32_t>(d.imms) << 28);
        const auto t1 = alloc();
        const auto c = condition(d.cond);
        a_.setcc(k ? x64::invert(c) : c, t1);
        do_compare();
        set_flags(producer);
        const auto t2 = alloc();
        a_.setcc(condition(c2), t2);
        if (k) a_.alu(Alu::or_, 8, t1, t2);
        else a_.test(8, t1, t2);
        set_flags(FlagsProducer::logic);
        bool_reader_ = reader;
        return;
    }
    const auto c = condition(d.cond);
    const auto lfalse = a_.new_label(), ldone = a_.new_label();
    const unsigned nz = d.imms;
    const bool fn = (nz & 8) != 0, fz = (nz & 4) != 0, fc = (nz & 2) != 0, fv = (nz & 1) != 0;
    const bool cf = emit_add ? fc : !fc;
    const unsigned ah = (fn ? 0x80u : 0u) | (fz ? 0x40u : 0u) | (cf ? 1u : 0u);
    const unsigned imm = (ah << 8) | (fv ? 1u : 0u);
    // The usual fallback NZCV values can be synthesized with XOR or TEST.
    // Keep SAHF for overflow and for the non-arithmetic N=Z=1 combination.
    const auto emit_const_flags = [this, fn, fz, cf, fv, imm]() {
        if (fv || (fz && fn)) {
            a_.mov_imm(Gp::rax, imm);
            a_.alu(Alu::add, 8, Gp::rax, 0x7f);   // OF = (al == 1)
            a_.sahf();
            return;
        }
        if (fz) {
            a_.xor_(32, Gp::rax, Gp::rax);
        } else {
            mov8_imm(a_, Gp::rax, fn ? 0x80u : 1u);
            a_.test(8, Gp::rax, Gp::rax);
        }
        if (cf) a_.db(0xf9);   // STC, preserving SF/ZF/OF
    };
    // When CCMP feeds an adjacent B.cond:
    //  - If the immediate-NZCV outcome forces B.cond taken (k == true), defer
    //    the immediate-NZCV sahf block out-of-line jumping straight to B.cond's
    //    taken destination (via cond_branch): zero hot jmp, zero hot sahf bytes,
    //    strictly better or equal on every path (0/1/2 jumps vs 1/2/2 inline).
    //  - If k == false and the fallthrough exits the region, defer back to ldone.
    bool defer_taken = false;
    bool defer_ldone = false;
    if (can_defer_cold() && index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
        const auto& pb = plan_.insts[static_cast<std::size_t>(index_) + 1];
        if (pb.inst.kind == Kind::branch_cond && !pb.leader && pb.pc == cur_->pc + 4 && pb.inst.cond < 14) {
            const bool k = condition_holds(pb.inst.cond, static_cast<std::uint32_t>(d.imms) << 28);
            if (k) {
                // lfalse jumps straight to B.cond's taken destination, bypassing
                // any code between CCMP and B.cond's jcc. Allow only when
                // B.cond will emit neither alias resolves, nor dirty-cache
                // flushes, nor inline edge_cache(taken, true) before its jcc.
                const bool no_pre_flush =
                    alias_count_ == 0 && galias_count_ == 0 && slot_alias_count_ == 0 &&
                    ((gc_.dirty | vc_.dirty) == 0 || dirty_crosses_branch(index_ + 1));
                const bool no_inline_edge =
                    pb.taken < 0 ||
                    (pb.taken > index_ + 1 && plan_.insts[static_cast<std::size_t>(pb.taken)].leader &&
                     lent_at(pb.taken) == lent_ &&
                     (is_pending_target(pb.taken) || s_.cache_slot[static_cast<std::size_t>(pb.taken)] >= 0));
                if (no_pre_flush && no_inline_edge) defer_taken = true;
                else defer_ldone = true;
            } else if (pb.fall < 0) {
                defer_ldone = true;
            }
        }
    }
    if (defer_taken) {
        a_.jcc(x64::invert(c), lfalse);
        do_compare();
        ccmp_cold_inst_ = index_ + 1;
        ccmp_cold_label_ = lfalse;
        ccmp_cold_nzcv_ = nz;
    } else if (defer_ldone) {
        a_.jcc(x64::invert(c), lfalse);
        do_compare();
        a_.bind(ldone);
        defer_cold([this, lfalse, ldone, emit_const_flags]() {
            a_.bind(lfalse);
            emit_const_flags();
            a_.jmp(ldone);
        });
    } else {
        a_.jcc_short(x64::invert(c), lfalse);
        do_compare();
        a_.jmp_short(ldone);
        a_.bind(lfalse);
        emit_const_flags();
        a_.bind(ldone);
    }
    set_flags(producer);
}

// CCMP fusion (e_ccmp): index of its flags reader when that is a B.cond or a
// CSEL-family instruction in the same block after which NZCV is dead, with
// at most three instructions in between that neither touch the flags nor
// may fault (they keep EFLAGS or park the answer: RegionEmitter::park_bool);
// else -1. Single-flag FCMP conditions (e.g. LE/GT/GE/LT/VS/VC) fuse directly
// via their native x64 condition without needing parity checks.
std::int32_t RegionEmitter::ccmp_bool_reader() const {
    if (!codegen_on(knob_no_ccmp_fusion)) return -1;
    if (is_fcmp(flags_) && (cur_->inst.cond >= 14 || fcmp_cond(cur_->inst.cond).k != FcmpCond::K::single)) return -1;
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    for (std::int32_t j = index_ + 1; j < n && j <= index_ + 4; ++j) {
        const auto& pj = plan_.insts[static_cast<std::size_t>(j)];
        if (pj.leader || pj.pc != plan_.insts[static_cast<std::size_t>(j) - 1].pc + 4 || pj.family >= 0 ||
            pj.try_family || pj.inst.kind == Kind::unknown || pj.conservative_writes || pj.inline_call || pj.inline_ret)
            return -1;
        if (pj.reads_flags) {
            if (pj.flags_live_out || pj.writes_flags) return -1;
            if (pj.inst.kind != Kind::branch_cond && pj.inst.kind != Kind::csel) return -1;
            return pj.inst.cond < 14 ? j : -1;
        }
        if (pj.writes_flags || pj.may_fault || pj.flow != Flow::normal) return -1;
    }
    return -1;
}

// Branchless dead-CSET byte-OR/AND fusion:
//   CSET w1, c1 ; [LDR wT, =lit ;] CMP a, b ; CSET w2, c2 ; ORR/AND w3, w1, w2 ; CBZ/CBNZ/TBZ#0/TBNZ#0 w3
// When w1, w2, w3 (and optional same-page wT) are observably dead after the
// branch (or dead on fallthrough with uniquely known architectural values on a
// cold taken/deopt edge) and NZCV is dead after CSET2, skips both 32-bit
// zero-extensions (`mov r32, 0`), folds an optional same-page literal load
// straight into `cmp reg, [lit_base+disp]`, evaluates `setcc t1b; cmp;
// setcc t2b; or/test t1b, t2b` in two scratch bytes, and feeds the adjacent
// branch via cset_inst_ (consumed = 4 or 5).
unsigned RegionEmitter::try_fuse_cset_bool(const Inst& d) {
    if (flags_saved_ || bool_reader_ >= 0 || d.rd >= 31) return 0;
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    if (index_ + 4 >= n) return 0;
    const auto& p1_raw = plan_.insts[static_cast<std::size_t>(index_ + 1)];
    const bool has_lit = p1_raw.inst.kind == Kind::load_literal;
    const std::int32_t off = has_lit ? 1 : 0;
    if (index_ + 4 + off >= n) return 0;
    if (has_lit && !is_host(flags_) && std::popcount(free_gpr_) < 6) return 0;
    for (std::int32_t k = 1; k <= 4 + off; ++k) {
        const auto& pk = plan_.insts[static_cast<std::size_t>(index_ + k)];
        const bool lit_ok = has_lit && k == 1;
        if (pk.leader || pk.pc != cur_->pc + 4u * static_cast<unsigned>(k) || (!lit_ok && pk.may_fault) ||
            pk.conservative_writes || pk.family >= 0 || pk.try_family || pk.inline_call || pk.inline_ret)
            return 0;
        if (k <= 3 + off && pk.flow != Flow::normal) return 0;
    }
    const unsigned w1 = d.rd;
    unsigned wT = 31;
    std::uint64_t lit_addr = 0;
    std::uint8_t lit_bits = 32;
    if (has_lit) {
        const auto& pl = p1_raw.inst;
        if (pl.mem != MemOp::load || (pl.size != 2 && pl.size != 3) || pl.rd >= 31 || pl.rd == w1) return 0;
        lit_addr = static_cast<std::uint64_t>(pl.imm);
        const auto lit_end = lit_addr + (std::uint64_t{1} << pl.size) - 1u;
        // Same 4 KiB page as executing cur_->pc OR as an already-executed
        // literal-pool load in this basic block: guaranteed mapped (never faults).
        const bool same_pc_page =
            ((lit_addr ^ cur_->pc) & ~4095ULL) == 0 && ((lit_end ^ cur_->pc) & ~4095ULL) == 0;
        const bool same_lit_page = lit_base_reg_ != Gp::none &&
                                   ((lit_addr ^ lit_base_pc_) & ~4095ULL) == 0 &&
                                   ((lit_end ^ lit_base_pc_) & ~4095ULL) == 0;
        if (!same_pc_page && !same_lit_page) return 0;
        wT = pl.rd;
        lit_bits = pl.size == 3 ? 64 : 32;
    }
    const auto& p1 = plan_.insts[static_cast<std::size_t>(index_ + 1 + off)];
    const auto& p2 = plan_.insts[static_cast<std::size_t>(index_ + 2 + off)];
    const auto& p3 = plan_.insts[static_cast<std::size_t>(index_ + 3 + off)];
    const auto& p4 = plan_.insts[static_cast<std::size_t>(index_ + 4 + off)];
    const auto& c1 = p1.inst;
    const bool cmp_imm = !has_lit && c1.kind == Kind::add_sub_imm && c1.op == 1 && c1.s && c1.rd == 31;
    const bool cmp_reg = c1.kind == Kind::add_sub_shift && c1.op == 1 && c1.s && c1.rd == 31 && c1.amount == 0;
    if (!cmp_imm && !cmp_reg) return 0;
    if (has_lit && (c1.sf != (p1_raw.inst.size == 3) || c1.rm != wT || c1.rn == wT)) return 0;
    if ((p1.reads >> w1) & 1u) return 0;
    const auto& c2 = p2.inst;
    if (c2.kind != Kind::csel || c2.op != 1 || c2.rn != 31 || c2.rm != 31 || c2.cond >= 14 || c2.rd >= 31 ||
        c2.rd == w1 || p2.flags_live_out)
        return 0;
    const unsigned w2 = c2.rd;
    const auto& c3 = p3.inst;
    if (c3.kind != Kind::logic_shift || (c3.op != 0 && c3.op != 1) || c3.invert || c3.amount != 0 || c3.s ||
        c3.rd >= 31)
        return 0;
    if (!((c3.rn == w1 && c3.rm == w2) || (c3.rn == w2 && c3.rm == w1))) return 0;
    const unsigned w3 = c3.rd;
    const auto& c4 = p4.inst;
    const bool br_ok = (c4.kind == Kind::compare_branch && c4.rd == w3) ||
                       (c4.kind == Kind::test_branch && c4.rd == w3 && c4.amount == 0);
    if (!br_ok || p4.flags_live_in) return 0;
    const std::int32_t br_idx = index_ + 4 + off;

    const auto is_cold_taken = [&](std::int32_t tgt) -> bool {
        if (tgt < 0) return true;
        if (tgt <= br_idx || plan_.insts[static_cast<std::size_t>(tgt)].loop_header) return false;
        std::int32_t cur_i = tgt;
        for (int steps = 0; steps < 8 && cur_i >= 0 && cur_i < n; ++steps) {
            const auto& pt = plan_.insts[static_cast<std::size_t>(cur_i)];
            if (pt.flow == Flow::call || pt.flow == Flow::trap || pt.flow == Flow::interpret || pt.flow == Flow::svc)
                return true;
            if (pt.flow == Flow::jump) {
                if (pt.taken < 0) return true;
                cur_i = pt.taken;
                continue;
            }
            if (pt.flow == Flow::normal) {
                if (pt.fall < 0) return true;
                cur_i = pt.fall;
                continue;
            }
            return false;
        }
        return false;
    };
    const bool can_cold_taken = can_defer_cold() && dead_on_ && p4.flow == Flow::cond && p4.fall == br_idx + 1 &&
                                static_cast<std::size_t>(p4.fall) < s_.olive_in.size() && is_cold_taken(p4.taken);
    const std::uint64_t fall_live = can_cold_taken ? s_.olive_in[static_cast<std::size_t>(p4.fall)] : ~0ULL;

    // On ORR + CBZ/TBZ#0, taken implies w1==0, w2==0, w3==0.
    // On AND + CBNZ/TBNZ#0, taken implies w1==1, w2==1, w3==1.
    // On ORR + CBNZ or AND + CBZ, only w3's value (1 or 0) is uniquely known.
    const bool all_known_taken = (c3.op == 1 && c4.op == 0) || (c3.op == 0 && c4.op == 1);
    const std::uint64_t taken_val = c4.op == 0 ? 0ULL : 1ULL;
    CsetColdFix fixes[4]{};
    unsigned fix_count = 0;
    const auto check_reg = [&](unsigned r, bool known_taken, bool is_lit_fix) -> bool {
        if (gpr_dead_after(br_idx, r)) return true;
        if (!can_cold_taken || !known_taken || ((fall_live >> r) & 1u) != 0) return false;
        fixes[fix_count++] = {static_cast<std::uint8_t>(r), is_lit_fix, lit_bits, is_lit_fix ? lit_addr : taken_val};
        return true;
    };
    if (has_lit && wT != w2 && wT != w3 && !check_reg(wT, true, true)) return 0;
    if (w1 != w3 && !check_reg(w1, all_known_taken, false)) return 0;
    if (w2 != w3 && !check_reg(w2, all_known_taken, false)) return 0;
    if (!check_reg(w3, true, false)) return 0;

    // Reserve an existing lit_base_reg_ in range BEFORE alloc() for t1 so t1
    // does not clobber it and we reuse [lit_base_reg_ + delta] without movabs.
    Gp lit_reg = Gp::none;
    std::int32_t lit_disp = 0;
    if (has_lit && lit_base_reg_ != Gp::none && is_free(lit_base_reg_) &&
        !((gc_.mask >> x64::id(lit_base_reg_)) & 1u)) {
        const auto delta = static_cast<std::int64_t>(lit_addr) - static_cast<std::int64_t>(lit_base_pc_);
        if (delta >= -1048576 && delta <= 1048576) {
            free_gpr_ &= ~(1u << x64::id(lit_base_reg_));
            lit_reg = lit_base_reg_;
            lit_disp = static_cast<std::int32_t>(delta);
        }
    }
    // Protect c1's cached operands from being chosen as the eviction victim by
    // alloc() for t1, avoiding a spill immediately followed by a reload.
    if (std::popcount(free_gpr_) > (has_lit && lit_reg == Gp::none ? 3 : 2)) {
        if (c1.rn < 31 && !pinned(c1.rn)) (void)borrow_gpr(c1.rn);
        if (!has_lit && !cmp_imm && c1.rm < 31 && !pinned(c1.rm) && std::popcount(free_gpr_) > 2)
            (void)borrow_gpr(c1.rm);
    }
    const auto t1 = alloc();
    a_.setcc(x64::invert(condition(d.cond)), t1);
    const unsigned cbits = c1.sf ? 64 : 32;
    if (has_lit) {
        if (lit_reg == Gp::none) {
            lit_reg = alloc();
            fixup_imm64(lit_reg, lit_addr);
            lit_base_reg_ = lit_reg;
            lit_base_pc_ = lit_addr;
        }
        const auto cn = val(c1.rn);
        const Gp nr = cn.is_zero() ? zero_reg() : in_reg(cn);
        a_.alu(x64::Alu::cmp, cbits, nr, ptr(lit_reg, lit_disp));
        free_gpr_ |= 1u << x64::id(lit_reg);   // done with lit_reg; alloc() preserves lit_base_reg_ if another reg is free
    } else if (cmp_imm) {
        const auto cn = val(c1.rn, true);
        if (cn.is_reg()) a_.cmp(cbits, cn.r, static_cast<std::int32_t>(c1.imm));
        else if (const auto h = cached_gpr(cn.g); h != Gp::none) a_.cmp(cbits, h, static_cast<std::int32_t>(c1.imm));
        else a_.cmp(cbits, gmem(cn.g), static_cast<std::int32_t>(c1.imm));
    } else {
        compare(cbits, val(c1.rn), val(c1.rm));
    }
    set_flags(FlagsProducer::sub);
    const auto t2 = alloc();
    a_.setcc(x64::invert(condition(c2.cond)), t2);
    if (c3.op == 1) a_.alu(Alu::or_, 8, t1, t2);
    else a_.test(8, t1, t2);
    if (!pinned(w1)) cache_drop_guest(gc_, w1);
    if (has_lit && !pinned(wT)) cache_drop_guest(gc_, wT);
    if (!pinned(w2)) cache_drop_guest(gc_, w2);
    if (!pinned(w3)) cache_drop_guest(gc_, w3);
    flags_ = FlagsState::ctx;
    cset_inst_ = index_ + 3 + off;
    cset_guest_ = static_cast<std::uint8_t>(w3);
    cset_cond_ = Cond::ne;
    if (fix_count > 0) {
        cset_cold_inst_ = br_idx;
        cset_cold_fix_count_ = fix_count;
        for (unsigned i = 0; i < fix_count; ++i) cset_cold_fixes_[i] = fixes[i];
    }
    return static_cast<unsigned>(4 + off);
}

unsigned RegionEmitter::e_csel(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const auto n = val(d.rn), m = val(d.rm);
    // Fused FCMP flags whose condition needs the parity flag as well: two cmovs.
    const bool pair = d.cond < 14 && is_fcmp(flags_) && fcmp_cond(d.cond).k != FcmpCond::K::single;
    if (d.cond < 14 && d.op == 1 && n.is_zero() && m.is_zero() && !pair) {
        if (const unsigned consumed = try_fuse_cset_bool(d); consumed != 0) return consumed;
    }
    // Dead CSET/CSETM feeding an adjacent CBZ/CBNZ or TBZ/TBNZ #0: the branch
    // consumes host EFLAGS directly via cset_inst_. When d.rd is dead after the
    // branch (or dead on fallthrough with a cold taken/deopt edge), skip
    // materializing d.rd on the hot path completely.
    if (d.cond < 14 && (d.op == 1 || d.op == 2) && n.is_zero() && m.is_zero() && !pair && d.rd < 31 && !flags_saved_ &&
        (bool_reader_ < 0 || bool_reader_ == index_) && index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
        const std::int32_t br_idx = index_ + 1;
        const auto& nxt = plan_.insts[static_cast<std::size_t>(br_idx)];
        const bool br_ok = !nxt.leader && nxt.pc == cur_->pc + 4 && !nxt.may_fault && !nxt.conservative_writes &&
                           nxt.family < 0 && !nxt.try_family && !nxt.inline_call && !nxt.inline_ret &&
                           ((nxt.inst.kind == Kind::compare_branch && nxt.inst.rd == d.rd) ||
                            (nxt.inst.kind == Kind::test_branch && nxt.inst.rd == d.rd && nxt.inst.amount == 0));
        if (br_ok) {
            bool elide = gpr_dead_after(br_idx, d.rd);
            bool need_cold_fix = false;
            if (!elide && can_defer_cold() && dead_on_ && nxt.flow == Flow::cond && nxt.fall == br_idx + 1 &&
                static_cast<std::size_t>(nxt.fall) < s_.olive_in.size() &&
                ((s_.olive_in[static_cast<std::size_t>(nxt.fall)] >> d.rd) & 1u) == 0) {
                bool cold_tgt = nxt.taken < 0;
                if (!cold_tgt && nxt.taken > br_idx && !plan_.insts[static_cast<std::size_t>(nxt.taken)].loop_header) {
                    const auto n_inst = static_cast<std::int32_t>(plan_.insts.size());
                    std::int32_t cur_i = nxt.taken;
                    for (int steps = 0; steps < 8 && cur_i >= 0 && cur_i < n_inst; ++steps) {
                        const auto& pt = plan_.insts[static_cast<std::size_t>(cur_i)];
                        if (pt.flow == Flow::call || pt.flow == Flow::trap || pt.flow == Flow::interpret ||
                            pt.flow == Flow::svc) {
                            cold_tgt = true;
                            break;
                        }
                        if (pt.flow == Flow::jump) {
                            if (pt.taken < 0) { cold_tgt = true; break; }
                            cur_i = pt.taken;
                        } else if (pt.flow == Flow::normal) {
                            if (pt.fall < 0) { cold_tgt = true; break; }
                            cur_i = pt.fall;
                        } else {
                            break;
                        }
                    }
                }
                if (cold_tgt) {
                    elide = true;
                    need_cold_fix = true;
                }
            }
            if (elide) {
                if (!pinned(d.rd)) cache_drop_guest(gc_, d.rd);
                const auto c = condition(d.cond);
                cset_inst_ = index_;
                cset_guest_ = static_cast<std::uint8_t>(d.rd);
                cset_cond_ = x64::invert(c);
                if (need_cold_fix) {
                    const std::uint64_t tv = nxt.inst.op == 0 ? 0ULL : (d.op == 1 ? 1ULL : ones(bits));
                    cset_cold_inst_ = br_idx;
                    cset_cold_fix_count_ = 1;
                    cset_cold_fixes_[0] = {static_cast<std::uint8_t>(d.rd), false, 0, tv};
                }
                return 1;
            }
        }
    }
    if (d.cond >= 14) {
        const auto dd = dst(d.rd);
        load(bits, dd, n);
        return 1;
    }
    if (d.op == 1 && n.is_zero() && m.is_zero() && !pair) {   // CSET
        const auto c = condition(d.cond);
        const auto inv_c = x64::invert(c);
        if (d.rd < 31 && !pinned(d.rd) && !family_mode_ && cur_ && isel_on(isel_no_srcreg) &&
            galias_host_[d.rd] < 0 && !(branch_alias_pin_ != Gp::none && branch_alias_guest_ == d.rd) &&
            (gc_.host[d.rd] < 0 ||
             (galias_of_[static_cast<unsigned>(gc_.host[d.rd])] == 0 &&
              is_free(x64::gp(static_cast<unsigned>(gc_.host[d.rd]))))) &&
            direct_ctx_plan_ok(plan_, s_.olive_out, dead_on_, write_back_, index_, d.rd,
                               (free_gpr_ & ~gc_.dirty) == 0) &&
            merge_host(d.rd, false) < 0) {
            if (gc_.host[d.rd] >= 0) cache_drop_guest(gc_, d.rd);
            note_write(d.rd);
            a_.mov(64, gmem(d.rd), 0);
            a_.emit_rm(0, false, {0x0f, static_cast<std::uint8_t>(0x90 + static_cast<unsigned>(inv_c))}, 0, gmem(d.rd));
            if (!flags_saved_) {
                cset_inst_ = index_;
                cset_guest_ = static_cast<std::uint8_t>(d.rd);
                cset_cond_ = inv_c;
            }
            return 1;
        }
        const auto dd = dst(d.rd);
        a_.setcc(inv_c, dd);
        a_.movzx(32, dd, dd, 8);
        if (d.rd < 31 && !flags_saved_) {
            cset_inst_ = index_;
            cset_guest_ = static_cast<std::uint8_t>(d.rd);
            cset_cond_ = inv_c;
        }
        return 1;
    }
    // Claim an unpinned guest's own cached host register in-place so CSEL/CSINC
    // with Rd == Rm or Rd == Rn updates the register directly without a mov.
    const auto reuse_own_cached = [&](unsigned g) -> Gp {
        if (!codegen_on(knob_no_gpr_reuse) || family_mode_ || !cur_ || !may_cache()) return Gp::none;
        if (g >= 31 || pinned(g) || pending_gpr_count_ >= std::size(pending_gpr_)) return Gp::none;
        const auto h = gc_.host[g];
        if (h < 0) return Gp::none;
        const auto uh = static_cast<unsigned>(h);
        const auto r = x64::gp(uh);
        if (!is_free(r) || galias_of_[uh] != 0) return Gp::none;
        free_gpr_ &= ~(1u << uh);
        note_write(g);
        pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(g), r};
        return r;
    };
    // Once NZCV dies, CF can be consumed destructively. After SUB, CF is
    // borrow, whereas after ADD it is carry. Leave fused CCMP readers alone.
    if (!live_out_ && bool_reader_ < 0 && !flags_saved_ && isel_on(isel_no_srcreg) &&
        ((flags_ == FlagsState::host_sub && d.cond == 2) || (flags_ == FlagsState::host_add && d.cond == 3))) {
        if (d.op == 2 && n.is_zero() && m.is_zero()) {
            const auto dd = dst(d.rd);
            a_.sbb(bits, dd, dd);   // CSETM: -CF
            flags_ = FlagsState::ctx;
            return 1;
        }
        if (d.op == 1 && d.rn == d.rm && !n.is_zero()) {
            Gp dd = Gp::none;
            if (d.rd == d.rn && !pinned(d.rd)) dd = reuse_own_cached(d.rd);
            else if (d.rd < 31 && d.rd != d.rn) dd = handoff_dead_src(d.rd, d.rn);
            const bool in_place = dd != Gp::none;
            if (!in_place) {
                dd = dst(d.rd);
                load(64, dd, n);   // ADC r32 also clears the upper half
            }
            a_.alu(Alu::adc, bits, dd, 0);
            flags_ = FlagsState::ctx;
            return 1;
        }
    }
    if (!live_out_ && bool_reader_ < 0 && !flags_saved_ && isel_on(isel_no_srcreg) && d.op == 2 &&
        n.is_zero() && m.is_zero() &&
        ((flags_ == FlagsState::host_sub && d.cond == 3) || (flags_ == FlagsState::host_add && d.cond == 2))) {
        const auto dd = dst(d.rd);
        a_.cmc();
        a_.sbb(bits, dd, dd);   // CSETM (inverted CF): -(~CF)
        flags_ = FlagsState::ctx;
        return 1;
    }
    if (d.op == 1 && n.is_zero() && m.is_zero() && pair && !live_out_ && !flags_saved_ && bool_reader_ < 0) {
        // CSET on two-flag FCMP condition with dead flags: 4 compact byte insns
        // (11-13B vs 20B cmov sequence) and sets ZF for adjacent CBZ/CBNZ.
        const auto fc = fcmp_cond(d.cond);
        const auto dd = dst(d.rd);
        const auto t = alloc();
        a_.setcc(x64::invert(fc.c), dd);
        if (fc.k == FcmpCond::K::and_np) {
            a_.setcc(Cond::p, t);
            a_.alu(Alu::or_, 8, dd, t);
        } else {
            a_.setcc(Cond::np, t);
            a_.alu(Alu::and_, 8, dd, t);
        }
        a_.movzx(32, dd, dd, 8);
        flags_ = FlagsState::ctx;
        if (d.rd < 31) {
            zf_inst_ = index_;
            zf_guest_ = static_cast<std::uint8_t>(d.rd);
            zf_bits_ = static_cast<std::uint8_t>(bits);
        }
        return 1;
    }
    if (d.op == 2 && n.is_zero() && m.is_zero() && !pair) {   // CSETM
        if (!live_out_ && !flags_saved_ && (bool_reader_ < 0 || bool_reader_ == index_)) {
            // Dead flags: setcc + movzx + neg (8-11B, 0 scratch GPRs vs 15-19B + 1 GPR).
            const auto inv_c = x64::invert(condition(d.cond));
            const auto dd = dst(d.rd);
            a_.setcc(inv_c, dd);
            a_.movzx(32, dd, dd, 8);
            a_.neg(bits, dd);
            if (is_host(flags_)) flags_ = FlagsState::ctx;
            if (d.rd < 31) {
                zf_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            return 1;
        }
        // Live flags: flag-free `set<c> dd8; movzx dd32, dd8; lea dd, [dd - 1]`
        // (1 -> 0 when d.cond holds, 0 -> ones(bits) when d.cond fails):
        // 9-12B, 0 scratch GPRs (vs 15-19B + 1 GPR cmov), preserves EFLAGS & cset_inst_.
        const auto c = condition(d.cond);
        const auto dd = dst(d.rd);
        a_.setcc(c, dd);
        a_.movzx(32, dd, dd, 8);
        a_.lea(bits, dd, ptr(dd, -1));
        if (d.rd < 31 && !flags_saved_) {
            cset_inst_ = index_;
            cset_guest_ = static_cast<std::uint8_t>(d.rd);
            cset_cond_ = x64::invert(c);
        }
        return 1;
    }
    const auto emit_cmov_val = [&](Cond c, Gp dest, const Val& v, Gp zr) {
        if (v.is_zero()) a_.cmov(c, bits, dest, zr);
        else if (v.is_reg()) a_.cmov(c, bits, dest, v.r);
        else if (const auto h = cached_gpr(v.g); h != Gp::none) a_.cmov(c, bits, dest, h);
        else a_.cmov(c, bits, dest, gmem(v.g));
    };

    // Pure CSEL with identical operands (CSEL Xd, Xn, Xn, cond): always Rn.
    if (!pair && d.op == 0 && d.rn == d.rm) {
        if (bool_reader_ == index_) {
            bool_reader_ = -1;
            bool_in_slot_ = false;
            flags_ = FlagsState::ctx;
        }
        if (d.rd == 31) return 1;
        if (d.rd == d.rn) {
            if (const Gp dd = pinned(d.rd) ? dst(d.rd) : reuse_own_cached(d.rd); dd != Gp::none) {
                if (bits == 32) a_.mov(32, dd, dd);
                return 1;
            }
        }
        const auto dd = dst(d.rd);
        load(bits, dd, n);
        return 1;
    }

    Gp dd = Gp::none;
    bool dd_holds_n = false;
    bool dd_holds_m = false;
    if (!pair && d.rd < 31) {
        if (pinned(d.rd)) {
            dd = dst(d.rd);
            dd_holds_n = d.rd == d.rn;
            dd_holds_m = d.rd == d.rm;
        } else if (d.rd == d.rm || d.rd == d.rn) {
            if (const Gp r = reuse_own_cached(d.rd); r != Gp::none) {
                dd = r;
                dd_holds_n = d.rd == d.rn;
                dd_holds_m = d.rd == d.rm;
            }
        } else if (d.rn != d.rm) {
            // Hand off a dead cached source: prefer Rm (in-place for CSEL,
            // CSINC, CSINV and CSNEG), else Rn for pure CSEL (invert cond).
            if (const Gp rm_r = handoff_dead_src(d.rd, d.rm); rm_r != Gp::none) {
                dd = rm_r;
                dd_holds_m = true;
            } else if (d.op == 0) {
                if (const Gp rn_r = handoff_dead_src(d.rd, d.rn); rn_r != Gp::none) {
                    dd = rn_r;
                    dd_holds_n = true;
                }
            }
        }
    }
    if (dd == Gp::none) {
        dd = dst(d.rd);
        dd_holds_n = n.is_reg() && n.r == dd;
        dd_holds_m = m.is_reg() && m.r == dd;
    }

    // Fast non-pair CSEL paths: eliminate extra moves and scratch registers by
    // keeping Rn or Rm in `dd` (or zeroing `dd` when Rn == XZR) and inverting
    // the condition when `dd` holds Rn. (32-bit x86 cmov unconditionally
    // zeroes bits 63..32 of `dd`, even when the condition is false.)
    if (!pair && d.op == 0) {
        if (dd_holds_n) {
            Gp zr = Gp::none;
            if (m.is_zero()) {
                zr = alloc();
                a_.mov_imm(zr, 0);
            }
            const auto c = x64::invert(condition(d.cond));
            emit_cmov_val(c, dd, m, zr);
            return 1;
        }
        if (dd_holds_m) {
            Gp zr = Gp::none;
            if (n.is_zero()) {
                zr = alloc();
                a_.mov_imm(zr, 0);
            }
            const auto c = condition(d.cond);
            emit_cmov_val(c, dd, n, zr);
            return 1;
        }
        if (n.is_zero()) {
            a_.mov_imm(dd, 0);
            const auto c = x64::invert(condition(d.cond));
            if (!m.is_zero()) emit_cmov_val(c, dd, m, Gp::none);
            return 1;
        }
    }

    // x = else-value f(m)
    const bool dd_is_n = dd_holds_n;
    const Gp x = dd_is_n ? alloc() : dd;
    switch (d.op) {
    case 0:
        if (dd_holds_m) {
            if (x != dd) a_.mov(bits, x, dd);
            else if (bits == 32 && pair) a_.mov(32, x, dd);
        } else if (m.is_zero()) {
            a_.mov_imm(x, 0);
        } else {
            load(bits, x, m);
        }
        break;
    case 1:
        if (dd_holds_m) {
            a_.lea(bits, x, ptr(dd, 1));
        } else if (m.is_zero()) {
            a_.mov_imm(x, 1);
        } else {
            const auto mv = resolve(m);   // a cached source needs no copy
            Gp mr = mv.r;
            if (!mv.is_reg()) {
                load(64, x, mv);
                mr = x;
            }
            a_.lea(bits, x, ptr(mr, 1));
        }
        break;
    case 2:
        if (dd_holds_m) {
            if (x != dd) a_.mov(bits, x, dd);
            a_.not_(bits, x);
            break;
        }
        if (m.is_zero() && isel_on(isel_no_srcreg)) {   // ~XZR: all ones
            mov_literal(x, ones(bits));
            break;
        }
        if (m.is_zero()) a_.mov_imm(x, 0);
        else load(bits, x, m);
        a_.not_(bits, x);
        break;
    default:
        if (dd_holds_m) {
            if (x != dd) a_.mov(bits, x, dd);
            a_.not_(bits, x);
            a_.lea(bits, x, ptr(x, 1));
            break;
        }
        if (m.is_zero() && isel_on(isel_no_srcreg)) {   // -XZR: zero
            a_.mov_imm(x, 0);
            break;
        }
        if (m.is_zero()) a_.mov_imm(x, 0);
        else load(bits, x, m);
        a_.not_(bits, x);
        a_.lea(bits, x, ptr(x, 1));
        break;
    }
    if (pair) {
        const auto fc = fcmp_cond(d.cond);
        if (dd_is_n) {   // dd holds n: replace it by x unless (c AND ordered) / (c OR unordered)
            if (fc.k == FcmpCond::K::and_np) {
                a_.cmov(x64::invert(fc.c), bits, dd, x);
                a_.cmov(Cond::p, bits, dd, x);
            } else {
                a_.cmov(fc.c, bits, x, dd);
                a_.cmov(Cond::p, bits, x, dd);
                a_.mov(bits, dd, x);
            }
            return 1;
        }
        // t = n in a writable register.
        const auto t = alloc();
        if (n.is_zero()) a_.mov_imm(t, 0);
        else load(bits, t, n);
        if (fc.k == FcmpCond::K::and_np) {
            a_.cmov(Cond::p, bits, t, x);   // unordered: else-value
            a_.cmov(fc.c, bits, x, t);
        } else {
            a_.cmov(fc.c, bits, x, t);
            a_.cmov(Cond::p, bits, x, t);
        }
        return 1;
    }
    if (dd_is_n) {
        const auto c = condition(d.cond);
        a_.cmov(x64::invert(c), bits, dd, x);
        return 1;
    }
    Gp zr = Gp::none;
    if (n.is_zero()) {
        zr = alloc();
        a_.mov_imm(zr, 0);
    }
    const auto c = condition(d.cond);
    emit_cmov_val(c, x, n, zr);
    return 1;
}

// RBIT Xd, Xn feeding CLZ Xm, Xd a few instructions later (the ARM64
// count-trailing-zeros idiom):
//  - When Xd is overwritten before any other read and nothing in between may
//    fault or leave the block (`elide_rbit = true`), RBIT emits nothing and
//    CLZ emits TZCNT Xm, Xn.
//  - Otherwise (`elide_rbit = false`), when Xd != Xn and neither is written
//    before the CLZ, RBIT still emits for exact architectural state (e.g. a
//    following faulting load), while CLZ emits TZCNT Xm, Xn directly on Xn to
//    break the RBIT latency chain.
std::int32_t RegionEmitter::rbit_clz_target(const Inst& d, bool& elide_rbit) const {
    elide_rbit = false;
    if (!plan_.rbit_fusion || !cpu_features().bmi1 || d.rd == 31) return -1;
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    const std::uint32_t xd = 1u << d.rd, xn = d.rn == 31 ? 0u : 1u << d.rn;
    std::int32_t clz = -1;
    bool can_elide = true;
    for (std::int32_t j = index_ + 1; j < n && j <= index_ + 16; ++j) {
        const auto& pj = plan_.insts[j];
        if (pj.leader || pj.flow != Flow::normal || pj.conservative_writes) break;
        if (pj.may_fault) {
            if (clz < 0) return -1;
            can_elide = false;
            break;
        }
        if (clz < 0) {
            if (pj.reads & xd) {
                const auto& c = pj.inst;
                if (c.kind != Kind::dp1 || c.op != dp1_clz || c.sf != d.sf || c.rn != d.rd) return -1;
                clz = j;
                if (c.rd == d.rd) {
                    elide_rbit = true;
                    return clz;   // the CLZ overwrites Xd itself
                }
                continue;
            }
            if (pj.writes & (xd | xn)) return -1;
        } else {
            if (pj.reads & xd) {
                can_elide = false;
                break;
            }
            if (pj.writes & xd) {
                elide_rbit = true;
                return clz;     // Xd overwritten: the RBIT value is dead
            }
        }
    }
    if (clz >= 0 && d.rd != d.rn) {
        (void)can_elide;
        elide_rbit = false;
        return clz;
    }
    return -1;
}

// Reverse each byte with GF2P8AFFINEQB, then the byte order with BSWAP.
void RegionEmitter::reverse_gfni(unsigned bits, Gp dd, Gp src) {
    if (!rbit_const_label_.valid()) rbit_const_label_ = a_.new_label();
    const auto x = alloc_vec();
    const bool w = bits == 64;
    if (src == Gp::none) a_.vex_rr({1, 1, 0xef, false}, false, x64::id(x), x64::id(x), x64::id(x));
    else a_.vex_rr({1, 1, 0x6e, w}, false, x64::id(x), 0, x64::id(src));
    rbit_sites_.push_back(static_cast<std::uint32_t>(a_.size()));
    a_.vex_rm({1, 3, 0xce, true}, false, x64::id(x), x64::id(x), x64::rip(rbit_const_label_), 1);
    a_.db(0);
    a_.vex_rr({1, 1, 0x7e, w}, false, x64::id(x), 0, x64::id(dd));
    a_.bswap(bits, dd);
}

// Walk the set bits of a word in descending order, XORing indexed table
// entries (e.g. Sobol sampling). A parallel reversed mask lets BLSR advance
// independently of the CLZ -> LSLV -> LSL chain on the architectural mask.
bool RegionEmitter::try_clz_index_walk(const PlanInst& pi) {
    const auto& cpu = cpu_features();
    if (!pi.loop_header || !plan_.optimize || !plan_.rbit_fusion || !isel_on(isel_no_fold) ||
        !cpu.gfni || !cpu.avx || !cpu.bmi1 || !cpu.bmi2 || !free_xmm_ || !fault_maps_ || !fault_flush_ ||
        flags_ != FlagsState::ctx || !may_cache() || alias_count_ || galias_count_ ||
        (options_.interrupt_checks && !s_.no_check[index_]) || index_ + 8 >= static_cast<int>(plan_.insts.size()))
        return false;
    const auto* p = &plan_.insts[index_];
    for (int j = 1; j <= 8; ++j)
        if (p[j].leader || p[j].entry || p[j].pc != pi.pc + 4 * j || p[j - 1].flow != Flow::normal ||
            p[j - 1].fall != index_ + j || lent_at(index_ + j) != lent_) return false;
    const auto& clz = pi.inst;
    const auto& add = p[1].inst;
    // A split index puts the position in the address temporary and
    // increments the running index before forming the address. Both
    // shifts can precede the load (early) or follow the XOR.
    const bool split = add.rd != add.rn && add.rd != add.rm;
    const bool early = p[6].inst.kind == Kind::load_store;
    struct Schedule { int addr, load, inc, shift, step; };
    Schedule at;
    if (!split) at = early ? Schedule{3, 6, 4, 2, 5} : Schedule{2, 3, 5, 6, 7};
    else if (!early) at = {3, 4, 2, 6, 7};
    else if (p[2].inst.kind == Kind::dp2) at = {4, 6, 3, 2, 5};
    else at = {3, 6, 2, 4, 5};
    const auto& addr = p[at.addr].inst;
    const auto& load = p[at.load].inst;
    const auto& mix = p[at.load + 1].inst;
    const auto& inc = p[at.inc].inst;
    const auto& shift = p[at.shift].inst;
    const auto& step = p[at.step].inst;
    const auto& back = p[8].inst;
    const unsigned m = clz.rn, d = clz.rd, i = inc.rd, b = addr.rn, t = addr.rd, s = mix.rd;
    const auto pair = [](const Inst& op, unsigned x, unsigned y) {
        return (op.rn == x && op.rm == y) || (op.rn == y && op.rm == x);
    };
    if (clz.sf || add.kind != Kind::add_sub_shift || add.sf || add.s || add.op || add.amount || !pair(add, i, d) ||
        add.rd != (split ? t : i) || addr.kind != Kind::add_sub_ext || !addr.sf || addr.s || addr.op ||
        addr.shift != 2 || addr.amount != 2 || addr.rm != add.rd ||
        load.kind != Kind::load_store || load.mem != MemOp::load || load.size != 2 || load.mode != AddrMode::offset ||
        load.rd != (early && !split ? d : t) || load.rn != t ||
        mix.kind != Kind::logic_shift || mix.op != 2 || mix.invert || mix.amount || !pair(mix, s, load.rd) ||
        inc.kind != Kind::add_sub_imm || inc.sf || inc.s || inc.op || inc.rn != add.rd || inc.imm != 1 ||
        shift.kind != Kind::dp2 || shift.sf || shift.op != dp2_lslv || shift.rn != m || shift.rm != d || shift.rd != m ||
        step.kind != Kind::bitfield || step.sf || step.op != 2 || step.amount != 31 || step.imms != 30 ||
        step.rn != m || step.rd != m || back.kind != Kind::compare_branch || back.sf || !back.op ||
        back.rd != m || p[8].taken != index_ || p[8].fall != index_ + 9) return false;

    std::uint32_t operands = 0;
    unsigned needed = 1;
    for (unsigned g : {m, d, i, b, t, s}) {
        if (g == 31 || (operands & (1u << g))) return false;
        operands |= 1u << g;
        if (!pinned(g)) ++needed;
    }
    // The local loop handles the back edge itself. A zero index from the
    // preheader is valid only if no other edge can enter at the CLZ.
    std::uint64_t initial = 0;
    bool zero_start = !pi.entry && index_ > 0 && p[-1].flow == Flow::normal && p[-1].fall == index_ &&
                      !p[-1].conservative_writes && !(p[-1].writes & (1u << i)) &&
                      known_constant(plan_, index_ - 1, i, initial) && initial == 0;
    if (zero_start) {
        for (int j = 0; j < static_cast<int>(plan_.insts.size()) && zero_start; ++j) {
            if (j == index_ - 1 || j == index_ + 8) continue;
            plan_.for_each_successor(j, [&](int target) { if (target == index_) zero_start = false; });
        }
    }
    if (needed + !zero_start > static_cast<unsigned>(std::popcount(free_gpr_))) return false;
    const Gp mask = read_gpr(m, false), delta = read_gpr(d, false), index = read_gpr(i, false);
    const Gp base = read_gpr(b, false), address = read_gpr(t, false), sum = read_gpr(s, false);
    const Gp remaining = alloc(), start = zero_start ? Gp::none : alloc();
    const Gp shifted = zero_start && free_gpr_ ? alloc() : Gp::none;
    // Include all loop-carried writes in the fault map even on the first
    // iteration. Registers not yet modified still hold their input values.
    for (unsigned g : {m, d, i, t, s})
        if (!pinned(g)) gc_.dirty |= 1u << gc_.host[g];
    reverse_gfni(32, remaining, mask);
    if (!zero_start) a_.mov(32, start, index);
    // At origin zero TZCNT is an absolute position. Pre-shift the
    // original word by one so even position 31 yields zero without
    // wrapping a 32-bit shift count. A zero input also stays zero.
    if (shifted != Gp::none) a_.lea(32, shifted, ptr(mask, mask, 1));
    const auto loop = a_.bound_label();
    // In the early and split schedules the address is overwritten before the load.
    // Use it for the absolute position so the old index can feed SUB
    // directly and the increment can run in parallel with both shifts.
    const Gp position = early || split ? address : index;
    if (position == index) {
        a_.mov(32, delta, index);
        a_.neg(32, delta);
    }
    a_.tzcnt(32, position, remaining);    // zero input: one iteration with CLZ = 32
    if (!zero_start) a_.add(32, position, start);
    if (position == address) {
        a_.mov(32, delta, position);
        a_.sub(32, delta, index);
        a_.lea(32, index, ptr(position, 1));
    } else a_.add(32, delta, position);
    const auto advance_mask = [&] {
        if (shifted != Gp::none) {
            // A late split load has replaced the position with the word.
            if (split && !early) a_.lea(32, mask, ptr(index, -1));
            a_.shlx(32, mask, shifted, split && !early ? mask : position);
        } else {
            a_.shlx(32, mask, mask, delta);
            a_.shl(32, mask, 1);
        }
    };
    if (early) {
        advance_mask();
        a_.lea(64, address, ptr(base, position, 4));
    }
    // A folded load faults at the ADD with the old address destination.
    // The scheduled version faults at LDR with the new address and index.
    cur_ = p + (early ? at.load : at.addr);
    fault_pc_ = cur_->pc;
    mark_may_fault();
    const auto disp = static_cast<std::int32_t>(load.imm);
    const Gp word = load.rd == d ? delta : address;
    a_.mov(32, word, early ? ptr(address, disp) : ptr(base, position, 4, disp));
    fault_close();
    cur_ = &pi;
    a_.xor_(mix.sf ? 64 : 32, sum, word);
    if (!early) advance_mask();
    if (position == index) a_.lea(32, index, ptr(index, 1));
    a_.blsr(32, remaining, remaining);
    a_.jcc_short(Cond::ne, loop);
    return true;   // BLSR's ZF implements the final CBNZ as well
}

unsigned RegionEmitter::e_dp1(const PlanInst& pi) {
    const auto& d = pi.inst;
    if (d.op == dp1_clz && try_clz_index_walk(pi)) return 9;
    const unsigned bits = d.sf ? 64 : 32;
    unsigned consumed = 1;
    Gp in_place_nr = Gp::none;
    if (d.op == dp1_rbit) {
        // One fusion at a time: a second RBIT before the first one's CLZ (two
        // ctz idioms interleaved) is emitted plainly, or it would take over
        // the pending CLZ and leave the first RBIT's register unwritten.
        bool elide_rbit = false;
        if (const auto j = tz_clz_ < 0 ? rbit_clz_target(d, elide_rbit) : -1; j >= 0) {
            tz_clz_ = j;   // emitted by the CLZ as TZCNT of Xn
            tz_src_ = static_cast<std::uint8_t>(d.rn);
            if (elide_rbit) return 1;
        } else if (plan_.rbit_fusion && cpu_features().bmi1 && tz_clz_ < 0 && d.rd != 31 && d.rd == d.rn &&
                   index_ + 1 < static_cast<std::int32_t>(plan_.insts.size())) {
            // In-place RBIT Xd, Xd immediately followed by CLZ Xm, Xd (Xm != Xd)
            // where RBIT could not be elided (e.g. a faulting load/store follows):
            // emit TZCNT Xm, Xd BEFORE RBIT overwrites Xd to break the dependency chain.
            const auto& next = plan_.insts[static_cast<std::size_t>(index_ + 1)];
            if (!next.leader && next.pc == pi.pc + 4 && next.inst.kind == Kind::dp1 && next.inst.op == dp1_clz &&
                next.inst.sf == d.sf && next.inst.rn == d.rd && next.inst.rd != d.rd && next.inst.rd != 31 &&
                !next.may_fault && next.flow == Flow::normal) {
                prepare_clobber();
                in_place_nr = in_reg(val(d.rn));
                const auto clz_dst = dst(next.inst.rd);
                a_.tzcnt(bits, clz_dst, in_place_nr);
                consumed = 2;
            }
        }
    } else if (d.op == dp1_clz && index_ == tz_clz_) {
        tz_clz_ = -1;
        const auto src = val(tz_src_);
        const auto dd = dst(d.rd);
        prepare_clobber();
        if (src.is_zero()) a_.mov_imm(dd, bits);
        else if (src.is_mem() && cached_gpr(src.g) == Gp::none &&
                 (!may_cache() || !gpr_read_soon(src.g) || (free_gpr_ & ~gc_.mask) == 0))
            a_.emit_rm(0xf3, bits == 64, {0x0f, 0xbc}, x64::id(dd), gmem(src.g));
        else a_.tzcnt(bits, dd, in_reg(src));
        return 1;
    }
    const auto nv = val(d.rn);
    const auto dd = dst(d.rd);
    const auto& cpu = cpu_features();
    const auto use_ctx_mem = [&](unsigned g) {
        return g < 31 && !pinned(g) && cached_gpr(g) == Gp::none &&
               (!may_cache() || !gpr_read_soon(g) || (free_gpr_ & ~gc_.mask) == 0);
    };
    switch (d.op) {
    case dp1_rev:
        if (cpu.movbe && nv.is_mem() && use_ctx_mem(nv.g)) {
            a_.movbe(bits, dd, gmem(nv.g));
            return 1;
        }
        load(64, dd, nv);   // BSWAP r32 itself clears the high half
        a_.bswap(bits, dd);
        return 1;
    case dp1_rev32:   // X: swap bytes in each word
    case dp1_rev16:
        if (d.op == dp1_rev32 || bits == 32) {
            // Rotating by half the width commutes with BSWAP. RORX
            // supplies the copy into a distinct destination for free.
            if (nv.is_zero()) { zero(dd); return 1; }
            if (cpu.bmi2 && nv.is_mem() && use_ctx_mem(nv.g)) {
                a_.vex_rm({3, 3, 0xf0, bits == 64}, false, x64::id(dd), 0, gmem(nv.g), 1);
                a_.db(static_cast<std::uint8_t>(bits / 2));
                a_.bswap(bits, dd);
                return 1;
            }
            const auto src = resolve(nv);
            if (!src.is_reg()) load(64, dd, src);
            shift_imm(Shift::ror, bits, dd, src.is_reg() ? src.r : dd, bits / 2);
            a_.bswap(bits, dd);
            return 1;
        }
        {
            prepare_clobber();
            const auto t = dd, u = alloc(), k = alloc();
            mov_literal(k, 0x00ff00ff00ff00ffULL);
            load(64, t, nv);
            a_.mov(64, u, t);
            a_.shr(64, u, 8);
            a_.and_(64, u, k);
            a_.and_(64, t, k);
            a_.shl(64, t, 8);
            a_.or_(64, t, u);
        }
        return 1;
    case dp1_clz: {
        prepare_clobber();
        if (cpu.lzcnt) {
            if (nv.is_mem() && use_ctx_mem(nv.g))
                a_.emit_rm(0xf3, bits == 64, {0x0f, 0xbd}, x64::id(dd), gmem(nv.g));
            else
                a_.lzcnt(bits, dd, in_reg(nv));
            return 1;
        }
        const auto nr = in_reg(nv);
        const auto t = alloc(), c = alloc();
        a_.mov_imm(c, ones(64));
        bsr(a_, bits, t, nr);
        a_.cmov(Cond::e, 64, t, c);
        a_.neg(64, t);
        a_.lea(bits, dd, ptr(t, static_cast<std::int32_t>(bits - 1)));
        return 1;
    }
    case dp1_cls: {
        prepare_clobber();
        const auto nr = in_reg(nv);
        const auto t = alloc();
        a_.lea(bits, t, ptr(nr, nr, 1));
        a_.xor_(bits, t, nr);
        a_.or_(bits, t, 1);
        if (cpu.lzcnt) {
            a_.lzcnt(bits, dd, t);
        } else {
            const auto u = alloc();
            bsr(a_, bits, u, t);
            a_.mov_imm(dd, bits - 1);
            a_.sub(bits, dd, u);
        }
        return 1;
    }
    default: {   // RBIT
        if (cpu.gfni && cpu.avx && std::popcount(free_xmm_) >= 1) {
            reverse_gfni(bits, dd, in_place_nr != Gp::none ? in_place_nr : nv.is_zero() ? Gp::none : in_reg(nv));
            return consumed;
        }
        // Without GFNI, AVX VPSHUFB with a 32-byte cold nibble-reverse table
        // reverses 32- or 64-bit words in 11 flag-free instructions (vs 17-22
        // scalar instructions + 3x10-byte movabs constants on 64-bit).
        if (cpu.avx && std::popcount(free_xmm_) >= 3 && can_defer_cold()) {
            const Gp src = in_place_nr != Gp::none ? in_place_nr : (nv.is_zero() ? Gp::none : in_reg(nv));
            if (src == Gp::none) {
                zero(dd);
                return consumed;
            }
            const auto x0 = alloc_vec(), x1 = alloc_vec(), tbl = alloc_vec();
            const auto mask_lbl = a_.new_label(), rev_lbl = a_.new_label();
            const bool w = bits == 64;
            a_.vex_rr({1, 1, 0x6e, w}, false, x64::id(x0), 0, x64::id(src));                         // vmovd/q x0, src
            a_.vex_rr({1, 1, 0x71, false}, false, 2, x64::id(x1), x64::id(x0)); a_.db(4);            // vpsrlw x1, x0, 4
            a_.vex_rm({1, 1, 0xdb, false}, false, x64::id(x0), x64::id(x0), x64::rip(mask_lbl));     // vpand x0, x0, [0x0f...]
            a_.vex_rm({1, 1, 0xdb, false}, false, x64::id(x1), x64::id(x1), x64::rip(mask_lbl));     // vpand x1, x1, [0x0f...]
            a_.vex_rm({2, 1, 0x6f, false}, false, x64::id(tbl), 0, x64::rip(rev_lbl));               // vmovdqu tbl, [rev_nib]
            a_.vex_rr({1, 2, 0x00, false}, false, x64::id(x0), x64::id(tbl), x64::id(x0));           // vpshufb x0, tbl, x0
            a_.vex_rr({1, 2, 0x00, false}, false, x64::id(x1), x64::id(tbl), x64::id(x1));           // vpshufb x1, tbl, x1
            a_.vex_rr({1, 1, 0x71, false}, false, 6, x64::id(x0), x64::id(x0)); a_.db(4);            // vpsllw x0, x0, 4
            a_.vex_rr({1, 1, 0xeb, false}, false, x64::id(x0), x64::id(x0), x64::id(x1));            // vpor x0, x0, x1
            a_.vex_rr({1, 1, 0x7e, w}, false, x64::id(x0), 0, x64::id(dd));                          // vmovd/q dd, x0
            a_.bswap(bits, dd);
            defer_cold([this, mask_lbl, rev_lbl]() {
                a_.align(16);
                a_.bind(mask_lbl);
                a_.dq(0x0f0f0f0f0f0f0f0fULL);
                a_.dq(0x0f0f0f0f0f0f0f0fULL);
                a_.bind(rev_lbl);
                a_.dq(0x0e060a020c040800ULL);
                a_.dq(0x0f070b030d050901ULL);
            });
            return consumed;
        }
        prepare_clobber();
        const auto t = dd, u = alloc();
        if (in_place_nr != Gp::none) {
            if (t != in_place_nr) a_.mov(bits, t, in_place_nr);
        } else load(64, t, nv);
        a_.bswap(bits, t);
        struct Step { unsigned k; std::uint64_t mask; };
        static constexpr Step steps[3] = {{4, 0x0f0f0f0f0f0f0f0fULL}, {2, 0x3333333333333333ULL}, {1, 0x5555555555555555ULL}};
        const auto k = bits == 64 ? alloc() : Gp::none;
        for (const auto& s : steps) {
            a_.mov(bits, u, t);
            a_.shr(bits, u, static_cast<std::uint8_t>(s.k));
            if (bits == 64) {
                mov_literal(k, s.mask);
                a_.and_(64, u, k);
                a_.and_(64, t, k);
            } else {
                a_.and_(32, u, static_cast<std::int32_t>(static_cast<std::uint32_t>(s.mask)));
                a_.and_(32, t, static_cast<std::int32_t>(static_cast<std::uint32_t>(s.mask)));
            }
            if (s.k == 4) {
                a_.shl(bits, t, 4);
                a_.or_(bits, t, u);
            } else {
                a_.lea(bits, t, ptr(u, t, 1u << s.k));
            }
        }
        return consumed;
    }
    }
}

void RegionEmitter::e_dp2(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const auto& cpu = cpu_features();
    if (d.op == dp2_udiv || d.op == dp2_sdiv) {
        if (d.rd == 31) return;
        const auto nv = val(d.rn), mv = val(d.rm);
        if (mv.is_zero()) {
            zero(dst(d.rd));
            return;
        }
        const bool sdiv = d.op == dp2_sdiv;
        std::uint64_t dval = 0;
        const bool has_const = isel_on(isel_no_fold) && known_constant(plan_, index_, d.rm, dval);
        const auto dk = dval & ones(bits);
        const auto sd = bits == 64 ? static_cast<std::int64_t>(dk)
                                   : static_cast<std::int64_t>(static_cast<std::int32_t>(dk));
        if (has_const) {
            if (dk == 0) {
                zero(dst(d.rd));
                return;
            }
            if (dk == 1) {
                load(bits, dst(d.rd), nv);
                return;
            }
            if (sdiv && sd == -1) {
                const auto dd = dst(d.rd);
                if (!keep_flags()) {
                    prepare_clobber();
                    const Gp nr = nv.is_reg() ? nv.r : (nv.is_mem() ? cached_gpr(nv.g) : Gp::none);
                    if (nr != dd) load(bits, dd, nv);
                    a_.neg(bits, dd);
                } else {
                    sub_value(bits, dd, Val{}, nv);
                }
                return;
            }
            if (!sdiv && std::has_single_bit(dk)) {
                const auto dd = dst(d.rd);
                const auto nr = resolve(nv);
                Gp src = nr.r;
                if (!nr.is_reg()) {
                    load(64, dd, nr);
                    src = dd;
                }
                shift_imm(Shift::shr, bits, dd, src, static_cast<unsigned>(std::countr_zero(dk)));
                return;
            }
        }
        take(Gp::rax);
        take(Gp::rdx);
        prepare_clobber();
        if (has_const && dk != 0 && (!sdiv || sd != -1)) {
            load(bits, Gp::rax, nv);
            const bool direct_dv = mv.is_mem() && cached_gpr(mv.g) == Gp::none &&
                                   (!may_cache() || !gpr_read_soon(mv.g) || (free_gpr_ & ~gc_.mask) == 0);
            if (sdiv) {
                if (bits == 64) a_.cqo();
                else a_.cdq();
                if (direct_dv) a_.unary(7, bits, gmem(mv.g));
                else a_.idiv(bits, in_reg(mv));
            } else {
                a_.xor_(32, Gp::rdx, Gp::rdx);
                if (direct_dv) a_.unary(6, bits, gmem(mv.g));
                else a_.div(bits, in_reg(mv));
            }
        } else {
            const auto dv = in_reg(mv);
            const auto done = a_.new_label();
            if (sdiv) {
                // The only divisors that can trap IDIV are 0 and -1. One
                // unsigned range check covers both, including INT_MIN / -1.
                load(bits, Gp::rax, nv);
                a_.lea(bits, Gp::rdx, ptr(dv, 1));
                a_.cmp(bits, Gp::rdx, 1);
                if (can_defer_cold()) {
                    const auto cold_div = a_.new_label();
                    a_.jcc(Cond::be, cold_div);
                    if (bits == 64) a_.cqo();
                    else a_.cdq();
                    a_.idiv(bits, dv);
                    a_.bind(done);
                    defer_cold([this, cold_div, done, bits, dv]() {
                        a_.bind(cold_div);
                        a_.neg(bits, Gp::rax);
                        a_.and_(bits, Gp::rax, dv);   // -n & 0 = 0, -n & -1 = -n
                        a_.jmp(done);
                    });
                } else {
                    const auto do_div = a_.new_label();
                    a_.jcc_short(Cond::a, do_div);
                    a_.neg(bits, Gp::rax);
                    a_.and_(bits, Gp::rax, dv);   // -n & 0 = 0, -n & -1 = -n
                    a_.jmp_short(done);
                    a_.bind(do_div);
                    if (bits == 64) a_.cqo();
                    else a_.cdq();
                    a_.idiv(bits, dv);
                    a_.bind(done);
                }
            } else if (can_defer_cold()) {
                const auto cold_div = a_.new_label();
                load(bits, Gp::rax, nv);
                a_.test(bits, dv, dv);
                a_.jcc(Cond::e, cold_div);
                a_.xor_(32, Gp::rdx, Gp::rdx);
                a_.div(bits, dv);
                a_.bind(done);
                defer_cold([this, cold_div, done]() {
                    a_.bind(cold_div);
                    a_.xor_(32, Gp::rax, Gp::rax);
                    a_.jmp(done);
                });
            } else {
                a_.xor_(32, Gp::rax, Gp::rax);
                a_.test(bits, dv, dv);
                a_.jcc_short(Cond::e, done);
                load(bits, Gp::rax, nv);
                a_.xor_(32, Gp::rdx, Gp::rdx);
                a_.div(bits, dv);
                a_.bind(done);
            }
        }
        if (pinned(d.rd)) {
            a_.mov(bits, dst(d.rd), Gp::rax);
        } else if (pending_gpr_count_ < std::size(pending_gpr_)) {
            note_write(d.rd);
            pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(d.rd), Gp::rax};
        } else {
            a_.mov(bits, dst(d.rd), Gp::rax);
        }
        return;
    }
    const auto nv = val(d.rn), mv = val(d.rm);
    if (d.op == dp2_rorv || !cpu.bmi2) {
        prepare_clobber();
        take(Gp::rcx);
        load(32, Gp::rcx, mv);
        const auto dd = dst(d.rd);
        const auto t = alloc();
        load(bits, t, nv);
        static constexpr Shift ops[4] = {Shift::shl, Shift::shr, Shift::sar, Shift::ror};
        a_.shift_cl(ops[d.op - dp2_lslv], bits, t);
        a_.mov(bits, dd, t);
        return;
    }
    const auto dd = dst(d.rd);
    if (nv.is_zero()) {
        zero(dd);
        return;
    }
    if (mv.is_zero()) {
        load(bits, dd, nv);
        return;
    }
    const auto mr = in_reg(mv);
    if (nv.is_mem() && cached_gpr(nv.g) == Gp::none &&
        (!may_cache() || !gpr_read_soon(nv.g) || (free_gpr_ & ~gc_.mask) == 0)) {
        const std::uint8_t pp = d.op == dp2_lslv ? 1u : (d.op == dp2_lsrv ? 3u : 2u);
        a_.vex_rm({pp, 2, 0xf7, d.sf}, false, x64::id(dd), x64::id(mr), gmem(nv.g));
        return;
    }
    const auto nr = in_reg(nv);
    if (d.op == dp2_lslv) a_.shlx(bits, dd, nr, mr);
    else if (d.op == dp2_lsrv) a_.shrx(bits, dd, nr, mr);
    else a_.sarx(bits, dd, nr, mr);
}

void RegionEmitter::e_dp3(const Inst& d) {
    const unsigned bits = d.sf ? 64 : 32;
    const auto& cpu = cpu_features();
    const auto nv = val(d.rn), mv = val(d.rm);
    if (d.op == dp3_smulh || d.op == dp3_umulh) {
        if (d.op == dp3_umulh && cpu.bmi2 && keep_flags()) {
            take(Gp::rdx);
            load(64, Gp::rdx, nv);
            const auto hi = alloc();
            if (mv.is_mem() && cached_gpr(mv.g) == Gp::none &&
                (!may_cache() || !gpr_read_soon(mv.g) || (free_gpr_ & ~gc_.mask) == 0))
                a_.vex_rm({3, 2, 0xf6, true}, false, x64::id(hi), x64::id(Gp::rdx), gmem(mv.g));
            else
                a_.mulx(64, hi, Gp::rdx, in_reg(mv));   // low half (unused) overwrites the rdx source
            const auto dd = dst(d.rd);
            a_.mov(64, dd, hi);
            return;
        }
        prepare_clobber();
        take(Gp::rax);
        take(Gp::rdx);
        const auto dd = dst(d.rd);
        if (nv.is_zero() || mv.is_zero()) {
            a_.xor_(32, dd, dd);
            return;
        }
        load(64, Gp::rax, nv);
        const unsigned ext = d.op == dp3_smulh ? 5 : 4;
        const Gp mh = mv.is_reg() ? mv.r : cached_gpr(mv.g);
        if (mh != Gp::none) a_.unary(ext, 64, mh);
        else a_.unary(ext, 64, gmem(mv.g));
        a_.mov(64, dd, Gp::rdx);
        return;
    }
    const auto av = val(d.ra);
    const bool sub = d.op == dp3_msub || d.op == dp3_smsubl || d.op == dp3_umsubl;
    const bool widen = d.op >= dp3_smaddl;
    const bool sign = d.op == dp3_smaddl || d.op == dp3_smsubl;
    const unsigned mbits = widen ? 64 : bits;
    Gp p = Gp::none;   // product
    if (nv.is_zero() || mv.is_zero()) {
        // a +/- 0
        const auto dd = dst(d.rd);
        load(widen ? 64 : bits, dd, av);
        return;
    }
    const auto widen_operand = [&](const Val& v, Gp t = Gp::none) {
        if (t == Gp::none) t = alloc();
        const Gp vr = v.is_reg() ? v.r : cached_gpr(v.g);
        if (vr != Gp::none) {
            if (sign) a_.movsx(64, t, vr, 32);
            else a_.mov(32, t, vr);
        } else {
            if (sign) a_.movsx(64, t, gmem(v.g), 32);
            else a_.mov(32, t, gmem(v.g));
        }
        return t;
    };
    // SMADDL/UMADDL operands whose producer already sign/zero-extended them
    // are used as they are (no movsxd / mov r32 copy).
    const unsigned want = sign ? ext_sign32 : ext_zero32;
    const bool zext_on = widen && isel_on(isel_no_zext);
    const bool known_n =
        zext_on && ((ext_facts(plan_, index_, d.rn) & want) != 0 ||
                    zero_extended(index_, d.rn, sign ? kQuerySign32 : 32u));
    const bool known_m =
        zext_on && ((ext_facts(plan_, index_, d.rm) & want) != 0 ||
                    zero_extended(index_, d.rm, sign ? kQuerySign32 : 32u));
    // Include the addend and the sign of the product when selecting an
    // immediate multiply. Widening forms use the low *word* of each source,
    // even if the known constant was constructed with X instructions.
    if (isel_on(isel_no_fold) && d.rd < 31) {
        const auto operand = [&](std::uint64_t x) -> std::uint64_t {
            if (!widen) return x & ones(bits);
            if (sign) return static_cast<std::uint64_t>(static_cast<std::int32_t>(x));
            return static_cast<std::uint32_t>(x);
        };
        std::uint64_t nval = 0, mval = 0;
        const bool nc = known_constant(plan_, index_, d.rn, nval);
        const bool mc = known_constant(plan_, index_, d.rm, mval);
        if (nc || mc) {
            const auto factor = operand(mc ? mval : nval);
            const auto k = ((sub ? 0 - factor : factor) * (nc && mc ? operand(nval) : 1)) & ones(mbits);
            if (k == 0) {
                load(mbits, dst(d.rd), av);
                return;
            }
            if (nc && mc) {
                if (av.is_zero()) {
                    mov_literal(dst(d.rd), k);
                    return;
                }
                if (fits_imm32(k, mbits)) {
                    const auto base = in_reg(av);
                    a_.lea(mbits, dst(d.rd), ptr(base, static_cast<std::int32_t>(k)));
                    return;
                }
            } else if (fits_imm32(k, mbits)) {
                const bool scale = k == 1 || k == 2 || k == 4 || k == 8;
                const bool self_add = k == 3 || k == 5 || k == 9;
                unsigned mul_code = 0, lea_sh = 0;
                const bool two_lea = !scale && !self_add && (!av.is_zero() || keep_flags()) &&
                                     decompose_lea_scale(k, mul_code, lea_sh);
                if (scale || self_add || two_lea || !keep_flags()) {
                    if (!scale && !self_add && !two_lea) prepare_clobber();
                    const auto& v = mc ? nv : mv;
                    const bool src_is_temp = widen && !(mc ? known_n : known_m);
                    const auto i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(k));
                    if (!scale && !self_add && !two_lea && !src_is_temp && v.is_mem() && cached_gpr(v.g) == Gp::none &&
                        ((i32 >= -128 && i32 <= 127) || safe_mem_imm32(i32, true)) &&
                        (!may_cache() || !gpr_read_soon(v.g) || (free_gpr_ & ~gc_.mask) == 0)) {
                        const bool direct_dst = av.is_zero() || d.rd != d.ra;
                        const auto prod = direct_dst ? dst(d.rd) : alloc();
                        emit_imul_mem_imm(a_, mbits, prod, gmem(v.g), i32);
                        if (!av.is_zero()) {
                            if (direct_dst) {
                                alu(Alu::add, mbits, prod, resolve(av));
                                if (!flags_saved_) {
                                    zf_inst_ = index_;
                                    zf_guest_ = static_cast<std::uint8_t>(d.rd);
                                    zf_bits_ = static_cast<std::uint8_t>(mbits);
                                }
                            } else {
                                add_value(mbits, dst(d.rd), av, Val{Val::K::reg, prod, 0}, 0);
                            }
                        }
                        return;
                    }
                    const auto src = src_is_temp ? widen_operand(v) : in_reg(v);
                    if (scale) {
                        add_value(mbits, dst(d.rd), av, Val{Val::K::reg, src, 0}, std::countr_zero(k));
                        return;
                    }
                    // When `!keep_flags() && d.rd != d.ra`, compute imul directly into
                    // dst(d.rd) and add `av` in-place (direct `[r15+x_disp]` addend, 0 extra GPRs).
                    const bool direct_imul_add = !scale && !self_add && !two_lea && !av.is_zero() && !keep_flags() &&
                                                 d.rd != d.ra;
                    const auto prod = ((av.is_zero() && !two_lea) || direct_imul_add) ? dst(d.rd)
                                                                                       : (src_is_temp ? src : alloc());
                    if (self_add) {
                        a_.lea(mbits, prod, ptr(src, src, static_cast<unsigned>(k - 1)));
                    } else if (two_lea) {
                        if (mul_code == 0) {   // k == 16: lea prod, [src + src]; add_value(..., 3)
                            a_.lea(mbits, prod, ptr(src, src, 1));
                            add_value(mbits, dst(d.rd), av, Val{Val::K::reg, prod, 0}, 3);
                            return;
                        }
                        if (mul_code <= 3) {
                            const unsigned mscale = mul_code == 1 ? 2u : (mul_code == 2 ? 4u : 8u);
                            a_.lea(mbits, prod, ptr(src, src, mscale));
                        } else {
                            a_.lea(mbits, prod, x64::ptr_index(src, mul_code == 4 ? 4u : 8u));
                        }
                        add_value(mbits, dst(d.rd), av, Val{Val::K::reg, prod, 0}, lea_sh);
                        return;
                    } else {
                        a_.imul(mbits, prod, src, static_cast<std::int32_t>(k));
                    }
                    if (!av.is_zero()) {
                        if (direct_imul_add) {
                            alu(Alu::add, mbits, prod, resolve(av));
                            if (!flags_saved_) {
                                zf_inst_ = index_;
                                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                                zf_bits_ = static_cast<std::uint8_t>(mbits);
                            }
                        } else {
                            add_value(mbits, dst(d.rd), av, Val{Val::K::reg, prod, 0}, 0);
                        }
                    }
                    return;
                }
            }
        }
    }
    if (keep_flags() && cpu.bmi2) {
        // Low 64 bits of unsigned mulx(sext64(Wn), sext64(Wm)) equal signed
        // int64(int32(Wn)) * int64(int32(Wm)) identically, without clobbering
        // host flags (avoids 4-5 insn flag saves on Cycles SMADDL/SMSUBL).
        // Commute nv/mv when nv is uncached memory and mv is a ready register
        // so mulx reads `[r15+disp]` directly via vex_rm.
        const bool m_ready = (!widen || known_m) && (mv.is_reg() || cached_gpr(mv.g) != Gp::none);
        const bool n_mem_ready = (!widen || known_n) && nv.is_mem() && cached_gpr(nv.g) == Gp::none &&
                                 (!may_cache() || !gpr_read_soon(nv.g) || (free_gpr_ & ~gc_.mask) == 0);
        const bool swap_nm = m_ready && n_mem_ready;
        const Val& rdx_v = swap_nm ? mv : nv;
        const Val& mem_v = swap_nm ? nv : mv;
        const bool rdx_known = swap_nm ? known_m : known_n;
        const bool mem_known = swap_nm ? known_n : known_m;
        take(Gp::rdx);
        if (widen && !rdx_known) widen_operand(rdx_v, Gp::rdx);
        else load(mbits, Gp::rdx, rdx_v);
        const bool mem_src = (!widen || mem_known) && mem_v.is_mem() && cached_gpr(mem_v.g) == Gp::none &&
                             (!may_cache() || !gpr_read_soon(mem_v.g) || (free_gpr_ & ~gc_.mask) == 0);
        const Gp mr = mem_src ? Gp::none : (widen && !mem_known ? widen_operand(mem_v) : in_reg(mem_v));
        // MULX can overwrite an input, but the addend must survive the product.
        const bool direct_dd = d.rd < 31 && (av.is_zero() || d.rd != d.ra);
        const Gp low_dst = direct_dd ? dst(d.rd) : alloc();
        if (mem_src)
            a_.vex_rm({3, 2, 0xf6, mbits == 64}, false, x64::id(Gp::rdx), x64::id(low_dst), gmem(mem_v.g));
        else
            a_.mulx(mbits, Gp::rdx, low_dst, mr);   // high half (unused) overwrites the rdx source
        if (direct_dd) {
            if (av.is_zero() && !sub) return;
            if (sub) {
                a_.not_(mbits, low_dst);
                if (av.is_zero()) a_.lea(mbits, low_dst, ptr(low_dst, 1));
                else a_.lea(mbits, low_dst, ptr(in_reg(resolve(av)), low_dst, 1, 1));
            } else {
                add_value(mbits, low_dst, av, Val{Val::K::reg, low_dst, 0}, 0);
            }
            return;
        }
        p = low_dst;
    } else {
        prepare_clobber();
        const auto try_reuse = [&](unsigned g) -> Gp {
            if (!codegen_on(knob_no_gpr_reuse) || !may_cache()) return Gp::none;
            const auto h = gc_.host[g];
            const bool ok = (h >= 8 && h <= 11) || h == 1 || h == 2;
            if (!ok) return Gp::none;
            const auto r = x64::gp(static_cast<unsigned>(h));
            if (!is_free(r) || galias_of_[static_cast<unsigned>(h)] != 0) return Gp::none;
            if (pending_gpr_count_ >= std::size(pending_gpr_)) return Gp::none;
            free_gpr_ &= ~(1u << static_cast<unsigned>(h));
            pending_gpr_[pending_gpr_count_++] = {static_cast<std::uint8_t>(g), r};
            note_write(g);
            return r;
        };
        if (widen) {
            // If Rd aliases the already extended operand, keep that operand
            // intact until IMUL. Both inputs must also survive widening.
            const bool swap = known_n && !known_m;
            const auto& first = swap ? mv : nv;
            const auto& second = swap ? nv : mv;
            const bool extended = known_n || known_m;
            const bool direct = d.rd < 31 && d.rd != d.ra &&
                                (!extended || d.rd != (swap ? d.rn : d.rm));
            const auto q = extended ? resolve(second) : Val{Val::K::reg, widen_operand(second), 0};
            p = widen_operand(first, direct ? dst(d.rd) : Gp::none);
            const Gp qh = q.is_reg() ? q.r : cached_gpr(q.g);
            if (qh != Gp::none) a_.imul(64, p, qh);
            else a_.imul(64, p, gmem(q.g));
            if (direct) {
                if (sub) a_.neg(64, p);
                if (!av.is_zero()) alu(Alu::add, 64, p, resolve(av));
                return;
            }
        } else if (av.is_zero() && !sub && isel_on(isel_no_zext)) {
            // MUL Xd/Wd, Xn/Wn, Xm/Wm: emit directly into destination (1 insn
            // in-place, 2 insns otherwise, 0 extra scratch GPRs).
            if (d.rd == 31) return;
            if (pinned(d.rd)) {
                const auto dd = pin(d.rd);
                note_write(d.rd);
                if (nv.is_reg() && nv.r == dd) {
                    const Gp mh = mv.is_reg() ? mv.r : cached_gpr(mv.g);
                    if (mh != Gp::none) a_.imul(bits, dd, mh);
                    else a_.imul(bits, dd, gmem(mv.g));
                } else if (mv.is_reg() && mv.r == dd) {
                    const Gp nh = nv.is_reg() ? nv.r : cached_gpr(nv.g);
                    if (nh != Gp::none) a_.imul(bits, dd, nh);
                    else a_.imul(bits, dd, gmem(nv.g));
                } else {
                    load(bits, dd, nv);
                    const Gp mh = mv.is_reg() ? mv.r : cached_gpr(mv.g);
                    if (mh != Gp::none) a_.imul(bits, dd, mh);
                    else a_.imul(bits, dd, gmem(mv.g));
                }
                return;
            }
            if (d.rd == d.rn || d.rd == d.rm) {
                if (const auto dd = try_reuse(d.rd); dd != Gp::none) {
                    const Val& other = d.rd == d.rn ? mv : nv;
                    const Gp oh = other.is_reg() ? other.r : cached_gpr(other.g);
                    if (oh != Gp::none) a_.imul(bits, dd, oh);
                    else a_.imul(bits, dd, gmem(other.g));
                    return;
                }
            } else {
                Gp dd = handoff_dead_src(d.rd, d.rn);
                const Val* other = &mv;
                bool handed_sq = dd != Gp::none && d.rn == d.rm;
                if (dd == Gp::none && d.rn != d.rm) {
                    dd = handoff_dead_src(d.rd, d.rm);
                    other = &nv;
                }
                if (dd != Gp::none) {
                    if (handed_sq) {
                        a_.imul(bits, dd, dd);
                    } else {
                        const Gp oh = other->is_reg() ? other->r : cached_gpr(other->g);
                        if (oh != Gp::none) a_.imul(bits, dd, oh);
                        else a_.imul(bits, dd, gmem(other->g));
                    }
                    return;
                }
            }
            const Gp nh = nv.is_reg() ? nv.r : (nv.is_mem() ? borrow_gpr(nv.g) : Gp::none);
            const Gp mh = mv.is_reg() ? mv.r : (mv.is_mem() ? borrow_gpr(mv.g) : Gp::none);
            const auto dd = dst(d.rd);
            if (nh != Gp::none) a_.mov(bits, dd, nh);
            else a_.mov(bits, dd, gmem(nv.g));
            if (mh != Gp::none) a_.imul(bits, dd, mh);
            else a_.imul(bits, dd, gmem(mv.g));
            return;
        } else if (d.rd < 31 && d.rd != d.ra) {
            // MADD/MSUB/MNEG Xd, Xn, Xm, Xa with Xd != Xa: multiply directly in
            // Xd (with in-place reuse or dead-source handoff), avoiding a scratch
            // product reg; MSUB uses `imul; neg; add` (3 insns in-place).
            Gp dd = Gp::none;
            const Val* other = nullptr;
            bool handed_sq = false;
            if (pinned(d.rd)) {
                dd = pin(d.rd);
                note_write(d.rd);
                if (d.rd == d.rn) other = &mv;
                else if (d.rd == d.rm) other = &nv;
            } else if (d.rd == d.rn || d.rd == d.rm) {
                if (const auto r = try_reuse(d.rd); r != Gp::none) {
                    dd = r;
                    other = d.rd == d.rn ? &mv : &nv;
                }
            } else {
                if (d.rn != d.ra && (dd = handoff_dead_src(d.rd, d.rn)) != Gp::none) {
                    other = &mv;
                    handed_sq = d.rn == d.rm;
                } else if (d.rm != d.ra && d.rn != d.rm && (dd = handoff_dead_src(d.rd, d.rm)) != Gp::none) {
                    other = &nv;
                }
            }
            if (other == nullptr) {
                const Gp nh = nv.is_reg() ? nv.r : (nv.is_mem() ? borrow_gpr(nv.g) : Gp::none);
                if (dd == Gp::none) dd = dst(d.rd);
                if (nh != Gp::none) {
                    if (nh != dd || bits == 32) a_.mov(bits, dd, nh);
                } else {
                    a_.mov(bits, dd, gmem(nv.g));
                }
                other = &mv;
            }
            if (handed_sq) {
                a_.imul(bits, dd, dd);
            } else {
                const Gp oh = other->is_reg() ? other->r : cached_gpr(other->g);
                if (oh != Gp::none) a_.imul(bits, dd, oh);
                else a_.imul(bits, dd, gmem(other->g));
            }
            if (sub) a_.neg(bits, dd);
            if (!av.is_zero()) alu(Alu::add, bits, dd, resolve(av));
            if (!flags_saved_) {
                zf_inst_ = index_;
                zf_guest_ = static_cast<std::uint8_t>(d.rd);
                zf_bits_ = static_cast<std::uint8_t>(bits);
            }
            return;
        } else {
            p = copy_of(nv);
            const Gp mh = mv.is_reg() ? mv.r : cached_gpr(mv.g);
            if (mh != Gp::none) a_.imul(bits, p, mh);
            else a_.imul(bits, p, gmem(mv.g));
        }
    }
    const auto dd = dst(d.rd);
    const Val pv{Val::K::reg, p, 0};
    if (av.is_zero() && !sub && isel_on(isel_no_zext)) {   // MUL: the product register is already zero-extended
        if (dd != p) a_.mov(mbits == 64 ? 64 : 32, dd, p);
        return;
    }
    if (sub) sub_value(mbits, dd, av, pv, true);
    else add_value(mbits, dd, av, pv, 0);
}

} // namespace transmute::fx::core
