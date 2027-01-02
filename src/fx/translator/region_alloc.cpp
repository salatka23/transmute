// Tier-2 region-wide analyses and register assignment at block entries
// (owner: translator core). See RegionEmitter (region_emitter.hpp) and
// NOTES_CORE.md, "Tier 2".
#include "fx/translator/region_emitter.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace transmute::fx::core {

namespace {

constexpr std::uint64_t kAll = ~std::uint64_t{0};

std::uint64_t pack(std::uint32_t gpr, std::uint32_t vec) { return gpr | (static_cast<std::uint64_t>(vec) << 32); }

bool is_add_sub(Kind k) { return k == Kind::add_sub_imm || k == Kind::add_sub_shift || k == Kind::add_sub_ext; }

// A single-block loop initialized by MOVZ, incrementing by one and ending
// at CMP #limit / B.NE. A zero trip count would wrap the counter.
bool bounded_counter(const Plan& plan, std::int32_t h, std::int32_t e, std::vector<std::uint8_t>& incoming) {
    const auto& p = plan.insts;
    if (h == 0 || p[h].entry || p[h - 1].fall != h ||
        p[e].inst.kind != Kind::branch_cond || p[e].inst.cond != 1) return false;
    const auto& init = p[h - 1].inst;
    if (init.kind != Kind::move_wide || init.op != 2 || init.amount || init.rd >= 31) return false;
    bool advanced = false, compared = false;
    for (auto i = h; i < e; ++i) {
        const auto& d = p[i].inst;
        if (p[i].writes & (1u << init.rd)) {
            if (advanced || d.kind != Kind::add_sub_imm || d.op || d.s || d.rn != init.rd ||
                d.rd != init.rd || d.imm != 1) return false;
            advanced = true;
        }
        if (p[i].writes_flags) {
            if (!advanced || compared || d.kind != Kind::add_sub_imm || d.op != 1 || !d.s ||
                d.rd != 31 || d.rn != init.rd || d.imm <= init.imm || d.imm - init.imm > 256) return false;
            compared = true;
        }
    }
    if (!compared) return false;
    // preds saturates at two. Exclude every other entry, including switch
    // targets that bypass MOVZ. Count lazily, once per region.
    if (incoming.empty()) {
        incoming.resize(p.size());
        for (std::int32_t i = 0; i < static_cast<std::int32_t>(p.size()); ++i)
            plan.for_each_successor(i, [&](std::int32_t t) { if (incoming[t] < 3) ++incoming[t]; });
    }
    return incoming[h] == 2;
}

} // namespace

std::uint32_t RegionEmitter::loop_invariants(bool vec) const {
    if (alloc_pass_ != 2 || !dispatch_.loop_hoist) return 0;
    const auto h = s_.loop_of[index_];
    return h < 0 ? 0u : static_cast<std::uint32_t>(s_.invariants[h] >> (vec ? 32 : 0));
}

// Make room for a new destination in a full, dirty bank. An unaliased
// constant can give up its host without a store if we can reconstruct it
// before the next use. Require a single reaching definition in this block.
void RegionEmitter::displace_literal(bool vec) {
    auto& c = vec ? vc_ : gc_;
    const auto hosts = vec ? free_xmm_ : free_gpr_;
    if (!hosts || (hosts & ~c.dirty) || alias_count_ || galias_count_ || slot_alias_count_ || cur_->leader ||
        cur_->may_fault || cur_->flow != Flow::normal || cur_->conservative_writes) return;
    const auto defs = vec ? cur_->vwrites & ~plan_.vpinned : cur_->writes & ~plan_.pinned;
    if (!std::has_single_bit(defs) || c.host[std::countr_zero(defs)] >= 0) return;
    std::uint32_t candidates = 0;
    for (auto m = hosts; m; m &= m - 1) {
        const auto g = static_cast<unsigned>(c.guest[std::countr_zero(m)]);
        if (!observed(g, vec)) return;   // already a free victim
        candidates |= 1u << g;
    }
    // Displace a farthest-next-use value only. If another host doesn't
    // need reloading, forcing a literal out could just add an instruction.
    candidates &= ~(vec ? cur_->vreads : cur_->reads);
    if (!candidates) return;
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    std::int32_t use = -1;
    for (auto j = index_; j + 1 < n && j < index_ + 16; ++j) {
        const auto& a = plan_.insts[j];
        const auto& b = plan_.insts[j + 1];
        if (a.may_fault || a.conservative_writes || a.flow != Flow::normal || a.fall != j + 1 ||
            a.inline_call || a.inline_ret || b.leader || b.conservative_writes || a.writes_flags ||
            b.flow != Flow::normal || b.inline_call || b.inline_ret ||
            ((vec ? a.vwrites : a.writes) & candidates)) return;
        // Only simple arithmetic in the gap. Do not allow folded
        // addresses, ADD chains or MOVK chains to absorb the use.
        const auto k = a.inst.kind;
        const bool add = is_add_sub(k) && !b.may_fault && b.inst.kind != Kind::add_sub_imm;
        const bool mov = k == Kind::move_wide && b.inst.kind == Kind::move_wide && b.inst.op != 3;
        const auto op = a.inst.word & 0xffe0fc00u;
        const bool simd = a.family >= 0 && (op == 0x4ea08400u || op == 0x6ea08400u || op == 0x6e201c00u);
        if (!add && !mov && !simd && k != Kind::dp3 && k != Kind::extr) return;
        const auto pending = candidates & ~(vec ? b.vreads : b.reads);
        if (!pending) {
            use = j + 1;
            break;
        }
        candidates = pending;
    }
    if (use < 0) return;
    for (auto i = index_ - 1; candidates && i >= 0 && i >= index_ - 24; --i) {
        const auto& p = plan_.insts[i];
        if (p.conservative_writes || p.flow != Flow::normal || p.inline_call || p.inline_ret) break;
        const auto writes = vec ? p.vwrites : p.writes;
        const auto& d = p.inst;
        const auto w = d.word;
        const unsigned g = w & 31u;
        const auto bit = 1u << g;
        if (writes & candidates & bit) {
            const bool address = d.kind == Kind::adr;
            const bool wide = d.kind == Kind::move_wide && d.op == 2 && d.amount < 32;
            const bool zero = (w & 0xffffffe0u) == 0x4f00e400u ||   // MOVI Vd.16B, #0
                              ((w & 0xffe0fc00u) == 0x6e201c00u && ((w >> 16) & 31) == ((w >> 5) & 31));
            if (vec ? zero : (address || wide)) {
                const auto value = static_cast<std::uint64_t>(d.imm);
                remat_ = {use, g, vec, address, wide ? value << d.amount : value};
                drop_entry(c, static_cast<unsigned>(c.host[g]));
                return;
            }
        }
        candidates &= ~writes;
        if (p.leader) break;
    }
}

void RegionEmitter::restore_literal() {
    const auto g = remat_.guest;
    if (remat_.vec) {
        const auto x = alloc_vec_for(g);
        const auto h = x64::id(x);
        if (vex_moves_) a_.vex_rr({0, 1, 0x57, false}, false, h, h, h);
        else a_.pxor(x, x);
        cache_set(vc_, g, h);
        vc_.dirty |= 1u << h;
    } else {
        const auto r = alloc_for(g);
        if (remat_.address) fixup_imm64(r, remat_.value);
        else if (!remat_.value && !is_host(flags_)) a_.xor_(32, r, r);
        else mov_literal(r, remat_.value);
        cache_set(gc_, g, x64::id(r));
        gc_.dirty |= 1u << x64::id(r);
    }
    remat_.use = -1;
    reset_scratch();
}

// One lookahead for all eligible victims of this allocation. Further
// allocations at the same instruction can free more hosts, so only memoize
// the guest registers actually queried. Current reads are scored separately.
void RegionEmitter::batch_next_use(bool vec, std::uint32_t current_reads) {
    auto& known = next_use_known_[vec];
    if (next_use_index_[vec] != index_) {
        next_use_index_[vec] = index_;
        known = 0;
    }
    const auto& cache = vec ? vc_ : gc_;
    const auto candidates = (vec ? free_xmm_ : free_gpr_) & cache.mask;
    std::uint32_t pending = 0;
    for (auto m = candidates; m; m &= m - 1)
        pending |= 1u << cache.guest[std::countr_zero(m)];
    pending &= ~(known | current_reads);
    known |= pending;
    auto& score = next_use_score_[vec];
    for (auto m = pending; m; m &= m - 1) score[std::countr_zero(m)] = 0;
    // At a pure definition only the new value has future users. The old
    // one can still incur a store at a fault, accounted for by evict_cost.
    if (cur_) pending &= ~(vec ? cur_->vwrites : cur_->writes);

    constexpr std::int32_t kLookahead = 64;
    const auto end = static_cast<std::int32_t>(plan_.uses.size());
    const auto carry = pending & loop_invariants(vec);
    unsigned reload = 2;
    auto j = index_ + 1;
    for (unsigned distance = 1; pending && j < end && distance <= kLookahead; ++distance) {
        const auto& u = plan_.uses[j];
        if (u.bits & kUseOpaque) break;
        if (u.bits & kUseLeader) {
            // A read in a nested loop can cost a reload per iteration.
            reload = alloc_pass_ == 2 && s_.depth[j] > s_.depth[index_] ? 2 : 1;
        }
        const auto reads = vec ? u.vreads : u.reads;
        const auto writes = vec ? u.vwrites : u.writes;
        // A read-modify-write still needs its input. A pure overwrite
        // resolves the candidate with the default score of zero.
        for (auto m = pending & reads; m; m &= m - 1)
            score[std::countr_zero(m)] = (reload << 16) | (255u - distance);
        pending &= ~(reads | writes);
        if (u.bits & kUseStraight) {
            ++j;
        } else {
            const auto& pj = plan_.insts[j];
            if (pj.flow != Flow::jump || pj.taken < 0 || !plan_.optimize) break;
            j = pj.taken;
        }
    }
    // A header preload has a use across the latch even if layout lookahead
    // found a colder read beyond a leader or a write on the exit path.
    // Rank it above a one-shot dirty temporary, below a local read.
    for (auto m = carry; m; m &= m - 1) {
        auto& cost = score[std::countr_zero(m)];
        cost = std::max(cost, (2u << 16) | (255u - kLookahead - 1u));
    }
}

// Loop depth, interrupt checks covered by other headers, and liveness.
void RegionEmitter::compute_tier2() {
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    const auto& insts = plan_.insts;

    if (!plan_.has_back_edges) {
        // Acyclic regions have no loops, loop headers, or pin-lending ranges.
        s_.depth.assign(static_cast<std::size_t>(n), 0);
        s_.no_check.clear();
        s_.lent.clear();
        compute_liveness();
        return;
    }

    // Loop depth: layout ranges [header, last back-edge source] (s_.loop_end).
    s_.depth.assign(static_cast<std::size_t>(n), 0);
    {
        thread_local std::vector<std::int32_t> delta;
        delta.assign(static_cast<std::size_t>(n) + 1, 0);
        for (std::int32_t h = 0; h < n; ++h)
            if (const auto e = s_.loop_end[static_cast<std::size_t>(h)]; e >= 0) {
                ++delta[static_cast<std::size_t>(h)];
                --delta[static_cast<std::size_t>(e) + 1];
            }
        std::int32_t level = 0;
        for (std::int32_t i = 0; i < n; ++i) {
            level += delta[static_cast<std::size_t>(i)];
            s_.depth[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(std::clamp(level, 0, 255));
        }
    }

    // Interrupt checks (Plan::t2_checks): every cycle of the region passes a
    // loop header; a header H needs no check of its own when another header
    // H2 that keeps its check lies on every path from H to each back edge
    // into H (each cycle through H then contains H2). Headers are decided
    // from the last one back, so every H2 a header relies on is already
    // final (it keeps its check for good). In layout order a chain of
    // headers falling into one another (a loop's shared tail, then its
    // dispatch) then keeps only its last check; deciding them first to last
    // locked the second and kept two.
    s_.no_check.assign(static_cast<std::size_t>(n), 0);
    if (plan_.t2_checks && options_.interrupt_checks && !plan_.count_loops) {
        // Decide bounded loops first. A removed inner check cannot cover
        // another (possibly unbounded) cycle through the outer header.
        thread_local std::vector<std::uint8_t> incoming;
        incoming.clear();

        // Provably bounded shift-until-zero single-block loops (e.g. Cycles Sobol
        // `lzcnt; add; ldr; eor; lslv; adds r, r, r; b.ne` — guaranteed <= 64
        // iterations): skip the per-iteration interrupt check; any pending
        // interrupt is serviced immediately on loop exit / next region or header.
        for (std::int32_t h = 0; h < n; ++h) {
            if (!insts[static_cast<std::size_t>(h)].loop_header || s_.no_check[static_cast<std::size_t>(h)]) continue;
            const auto e = s_.loop_end[static_cast<std::size_t>(h)];
            if (e <= h || e - h > 16) continue;
            bool straight = true;
            for (std::int32_t i = h; i < e && straight; ++i) {
                const auto& pi = insts[static_cast<std::size_t>(i)];
                if (pi.flow != Flow::normal || pi.fall != i + 1 || pi.conservative_writes ||
                    (pi.inst.kind == Kind::unknown && pi.family < 0))
                    straight = false;
                if (i > h && (pi.leader || pi.entry)) straight = false;
            }
            if (!straight) continue;
            const auto& pe = insts[static_cast<std::size_t>(e)];
            if (pe.taken != h || pe.fall != e + 1 || pe.leader || pe.entry) continue;
            if (bounded_counter(plan_, h, e, incoming)) {
                s_.no_check[static_cast<std::size_t>(h)] = 1;
                continue;
            }
            unsigned ind = 31;
            bool sf = false;
            int dir = 0;   // +1: monotonic logical left-shift, -1: monotonic logical right-shift
            bool strict = false;
            if (pe.inst.kind == Kind::compare_branch && pe.inst.op == 1 && pe.inst.rd < 31) {
                // CBNZ r, h
                ind = pe.inst.rd;
                sf = pe.inst.sf;
            } else if (pe.inst.kind == Kind::branch_cond && pe.inst.cond == 1) {
                // B.NE h: last flag writer in [h..e-1] must be ADDS r, r, r (r <<= 1, Z=(r==0)).
                std::int32_t fw = -1;
                for (std::int32_t i = e - 1; i >= h; --i) {
                    if (insts[static_cast<std::size_t>(i)].writes_flags) {
                        fw = i;
                        break;
                    }
                }
                if (fw < h) continue;
                const auto& f = insts[static_cast<std::size_t>(fw)].inst;
                if (f.kind != Kind::add_sub_shift || f.op != 0 || !f.s || f.shift != 0 || f.amount != 0 ||
                    f.rd >= 31 || f.rn != f.rd || f.rm != f.rd)
                    continue;
                ind = f.rd;
                sf = f.sf;
                dir = 1;
                strict = true;
            } else {
                continue;
            }
            const auto bit = 1u << ind;
            bool ok = true;
            for (std::int32_t i = h; i < e && ok; ++i) {
                const auto& pi = insts[static_cast<std::size_t>(i)];
                if ((pi.writes & bit) == 0) continue;
                const auto& d = pi.inst;
                if (d.rd != ind || d.sf != sf) { ok = false; break; }
                int op_dir = 0;
                bool op_strict = false;
                if (d.kind == Kind::add_sub_shift && d.op == 0 && d.shift == 0 && d.amount == 0 &&
                    d.rn == ind && d.rm == ind) {
                    op_dir = 1;   // ADD/ADDS r, r, r => r <<= 1
                    op_strict = true;
                } else if (d.kind == Kind::dp2 && d.rn == ind && (d.op == dp2_lslv || d.op == dp2_lsrv)) {
                    op_dir = d.op == dp2_lslv ? 1 : -1;   // LSLV / LSRV r, r, shift
                } else if (d.kind == Kind::bitfield && d.op == 2 && d.rn == ind) {
                    const unsigned width = sf ? 64u : 32u;
                    if (d.imms == width - 1 && d.amount > 0 && d.amount < width) {
                        op_dir = -1;   // LSR r, r, #k (k >= 1)
                        op_strict = true;
                    } else if (d.amount > 0 && d.amount < width && d.imms + 1 == d.amount) {
                        op_dir = 1;    // LSL r, r, #k (k >= 1)
                        op_strict = true;
                    } else {
                        ok = false;
                    }
                } else {
                    ok = false;
                }
                if (!ok) break;
                if (dir == 0) dir = op_dir;
                else if (dir != op_dir) ok = false;
                strict |= op_strict;
            }
            if (ok && dir != 0 && strict) s_.no_check[static_cast<std::size_t>(h)] = 1;
        }

        thread_local std::vector<std::uint32_t> seen;
        thread_local std::vector<std::int32_t> stack;
        seen.assign(static_cast<std::size_t>(n), 0);
        stack.clear();
        std::uint32_t stamp = 0;
        unsigned budget = 4u << 20;   // bounds the analysis on huge regions (successor visits)
        for (std::int32_t h = n - 1; h >= 0 && budget != 0; --h) {
            if (!insts[static_cast<std::size_t>(h)].loop_header || s_.no_check[static_cast<std::size_t>(h)]) continue;
            const auto end = s_.loop_end[static_cast<std::size_t>(h)];
            for (std::int32_t h2 = h + 1; h2 <= end && budget != 0; ++h2) {
                const auto& p2 = insts[static_cast<std::size_t>(h2)];
                if (!p2.loop_header || s_.no_check[static_cast<std::size_t>(h2)]) continue;
                // Does a path from h reach a back-edge source of h without passing h2?
                ++stamp;
                bool escapes = false;
                stack.clear();
                stack.push_back(h);
                seen[static_cast<std::size_t>(h)] = stamp;
                while (!stack.empty() && !escapes && budget != 0) {
                    const auto i = stack.back();
                    stack.pop_back();
                    plan_.for_each_successor(i, [&](std::int32_t s) {
                        if (budget == 0) return;
                        --budget;
                        if (s == h && i >= h) escapes = true;   // a back edge into h reached without h2
                        if (s == h2 || seen[static_cast<std::size_t>(s)] == stamp) return;
                        seen[static_cast<std::size_t>(s)] = stamp;
                        stack.push_back(s);
                    });
                }
                if (escapes || budget == 0) continue;
                s_.no_check[static_cast<std::size_t>(h)] = 1;
                break;
            }
        }
        if (budget == 0) std::fill(s_.no_check.begin(), s_.no_check.end(), std::uint8_t{0});
    }

    // Pin lending (see "pin lending" below): innermost loops first, ranges
    // that do not overlap; no switch dispatch in the region (its multiway
    // edges have no stubs to lend or return pins).
    if (!plan_.t2_lend || !fault_maps_ || !fault_flush_ || !plan_.tables.empty() || (plan_.pinned | plan_.vpinned) == 0) {
        s_.lent.clear();
    } else {
        s_.lent.assign(static_cast<std::size_t>(n), 0);
        struct Loop {
            std::int32_t h, e;
        };
        thread_local std::vector<Loop> loops;
        loops.clear();
        for (std::int32_t h = 0; h < n; ++h)
            if (const auto e = s_.loop_end[static_cast<std::size_t>(h)]; e >= 0) loops.push_back({h, e});
        std::stable_sort(loops.begin(), loops.end(), [](const Loop& a, const Loop& b) { return a.e - a.h < b.e - b.h; });
        thread_local std::vector<std::uint8_t> chosen;
        chosen.assign(static_cast<std::size_t>(n), 0);
        const auto free_g = static_cast<unsigned>(std::popcount(kCacheGprs & ~plan_.pin_hosts));
        const auto free_v = static_cast<unsigned>(std::popcount(0xffffu & ~plan_.vpin_hosts));
        for (const auto& l : loops) {
            bool skip = false, leaf = true;
            std::uint32_t ref = 0, vref = 0;
            for (std::int32_t i = l.h; i <= l.e && !skip; ++i) {
                const auto& pi = insts[static_cast<std::size_t>(i)];
                skip = chosen[static_cast<std::size_t>(i)] || pi.conservative_writes || pi.inline_call || pi.inline_ret ||
                       (pi.flow != Flow::normal && pi.flow != Flow::jump && pi.flow != Flow::cond);
                // Family code can call helpers. Reserve GPR pins throughout
                // any range that can fault or leave the simple integer fast path.
                if (pi.may_fault || pi.inst.kind == Kind::unknown) leaf = false;
                ref |= pi.reads | pi.writes;
                vref |= pi.vreads | pi.vwrites;
            }
            // No loop may cross the range's boundary (each iteration of it would
            // lend and return the pins): every other loop overlapping it lies
            // inside it or contains it.
            for (const auto& o : loops)
                if (o.h <= l.e && o.e >= l.h && !(o.h >= l.h && o.e <= l.e) && !(o.h <= l.h && o.e >= l.e)) skip = true;
            if (skip) continue;
            // Pay an entry store/exit reload only for the actual shortfall.
            // Reserve one GPR for temporaries. SP is never available to lend.
            const auto borrow = [](std::uint32_t unused, unsigned demand, unsigned capacity) {
                std::uint32_t mask = 0;
                for (; unused && demand > capacity; --demand) {
                    mask |= unused & (0u - unused);
                    unused &= unused - 1;
                }
                return mask;
            };
            const auto unused = leaf ? plan_.pinned & ~ref & ~(1u << 31) : 0u;
            const auto lend = pack(borrow(unused, std::popcount(ref & ~plan_.pinned) + 1u, free_g),
                                   borrow(plan_.vpinned & ~vref, std::popcount(vref & ~plan_.vpinned), free_v));
            // Diagnostics: TRANSMUTE_FX_TRACE_LEND=1 prints each loop's decision.
            static const bool trace = std::getenv("TRANSMUTE_FX_TRACE_LEND") != nullptr;
            if (trace)
                std::fprintf(stderr, "lend %llx..%llx: refs %08x/%08x pinned %08x/%08x free %u/%u -> %016llx\n",
                             static_cast<unsigned long long>(insts[static_cast<std::size_t>(l.h)].pc),
                             static_cast<unsigned long long>(insts[static_cast<std::size_t>(l.e)].pc), ref, vref, plan_.pinned,
                             plan_.vpinned, free_g, free_v, static_cast<unsigned long long>(lend));
            if (lend == 0) continue;
            for (std::int32_t i = l.h; i <= l.e; ++i) {
                chosen[static_cast<std::size_t>(i)] = 1;
                s_.lent[static_cast<std::size_t>(i)] = lend;
            }
        }
    }

    compute_liveness();
}

// A folded access reports the producer's PC. Preserve the pre-producer
// state both when evicting dirty registers and when skipping entry loads.
bool RegionEmitter::may_fold_fault(std::int32_t i) const {
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    const auto* insts = plan_.insts.data();
    if (i + 1 >= n || insts[i + 1].leader) return false;
    const auto& d = insts[i].inst;
    const auto& next = insts[i + 1];
    if (is_add_sub(d.kind) || (d.kind == Kind::dp3 && (d.op == dp3_smaddl || d.op == dp3_umaddl)))
        return next.may_fault;
    if (d.kind == Kind::bitfield || d.kind == Kind::adr)
        return next.may_fault || (next.inst.kind == Kind::add_sub_imm && i + 2 < n &&
                                  !insts[i + 2].leader && insts[i + 2].may_fault);
    if (d.kind != Kind::move_wide || d.op == 3) return false;
    auto k = i + 1;
    while (k < n && k <= i + 3 && !insts[k].leader && insts[k].inst.kind == Kind::move_wide &&
           insts[k].inst.op == 3 && insts[k].inst.rd == d.rd)
        ++k;
    return k < n && !insts[k].leader && insts[k].may_fault;
}

void RegionEmitter::compute_liveness() {
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    const auto* insts = plan_.insts.data();
    // Liveness (backward, to a fixed point).
    if (!dead_on_ && !plan_.t2_alloc) {
        s_.olive_in.assign(static_cast<std::size_t>(n), 0);
        s_.olive_out.assign(static_cast<std::size_t>(n), 0);
        s_.rlive_in.assign(static_cast<std::size_t>(n), 0);
        return;
    }
    const bool back_edges = plan_.has_back_edges;
    if (back_edges) {
        s_.olive_in.assign(static_cast<std::size_t>(n), 0);
        s_.olive_out.assign(static_cast<std::size_t>(n), 0);
        s_.rlive_in.assign(static_cast<std::size_t>(n), 0);
    } else {
        // Acyclic: every edge i -> s has s > i, so each entry is written once
        // before any predecessor reads it (no zero-fill needed).
        s_.olive_in.resize(static_cast<std::size_t>(n));
        s_.olive_out.resize(static_cast<std::size_t>(n));
        s_.rlive_in.resize(static_cast<std::size_t>(n));
    }
    auto* rlive_in = s_.rlive_in.data();
    auto* olive_in = s_.olive_in.data();
    auto* olive_out = s_.olive_out.data();
    const auto* no_check = s_.no_check.empty() ? nullptr : s_.no_check.data();
    const auto compute_obs = [&](std::int32_t i, const PlanInst& pi) -> bool {
        // Observation points: a fault (the state before the instruction),
        // unknown family usage, an interrupt check at the block start,
        // or a producer folded into an adjacent faulting access.
        if (pi.may_fault || pi.conservative_writes || pi.flow == Flow::interpret ||
            (pi.family < 0 && (pi.try_family || pi.inst.kind == Kind::unknown)) ||
            (pi.loop_header && options_.interrupt_checks && (!no_check || !no_check[i])))
            return true;
        return may_fold_fault(i);
    };
    if (!back_edges) {
        for (std::int32_t i = n - 1; i >= 0; --i) {
            const auto& pi = insts[i];
            std::uint64_t rout = kAll, oout = kAll;
            if (pi.flow == Flow::normal) {
                if (pi.fall >= 0) {
                    rout = rlive_in[pi.fall];
                    oout = olive_in[pi.fall];
                }
            } else if (pi.flow == Flow::jump) {
                if (pi.taken >= 0) {
                    rout = rlive_in[pi.taken];
                    oout = olive_in[pi.taken];
                }
            } else if (pi.flow == Flow::cond) {
                if (pi.taken >= 0 && pi.fall >= 0) {
                    rout = rlive_in[pi.fall] | rlive_in[pi.taken];
                    oout = olive_in[pi.fall] | olive_in[pi.taken];
                }
            }
            const auto reads = pack(pi.reads, pi.vreads);
            const auto writes = pack(pi.writes, pi.vwrites);
            rlive_in[i] = reads | (rout & ~writes);
            olive_out[i] = oout;
            olive_in[i] = compute_obs(i, pi) ? kAll : reads | (oout & ~writes);
        }
        return;
    }
    s_.obs_flags.resize(static_cast<std::size_t>(n));
    auto* obs_flags = s_.obs_flags.data();
    for (std::int32_t pass_start = n - 1, pass = 0;; ++pass) {
        bool back_changed = false;
        for (std::int32_t i = pass_start; i >= 0; --i) {
            const auto& pi = insts[i];
            std::uint64_t rout = kAll, oout = kAll;
            if (pi.flow == Flow::normal) {
                if (pi.fall >= 0) {
                    rout = rlive_in[pi.fall];
                    oout = olive_in[pi.fall];
                }
            } else if (pi.flow == Flow::jump) {
                if (pi.taken >= 0) {
                    rout = rlive_in[pi.taken];
                    oout = olive_in[pi.taken];
                }
            } else if (pi.flow == Flow::cond) {
                if (pi.taken >= 0 && pi.fall >= 0) {
                    rout = rlive_in[pi.fall] | rlive_in[pi.taken];
                    oout = olive_in[pi.fall] | olive_in[pi.taken];
                }
            }
            const auto reads = pack(pi.reads, pi.vreads);
            const auto writes = pack(pi.writes, pi.vwrites);
            const auto rin = reads | (rout & ~writes);
            bool obs;
            if (pass == 0) {
                obs = compute_obs(i, pi);
                obs_flags[i] = obs ? 1 : 0;
            } else {
                obs = obs_flags[i] != 0;
            }
            const auto oin = obs ? kAll : reads | (oout & ~writes);
            auto& ri = rlive_in[i];
            auto& oi = olive_in[i];
            auto& oo = olive_out[i];
            if (rin != ri || oin != oi || oout != oo) {
                if (pi.back_target && (rin != ri || oin != oi)) back_changed = true;
                ri = rin;
                oi = oin;
                oo = oout;
            }
        }
        if (!back_changed) break;
        if (pass == 0) pass_start = plan_.max_back_source;
    }
}

// ---- pin lending -------------------------------------------------------------------
// Pins are region-wide; inside a loop that never uses a pinned register
// (reads or writes it), that pin's host serves the register cache instead
// (Plan::t2_lend): the value goes to the context on every edge into the loop
// and comes back into its host on every edge out of it (and before exits:
// convention registers like evicted ones). Fault maps name lent registers as
// in the context. Loops are chosen innermost first, without overlapping
// ranges, where the loop references more unpinned registers of that class
// than the cache has hosts.

void RegionEmitter::set_lent(std::uint64_t lent) {
    lent_ = lent;
    lent_hosts_ = lent_vhosts_ = 0;
    for (auto m = lent; m; m &= m - 1) {
        const auto b = static_cast<unsigned>(std::countr_zero(m));
        if (b < 32) lent_hosts_ |= 1u << static_cast<unsigned>(plan_.pin_host[b]);
        else lent_vhosts_ |= 1u << static_cast<unsigned>(plan_.vpin_host[b - 32]);
    }
}

std::uint64_t RegionEmitter::cache_hosts_at(std::int32_t index) const {
    std::uint32_t gpr = kCacheGprs & ~plan_.pin_hosts;
    std::uint32_t vec = 0xffffu & ~plan_.vpin_hosts;
    for (auto m = lent_at(index); m; m &= m - 1) {
        const auto b = static_cast<unsigned>(std::countr_zero(m));
        if (b < 32) gpr |= 1u << static_cast<unsigned>(plan_.pin_host[b]);
        else vec |= 1u << static_cast<unsigned>(plan_.vpin_host[b - 32]);
    }
    return gpr | (static_cast<std::uint64_t>(vec) << 32);
}

void RegionEmitter::restrict_hosts(RegCache& c, std::uint32_t hosts) {
    for (auto m = c.mask & ~hosts; m; m &= m - 1) drop_entry(c, static_cast<unsigned>(std::countr_zero(m)));
}

void RegionEmitter::lend_enter(std::uint64_t from, std::uint64_t to) {
    for (auto m = to & ~from; m; m &= m - 1) {
        const auto b = static_cast<unsigned>(std::countr_zero(m));
        if (b < 32) a_.mov(64, gmem(b), x64::gp(static_cast<unsigned>(plan_.pin_host[b])));
        else vmove(x64::ptr(x64::Gp::r15, v_disp(b - 32)), x64::xmm(static_cast<unsigned>(plan_.vpin_host[b - 32])));
    }
}

void RegionEmitter::lend_leave(std::uint64_t from, std::uint64_t to) {
    for (auto m = from & ~to; m; m &= m - 1) {
        const auto b = static_cast<unsigned>(std::countr_zero(m));
        if (b < 32) a_.mov(64, x64::gp(static_cast<unsigned>(plan_.pin_host[b])), gmem(b));
        else vmove(x64::xmm(static_cast<unsigned>(plan_.vpin_host[b - 32])), x64::ptr(x64::Gp::r15, v_disp(b - 32)));
    }
}

bool RegionEmitter::observed(unsigned g, bool vec) const {
    if (!dead_on_ || !cur_) return true;
    const auto mask = in_instruction_ ? s_.olive_in[static_cast<std::size_t>(index_)]
                                      : s_.olive_out[static_cast<std::size_t>(after_last_)];
    return ((mask >> (g + (vec ? 32u : 0u))) & 1u) != 0;
}

std::uint64_t RegionEmitter::dead_at(std::int32_t target) const {
    if (!dead_on_ || target < 0) return 0;
    return ~s_.olive_in[static_cast<std::size_t>(target)];
}

// Pass 1: the cache as it reaches each internal successor of `from` that
// starts a block (only `only`, if given), before any store or reconcile.
void RegionEmitter::record_edges(std::int32_t from, std::int32_t only) {
    if (alloc_pass_ != 1 || alias_count_ != 0 || galias_count_ != 0) return;
    std::int32_t snap = -1;
    const auto add = [&](std::int32_t to) {
        if (to < 0 || !plan_.insts[static_cast<std::size_t>(to)].leader || (only >= 0 && to != only)) return;
        if (snap < 0) snap = push_snap();
        s_.edge_recs.push_back({from, to, snap});
    };
    if (only >= 0) add(only);
    else plan_.for_each_successor(from, add);
}

// Between the passes: the entry state of every block that pass 1 could not
// take from a single predecessor laid out before it (merge points, loop
// headers, blocks only reached by back edges). Weight by 8^loop depth of
// the source. Price register moves separately from stores and reloads:
// disagreements about placement shouldn't force a spill on every arm.
void RegionEmitter::build_presets() {
    const auto n = static_cast<std::int32_t>(plan_.insts.size());
    auto& recs = s_.edge_recs;
    s_.preset_of.assign(static_cast<std::size_t>(n), -1);
    s_.presets.clear();
    if (dispatch_.loop_hoist) s_.invariants.assign(static_cast<std::size_t>(n), 0);
    std::stable_sort(recs.begin(), recs.end(), [](const Scratch::EdgeRec& a, const Scratch::EdgeRec& b) { return a.to < b.to; });
    const auto weight = [&](std::int32_t from) -> std::uint32_t {
        return 1u << (3u * std::min<unsigned>(s_.depth[static_cast<std::size_t>(from)], 6u));
    };
    const auto place = [](RegCache& c, unsigned g, unsigned h) {
        c.host[g] = static_cast<std::int8_t>(h);
        c.guest[h] = static_cast<std::int8_t>(g);
        c.used[h] = 0;
        c.mask |= 1u << h;
    };
    std::int64_t same[32][16];
    for (std::size_t a = 0; a < recs.size();) {
        std::size_t b = a;
        while (b < recs.size() && recs[b].to == recs[a].to) ++b;
        const auto t = recs[a].to;
        const auto& pt = plan_.insts[static_cast<std::size_t>(t)];
        const bool in_loop_merge = !pt.loop_header && !pt.entry && pt.preds > 1 && pt.first_pred < t &&
                                   s_.loop_of[static_cast<std::size_t>(t)] >= 0;
        // A purely forward join can choose from the actual incoming
        // caches in pass 2. First-pass placements there go stale as soon
        // as a header preload changes which scratch hosts are available.
        const bool need = pt.loop_header || pt.first_pred >= t ||
                          (in_loop_merge && (pt.back_target || !plan_.merge_moves || !merge_dirty_));
        if (need) {
            std::int64_t total = 0;
            for (auto k = a; k < b; ++k) total += weight(recs[k].from);
            CacheSnapshot e{};
            reset_cache(e.gpr);
            reset_cache(e.vec);
            for (const bool vec : {false, true}) {
                std::memset(same, 0, sizeof same);
                std::int64_t present[32]{}, dirty[32]{};
                std::uint32_t occupied = 0, incoming = 0;
                for (auto k = a; k < b; ++k) {
                    const auto& snap = s_.cache_snaps[static_cast<std::size_t>(recs[k].snap)];
                    const auto& c = vec ? snap.vec : snap.gpr;
                    const auto w = weight(recs[k].from);
                    occupied |= c.mask;
                    for (auto m = c.mask; m; m &= m - 1) {
                        const auto h = static_cast<unsigned>(std::countr_zero(m));
                        const auto g = static_cast<unsigned>(c.guest[h]);
                        incoming |= 1u << g;
                        same[g][h] += w;
                        present[g] += w;
                        if ((c.dirty >> h) & 1u) dirty[g] += w;
                    }
                }
                const unsigned shift = vec ? 32u : 0u;
                const auto rlive_all = static_cast<std::uint32_t>(s_.rlive_in[static_cast<std::size_t>(t)] >> shift);
                const auto olive_all = static_cast<std::uint32_t>(s_.olive_in[static_cast<std::size_t>(t)] >> shift);
                // The first block may consist of just a bounds check. Scan
                // through internal branches, but don't count a nested loop's
                // reads against this one's budget. Layout order ranks demand
                // only: liveness and edge reconciliation still follow the CFG.
                const auto loop = s_.loop_of[static_cast<std::size_t>(t)];
                const auto end = loop >= 0 ? s_.loop_end[static_cast<std::size_t>(loop)] + 1 : n;
                const bool scan_loop = pt.loop_header && dispatch_.loop_hoist;
                const auto limit = std::min(end, t + (scan_loop ? 512 : loop >= 0 ? 192 : 32));
                std::int32_t first_read[32];
                std::fill(std::begin(first_read), std::end(first_read), 1 << 20);
                std::uint32_t wr = 0, seen = 0, loaded = 0, fixed = 0, early = 0;
                bool prefix = scan_loop && !pt.entry;
                auto j = t;
                for (; j < limit; ++j) {
                    const auto& pj = plan_.insts[static_cast<std::size_t>(j)];
                    if (pj.conservative_writes || pj.inline_call ||
                        (pj.flow != Flow::normal && pj.flow != Flow::cond && pj.flow != Flow::jump)) break;
                    if (loop < 0 && j != t && pj.leader) break;
                    if (pt.loop_header) {
                        fixed |= s_.scratch_use[j].fixed;
                        if (pj.inline_ret || pj.entry || lent_at(j) != lent_at(t)) fixed = ~0u;
                    }
                    if (s_.loop_of[static_cast<std::size_t>(j)] == loop) {
                        const auto reads = (vec ? pj.vreads : pj.reads) & ~wr;
                        for (auto m = reads & ~seen; m; m &= m - 1) first_read[std::countr_zero(m)] = j - t;
                        seen |= reads;
                        if (prefix) early |= reads;
                        if (scan_loop) loaded |= static_cast<std::uint32_t>(s_.scratch_use[j].loads >> shift);
                    }
                    if (pj.taken >= 0 && pj.taken <= j) prefix = false;
                    wr |= vec ? pj.vwrites : pj.writes;
                    if (loop < 0 && pj.flow != Flow::normal) break;
                }
                const auto demand = rlive_all & seen;
                const auto pins = vec ? plan_.vpinned : plan_.pinned;
                // Require a complete scan: even a write or helper after
                // the first latch rules out hoisting.
                const auto invariant = scan_loop && j == end && fixed != ~0u
                    ? demand & ~wr & ~pins & (vec ? ~0u : 0x7fffffffu) : 0u;
                const auto hoist = invariant & loaded;
                // A folded operand may be absent from every snapshot. For
                // those speculative preloads keep the unused-host rule.
                const auto seed = invariant & ~incoming;
                auto hosts = static_cast<std::uint32_t>(cache_hosts_at(t) >> shift);
                const auto cap = std::max(1, std::popcount(hosts) - (in_loop_merge ? 1 : 2));
                if (!vec && pt.flags_live_in) hosts &= ~1u;   // edge materialization clobbers RAX
                auto& out = vec ? e.vec : e.gpr;
                const auto live = demand | (in_loop_merge ? olive_all : 0u);
                auto candidates = ((live & incoming) | seed) & ~pins;
                // Don't crowd out the short cycle for a clean value used
                // only on the long path after its back edge.
                if (std::popcount(hoist & early) >= cap)
                    candidates &= ~(invariant & ~early);
                // The first pass did not have the header preloads. A merge
                // selected from its snapshots alone can discard them on
                // both arms of a diamond, forcing a reload at the latch.
                // Keep the header placement through same-loop joins.
                if (in_loop_merge && dispatch_.loop_hoist && s_.preset_of[loop] >= 0 && lent_at(t) == lent_at(loop)) {
                    const auto& header = s_.presets[s_.preset_of[loop]];
                    const auto& c = vec ? header.vec : header.gpr;
                    const auto keep = static_cast<std::uint32_t>(s_.invariants[loop] >> shift);
                    for (auto m = c.mask & hosts; m && std::popcount(out.mask) < cap; m &= m - 1) {
                        const auto h = static_cast<unsigned>(std::countr_zero(m));
                        const auto g = static_cast<unsigned>(c.guest[h]);
                        const auto bit = 1u << g;
                        const bool dirty_input = (c.dirty & (1u << h)) && (demand & bit);
                        if (!(keep & bit) && !dirty_input) continue;
                        place(out, g, h);
                        out.dirty |= c.dirty & (1u << h);
                        hosts &= ~(1u << h);
                        candidates &= ~bit;
                    }
                }
                std::uint32_t carried = 0;
                // Greedy bounded matching, at most 16 rounds. A host claimed
                // by another guest only loses its placement bonus: the next
                // round can still choose a different, profitable host.
                while (hosts && candidates && std::popcount(out.mask) < cap) {
                    std::int64_t best = 0;
                    unsigned g = 32, h = 16;
                    for (auto m = candidates; m; m &= m - 1) {
                        const auto x = static_cast<unsigned>(std::countr_zero(m));
                        const auto bit = 1u << x;
                        // Leave the last slot for a temporary if pass 1
                        // folded this operand and never loaded a register.
                        // Otherwise a latch can reload a value that the
                        // next iteration still reads directly from memory.
                        if ((seed & ~hoist & bit) && std::popcount(out.mask) + 1 >= cap) continue;
                        const auto available = (seed & bit) ? hosts & ~occupied & (vec ? ~0u : ~fixed) : hosts;
                        if (!available) continue;
                        const bool read = (demand & bit) != 0;
                        const bool store = dirty[x] && 2 * dirty[x] >= present[x];
                        // Reload = 3, store = 2, move = 1. Charge one more
                        // for speculative loads on paths missing this value.
                        const auto missing = total - present[x];
                        const auto gain = (read ? 3 * total : 0) + (store ? 2 * dirty[x] : 0) -
                                          4 * missing - present[x];
                        for (auto hm = available; hm; hm &= hm - 1) {
                            const auto y = static_cast<unsigned>(std::countr_zero(hm));
                            auto value = gain + same[x][y];
                            // Lowest priority: speculative preloads and free
                            // carry-through of a value used beyond this scan.
                            if (seed & bit) value = 1;
                            else if (!read && !store && same[x][y] == total && (rlive_all & bit)) value = 1;
                            if (value > best || (value == best && g < 32 && first_read[x] < first_read[g])) {
                                best = value;
                                g = x;
                                h = y;
                            }
                        }
                    }
                    if (g == 32) break;
                    candidates &= ~(1u << g);
                    hosts &= ~(1u << h);
                    place(out, g, h);
                    if (dirty[g] && 2 * dirty[g] >= present[g]) out.dirty |= 1u << h;
                    else if ((hoist & (1u << g)) && (vec || !(fixed & (1u << h)))) carried |= 1u << g;
                }
                // A short back edge can have much less weight than a sibling
                // loop's edges. Give missing invariants the unused header
                // hosts, even if pass 1 held unrelated temporaries there.
                if (!hoist) continue;
                auto extra = hoist & candidates;
                const auto& li = loop_info(t);
                const auto* count = vec ? li.vweight : li.weight;
                // Leave two working registers. One can be the dirty GPR
                // we already carry, which is reusable after its last read.
                const auto capacity = cap + (!vec && out.dirty ? 1 : 0);
                if (!vec) hosts &= ~fixed;
                while (hosts && extra && std::popcount(out.mask) < capacity) {
                    const auto pool = (extra & early) ? extra & early : extra;
                    auto g = std::countr_zero(pool);
                    for (auto m = pool; m; m &= m - 1) {
                        const auto x = std::countr_zero(m);
                        if (count[x] > count[g] || (count[x] == count[g] && first_read[x] < first_read[g])) g = x;
                    }
                    auto h = std::countr_zero(hosts);
                    for (auto m = hosts; m; m &= m - 1) {
                        const auto y = std::countr_zero(m);
                        if (same[g][y] > same[g][h]) h = y;
                    }
                    extra &= ~(1u << g);
                    carried |= 1u << g;
                    hosts &= ~(1u << h);
                    place(out, g, h);
                }
                s_.invariants[t] |= static_cast<std::uint64_t>(carried) << shift;
                // A short latch may jump to a one-instruction header that
                // falls straight through to this one. Preserve the same
                // placements there, or that hot edge would reload them.
                if (carried && t > 0 && s_.preset_of[t - 1] >= 0) {
                    const auto& prev = plan_.insts[t - 1];
                    if (!prev.loop_header || prev.entry || prev.flow != Flow::normal || prev.fall != t ||
                        prev.loop_end >= end || prev.conservative_writes || prev.inline_call || prev.inline_ret ||
                        s_.scratch_use[t - 1].fixed == ~0u || lent_at(t - 1) != lent_at(t)) continue;
                    auto& p = s_.presets[s_.preset_of[t - 1]];
                    auto& c = vec ? p.vec : p.gpr;
                    const auto fixed_prev = vec ? 0u : (s_.scratch_use[t - 1].fixed | (prev.flags_live_in ? 1u : 0u));
                    for (auto m = carried & ~(vec ? prev.vwrites : prev.writes); m; m &= m - 1) {
                        if (std::popcount(c.mask) >= cap) break;
                        const auto g = std::countr_zero(m);
                        const auto h = out.host[g];
                        if (c.host[g] >= 0 || ((c.mask | fixed_prev) & (1u << h))) continue;
                        place(c, g, h);
                        s_.invariants[t - 1] |= 1ull << (g + shift);
                    }
                }
            }
            if (in_loop_merge && e.gpr.mask == 0 && e.vec.mask == 0) {
                a = b;
                continue;
            }
            // Diagnostics: TRANSMUTE_FX_TRACE_PRESETS=1 prints every chosen entry state.
            static const bool trace = std::getenv("TRANSMUTE_FX_TRACE_PRESETS") != nullptr;
            if (trace) {
                std::fprintf(stderr, "preset %llx (%u edges, total %lld):", static_cast<unsigned long long>(pt.pc),
                             static_cast<unsigned>(b - a), static_cast<long long>(total));
                for (unsigned h = 0; h < 16; ++h)
                    if ((e.gpr.mask >> h) & 1u) std::fprintf(stderr, " x%d@%u%s", e.gpr.guest[h], h, ((e.gpr.dirty >> h) & 1u) ? "*" : "");
                for (unsigned h = 0; h < 16; ++h)
                    if ((e.vec.mask >> h) & 1u) std::fprintf(stderr, " v%d@%u%s", e.vec.guest[h], h, ((e.vec.dirty >> h) & 1u) ? "*" : "");
                for (auto k = a; k < b; ++k) {
                    const auto& snap = s_.cache_snaps[static_cast<std::size_t>(recs[k].snap)];
                    std::fprintf(stderr, " | from %llx w%u:", static_cast<unsigned long long>(plan_.insts[static_cast<std::size_t>(recs[k].from)].pc),
                                 weight(recs[k].from));
                    for (unsigned h = 0; h < 16; ++h)
                        if ((snap.gpr.mask >> h) & 1u) std::fprintf(stderr, " x%d@%u", snap.gpr.guest[h], h);
                }
                std::fputc('\n', stderr);
            }
            s_.preset_of[static_cast<std::size_t>(t)] = static_cast<std::int32_t>(s_.presets.size());
            s_.presets.push_back(e);
        }
        a = b;
    }
}

} // namespace transmute::fx::core

namespace transmute::fx::core {

// ---- Whole-function switch edges ----------------------------------------------------------
std::size_t RegionEmitter::save_switch_state() {
    // Cache-owned copies must be resolved before taking the snapshot.
    // A pin, unlike a scratch register, survives the dispatch untouched.
    for (unsigned h = 0; h < 16; ++h)
        if (galias_of_[h] && !(plan_.pin_hosts & (1u << h))) galias_drop_host(h);
    auto& ss = switch_states_.emplace_back();
    ss.dirty = galias_dirty_;
    std::copy_n(galias_host_, 32, ss.host);
    std::fill_n(galias_host_, 32, static_cast<std::int8_t>(-1));
    std::fill_n(galias_of_, 16, 0u);
    galias_count_ = galias_dirty_ = 0;
    ss.snap = push_snap();
    return switch_states_.size() - 1;
}

x64::Label RegionEmitter::switch_case_label(std::int32_t target, std::size_t state) {
    const auto& ss = switch_states_[state];
    const auto& handler = plan_.insts[target];
    if (ss.dirty && target > index_ && handler.switch_prefix) {
        if (switch_edge_at_.empty()) switch_edge_at_.assign(plan_.insts.size(), -1);
        if (switch_edge_at_[target] < 0) {
            switch_edge_at_[target] = static_cast<std::int32_t>(switch_edges_.size());
            switch_edges_.push_back({a_.new_label(), a_.new_label(), target, state});
            return switch_edges_.back().internal;
        }
    }
    // Secondary entries load the same scratch layout from context.
    // Other predecessors reconcile into it just like any preset.
    if (target > index_ && s_.cache_slot[target] < 0 && !handler.loop_header)
        s_.cache_slot[target] = ss.snap;
    const auto dst = multiway_label(target);
    if (!ss.dirty) return dst;
    // Backward targets, checked headers and other dispatches to an already
    // specialized handler use its ordinary path.
    const auto label = a_.new_label();
    defer_cold([this, label, dst, state]() {
        a_.bind(label);
        spill_switch_aliases(switch_states_[state]);
        a_.jmp(dst);
    });
    return label;
}

void RegionEmitter::spill_switch_aliases(const SwitchState& state) {
    for (auto m = state.dirty; m; m &= m - 1) {
        const auto g = static_cast<unsigned>(std::countr_zero(m));
        a_.mov(64, gmem(g), x64::gp(state.host[g]));
    }
}

// With only one internal predecessor, the independent prefix can live in
// the secondary entry stub itself. Entry zero always keeps its prologue.
bool RegionEmitter::switch_only_entry(std::int32_t index) const {
    const auto& pi = plan_.insts[index];
    return pi.entry_slot > 0 && pi.preds == 1 && !switch_edge_at_.empty() && switch_edge_at_[index] >= 0;
}

// Only the checked table edge enters the inline prefix with copies of
// pins still aliased. Other incoming edges go to the ordinary version.
void RegionEmitter::start_switch_prefix(std::int32_t index) {
    const auto& edge = switch_edges_[switch_edge_at_[index]];
    const auto& state = switch_states_[edge.state];
    if (!switch_only_entry(index)) a_.jmp(edge.ordinary);
    a_.bind(edge.internal);
    gc_ = s_.cache_snaps[state.snap].gpr;
    vc_ = s_.cache_snaps[state.snap].vec;
    last_dm_valid_ = false;
    for (auto m = state.dirty; m; m &= m - 1) {
        const auto g = static_cast<unsigned>(std::countr_zero(m));
        const auto h = state.host[g];
        galias_of_[h] |= 1u << g;
        galias_host_[g] = h;
        ++galias_count_;
    }
    galias_dirty_ = state.dirty;
    switch_end_ = index + plan_.insts[index].switch_prefix;
}

// Cold version of the short integer prefix for independent entry values.
// No flags, control flow, vector operations or helpers (see build_plan).
// Reuse the normal integer lowering, including fault sites, then reconcile
// to the same entry state as the fall-through from the internal prefix.
void RegionEmitter::emit_switch_edges() {
    for (const auto& edge : switch_edges_) {
        const auto target = edge.target;
        const auto join = target + plan_.insts[target].switch_prefix;
        if (switch_only_entry(target)) {
            const auto slot = static_cast<std::size_t>(plan_.insts[target].entry_slot);
            bind_entry(slot);
            normalize_entry_flags(target);
            entry_pins(target);
            load_entry_state(target);
            s_.entry_inline[slot] = 1;
        }
        a_.bind(edge.ordinary);
        const auto& snap = s_.cache_snaps[s_.cache_slot[target]];
        gc_ = snap.gpr;
        vc_ = snap.vec;
        last_dm_valid_ = false;
        clear_lit_base();
        flags_ = FlagsState::ctx;
        for (auto i = target; i < join;) {
            begin_instruction(i);
            const auto consumed = static_cast<std::int32_t>(emit_core(plan_.insts[i]));
            if (consumed < 1 || i + consumed > join)
                throw RetryTranslation{pc_, false, RetryTranslation::Resource::aliases};
            end_instruction();
            i += consumed;
        }
        reconcile(s_.cache_snaps[s_.cache_slot[join]], false, dead_at(join));
        jmp_label(label_of(join));
    }
}

// ---- GPR copy aliases --------------------------------------------------------------------
// MOV Xd, Xn into an unpinned register, Xn in a cache register or pin: no code
// (region_emitter.hpp, "GPR copy aliases").
bool RegionEmitter::emit_gpr_copy(const PlanInst& pi) {
    const auto& d = pi.inst;
    if (d.kind != Kind::logic_shift || d.op != 1 || d.s || d.invert || !d.sf || d.rn != 31 || d.amount != 0)
        return false;
    const unsigned dst = d.rd, src = d.rm;
    if (dst == 31 || src == 31 || dst == src || pinned(dst) || !may_cache() || pi.conservative_writes)
        return false;
    int h = gc_.host[src] >= 0 ? gc_.host[src] : galias_host_[src];
    if (pinned(src)) {
        // Emission-only A/B switch. Use fresh translations for comparisons.
        static const bool enabled = [] {
            const auto* env = std::getenv("TRANSMUTE_FX_CORE");
            std::string_view knobs = env ? env : "";
            while (!knobs.empty()) {
                const auto end = knobs.find(',');
                if (knobs.substr(0, end) == "nopinalias") return false;
                if (end == knobs.npos) break;
                knobs.remove_prefix(end + 1);
            }
            return true;
        }();
        if (!enabled) return false;
        h = plan_.pin_host[src];
    }
    if (h < 0) return false;   // Xn only in its slot: an ordinary copy
    gc_.used[h] = ++cache_clock_;
    if (galias_host_[dst] == h || gc_.host[dst] == h) return true;   // Xd already names that value
    const auto bit = 1u << dst;
    if (const auto old = galias_host_[dst]; old >= 0) {   // Xd's previous value is overwritten
        galias_of_[old] &= ~bit;
        galias_host_[dst] = -1;
        --galias_count_;
        galias_dirty_ &= ~bit;
    }
    if (const auto hd = gc_.host[dst]; hd >= 0) {
        if (const auto heirs = galias_of_[hd]) {
            // An alias of Xd's host takes the entry over (dirty iff it was).
            const auto heir = static_cast<unsigned>(std::countr_zero(heirs));
            const bool dirty = ((galias_dirty_ >> heir) & 1u) != 0;
            galias_of_[hd] &= ~(1u << heir);
            galias_host_[heir] = -1;
            galias_dirty_ &= ~(1u << heir);
            --galias_count_;
            gc_.host[dst] = -1;
            gc_.host[heir] = hd;
            gc_.guest[hd] = static_cast<std::int8_t>(heir);
            ++gc_.gen;   // the fault map changed even if the dirty host mask did not
            if (dirty) gc_.dirty |= 1u << hd;
            else gc_.dirty &= ~(1u << hd);
        } else {
            drop_entry(gc_, static_cast<unsigned>(hd));   // a dirty old value is dead (MOV does not fault)
        }
    }
    galias_host_[dst] = static_cast<std::int8_t>(h);
    galias_of_[h] |= bit;
    galias_dirty_ |= bit;
    ++galias_count_;
    fault_reopen();
    return true;
}

std::uint32_t RegionEmitter::galias_touched() const {
    std::uint32_t m = 0;
    // Pinned owners do not have a gc_.guest entry. A lent host, on the
    // other hand, belongs to its cache entry until the loan ends.
    for (auto pins = plan_.pinned & ~static_cast<std::uint32_t>(lent_); pins; pins &= pins - 1) {
        const auto g = std::countr_zero(pins);
        if (galias_of_[plan_.pin_host[g]]) m |= 1u << g;
    }
    for (unsigned h = 0; h < 16; ++h)
        if (galias_of_[h]) m |= galias_of_[h] | (gc_.guest[h] >= 0 ? 1u << static_cast<unsigned>(gc_.guest[h]) : 0u);
    return m;
}

void RegionEmitter::galias_drop_host(unsigned host) {
    for (auto m = galias_of_[host]; m; m &= m - 1) {
        const auto g = static_cast<unsigned>(std::countr_zero(m));
        if (((galias_dirty_ >> g) & 1u) && observed(g, false)) {
            if (a_.control_flow_count() != cf_mark_)   // the store would run on one path only
                throw RetryTranslation{pc_, false, RetryTranslation::Resource::aliases};
            a_.mov(64, gmem(g), x64::gp(host));
        }
        galias_host_[g] = -1;
        galias_dirty_ &= ~(1u << g);
        --galias_count_;
    }
    galias_of_[host] = 0;
    fault_reopen();
}

// Alias g becomes its host's cache entry (dirty iff it was) and the entry's
// guest an alias of it, so a later resolve keeps g in the register.
void RegionEmitter::galias_promote(unsigned g) {
    const auto h = static_cast<unsigned>(galias_host_[g]);
    const auto owner = static_cast<unsigned>(gc_.guest[h]);
    const bool alias_dirty = ((galias_dirty_ >> g) & 1u) != 0;
    const bool owner_dirty = ((gc_.dirty >> h) & 1u) != 0;
    galias_of_[h] = (galias_of_[h] & ~(1u << g)) | (1u << owner);
    galias_host_[g] = -1;
    galias_host_[owner] = static_cast<std::int8_t>(h);
    galias_dirty_ = (galias_dirty_ & ~(1u << g)) | (owner_dirty ? 1u << owner : 0u);
    gc_.host[owner] = -1;
    gc_.host[g] = static_cast<std::int8_t>(h);
    gc_.guest[h] = static_cast<std::int8_t>(g);
    ++gc_.gen;
    if (alias_dirty) gc_.dirty |= 1u << h;
    else gc_.dirty &= ~(1u << h);
    fault_reopen();
}

// Every alias becomes an entry of its own (a copy into a free cache register,
// as the MOV would have made) or, with no register free, is stored if dirty.
void RegionEmitter::galias_resolve() {
    if (galias_count_ == 0) return;
    if (a_.control_flow_count() != cf_mark_) throw RetryTranslation{pc_, false, RetryTranslation::Resource::aliases};
    // Nothing carries cache entries through an exit. The branch target,
    // if aliased, has already been promoted or captured from its pin.
    const bool exiting = in_instruction_ && (cur_->flow == Flow::call || cur_->flow == Flow::trap ||
                                            cur_->flow == Flow::svc || cur_->flow == Flow::interpret ||
                                            (cur_->flow == Flow::indirect && cur_->table < 0));
    // At a fall-through into a preset, a copy of a pin may already
    // have a destination register waiting for it (e.g. MOV X16,X8 at
    // the traversal latch). Avoid storing it only to reload it there.
    if (!in_instruction_ && alloc_pass_ == 2 && galias_dirty_) {
        const auto next = plan_.insts[after_last_].fall;
        if (next >= 0 && s_.preset_of[next] >= 0) {
            const auto& t = s_.presets[s_.preset_of[next]].gpr;
            for (auto m = t.dirty & free_gpr_ & ~gc_.mask; m; m &= m - 1) {
                const auto h = static_cast<unsigned>(std::countr_zero(m));
                const auto g = static_cast<unsigned>(t.guest[h]);
                if (!(galias_dirty_ & (1u << g))) continue;
                const auto src = static_cast<unsigned>(galias_host_[g]);
                a_.mov(64, x64::gp(h), x64::gp(src));
                galias_of_[src] &= ~(1u << g);
                galias_host_[g] = -1;
                galias_dirty_ &= ~(1u << g);
                --galias_count_;
                cache_set(gc_, g, h);
                gc_.dirty |= 1u << h;
            }
        }
    }
    for (unsigned h = 0; h < 16; ++h) {
        if (galias_of_[h] && (gc_.guest[h] < 0 || exiting)) {
            galias_drop_host(h);   // never allocate scratch just to spill a copy
            continue;
        }
        for (auto m = galias_of_[h]; m; m &= m - 1) {
            const auto g = static_cast<unsigned>(std::countr_zero(m));
            const bool dirty = ((galias_dirty_ >> g) & 1u) != 0;
            galias_host_[g] = -1;
            galias_dirty_ &= ~(1u << g);
            --galias_count_;
            const auto spare = static_cast<std::uint32_t>(cache_hosts_at(index_)) & free_gpr_ & ~gc_.mask & ~1u;   // not rax
            if (spare != 0) {
                const auto lit_bit = lit_base_reg_ != Gp::none ? (1u << x64::id(lit_base_reg_)) : 0u;
                const auto pick = (spare & ~lit_bit) != 0 ? (spare & ~lit_bit) : spare;
                const auto want = merge_host(g, false);   // where the next merge point expects it
                const auto nh = want >= 0 && ((pick >> want) & 1u) ? static_cast<unsigned>(want)
                                                                  : static_cast<unsigned>(std::countr_zero(pick));
                a_.mov(64, x64::gp(nh), x64::gp(h));
                cache_set(gc_, g, nh);
                if (dirty) gc_.dirty |= 1u << nh;
            } else if (dirty && observed(g, false)) {
                a_.mov(64, gmem(g), x64::gp(h));
            }
        }
        galias_of_[h] = 0;
    }
    fault_reopen();
}

} // namespace transmute::fx::core
