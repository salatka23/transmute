// Branch, call, return and trap lowering (owner: translator core).
#include "fx/translator/region_emitter.hpp"

#include "fx/runtime/runtime.hpp"   // lookup table encoding (constants only)

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace transmute::fx::core {

using x64::Cond;
using x64::Gp;
using x64::Mem;
using x64::ptr;

// Indirect branch to the guest address in rcx with the state flushed: the
// runtime's stub_indirect lookup inlined (fx/runtime/runtime.hpp), so every
// BR/BLR/RET-miss site has its own predicted `jmp`. Empty slots cannot
// match even an unaligned target. The hit clobbers RAX, R9 and EFLAGS.
void RegionEmitter::emit_indirect_jump() {
    const auto stub = a_.new_label();
    a_.mov(64, Gp::r9, ctx_mem(offsetof(GuestContext, fast_lookup)));
    a_.mov(32, Gp::rax, Gp::rcx);
    a_.shr(32, Gp::rax, static_cast<std::uint8_t>(kFastLookupBits));
    a_.xor_(32, Gp::rax, Gp::rcx);
    a_.and_(32, Gp::rax, static_cast<std::int32_t>(kFastLookupMask4));
    a_.cmp(64, Gp::rcx, ptr(Gp::r9, Gp::rax, 4));
    a_.jcc_short(Cond::ne, stub);
    a_.jmp(ptr(Gp::r9, Gp::rax, 4, 8));
    a_.bind(stub);
    if (dispatch_.live_refill) {
        // Runtime enter installs refill_live in reserved[0]. Preserve RCX,
        // R9 and the already computed scaled index in EAX across this jump.
        a_.jmp(ctx_mem(offsetof(GuestContext, stub_reserved)));
        return;
    }
    a_.mov(64, ctx_mem(offsetof(GuestContext, pc)), Gp::rcx);       // the miss path reads it
    a_.jmp(ctx_mem(offsetof(GuestContext, stub_indirect_live)));   // convention registers live
}

unsigned RegionEmitter::inline_cache_entries(const PlanInst& pi) const {
    // Keep noinlinecache and ic1 as hard upper bounds. Select a layout
    // once per translation; the runtime may quiesce and reset full sites.
    const unsigned limit = plan_.inline_cache_entries;
    if (!limit) return 0;
    for (const auto& [pc, entries] : dispatch_.sites)
        if (pc == pi.pc) return std::min(limit, entries);
    // One or two cached targets nearly always miss in a switch over many
    // handlers: straight to the lookup (e_shadow_branch if its index is live).
    if (pi.wide_switch >= 0) return 0;
    // The only BR copied into a callee segment is ADRP/LDR/BR through
    // one import slot. Keep one probe and let a rebind use the lookup.
    // An explicit site width above still takes precedence.
    if (pi.segment && pi.inst.kind == Kind::branch_reg) return 1;
    if (!dispatch_.adaptive_ic && (!plan_.optimize || limit < 2)) return limit;
    unsigned reg = pi.inst.rn;
    bool slot_load = false;
    for (auto i = index_; i > 0 && i > index_ - 8; --i) {
        if (plan_.insts[i].leader) break;
        const auto& prev = plan_.insts[i - 1];
        if (prev.flow != Flow::normal || prev.conservative_writes || prev.segment != pi.segment) break;
        if (!(prev.writes & (1u << reg))) continue;
        const auto& d = prev.inst;
        if (d.kind != Kind::load_store || d.mem != MemOp::load || d.rd != reg || d.size != 3) break;
        if (!slot_load && dispatch_.adaptive_ic && d.mode == AddrMode::reg && d.amount == 3 && d.rm != 31) return 0;
        if (limit < 2 || d.mode != AddrMode::offset || d.rn == 31) break;
        // A load through a loaded pointer (vtable/interface dispatch). Reserve
        // extra probes only for this shape. A single import load, an unknown
        // register or an explicit site override keeps its original width.
        if (slot_load) return plan_.optimize && pi.inst.kind == Kind::branch_link_reg ? 4u : 3u;
        slot_load = true;
        reg = d.rn;
    }
    return limit;
}

// With the return cache a plain BR only needs RAX for NZCV. A BLR and
// inlined import veneer also use RAX for a return-cache fill and may use
// RDX for LR. A convention register is always available after exit_pins,
// even if it was evicted or lent in this region.
// Other pins / cache entries must survive those restores.
static Gp probe_target(const Plan& plan, const PlanInst& pi, std::uint64_t lent, std::int8_t cached) {
    const auto& d = pi.inst;
    if (d.rn == 31 || (d.kind == Kind::branch_link_reg && d.rn == 30)) return Gp::rcx;
    const auto& conv = translator_register_convention();
    if ((conv.guest_mask >> d.rn) & 1u) return x64::gp(static_cast<unsigned>(conv.host[d.rn]));
    const auto h = (plan.pinned & ~static_cast<std::uint32_t>(lent) & (1u << d.rn)) ? plan.pin_host[d.rn] : cached;
    if (h < 0) return Gp::rcx;
    const auto r = x64::gp(static_cast<unsigned>(h));
    // A plain BR can probe a cached RAX directly. If NZCV needs RAX,
    // e_indirect first saves the target and drops the clobbered cache entry.
    if (r == Gp::rax && (d.kind != Kind::branch_reg || pi.segment || cached != h)) return Gp::rcx;
    if (r == Gp::rdx && (d.kind == Kind::branch_link_reg ||
                         (pi.segment && !(conv.guest_mask & (1u << 30))))) return Gp::rcx;
    for (auto m = plan.evicted | (plan.globals & static_cast<std::uint32_t>(lent)); m; m &= m - 1)
        if (conv.host[std::countr_zero(m)] == h) return Gp::rcx;
    return r;
}

// A BR/BLR inline cache (RegionExit::ic_offset), state flushed.
// An entry:
//   cmp target, [rip + slot] ; data after the stubs, kInlineCacheEmpty until filled
//   je rel32                ; the target's entry once linked; initially the lookup
// Consecutive probes use kInlineCacheStride bytes per key, in one or two
// independently aligned pairs. DS prefixes on the cmp (no-ops) align
// each je's rel32, so a hit runs two instructions. miss: an empty entry is
// filled (exit(link, its je's field)), the first one first; with all full,
// the lookup. The miss and the lookup are cold with Plan::cold_layout.
// Clobbers rax, rdx, r9 and EFLAGS.
void RegionEmitter::emit_inline_cache(unsigned entries) {
    const auto target = use_return_cache() ? probe_target(plan_, *cur_, lent_, gc_.host[cur_->inst.rn]) : Gp::rcx;
    if (!entries) {
        if (target != Gp::rcx) a_.mov(64, Gp::rcx, target);
        return emit_indirect_jump();
    }
    const bool cold = plan_.cold_layout && !cold_;
    Stub s{Stub::K::ic_miss, a_.new_label(), FlagsState::ctx, 0, 0, static_cast<std::int32_t>(ic_slots_.size())};
    s.lookup = a_.new_label();
    s.slots = a_.new_label();
    s.arg = x64::id(target);   // ic_miss: source for both fill and unlinked lookup
    ic_slots_.push_back({s.slots, static_cast<std::uint32_t>(out_.exits.size()), entries});
    for (unsigned entry = 0; entry < entries; ++entry) {
        // cmp r64, [rip + d] is 7 bytes and je's opcode 2.
        for (auto pad = (4 - (a_.size() + 9) % 4) % 4; pad != 0; --pad) a_.db(0x3e);
        a_.cmp(64, target, x64::rip(s.slots, static_cast<std::int32_t>(kInlineCacheStride * entry)));
        if (!entry) s.field = a_.bound_label();   // first je's opcode
        const auto field_offset = static_cast<std::uint32_t>(a_.jcc(Cond::e, s.lookup));
        if (field_offset % 4 != 0) throw std::logic_error("inline cache je not patchable");
        out_.exits.push_back({field_offset, 0, 0, 0});   // ic_offset: set_inline_cache_offsets
    }
    if (cold) {
        // The last je ends on a dword boundary. Align the trailing jmp's
        // rel32 too so link_exit can redirect it after the last fill.
        a_.nop(3);
        a_.jmp(s.label);
        stubs_.push_back(s);
        no_fall_at_ = a_.size();
        return;
    }
    emit_inline_cache_miss(s);
}

// The last entry is full: the lookup (bound here). Else the first empty
// entry is filled: ExitReason::link for its je's field.
void RegionEmitter::emit_inline_cache_miss(const Stub& s) {
    const auto empty = static_cast<std::int32_t>(kInlineCacheEmpty);
    const auto target = x64::gp(static_cast<unsigned>(s.arg));
    const auto& site = ic_slots_[static_cast<std::size_t>(s.target)];
    const auto key = [&](unsigned i) { return x64::rip(s.slots, static_cast<std::int32_t>(kInlineCacheStride * i)); };
    a_.cmp(64, key(site.entries - 1), empty);
    a_.jcc_short(Cond::ne, s.lookup);
    a_.mov(64, ctx_mem(offsetof(GuestContext, pc)), target);
    // The runtime treats only neighbours in a 16-byte pair as siblings.
    // Before filling the next pair, recheck the first pair for a concurrent
    // fill. Keys are immutable once published. Only the final probe is
    // followed by the runtime's patchable NOP + JMP to the miss stub.
    for (unsigned i = 0; i < site.entries; ++i) {
        const auto next = a_.new_label();
        if (i == 2) {
            for (unsigned j = 0; j < 2; ++j) {
                a_.cmp(64, target, key(j));
                a_.jcc_short(Cond::e, s.lookup);
            }
        }
        if (i + 1 < site.entries) {
            a_.cmp(64, key(i), empty);
            a_.jcc_short(Cond::ne, next);
        }
        const auto delta = out_.exits[site.first_exit + i].rel32_offset - out_.exits[site.first_exit].rel32_offset;
        a_.lea(64, Gp::rax, x64::rip(s.field, 2 + static_cast<std::int32_t>(delta)));
        a_.jmp(ctx_mem(offsetof(GuestContext, stub_link)));
        a_.bind(next);
    }
    a_.bind(s.lookup);
    if (target != Gp::rcx) a_.mov(64, Gp::rcx, target);
    emit_indirect_jump();
}

void RegionEmitter::emit_inline_cache_slots() {
    for (const auto& site : ic_slots_) {
        a_.align(2 * kInlineCacheStride);
        a_.bind(site.label);
        for (unsigned entry = 0; entry < site.entries; ++entry) a_.dq(kInlineCacheEmpty);
    }
}

void RegionEmitter::set_inline_cache_offsets() {
    for (const auto& site : ic_slots_)
        for (unsigned entry = 0; entry < site.entries; ++entry)
            out_.exits[site.first_exit + entry].ic_offset =
                static_cast<std::uint32_t>(a_.offset_of(site.label)) + kInlineCacheStride * entry;
}

void RegionEmitter::e_branch(const PlanInst& pi) {
    jump_to(pi.taken, static_cast<std::uint64_t>(pi.inst.imm));
}

// Only fixed pins survive both the branch's dirty flush and arbitrary
// register-cache reconciliation. No scratch allocation is allowed once the
// edge snapshots are taken. Leave shifted operands and wide masks in isel.
bool RegionEmitter::delay_branch_compare(const Inst& d) {
    if (!dispatch_.fuse_compare || !plan_.optimize || !d.s || d.rd != 31 || !d.op ||
        bool_reader_ >= 0 || flags_saved_ || !isel_on(isel_no_fold)) return false;
    const bool reg = d.kind == Kind::add_sub_shift || d.kind == Kind::logic_shift;
    if (!reg && d.kind != Kind::add_sub_imm && d.kind != Kind::logic_imm) return false;
    if (reg && (d.amount || d.invert || d.rm == 31 || !pinned(d.rm))) return false;
    if ((d.rn == 31 && d.kind != Kind::add_sub_imm) || !pinned(d.rn)) return false;
    if (d.kind == Kind::logic_imm && d.sf && d.imm != static_cast<std::int32_t>(d.imm)) return false;
    const auto inputs = (1u << d.rn) | (reg ? 1u << d.rm : 0u);
    if (galias_count_ && (galias_touched() & inputs)) return false;
    // Longer CMP-immediate spans already use delay_compare in emit_integer.
    const auto limit = index_ + (d.kind == Kind::add_sub_imm ? 1 : 16);
    for (auto i = index_ + 1; i <= limit && i < static_cast<std::int32_t>(plan_.insts.size()); ++i) {
        const auto& p = plan_.insts[i];
        if (p.leader || p.entry || p.segment != cur_->segment || p.pc != pc_ + 4ull * (i - index_) ||
            p.conservative_writes || lent_at(i) != lent_) break;
        if (p.inst.kind == Kind::branch_cond && p.inst.cond < 14 && p.flow == Flow::cond) {
            branch_compare_ = &d;
            flags_ = FlagsState::ctx;   // NZCV is unobservable until the branch
            return true;
        }
        if (p.flow != Flow::normal || p.may_fault || p.reads_flags || p.writes_flags ||
            p.inst.kind == Kind::unknown || p.inline_call || p.inline_ret || (p.writes & inputs)) break;
    }
    return false;
}

void RegionEmitter::emit_branch_compare() {
    if (!branch_compare_) return;
    const auto& d = *branch_compare_;
    branch_compare_ = nullptr;
    const unsigned bits = d.sf ? 64 : 32;
    if (d.rd != 31) {   // delayed ANDS/BICS: TEST the pinned result
        a_.test(bits, pin(d.rd), pin(d.rd));
    } else if (d.kind == Kind::add_sub_imm) {
        e_add_sub_imm(d);
    } else if (d.kind == Kind::logic_imm) {
        e_logic_imm(d);
    } else if (d.kind == Kind::add_sub_shift) {
        a_.cmp(bits, pin(d.rn), pin(d.rm));
    } else {
        a_.test(bits, pin(d.rn), pin(d.rm));
    }
}

void RegionEmitter::e_branch_cond(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto target = static_cast<std::uint64_t>(d.imm);
    if (d.cond >= 14) {
        jump_to(pi.taken, target);
        return;
    }
    // Decide the condition and both edge contracts now. Emit the producer
    // only after taken_label/edge_cache, immediately before the actual Jcc.
    if (branch_compare_) {
        const auto k = branch_compare_->kind;
        flags_ = k == Kind::add_sub_imm || k == Kind::add_sub_shift ? FlagsState::host_sub : FlagsState::host_logic;
    }
    if (is_fcmp(flags_)) {   // fused FCMP: one or two jcc on the raw compare flags
        cond_branch_fcmp(fcmp_cond(d.cond), pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    const auto c = condition(d.cond);
    cond_branch(c, pi.taken, target, pi.fall, pi.pc + 4);
}

void RegionEmitter::e_compare_branch(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto target = static_cast<std::uint64_t>(d.imm);
    const unsigned bits = d.sf ? 64 : 32;
    const auto v = val(d.rd);
    if (v.is_zero()) {   // CBZ XZR always branches, CBNZ XZR never does
        if (d.op == 0) {
            jump_to(pi.taken, target);
        } else if (pi.fall >= 0) {
            edge_inline(pi.fall);
        } else {
            flush_dirty(true);
            emit_direct_exit(pi.pc + 4, current_dirty(), flags_);
        }
        return;
    }
    // CSET/CSETM -> CBZ/CBNZ: EFLAGS still hold the condition directly, so
    // skip prepare_clobber() and test and branch straight off the compare.
    if (cset_inst_ == index_ - 1 && !pi.leader && cset_guest_ == d.rd && !flags_saved_ && bool_reader_ < 0) {
        if (is_host(flags_) && !pi.flags_live_in) flags_ = FlagsState::ctx;
        cond_branch(d.op == 0 ? x64::invert(cset_cond_) : cset_cond_, pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    // ALU/shift -> CBZ/CBNZ: host ZF already equals (Rd == 0), so skip
    // prepare_clobber() and test (preserving live host flags across the branch).
    // A W-register ALU result clears X[63:32]. The converse (CBZ W
    // following an X producer) cannot use a full-width ZF.
    const bool reuse_zf = zf_inst_ == index_ - 1 && !pi.leader && zf_guest_ == d.rd &&
                          (zf_bits_ == bits || (zf_bits_ == 32 && d.sf)) && !flags_saved_ && bool_reader_ < 0;
    if (reuse_zf) {
        if (is_host(flags_) && !pi.flags_live_in) flags_ = FlagsState::ctx;
        cond_branch(d.op == 0 ? Cond::e : Cond::ne, pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    // CMP r,#1 ; B.GT ... ; CBZ r,... (integer switch trees). Unsigned
    // borrow from subtracting one means exactly zero, even for a negative
    // signed input. The CBZ does not modify NZCV, so both edges can keep
    // the original compare. Only trust EFLAGS while guest flags are live.
    if (flags_ == FlagsState::host_sub && pi.flags_live_in && !flags_saved_ && bool_reader_ < 0 &&
        !pi.leader && index_ > 0 && plan_.insts[index_ - 1].inst.kind == Kind::branch_cond) {
        for (auto i = index_ - 1; i > 0 && i >= index_ - 16 && !plan_.insts[i].leader; --i) {
            const auto& p = plan_.insts[i - 1];
            if (p.flow != Flow::normal || p.conservative_writes || (p.writes & (1u << d.rd))) break;
            if (!p.writes_flags) continue;
            const auto& cmp = p.inst;
            if (cmp.kind == Kind::add_sub_imm && cmp.op && cmp.s && cmp.rd == 31 &&
                cmp.rn == d.rd && cmp.sf == d.sf && (cmp.imm == 0 || cmp.imm == 1)) {
                // When only the zero arm observes NZCV, its exact value
                // is known too (0 - 1 or 0 - 0). A merge can store that
                // constant instead of unpacking the arithmetic flags.
                const auto other = d.op ? pi.taken : pi.fall;
                if (other >= 0 && !plan_.insts[other].flags_live_in)
                    flags_ = cmp.imm ? FlagsState::host_sub_borrow : FlagsState::host_sub_zero;
                const auto zero = cmp.imm ? Cond::b : Cond::e;
                cond_branch(d.op ? x64::invert(zero) : zero, pi.taken, target, pi.fall, pi.pc + 4);
                return;
            }
            break;
        }
    }
    prepare_clobber();
    Gp r = v.is_reg() ? v.r : cached_gpr(v.g);
    if (r == Gp::none && may_cache() && pi.fall == index_ + 1 && (free_gpr_ & ~gc_.mask & ~1u) != 0 &&
        gpr_read_soon(v.g))
        r = read_unpinned(v.g);
    if (r != Gp::none) a_.test(bits, r, r);
    else a_.cmp(bits, gmem(v.g), 0);
    cond_branch(d.op == 0 ? Cond::e : Cond::ne, pi.taken, target, pi.fall, pi.pc + 4);
}

void RegionEmitter::e_test_branch(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto target = static_cast<std::uint64_t>(d.imm);
    const unsigned bit = d.amount;
    const auto v = val(d.rd);
    if (v.is_zero()) {   // the bit is clear
        if (d.op == 0) {
            jump_to(pi.taken, target);
        } else if (pi.fall >= 0) {
            edge_inline(pi.fall);
        } else {
            flush_dirty(true);
            emit_direct_exit(pi.pc + 4, current_dirty(), flags_);
        }
        return;
    }
    // CSET/CSETM -> TBZ/TBNZ #0: bit 0 equals the condition in host EFLAGS.
    if (bit == 0 && cset_inst_ == index_ - 1 && !pi.leader && cset_guest_ == d.rd && !flags_saved_ &&
        bool_reader_ < 0) {
        if (is_host(flags_) && !pi.flags_live_in) flags_ = FlagsState::ctx;
        cond_branch(d.op == 0 ? x64::invert(cset_cond_) : cset_cond_, pi.taken, target, pi.fall, pi.pc + 4);
        return;
    }
    // A full-width logic result supplies SF as well as ZF. For a one-bit
    // AND mask, nonzero is exactly the tested bit, even below the sign bit.
    if (!pi.leader && index_ > 0 && zf_inst_ == index_ - 1 && zf_guest_ == d.rd && !flags_saved_ && bool_reader_ < 0) {
        const auto& prev = plan_.insts[index_ - 1].inst;
        const bool sign = bit + 1 == zf_bits_ && logic_flags_inst_ == zf_inst_;
        const bool one_bit = prev.kind == Kind::logic_imm && (prev.op == 0 || prev.op == 3) &&
                             static_cast<std::uint64_t>(prev.imm) == (1ull << bit);
        if (sign || one_bit) {
            if (is_host(flags_) && !pi.flags_live_in) flags_ = FlagsState::ctx;
            const auto c = sign ? Cond::s : Cond::ne;
            cond_branch(d.op == 0 ? x64::invert(c) : c, pi.taken, target, pi.fall, pi.pc + 4);
            return;
        }
    }
    prepare_clobber();
    Cond taken_if_set;
    Gp r = v.is_reg() ? v.r : cached_gpr(v.g);
    if (r == Gp::none && may_cache() && pi.fall == index_ + 1 && (free_gpr_ & ~gc_.mask & ~1u) != 0 &&
        gpr_read_soon(v.g))
        r = read_unpinned(v.g);
    if (r == Gp::none) {
        a_.test(8, ptr(Gp::r15, x_disp(v.g) + static_cast<std::int32_t>(bit / 8)), static_cast<std::int32_t>(1u << (bit % 8)));
        taken_if_set = Cond::ne;
    } else if (bit == 31 || bit == 63) {
        // The sign test has no immediate, and unlike BT can fuse with Jcc.
        a_.test(bit + 1, r, r);
        taken_if_set = Cond::s;
    } else if (bit < 32) {
        // TBZ/TBNZ only consume ZF, including when bit 7 is set.
        a_.test(bit < 8 ? 8 : 32, r, static_cast<std::int32_t>(1u << bit));
        taken_if_set = Cond::ne;
    } else {
        a_.bt(64, r, static_cast<std::uint8_t>(bit));
        taken_if_set = Cond::b;
    }
    cond_branch(d.op == 0 ? x64::invert(taken_if_set) : taken_if_set, pi.taken, target, pi.fall, pi.pc + 4);
}

// A local continuation has a stable guest key in LR, also when the call
// goes through an inlined import veneer. Compute its host address only on
// a miss. The runtime retargets replaced entries and scrubbed slots safely
// redispatch through x30. Host leaves and thunks still need top on a hit.
static void cache_return(RegionEmitter& emitter, std::uint64_t return_pc, Gp lr, x64::Label host) {
    auto& a = emitter.as();
    const auto slot = static_cast<std::int32_t>((return_pc >> 2) & (kRsbEntries - 1));
    const auto offset = ctx_disp(offsetof(GuestContext, rsb)) + slot * static_cast<std::int32_t>(sizeof(RsbEntry));
    const auto fill = a.new_label(), done = a.new_label();
    a.cmp(64, lr, ptr(Gp::r15, offset));
    a.jcc(Cond::ne, fill);
    a.bind(done);
    a.mov(8, ptr(Gp::r15, ctx_disp(offsetof(GuestContext, rsb_top))), (slot + 1) & (kRsbEntries - 1));
    emitter.defer_cold([&a, fill, done, offset, lr, host]() {
        a.bind(fill);
        a.mov(64, ptr(Gp::r15, offset), lr);
        a.lea(64, Gp::rax, x64::rip(host));
        a.mov(64, ptr(Gp::r15, offset + 8), Gp::rax);
        a.jmp(done);
    });
}

void RegionEmitter::e_call(const PlanInst& pi) {
    const auto& d = pi.inst;
    const auto return_pc = pi.pc + 4;
    if (pi.inline_call) {
        // Inlined callee (laid out next): only x30 = return address. It stays
        // dirty in the register cache (fault maps describe it; a later write
        // before any observation point drops the store). Overwritten before
        // anything can observe it (the next inlined call): no code at all.
        if (dead_after(plan_, index_, 30)) return;
        fixup_imm64(dst(30, false), return_pc);
        return;
    }
    const bool indirect = d.kind == Kind::branch_link_reg;
    const bool hw_rsb = use_hw_rsb();
    // The target first (before x30 changes: BLR x30), while the register
    // cache may still hold it in rax/rdx/r8.
    if (indirect && (!use_return_cache() || pi.shadow_base >= 0 ||
                     probe_target(plan_, pi, lent_, gc_.host[d.rn]) == Gp::rcx))
        take_value(Gp::rcx, val(d.rn));
    else if (hw_rsb) take(Gp::rcx);
    take(Gp::rax);
    take(Gp::rdx);
    if (!use_return_cache()) take(Gp::r8);   // a fixed return slot needs no RSB index
    if (plan_.rsb_push == Plan::RsbPush::call) take(Gp::r9);   // the stub's scratch
    // A BL keeps host-form flags through the (flag-free) RSB push: its direct
    // exit stores them, past which a link to a flags-dead entry jumps
    // (emit_direct_exit). A BLR stores them here: the lookup clobbers EFLAGS.
    const bool keep_flags = !indirect && plan_.flag_skip && is_host(flags_) && plan_.rsb_push != Plan::RsbPush::old_masked;
    if (!keep_flags) {
        materialize_state(flags_, false, true);   // a region exit: the raw form (region_emitter.cpp)
        flags_ = FlagsState::ctx;
    }
    // x30 = return pc. Plan::cold_layout: straight into x30's pin (the RSB
    // push stores it from there), else through rdx. When x30 is an evicted or
    // lent convention register, exit_pins skips reloading gmem(30)
    // and we materialize return_pc directly into x30's convention host, saving
    // both the gmem(30) store and the store-forwarding stall on reload.
    const bool x30_evicted = !pinned(30) &&
                             ((plan_.evicted | (plan_.globals & static_cast<std::uint32_t>(lent_))) & (1u << 30)) != 0;
    Gp ret_reg = Gp::rdx;
    if (x30_evicted) {
        // Materialized into conv.host[30] right after exit_pins below.
    } else if (plan_.cold_layout && pinned(30)) {
        ret_reg = pin(30);
        fixup_imm64(ret_reg, return_pc);
    } else {
        fixup_imm64(Gp::rdx, return_pc);
        if (pinned(30)) a_.mov(64, pin(30), Gp::rdx);
        else a_.mov(64, gmem(30), Gp::rdx);
    }
    cache_drop_guest(gc_, 30);
    note_write(30);
    if (x30_evicted) {
        exit_pins(current_dirty(), true, 1u << 30);
        ret_reg = x64::gp(static_cast<unsigned>(translator_register_convention().host[30]));
        fixup_imm64(ret_reg, return_pc);
    }
    if (hw_rsb) {
        if (!x30_evicted) exit_pins(current_dirty());
        const auto free_mem = ctx_mem(offsetof(GuestContext, hw_rsb_free));
        const auto guest_disp = ctx_disp(offsetof(GuestContext, hw_rsb_guest));
        const bool cont_follows =
            plan_.cold_layout && plan_.inline_entries && !keep_flags &&
            pi.continuation == index_ + 1 &&
            plan_.insts[static_cast<std::size_t>(pi.continuation)].entry &&
            plan_.insts[static_cast<std::size_t>(pi.continuation)].entry_slot > 0 &&
            !plan_.insts[static_cast<std::size_t>(pi.continuation)].loop_header;
        const auto cont_host = [&]() -> x64::Label {
            if (pi.continuation >= 0)
                return entry_labels_[static_cast<std::size_t>(
                    plan_.insts[static_cast<std::size_t>(pi.continuation)].entry_slot)];
            return add_stub(Stub::K::return_trampoline, FlagsState::ctx, 0, return_pc, -1);
        };
        if (indirect) {
            const auto full = a_.new_label(), do_store = a_.new_label(), do_blr = a_.new_label();
            a_.mov(32, Gp::rax, free_mem);
            a_.sub(32, Gp::rax, 1);
            a_.jcc(Cond::b, full);
            a_.bind(do_store);
            a_.mov(32, free_mem, Gp::rax);
            a_.mov(64, ptr(Gp::r15, Gp::rax, 8, guest_disp), ret_reg);
            a_.call(do_blr);
            if (!cont_follows) a_.jmp(cont_host());
            defer_cold([this, full, do_store, do_blr, entries = inline_cache_entries(pi)]() {
                a_.bind(full);
                a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
                a_.mov_imm(Gp::rax, kHwRsbEntries - 1);
                a_.jmp(do_store);
                a_.bind(do_blr);
                emit_inline_cache(entries);
            });
            return;
        }
        const auto exit_flags = flags_;
        flags_ = FlagsState::ctx;
        if (keep_flags) {
            // Preserve live EFLAGS across the HW RSB push using jrcxz + lea.
            const auto full_local = a_.new_label(), full_cold = a_.new_label(), do_store = a_.new_label();
            a_.mov(32, Gp::rcx, free_mem);
            a_.jrcxz_short(full_local);
            a_.bind(do_store);
            a_.lea(32, Gp::r8, ptr(Gp::rcx, -1));
            a_.mov(32, free_mem, Gp::r8);
            a_.mov(64, ptr(Gp::r15, Gp::r8, 8, guest_disp), ret_reg);
            defer_cold([this, full_cold, do_store]() {
                a_.bind(full_cold);
                a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
                a_.mov_imm(Gp::rcx, kHwRsbEntries);
                a_.jmp(do_store);
            });
            emit_direct_exit(static_cast<std::uint64_t>(d.imm), 0, exit_flags, false, true);
            a_.jmp(cont_host());
            a_.bind(full_local);
            a_.jmp(full_cold);
            return;
        }
        const auto full = a_.new_label(), do_store = a_.new_label();
        a_.mov(32, Gp::rcx, free_mem);
        a_.sub(32, Gp::rcx, 1);
        a_.jcc(Cond::b, full);
        a_.bind(do_store);
        a_.mov(32, free_mem, Gp::rcx);
        a_.mov(64, ptr(Gp::r15, Gp::rcx, 8, guest_disp), ret_reg);
        defer_cold([this, full, do_store]() {
            a_.bind(full);
            a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
            a_.mov_imm(Gp::rcx, kHwRsbEntries - 1);
            a_.jmp(do_store);
        });
        emit_direct_exit(static_cast<std::uint64_t>(d.imm), 0, exit_flags, false, true);
        if (!cont_follows) a_.jmp(cont_host());
        return;
    }
    if (use_return_cache() && !keep_flags && pi.continuation >= 0 && pi.continuation != recursive_continuation_) {
        const auto host = entry_labels_[plan_.insts[pi.continuation].entry_slot];
        cache_return(*this, return_pc, ret_reg, host);
    } else {
        rsb_push(return_pc, pi.continuation, ret_reg, keep_flags);
    }
    if (!x30_evicted) exit_pins(current_dirty());
    if (indirect) {
        if (pi.shadow_base >= 0) {
            // After exit_pins: convention globals are in their convention hosts
            // (callee-saved, never rcx/rdx/r9) and all other guest GPRs are in context.
            const auto& conv = translator_register_convention();
            const auto load_after_exit = [&](Gp dst_reg, unsigned g) {
                if ((conv.guest_mask >> g) & 1u) {
                    const auto h = x64::gp(static_cast<unsigned>(conv.host[g]));
                    if (h != dst_reg) a_.mov(64, dst_reg, h);
                } else {
                    a_.mov(64, dst_reg, gmem(g));
                }
            };
            load_after_exit(Gp::rdx, static_cast<unsigned>(pi.shadow_index));
            if (pi.shadow_sub_stride) load_after_exit(Gp::r9, static_cast<unsigned>(pi.shadow_base));
            emit_shadow_dispatch(pi);
        } else {
            emit_inline_cache(inline_cache_entries(pi));
        }
        return;
    }
    if (recursive_start_.valid() && !keep_flags && pi.continuation == recursive_continuation_ &&
        static_cast<std::uint64_t>(d.imm) == plan_.start) {
        a_.jmp(recursive_start_);
        return;
    }
    // Other calls leave the region.
    const auto exit_flags = flags_;
    flags_ = FlagsState::ctx;
    emit_direct_exit(static_cast<std::uint64_t>(d.imm), 0, exit_flags, false);
}

// ---- switch dispatch --------------------------------------------------------------
// BR xN through a recognised jump table (Plan::tables). Dispatch stays in the
// region: index wI selects host table entry k = {target_k - region start,
// host label_k - table}; the jump is taken only if wI < count and xN ==
// target_k, so the guest's own computation decides the target and the table
// is only a fast path. Anything else is the ordinary indirect exit. Pins stay
// in their registers (the dispatch is an internal edge for the dirty-pin
// dataflow). Whole-function tables retain the scratch cache too. Only their
// miss edge spills the entire state. Flags are in the context on every edge.
void RegionEmitter::e_table_branch(const PlanInst& pi) {
    const auto& t = plan_.tables[static_cast<std::size_t>(pi.table)];
    take(Gp::rax);
    take(Gp::rcx);
    if (!t.carry) {
        take(Gp::rdx);
        take(Gp::r8);
        take(Gp::r9);
    }
    if (pi.flags_live_out) {
        // Out-of-region direct exits and generic indirect exits accept raw flags
        // (next entry normalizes via normalize_entry_flags if needed); only an
        // in-region switch case that reads NZCV requires canonical flags here.
        bool raw_ok = codegen_on(knob_no_raw_flags);
        for (std::uint32_t k = 0; k < t.count && raw_ok; ++k) {
            const auto target = plan_.table_targets[t.first + k];
            if (target >= 0 && s_.flags_read[static_cast<std::size_t>(target)]) raw_ok = false;
        }
        materialize_state(flags_, false, raw_ok);   // clobbers rax only
    }
    flags_ = FlagsState::ctx;
    // A proven index bound says nothing about changes to the table data.
    // Always check the guest's computed target, including for image code.
    const bool target_pinned = pi.inst.rn < 31 && pinned(pi.inst.rn);
    const auto target_host = t.carry ? in_reg(pi.inst.rn) : target_pinned ? pin(pi.inst.rn) : Gp::rcx;
    if (!t.carry && !target_pinned) load(64, Gp::rcx, val(pi.inst.rn));
    const unsigned index_bits = t.guard_index64 ? 64 : 32;
    const auto idx = t.carry ? Gp::rax : Gp::rdx;
    auto entry_at = idx;   // the register the table is indexed with
    // A bytecode switch: the low byte of any index selects an entry, and the
    // target check below decides whether it is the right one.
    const bool byte_index = !t.by_target && t.count == 256 && !t.guard_index64;
    if (byte_index) {
        const auto index = val(t.index_reg);
        const auto src = index.is_reg() ? index.r : cached_gpr(index.g);
        if (src != Gp::none && isel_on(isel_no_zext) && zero_extended(index_, t.index_reg, 8)) entry_at = src;
        else if (src != Gp::none) a_.movzx(32, idx, src, 8);
        else a_.movzx(32, idx, gmem(index.g), 8);
    } else if (!t.by_target) {
        // The SIB index consumes all 64 bits, even after a 32-bit bound
        // check. Reuse an existing host only when its upper half is known
        // clear or the check itself is full width.
        const auto index = val(t.index_reg);
        const auto src = index.is_reg() ? index.r : cached_gpr(index.g);
        if (src != Gp::none && (t.guard_index64 ||
            (isel_on(isel_no_zext) && (ext_facts(plan_, index_, t.index_reg) & ext_zero32))))
            entry_at = src;
        else load(index_bits, idx, index);
    }
    const auto state = t.carry ? save_switch_state() : 0;
    if (!t.carry) {
        reset_cache(gc_);
        reset_cache(vc_);
    }
    forget_vec_zero();
    // The fallback (pins stored, the ordinary indirect exit) is only reached
    // by the checks' jumps: cold with Plan::cold_layout.
    const auto dirty = current_dirty();
    const bool cold = plan_.cold_layout;
    auto& ht = host_tables_.emplace_back();
    ht.label = a_.new_label();
    ht.table = pi.table;
    // Small local switches can afford an extra four bytes and a guest
    // relocation per case. Compare against the full PC in memory instead
    // of reconstructing it with MOVSXD + MOVABS + ADD on every dispatch.
    // Keep the relative format for large tables and for exits outside the
    // dispatch's image page (a target may belong to a different module).
    ht.absolute = !t.by_target && (t.carry ||
        (plan_.optimize && t.count <= 64 &&
         std::all_of(plan_.table_pcs.begin() + t.first, plan_.table_pcs.begin() + t.first + t.count,
                     [&](auto pc) { return (pc & 3) == 0 && (pc >> 12) == (pi.pc >> 12); })));
    // One label per distinct target: in-region blocks (multiway edges), else a linkable direct exit.
    const auto case_label = [&](std::uint32_t k) {
        const auto target = plan_.table_targets[t.first + k];
        if (t.carry) return switch_case_label(target, state);
        return target >= 0 ? multiway_label(target)
                           : add_stub(Stub::K::direct_exit, FlagsState::ctx, dirty, plan_.table_pcs[t.first + k], -1, -1);
    };
    const auto generic = cold && !t.carry ? add_stub(Stub::K::indirect_exit, FlagsState::ctx, dirty, 0,
                                                    target_pinned ? static_cast<int>(pi.inst.rn) : -1)
                                         : a_.new_label();
    if (t.carry) defer_cold([this, generic, dirty, state, target_host]() {
        a_.bind(generic);
        const auto& ss = switch_states_[state];
        spill_snap(ss.snap);
        spill_switch_aliases(ss);
        a_.mov(64, Gp::rcx, target_host);
        exit_pins(dirty);
        emit_indirect_jump();
    });
    if (t.by_target) {
        // Descending case PCs let us subtract the target directly from the
        // relocated immediate, without copying it. d = hi - xN selects slot
        // d / 4 when d <= hi - lo and d is aligned; slots of case pcs hold
        // their label, every other slot the fallback. The host table is dense
        // (guest_rel empty: emit_host_tables), one int32 offset per slot.
        std::uint64_t lo = ~0ULL, hi = 0;
        for (std::uint32_t k = 0; k < t.count; ++k)
            if (const auto pc = plan_.table_pcs[t.first + k]; (pc & 3) == 0) {
                lo = std::min(lo, pc);
                hi = std::max(hi, pc);
            }
        if (lo <= hi) {   // the plan bounds hi - lo (kMaxTargetSpan)
            fixup_imm64(Gp::rax, hi);
            a_.sub(64, Gp::rax, target_host);
            // Move misalignment into the high bits so one unsigned check
            // rejects both out-of-range and non-instruction targets.
            a_.ror(64, Gp::rax, 2);
            a_.cmp(64, Gp::rax, static_cast<std::int32_t>((hi - lo) / 4));
            a_.jcc(Cond::a, generic);
            const auto base = t.carry ? Gp::rcx : Gp::r8;
            a_.lea(64, base, x64::rip(ht.label));
            a_.movsx(64, Gp::rax, ptr(base, Gp::rax, 4), 32);
            a_.add(64, Gp::rax, base);
            a_.jmp(Gp::rax);
            ht.entries.assign(static_cast<std::size_t>((hi - lo) / 4 + 1), generic);
            for (std::uint32_t k = 0; k < t.count; ++k) {
                const auto pc = plan_.table_pcs[t.first + k];
                if (pc & 3) continue;
                auto& slot = ht.entries[static_cast<std::size_t>((hi - pc) / 4)];
                if (slot.id == generic.id) slot = case_label(k);
            }
        } else {
            a_.jmp(generic);
            ht.entries.assign(1, generic);
        }
        if (!cold) {
            a_.bind(generic);
            if (target_pinned) a_.mov(64, Gp::rcx, pin(pi.inst.rn));
            exit_pins(dirty);
            emit_indirect_jump();   // rcx = target
        }
        core_counters().tables.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // The planner checks that every path here executed the index bound.
    // Only the bounds check is redundant. A changed guest table can still
    // send us to any target, so always compare the full PC below.
    if (!byte_index && (!t.proven_bounded || t.guard_index64)) {
        a_.cmp(index_bits, entry_at, static_cast<std::int32_t>(t.count));
        a_.jcc(Cond::ae, generic);
    }
    if (ht.absolute) {
        // Two scratch registers suffice. The full-width comparison also
        // guards entry after the index mask, and a table changed at run time.
        // Without cache carry RCX can hold the unpinned guest target.
        const auto base = t.carry ? Gp::rcx : Gp::r8;
        a_.lea(64, base, x64::rip(ht.label));
        a_.cmp(64, target_host, ptr(base, entry_at, 8));
        a_.jcc(Cond::ne, generic);
        a_.movsx(64, idx, ptr(base, entry_at, 4, static_cast<std::int32_t>(8 * t.count)), 32);
        a_.add(64, idx, base);
        a_.jmp(idx);
    } else {
        a_.lea(64, Gp::r8, x64::rip(ht.label));
        a_.movsx(64, Gp::r9, ptr(Gp::r8, entry_at, 8), 32);
        fixup_imm64(Gp::rax, plan_.start);
        a_.add(64, Gp::r9, Gp::rax);
        a_.cmp(64, Gp::r9, target_host);
        a_.jcc(Cond::ne, generic);
        a_.movsx(64, Gp::r9, ptr(Gp::r8, entry_at, 8, 4), 32);
        a_.add(64, Gp::r9, Gp::r8);
        a_.jmp(Gp::r9);
    }
    // Unrepresentable entries take the fallback.
    ht.entries.resize(t.count);
    if (!ht.absolute) ht.guest_rel.resize(t.count);
    for (std::uint32_t k = 0; k < t.count; ++k) {
        const auto pc = plan_.table_pcs[t.first + k];
        const auto rel = static_cast<std::int64_t>(pc - plan_.start);
        std::uint32_t same = k;
        for (std::uint32_t j = 0; j < k && same == k; ++j)
            if (plan_.table_pcs[t.first + j] == pc) same = j;
        if (!ht.absolute && (rel != static_cast<std::int32_t>(rel) || (pc & 3) != 0)) {
            ht.entries[k] = generic;
            ht.guest_rel[k] = 0;   // the region start: a match takes the fallback, which is exact
            continue;
        }
        if (!ht.absolute) ht.guest_rel[k] = static_cast<std::int32_t>(rel);
        if (same != k) {
            ht.entries[k] = ht.entries[same];
            continue;
        }
        ht.entries[k] = case_label(k);
    }
    if (!cold) {
        a_.bind(generic);
        if (target_pinned) a_.mov(64, Gp::rcx, pin(pi.inst.rn));
        exit_pins(dirty);
        emit_indirect_jump();   // rcx = target
    }
    core_counters().tables.fetch_add(1, std::memory_order_relaxed);
}

x64::Label RegionEmitter::multiway_label(std::int32_t target) {
    const auto& t = plan_.insts[static_cast<std::size_t>(target)];
    if (is_pending_target(target)) return pending_edge(target, index_, FlagsState::ctx);
    if (t.inherit_flags) inherited_[static_cast<std::size_t>(target)] = FlagsState::ctx;
    if (s_.cache_slot[static_cast<std::size_t>(target)] < 0) decide_entry(target, true);
    const auto& e = s_.cache_snaps[static_cast<std::size_t>(s_.cache_slot[static_cast<std::size_t>(target)])];
    if (reconcile_needs_code(CacheSnapshot{gc_, vc_}, e))
        return add_stub(Stub::K::edge, FlagsState::ctx, 0, 0, target, push_snap());
    return label_of(target);
}

// Index tables: {guest target - region start, host offset} per entry. Target
// (dense) tables, guest_rel empty: one host offset per slot.
void RegionEmitter::emit_host_tables() {
    for (auto& ht : host_tables_) {
        const bool dense = ht.guest_rel.empty();
        a_.align(dense && !ht.absolute ? 4 : 8);
        a_.bind(ht.label);
        ht.offset = static_cast<std::uint32_t>(a_.size());
        if (ht.absolute) {
            const auto& t = plan_.tables[ht.table];
            for (std::uint32_t k = 0; k < t.count; ++k) {
                const auto pc = plan_.table_pcs[t.first + k];
                out_.fixups.push_back({static_cast<std::uint32_t>(a_.size()), FixupKind::guest_address_imm64, pc});
                a_.dq(pc);
            }
        }
        if (dense) {
            for (std::size_t k = 0; k < ht.entries.size(); ++k) a_.dd(0);   // host offset (patch_host_tables)
            continue;
        }
        for (const auto rel : ht.guest_rel) {
            a_.dd(static_cast<std::uint32_t>(rel));
            a_.dd(0);   // host offset (patch_host_tables)
        }
    }
}

void RegionEmitter::patch_host_tables() {
    for (const auto& ht : host_tables_) {
        const std::size_t stride = ht.guest_rel.empty() ? 4 : 8;
        const std::size_t at = ht.absolute ? 8 * ht.entries.size() : ht.guest_rel.empty() ? 0 : 4;
        for (std::size_t k = 0; k < ht.entries.size(); ++k) {
            const auto host = static_cast<std::int64_t>(a_.offset_of(ht.entries[k])) - static_cast<std::int64_t>(ht.offset);
            a_.put32(ht.offset + stride * k + at, static_cast<std::uint32_t>(static_cast<std::int32_t>(host)));
        }
    }
}

// BR through a heap table or wide switch. A slot in any shadow can
// satisfy the dispatch if its full PC matches. If the entry was scrubbed,
// its host pointer is the miss stub. Only a mismatch needs the table key.
void RegionEmitter::e_shadow_branch(const PlanInst& pi) {
    take_value(Gp::rcx, val(pi.inst.rn));
    take_value(Gp::rdx, val(static_cast<unsigned>(pi.shadow_index)));
    if (pi.shadow_sub_stride) take_value(Gp::r9, val(static_cast<unsigned>(pi.shadow_base)));
    materialize_state(flags_, false, true);
    flags_ = FlagsState::ctx;
    exit_pins(current_dirty());
    emit_shadow_dispatch(pi);
}

void RegionEmitter::emit_shadow_dispatch(const PlanInst& pi) {
    // An unshifted index is masked below, including for a UXTW load.
    if (pi.shadow_index32 && (pi.shadow_rshift || pi.shadow_sub_stride)) a_.mov(32, Gp::rdx, Gp::rdx);
    if (pi.shadow_rshift) a_.shr(64, Gp::rdx, pi.shadow_rshift);
    if (pi.shadow_sub_stride) {
        a_.mov(64, Gp::rax, Gp::rdx);
        a_.shl(64, Gp::rax, pi.shadow_sub_stride);
        a_.sub(64, Gp::r9, Gp::rax);
    }
    static_assert((kTableShadowSlots & (kTableShadowSlots - 1)) == 0, "kTableShadowSlots must be power of 2");
    // Interleaved 16-byte {pc, host}. Keep RCX = target, RDX = slot and
    // RAX = shadow for the miss stub, even on a hit in a scrubbed slot.
    const auto slow = a_.new_label();
    // A byte load or UBFX can already have produced a valid slot on
    // every incoming path. Entry after that writer must still mask it.
    if (!plan_.optimize || pi.inst.kind != Kind::branch_reg || pi.shadow_rshift || pi.shadow_sub_stride ||
        !isel_on(isel_no_zext) ||
        !zero_extended(index_, static_cast<unsigned>(pi.shadow_index), std::countr_zero(kTableShadowSlots)))
        a_.and_(32, Gp::rdx, static_cast<std::int32_t>(kTableShadowSlots - 1));
    a_.mov(64, Gp::rax, ctx_mem(offsetof(GuestContext, table_shadow)));
    a_.lea(64, Gp::r8, ptr(Gp::rax, Gp::rdx, 8));
    a_.cmp(64, Gp::rcx, ptr(Gp::r8, Gp::rdx, 8));
    a_.jcc(Cond::ne, slow);
    a_.jmp(ptr(Gp::r8, Gp::rdx, 8, 8));
    const auto emit_slow = [this, slow, &pi]() {
        const auto own = a_.new_label(), miss = a_.new_label(), lookup = a_.new_label();
        a_.bind(slow);
        if (pi.shadow_base < 0) {
            fixup_imm64(Gp::r9, plan_.wide_switches[static_cast<std::size_t>(pi.wide_switch)].table);
        } else if (!pi.shadow_sub_stride) {
            // After exit_pins the key is in its convention host or context.
            const auto g = static_cast<unsigned>(pi.shadow_base);
            const auto& conv = translator_register_convention();
            if ((conv.guest_mask >> g) & 1u) a_.mov(64, Gp::r9, x64::gp(static_cast<unsigned>(conv.host[g])));
            else a_.mov(64, Gp::r9, gmem(g));
        }
        a_.cmp(64, Gp::r9, ctx_mem(offsetof(GuestContext, table_shadow_base)));
        a_.jcc_short(Cond::e, own);
        // Another table: periodically switch shadows, otherwise use the lookup.
        a_.alu(x64::Alu::sub, 32, ctx_mem(offsetof(GuestContext, table_shadow_retry)), 1);
        a_.jcc_short(Cond::ne, lookup);
        a_.mov(64, ctx_mem(offsetof(GuestContext, table_shadow_base)), Gp::r9);
        a_.jmp_short(miss);
        a_.bind(own);
        a_.cmp(64, ptr(Gp::r8, Gp::rdx, 8), 1);   // kDisabledPc: colliding/disabled slot
        a_.jcc_short(Cond::e, lookup);
        a_.bind(miss);
        a_.jmp(ptr(Gp::rax, -8));
        a_.bind(lookup);
        emit_indirect_jump();
    };
    if (plan_.cold_layout && !cold_) defer_cold(emit_slow);
    else emit_slow();
}

// BL already materialized the link PC in this region. Its MOVABS immediate
// is immutable after relocation, unlike a link field or an inline-cache key.
// Compare against those bytes directly without allocating another register.
static bool compare_link_pc(x64::Assembler& a, const TranslatedRegion& out, Gp lr, std::uint64_t pc) {
    const auto n = std::min<std::size_t>(out.fixups.size(), 8);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& f = out.fixups[out.fixups.size() - i - 1];
        if (f.kind != FixupKind::guest_address_imm64 || f.value != pc) continue;
        const auto back = static_cast<std::int32_t>(a.size() - f.offset);
        a.cmp(64, lr, x64::rip(a.bound_label(), -back));
        return true;
    }
    return false;
}

// RET X30 of an inlined callee that reloaded x30 from its frame: into the
// continuation if it is still the call's return address, else an ordinary
// return (cold). Host flags mostly stay live to that exit alone, so they are
// kept past the comparison instead of stored on every return.
void RegionEmitter::e_checked_return(const PlanInst& pi) {
    const bool keep = is_host(flags_) && pi.flags_live_out && !flags_saved_ && bool_reader_ < 0;
    if (keep) take(Gp::rcx);
    else prepare_clobber();
    const auto lr = in_reg(val(30));
    if (keep) fixup_imm64(Gp::rcx, pi.link_pc);
    else if (!plan_.optimize || !compare_link_pc(a_, out_, lr, pi.link_pc)) {
        const auto t = alloc();
        fixup_imm64(t, pi.link_pc);
        a_.cmp(64, lr, t);
    }
    const auto miss = add_stub(Stub::K::indirect_exit, flags_, current_dirty(), 0, 30, dirty_snap());
    if (keep) {   // rcx = x30 - link_pc
        const auto hit = a_.new_label();
        a_.not_(64, Gp::rcx);
        a_.lea(64, Gp::rcx, ptr(Gp::rcx, lr, 1, 1));
        a_.jrcxz_short(hit);
        a_.jmp(miss);
        a_.bind(hit);
    } else {
        a_.jcc(Cond::ne, miss);
    }
    jump_edge(pi.taken, index_, pi.taken == index_ + 1);
}

void RegionEmitter::e_indirect(const PlanInst& pi) {
    const auto& d = pi.inst;
    if (pi.inline_ret && pi.flow == Flow::cond) {
        e_checked_return(pi);
        return;
    }
    if (pi.inline_ret) {   // RET X30 of an inlined callee: x30 == link_pc here
        if (pi.flow == Flow::jump) {
            jump_to(pi.taken, pi.link_pc);
        } else {
            // Zero-byte fallthrough into the continuation: keep adjacent
            // CSET/ALU flag forwarding alive across the return boundary.
            if (cset_inst_ == index_ - 1) cset_inst_ = index_;
            if (zf_inst_ == index_ - 1) zf_inst_ = index_;
            if (logic_flags_inst_ == index_ - 1) logic_flags_inst_ = index_;
        }
        return;            // Flow::normal: the continuation follows
    }
    if (pi.table >= 0) {
        e_table_branch(pi);
        return;
    }
    if (pi.shadow_index >= 0) {
        e_shadow_branch(pi);
        return;
    }
    // Plan::cold_layout: RET compares a pinned target register (x30's
    // convention host) with the RSB directly; only the miss path copies it
    // to rcx. Not when the exit reloads an evicted convention register there.
    Gp target = Gp::rcx;
    if (const auto v = val(d.rn); plan_.cold_layout && d.kind == Kind::ret && v.is_reg()) {
        bool restored = false;
        const auto& conv = translator_register_convention();
        for (auto m = plan_.evicted; m; m &= m - 1)
            restored |= conv.host[std::countr_zero(m)] == static_cast<std::int8_t>(x64::id(v.r));
        if (!restored) target = v.r;
    }
    if (d.kind == Kind::branch_reg && use_return_cache())
        target = probe_target(plan_, pi, lent_, gc_.host[d.rn]);
    if (d.kind == Kind::ret && d.rn == 30 && plan_.cold_layout && gc_.host[30] < 0 &&
        ((plan_.evicted | (plan_.globals & static_cast<std::uint32_t>(lent_))) & (1u << 30))) {
        // exit_pins reloads LR directly into its convention register.
        target = x64::gp(static_cast<unsigned>(translator_register_convention().host[30]));
    }
    if (d.kind == Kind::branch_reg && target == Gp::rax && is_host(flags_)) {
        take_value(Gp::rcx, val(d.rn));
        cache_drop_guest(gc_, d.rn);
        target = Gp::rcx;
    } else if (target == Gp::rcx) {
        take_value(Gp::rcx, val(d.rn));
    }
    materialize_state(flags_, false, true);   // a region exit: the raw form (region_emitter.cpp)
    flags_ = FlagsState::ctx;
    const bool x30_ret_evicted = d.kind == Kind::ret && d.rn == 30 && target == Gp::rcx &&
                                 ((plan_.evicted | (plan_.globals & static_cast<std::uint32_t>(lent_))) & (1u << 30)) != 0;
    exit_pins(current_dirty(), true, x30_ret_evicted ? (1u << 30) : 0u);
    if (x30_ret_evicted) {
        a_.mov(64, x64::gp(static_cast<unsigned>(translator_register_convention().host[30])), Gp::rcx);
    }
    if (pi.segment && d.kind == Kind::branch_reg) {
        // The inlined import stub already set x30 at BL, before the
        // potentially faulting load. Only the return prediction remains.
        const auto& conv = translator_register_convention();
        const bool pinned_lr = (conv.guest_mask & (1u << 30)) != 0;
        const auto lr = pinned_lr ? x64::gp(static_cast<unsigned>(conv.host[30])) : Gp::rdx;
        if (!pinned_lr) a_.mov(64, lr, gmem(30));
        if (use_return_cache() && pi.continuation >= 0 && pi.continuation != recursive_continuation_)
            cache_return(*this, pi.link_pc, lr, entry_labels_[plan_.insts[pi.continuation].entry_slot]);
        else
            rsb_push(pi.link_pc, pi.continuation, lr, false);
        emit_inline_cache(inline_cache_entries(pi));
        return;
    }
    if (d.kind == Kind::ret) {
        // An external tail folded into a single-entry leaf may no longer
        // have a start poll. A hardware stack consumes frames only once,
        // but the lookup on an empty stack can still return to the wrapper.
        if (options_.interrupt_checks && pi.return_poll && (!use_hw_rsb() || plan_.entries.size() == 1)) {
            a_.cmp(32, ctx_mem(offsetof(GuestContext, interrupt_pending)), 0);
            a_.jcc(Cond::ne, add_stub(Stub::K::interrupt, FlagsState::ctx, 0, pi.pc, -1, -1, true));
        }
        if (use_hw_rsb()) {
            const auto free_mem = ctx_mem(offsetof(GuestContext, hw_rsb_free));
            const auto guest_disp = ctx_disp(offsetof(GuestContext, hw_rsb_guest));
            const auto miss = a_.new_label(), slow = a_.new_label();
            a_.mov(32, Gp::rax, free_mem);
            a_.cmp(32, Gp::rax, static_cast<std::int32_t>(kHwRsbEntries));
            a_.jcc_short(Cond::ae, miss);
            // Invalidation poisons saved PCs with 1. Never let a guest
            // return to that value (or any invalid PC) consume a host frame.
            a_.test(64, target, target);
            a_.jcc_short(Cond::z, miss);
            a_.test(8, target, 3);
            a_.jcc_short(Cond::ne, miss);
            a_.cmp(64, target, ptr(Gp::r15, Gp::rax, 8, guest_disp));
            a_.jcc_short(Cond::ne, miss);
            a_.lea(32, Gp::rdx, ptr(Gp::rax, 1));
            a_.mov(32, free_mem, Gp::rdx);
            a_.ret();
            // Four short checks share one out-of-line miss jump.
            a_.bind(miss);
            a_.jmp(slow);
            defer_cold([this, slow, target]() {
                a_.bind(slow);
                a_.mov(64, Gp::rsp, ctx_mem(offsetof(GuestContext, host_rsp)));
                a_.mov(32, ctx_mem(offsetof(GuestContext, hw_rsb_free)), static_cast<std::int32_t>(kHwRsbEntries));
                if (target != Gp::rcx) a_.mov(64, Gp::rcx, target);
                emit_indirect_jump();
            });
            return;
        }
        // A scrubbed continuation redispatches x30. A RET through a
        // different register must use the ordinary lookup instead.
        if (d.rn != 30) {
            if (target != Gp::rcx) a_.mov(64, Gp::rcx, target);
            emit_indirect_jump();
            return;
        }
        const auto top = ctx_mem(offsetof(GuestContext, rsb_top));
        const auto rsb = ctx_disp(offsetof(GuestContext, rsb));
        const bool cold = plan_.cold_layout;
        const auto miss = cold ? add_stub(Stub::K::lookup, FlagsState::ctx, 0, 0,
                                          target == Gp::rcx ? -1 : static_cast<std::int32_t>(x64::id(target)))
                               : a_.new_label();
        if (recursive_continuation_ >= 0) {
            const auto& next = plan_.insts[recursive_continuation_];
            fixup_imm64(Gp::rax, next.pc);
            a_.cmp(64, target, Gp::rax);
            jcc_label(Cond::e, recursive_return_.valid() ? recursive_return_ : entry_labels_[next.entry_slot]);
        }
        if (use_return_cache()) {
            // Index by instruction address, then validate the full PC. Empty
            // slots hold rsb_empty_key(slot), which hashes to slot ^ 1 and has
            // bit 0 set, so no 64-bit target (including 0) can ever match one.
            a_.mov(32, Gp::rax, target);
            a_.db(0x25);   // and eax, imm32 (accumulator form, no ModRM)
            a_.dd((kRsbEntries - 1) * 4);
            a_.cmp(64, target, ptr(Gp::r15, Gp::rax, 4, rsb));
            a_.jcc(Cond::ne, miss);
            a_.jmp(ptr(Gp::r15, Gp::rax, 4, rsb + 8));
            return;
        }
        // A zero-initialized RSB entry has a null host pointer.
        a_.test(64, target, target);
        a_.jcc(Cond::e, miss);
        a_.movzx(32, Gp::rax, top, 8);
        a_.alu(x64::Alu::sub, 8, Gp::rax, 1);                  // rsb_top - 1, modulo 256 (kRsbEntries)
        a_.lea(32, Gp::rdx, ptr(Gp::rax, Gp::rax, 1));         // index * 2: entries are 16 bytes (scale 8)
        a_.cmp(64, target, ptr(Gp::r15, Gp::rdx, 8, rsb));
        if (cold) a_.jcc(Cond::ne, miss);
        else a_.jcc_short(Cond::ne, miss);
        a_.mov(8, top, Gp::rax);
        a_.jmp(ptr(Gp::r15, Gp::rdx, 8, rsb + 8));
        if (cold) return;
        a_.bind(miss);
    }
    if (d.kind == Kind::branch_reg) emit_inline_cache(inline_cache_entries(pi));
    else emit_indirect_jump();
}

void RegionEmitter::e_trap(const PlanInst& pi) {
    const auto& d = pi.inst;
    materialize_state(flags_, false);
    flags_ = FlagsState::ctx;
    const auto imm = static_cast<std::uint64_t>(d.imm);
    if (d.kind == Kind::svc) emit_reason_exit(current_dirty(), pi.pc + 4, ExitReason::svc, imm, true);
    else emit_reason_exit(current_dirty(), pi.pc, ExitReason::brk, imm, true);
}

} // namespace transmute::fx::core
