// Switch dispatch tests (owner: translator core). A BR through a recognised
// jump table (MSVC ARM64 lowering: adr; ldr{sw,sb,b,h} [xT, wI, uxtw]; [adr];
// add; br) dispatches inside the region (region_plan.cpp match_table,
// emit_branch.cpp e_table_branch). Checked here: differential execution of
// interpreter-like dispatch loops against the reference interpreter (every
// table form and bound form, out-of-range indices, cases outside the region),
// that the dispatch leaves no lookup exits, and that a table changed after
// translation still branches where the guest computes (the run-time target
// check). LLVM's lowering (ldr{b,h,sw} [xT, xI, lsl #k] with the table
// address set up before the loop) dispatches on the target: the same checks.
#include "fx/runtime/runtime.hpp"   // kTableShadowSlots
#include "fx/testing/harness.hpp"
#include "fx/testing/test.hpp"
#include "fx/translator/core_isel.hpp"   // set_p2_knobs_for_testing
#include "fx/translator/core_test_encode.hpp"
#include "fx/translator/core_test_gen.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/region_emitter.hpp"   // ScopedDispatchPolicyForTesting
#include "fx/translator/region_plan.hpp"
#include "fx/translator/translator.hpp"

#include <bit>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::coretest;

namespace {

DiffRunner& runner() {
    static DiffRunner r;
    return r;
}

bool tables_enabled() { return (core::codegen_knob_bits() & (1u << 20)) == 0; }
// Cases inside the dispatching region (not TRANSMUTE_FX_CORE=tableexits).
bool cases_in_region() { return tables_enabled() && (core::codegen_knob_bits() & (1u << 21)) == 0; }

enum class Form { ldrsw_base, ldrsb_self, ldrb_self, ldrh_self };
enum class Bound { cmp_hi, cmp_hs, and_mask, uxtb };

struct Switch {
    std::vector<std::uint32_t> words;
    std::size_t br{};          // word index of the BR
    std::size_t table{};       // word index of the table
    std::vector<std::size_t> case_at;   // word index of each case
    std::size_t base{};        // word index the entries are relative to
    unsigned entries{};
};

// mov w12, #iterations
// dispatch: add x14, x14, #step; and w14, w14, #mask (or uxtb) [cmp w14, #n; b.hi/b.hs default]
//           adr x9, table; ldr.. x8, [x9, w14, uxtw #size]; [adr x10, base]; add x8, x10|x9, x8, lsl #2; br x8
// case k:   1..4 random instructions; b tail (or fall into the next case)
// default:  1..2 random instructions
// tail:     subs w12, w12, #1; b.ne dispatch; b end
// table:    entries
Switch make_switch(std::uint64_t seed, Form form, Bound bound, unsigned cases, unsigned iterations) {
    using namespace a64;
    Rng rng(seed);
    InstGen g(rng);
    Switch s;
    auto& w = s.words;
    const unsigned mask = bound == Bound::uxtb ? 255u : cases <= 8 ? 7u : 15u;
    w.push_back(movw(false, 2, 0, iterations, 12));
    const auto dispatch = w.size();
    w.push_back(add_imm(true, false, false, 14, 14, 1 + rng.below(5)));
    if (bound == Bound::uxtb) w.push_back(bitfield(false, 2, 0, 7, 14, 14));
    else w.push_back(logic_imm(false, 0, 0, 0, mask == 7 ? 2 : 3, 14, 14));   // and w14, w14, #mask
    std::size_t to_default = SIZE_MAX;
    const unsigned entries = bound == Bound::and_mask ? mask + 1 : bound == Bound::uxtb ? 256 : cases;
    if (bound == Bound::cmp_hi) {
        w.push_back(add_imm(false, true, true, 31, 14, cases - 1));   // cmp w14, #cases-1
        to_default = w.size();
        w.push_back(bcond(8, 0));                                      // b.hi default
    } else if (bound == Bound::cmp_hs) {
        w.push_back(add_imm(false, true, true, 31, 14, cases));       // cmp w14, #cases
        to_default = w.size();
        w.push_back(bcond(2, 0));                                      // b.hs default
    }
    const auto adr_table = w.size();
    w.push_back(0);   // adr x9, table (patched)
    switch (form) {
    case Form::ldrsw_base: w.push_back(ldst_reg(2, 2, 14, 2, true, 9, 8)); break;    // ldrsw x8, [x9, w14, uxtw #2]
    case Form::ldrsb_self: w.push_back(ldst_reg(0, 2, 14, 2, false, 9, 8)); break;   // ldrsb x8, [x9, w14, uxtw]
    case Form::ldrb_self: w.push_back(ldst_reg(0, 1, 14, 2, false, 9, 8)); break;    // ldrb w8, [x9, w14, uxtw]
    case Form::ldrh_self: w.push_back(ldst_reg(1, 1, 14, 2, true, 9, 8)); break;     // ldrh w8, [x9, w14, uxtw #1]
    }
    std::size_t adr_base = SIZE_MAX;
    if (form == Form::ldrsw_base) {
        adr_base = w.size();
        w.push_back(0);   // adr x10, base (patched)
        w.push_back(add_shift(true, false, false, 0, 8, 2, 10, 8));   // add x8, x10, x8, lsl #2
    } else {
        w.push_back(add_shift(true, false, false, 0, 8, 2, 9, 8));    // add x8, x9, x8, lsl #2
    }
    s.br = w.size();
    w.push_back(br(8));
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < cases; ++k) {
        s.case_at.push_back(w.size());
        const unsigned n = 1 + rng.below(4);
        for (unsigned j = 0; j < n; ++j) w.push_back(g.data_or_memory());
        if (k + 1 == cases || rng.chance(75)) {
            to_tail.push_back(w.size());
            w.push_back(b(0));
        }
    }
    const auto deflt = w.size();
    for (unsigned j = 0, n = 1 + rng.below(2); j < n; ++j) w.push_back(g.data_or_memory());
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));   // subs w12, w12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    // Table: ldrsw entries are words relative to `base` (the first case);
    // byte/halfword entries are relative to the table itself, so the cases
    // sit before it (negative ldrsb offsets) or anywhere in reach.
    s.table = w.size();
    s.entries = entries;
    s.base = form == Form::ldrsw_base ? s.case_at[0] : s.table;
    std::vector<std::int32_t> rel(entries);
    for (unsigned k = 0; k < entries; ++k) {
        const auto target = k < cases ? s.case_at[k % cases] : (bound == Bound::uxtb ? s.case_at[k % cases] : deflt);
        rel[k] = static_cast<std::int32_t>(target) - static_cast<std::int32_t>(s.base);
    }
    const unsigned bytes = form == Form::ldrsw_base ? 4 : form == Form::ldrh_self ? 2 : 1;
    std::vector<std::uint8_t> data(entries * bytes);
    for (unsigned k = 0; k < entries; ++k) {
        const auto v = static_cast<std::uint32_t>(rel[k]);
        std::memcpy(data.data() + k * bytes, &v, bytes);
    }
    data.resize((data.size() + 3) & ~std::size_t{3});
    for (std::size_t at = 0; at < data.size(); at += 4) {
        std::uint32_t word;
        std::memcpy(&word, data.data() + at, 4);
        w.push_back(word);
    }
    const auto end = w.size();
    // Patch branches and ADRs.
    const auto rel_words = [](std::size_t from, std::size_t to) {
        return static_cast<std::int32_t>(to) - static_cast<std::int32_t>(from);
    };
    if (to_default != SIZE_MAX) w[to_default] |= (static_cast<std::uint32_t>(rel_words(to_default, deflt)) & 0x7ffff) << 5;
    for (const auto at : to_tail) w[at] = b(rel_words(at, tail));
    w[to_end] = b(rel_words(to_end, end));
    w[adr_table] = adr(false, 4 * rel_words(adr_table, s.table), 9);
    if (adr_base != SIZE_MAX) w[adr_base] = adr(false, 4 * rel_words(adr_base, s.base), 10);
    return s;
}

// LLVM's lowering (JumpTable::by_target): the table address in x18 is set up
// once before the loop (ADR, or ADRP+ADD), entries are relative to an ADR
// base before the first case, the index x14 is a 64-bit (LSL) operand and,
// with `clobber`, is rewritten between the load and the BR.
// mov w12, #iterations; adr x18, table | adrp x18, table; add x18, x18, #lo12
// dispatch: add x14, x14, #step; and w14, w14, #15; cmp w14, #n-1; b.hi default
//           adr x10, base; ldrb w8, [x18, x14] | ldrh w8, [x18, x14, lsl #1] | ldrsw x8, [x18, x14, lsl #2]
//           [and w14, w14, #15]; add x9, x10, x8, lsl #2; br x9
// base: case k: 1..4 random instructions; b tail (or fall into the next case)
// default, tail and table as in make_switch.
enum class LlvmForm { ldrb, ldrh, ldrsw };
// The index's bound: cmp + b.hi (as above), a byte load (ldrb w14, [x16, #5]: 256 entries, no
// compare), or a bit field (ubfx w14, w14, #2, #4: 16 entries).
enum class LlvmBound { cmp, byte_load, ubfx };
Switch make_llvm_switch(std::uint64_t seed, std::uint64_t program_base, LlvmForm form, bool adrp, bool clobber,
                        unsigned cases, unsigned iterations, LlvmBound bound = LlvmBound::cmp) {
    using namespace a64;
    Rng rng(seed);
    InstGen g(rng);
    Switch s;
    auto& w = s.words;
    w.push_back(movw(false, 2, 0, iterations, 12));
    const auto table_def = w.size();
    w.push_back(0);                                                    // adr/adrp x18 (patched)
    w.push_back(adrp ? 0u : nop());                                    // add x18, x18, #lo12 (patched)
    const auto dispatch = w.size();
    w.push_back(add_imm(true, false, false, 14, 14, 1 + rng.below(5)));
    std::size_t to_default = SIZE_MAX;
    unsigned entries = cases;
    if (bound == LlvmBound::cmp) {
        w.push_back(logic_imm(false, 0, 0, 0, 3, 14, 14));            // and w14, w14, #15
        w.push_back(add_imm(false, true, true, 31, 14, cases - 1));   // cmp w14, #cases-1
        to_default = w.size();
        w.push_back(bcond(8, 0));                                      // b.hi default
    } else if (bound == LlvmBound::byte_load) {
        w.push_back(ldst_uimm(0, 1, 5, 16, 14));                       // ldrb w14, [x16, #5]
        entries = 256;
    } else {
        w.push_back(bitfield(false, 2, 2, 5, 14, 14));                 // ubfx w14, w14, #2, #4
        entries = 16;
    }
    const auto adr_base = w.size();
    w.push_back(0);                                                    // adr x10, base (patched)
    switch (form) {
    case LlvmForm::ldrb: w.push_back(ldst_reg(0, 1, 14, 3, false, 18, 8)); break;   // ldrb w8, [x18, x14]
    case LlvmForm::ldrh: w.push_back(ldst_reg(1, 1, 14, 3, true, 18, 8)); break;    // ldrh w8, [x18, x14, lsl #1]
    case LlvmForm::ldrsw: w.push_back(ldst_reg(2, 2, 14, 3, true, 18, 8)); break;   // ldrsw x8, [x18, x14, lsl #2]
    }
    if (clobber) w.push_back(logic_imm(false, 0, 0, 0, 3, 14, 14));   // and w14, w14, #15 (x14 rewritten)
    w.push_back(add_shift(true, false, false, 0, 8, 2, 10, 9));        // add x9, x10, x8, lsl #2
    s.br = w.size();
    w.push_back(br(9));
    s.base = w.size();
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < cases; ++k) {
        s.case_at.push_back(w.size());
        const unsigned n = 1 + rng.below(4);
        for (unsigned j = 0; j < n; ++j) w.push_back(g.data_or_memory());
        if (k + 1 == cases || rng.chance(75)) {
            to_tail.push_back(w.size());
            w.push_back(b(0));
        }
    }
    const auto deflt = w.size();
    for (unsigned j = 0, n = 1 + rng.below(2); j < n; ++j) w.push_back(g.data_or_memory());
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));   // subs w12, w12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    s.table = w.size();
    s.entries = entries;
    const unsigned bytes = form == LlvmForm::ldrb ? 1 : form == LlvmForm::ldrh ? 2 : 4;
    std::vector<std::uint8_t> data(entries * bytes);
    for (unsigned k = 0; k < entries; ++k) {
        const auto v = static_cast<std::uint32_t>(s.case_at[k % cases] - s.base);   // (target - base) / 4
        std::memcpy(data.data() + k * bytes, &v, bytes);
    }
    data.resize((data.size() + 3) & ~std::size_t{3});
    for (std::size_t at = 0; at < data.size(); at += 4) {
        std::uint32_t word;
        std::memcpy(&word, data.data() + at, 4);
        w.push_back(word);
    }
    const auto end = w.size();
    const auto rel_words = [](std::size_t from, std::size_t to) {
        return static_cast<std::int32_t>(to) - static_cast<std::int32_t>(from);
    };
    if (to_default != SIZE_MAX) w[to_default] |= (static_cast<std::uint32_t>(rel_words(to_default, deflt)) & 0x7ffff) << 5;
    for (const auto at : to_tail) w[at] = b(rel_words(at, tail));
    w[to_end] = b(rel_words(to_end, end));
    w[adr_base] = adr(false, 4 * rel_words(adr_base, s.base), 10);
    if (adrp) {
        const auto table_pc = program_base + 4 * s.table, def_pc = program_base + 4 * table_def;
        const auto pages = static_cast<std::int64_t>(table_pc >> 12) - static_cast<std::int64_t>(def_pc >> 12);
        w[table_def] = adr(true, static_cast<std::int32_t>(pages), 18);
        w[table_def + 1] = add_imm(true, false, false, 18, 18, static_cast<unsigned>(table_pc & 0xfff));
    } else {
        w[table_def] = adr(false, 4 * rel_words(table_def, s.table), 18);
    }
    return s;
}

// Computed goto (label table): absolute 8-byte case addresses, the table
// address set up once before the loop (ADRP+ADD), `goto *labels[x14]`.
// bounded: and w14, w14, #15 right before the load (16 entries); else the
// index is masked earlier and moved (add x14, x14, #0), so no bound is in
// sight and the planner sizes the table from its contents (a zero entry
// ends it).
// mov w12, #iterations; adrp x18, labels; add x18, x18, #lo12
// dispatch: add x14, x14, #step; and w14, w14, #mask; [add x14, x14, #0]; ldr x9, [x18, x14, lsl #3]; br x9
// scaled false: the index is a byte offset (lsl x14, x14, #3; ldr x9, [x18, x14]).
Switch make_label_switch(std::uint64_t seed, std::uint64_t program_base, bool bounded, unsigned cases, unsigned iterations,
                         bool scaled = true) {
    using namespace a64;
    Rng rng(seed);
    InstGen g(rng);
    Switch s;
    auto& w = s.words;
    const unsigned entries = bounded ? 16 : cases;   // unbounded: cases is a power of two (the mask)
    w.push_back(movw(false, 2, 0, iterations, 12));
    const auto table_def = w.size();
    w.push_back(0);   // adrp x18 (patched)
    w.push_back(0);   // add x18, x18, #lo12 (patched)
    const auto dispatch = w.size();
    w.push_back(add_imm(true, false, false, 14, 14, 1 + rng.below(5)));
    if (bounded) {
        w.push_back(logic_imm(false, 0, 0, 0, 3, 14, 14));                                   // and w14, w14, #15
    } else {
        w.push_back(logic_imm(false, 0, 0, 0, static_cast<unsigned>(std::countr_zero(cases)) - 1, 14, 14));   // and w14, #cases-1
        w.push_back(add_imm(true, false, false, 14, 14, 0));                                 // add x14, x14, #0
    }
    if (scaled) {
        w.push_back(ldst_reg(3, 1, 14, 3, true, 18, 9));                                     // ldr x9, [x18, x14, lsl #3]
    } else {
        w.push_back(bitfield(true, 2, 61, 60, 14, 14));                                      // lsl x14, x14, #3
        w.push_back(ldst_reg(3, 1, 14, 3, false, 18, 9));                                    // ldr x9, [x18, x14]
    }
    s.br = w.size();
    w.push_back(br(9));
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < cases; ++k) {
        s.case_at.push_back(w.size());
        const unsigned n = 1 + rng.below(4);
        for (unsigned j = 0; j < n; ++j) w.push_back(g.data_or_memory());
        if (k + 1 == cases || rng.chance(75)) {
            to_tail.push_back(w.size());
            w.push_back(b(0));
        }
    }
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));   // subs w12, w12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    if (w.size() & 1) w.push_back(0);   // 8-byte aligned entries
    s.table = w.size();
    s.entries = entries;
    for (unsigned k = 0; k < entries; ++k) {
        const auto target = program_base + 4 * s.case_at[k % cases];
        w.push_back(static_cast<std::uint32_t>(target));
        w.push_back(static_cast<std::uint32_t>(target >> 32));
    }
    w.push_back(0);   // a zero entry ends an unbounded table
    w.push_back(0);
    const auto end = w.size();
    for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
    w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));
    const auto table_pc = program_base + 4 * s.table, def_pc = program_base + 4 * table_def;
    const auto pages = static_cast<std::int64_t>(table_pc >> 12) - static_cast<std::int64_t>(def_pc >> 12);
    w[table_def] = adr(true, static_cast<std::int32_t>(pages), 18);
    w[table_def + 1] = add_imm(true, false, false, 18, 18, static_cast<unsigned>(table_pc & 0xfff));
    return s;
}

// A dispatch table in memory (V8's Ignition: the table base is a long-lived
// register, no ADR/ADRP in sight), so the BR is not a label table but goes
// through the thread's table shadow (GuestContext::table_shadow).
// x18 = the table (the caller sets it); offset: added to the index first
// (indices past the shadow's slots); uxtw: the load extends wI; copy: the
// target goes through another register (V8: `mov x17, xN; br x17`).
// dispatch: add x14, x14, #step; and w14, w14, #15; add x15, x14, #offset
//           ldr x9, [x18, x15, lsl #3] (or [x18, w15, uxtw #3]); br x9
//           (copy: ldr x10, ...; mov x11, x10; mov x9, x11; br x9)
Switch make_heap_switch(std::uint64_t seed, std::uint64_t program_base, unsigned cases, unsigned iterations,
                        unsigned offset, bool uxtw, bool copy = false) {
    using namespace a64;
    Rng rng(seed);
    InstGen g(rng);
    Switch s;
    auto& w = s.words;
    w.push_back(movw(false, 2, 0, iterations, 12));
    const auto dispatch = w.size();
    w.push_back(add_imm(true, false, false, 14, 14, 1 + rng.below(5)));
    w.push_back(logic_imm(false, 0, 0, 0, 3, 14, 14));                       // and w14, w14, #15
    w.push_back(add_imm(true, false, false, 15, 14, offset));                // add x15, x14, #offset
    w.push_back(ldst_reg(3, 1, 15, uxtw ? 2 : 3, true, 18, copy ? 10 : 9));   // ldr x9, [x18, x15, lsl #3]
    if (copy) {
        w.push_back(logic_shift(true, 1, 0, false, 10, 0, 31, 11));          // mov x11, x10
        w.push_back(logic_shift(true, 1, 0, false, 11, 0, 31, 9));           // mov x9, x11
    }
    s.br = w.size();
    w.push_back(br(9));
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < cases; ++k) {
        s.case_at.push_back(w.size());
        const unsigned n = 1 + rng.below(4);
        for (unsigned j = 0; j < n; ++j) w.push_back(g.data_or_memory());
        if (k + 1 == cases || rng.chance(75)) {
            to_tail.push_back(w.size());
            w.push_back(b(0));
        }
    }
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));   // subs w12, w12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    if (w.size() & 1) w.push_back(0);   // 8-byte aligned entries
    s.table = w.size();
    s.entries = offset + 16;
    for (unsigned k = 0; k < s.entries; ++k) {
        const auto target = program_base + 4 * s.case_at[k % cases];
        w.push_back(static_cast<std::uint32_t>(target));
        w.push_back(static_cast<std::uint32_t>(target >> 32));
    }
    const auto end = w.size();
    for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
    w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));
    return s;
}

bool shadows_enabled() { return (core::codegen_layout_bits() & 32u) == 0; }

const char* form_name(Form f) {
    switch (f) {
    case Form::ldrsw_base: return "ldrsw+base";
    case Form::ldrsb_self: return "ldrsb";
    case Form::ldrb_self: return "ldrb";
    default: return "ldrh";
    }
}
const char* bound_name(Bound b) {
    switch (b) {
    case Bound::cmp_hi: return "cmp/b.hi";
    case Bound::cmp_hs: return "cmp/b.hs";
    case Bound::and_mask: return "and";
    default: return "uxtb";
    }
}

} // namespace

// Every form and bound: the dispatch is recognised (the BR's plan has a
// table), the program runs like the reference, and no lookup exits happen.
FX_TEST(table_dispatch_forms) {
    auto& r = runner();
    const Form forms[] = {Form::ldrsw_base, Form::ldrsb_self};   // unsigned entries: table_dispatch_unsigned_entries
    const Bound bounds[] = {Bound::cmp_hi, Bound::cmp_hs, Bound::and_mask, Bound::uxtb};
    unsigned seed = 1;
    for (const auto form : forms) {
        for (const auto bound : bounds) {
            for (unsigned cases : {3u, 7u, 12u}) {
                if (bound == Bound::and_mask && cases > 8) continue;   // and w14, #7: 8 entries
                const auto s = make_switch(seed++, form, bound, cases, 40);
                const std::string label = std::string(form_name(form)) + " " + bound_name(bound) + " " + std::to_string(cases);
                auto ctx = r.context(900 + seed);
                FX_CHECK(r.run(s.words, ctx, label));
                if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);
                if (cases_in_region()) FX_CHECK(r.last.dispatches <= 3u);
            }
        }
    }
}

// Unsigned byte/halfword entries: targets after the base (an ADR before the
// cases; make_switch places cases before the table).
FX_TEST(table_dispatch_unsigned_entries) {
    auto& r = runner();
    using namespace a64;
    for (unsigned variant = 0; variant < 2; ++variant) {
        // 0 mov w12, #20
        // 1 L: add x14, x14, #1 ; 2 and w14, w14, #3
        // 3 adr x9, table ; 4 ldrb/ldrh w8, [x9, w14, uxtw #s]; 5 adr x10, base; 6 add x8, x10, x8, lsl #2; 7 br x8
        // 8 base: case0: add x0, x0, #1; b tail ; case1 ...
        std::vector<std::uint32_t> w = {movw(false, 2, 0, 20, 12), add_imm(true, false, false, 14, 14, 1),
                                        logic_imm(false, 0, 0, 0, 1, 14, 14), 0,
                                        variant == 0 ? ldst_reg(0, 1, 14, 2, false, 9, 8) : ldst_reg(1, 1, 14, 2, true, 9, 8),
                                        0, add_shift(true, false, false, 0, 8, 2, 10, 8), br(8)};
        const std::size_t base = w.size();
        std::vector<std::size_t> cases, tails;
        for (unsigned k = 0; k < 4; ++k) {
            cases.push_back(w.size());
            w.push_back(add_imm(true, false, false, k, k, 1 + k));
            w.push_back(ldst_uimm(3, 1, k, 16, 20 + k));   // ldr x2k, [x16, #8k]
            tails.push_back(w.size());
            w.push_back(b(0));
        }
        const auto tail = w.size();
        w.push_back(add_imm(false, true, true, 12, 12, 1));
        w.push_back(bcond(1, 1 - static_cast<std::int32_t>(w.size())));
        const auto to_end = w.size();
        w.push_back(b(0));
        const auto table = w.size();
        if (variant == 0) {
            w.push_back(static_cast<std::uint32_t>(cases[0] - base) | static_cast<std::uint32_t>(cases[1] - base) << 8 |
                        static_cast<std::uint32_t>(cases[2] - base) << 16 | static_cast<std::uint32_t>(cases[3] - base) << 24);
        } else {
            w.push_back(static_cast<std::uint32_t>(cases[0] - base) | static_cast<std::uint32_t>(cases[1] - base) << 16);
            w.push_back(static_cast<std::uint32_t>(cases[2] - base) | static_cast<std::uint32_t>(cases[3] - base) << 16);
        }
        const auto end = w.size();
        for (const auto at : tails) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
        w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));
        w[3] = adr(false, 4 * (static_cast<std::int32_t>(table) - 3), 9);
        w[5] = adr(false, 4 * (static_cast<std::int32_t>(base) - 5), 10);
        FX_CHECK(r.run(w, r.context(950 + variant), variant == 0 ? "ldrb entries" : "ldrh entries"));
        if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);
    }
}

// Random interpreter-like loops: random case bodies (flags, memory, all
// registers), random index steps, indices beyond the bound (default path).
FX_TEST(table_dispatch_differential) {
    auto& r = runner();
    const Form forms[] = {Form::ldrsw_base, Form::ldrsb_self};
    const Bound bounds[] = {Bound::cmp_hi, Bound::cmp_hs, Bound::and_mask, Bound::uxtb};
    for (unsigned k = 0; k < 400; ++k) {
        Rng rng(77000 + k);
        const auto form = forms[rng.below(2)];
        const auto bound = bounds[rng.below(4)];
        const unsigned cases = bound == Bound::and_mask ? 2 + rng.below(7) : 2 + rng.below(14);
        const auto s = make_switch(77000 + k, form, bound, cases, 1 + rng.below(60));
        FX_CHECK(r.run(s.words, r.context(78000 + k), "table fuzz " + std::to_string(k)));
    }
}

// LLVM tables (target dispatch): every entry size, table address set up by
// ADR or ADRP+ADD before the loop, the index rewritten before the BR or not.
// Recognised (no lookup exits) and run like the reference.
FX_TEST(table_dispatch_llvm_forms) {
    auto& r = runner();
    const LlvmForm forms[] = {LlvmForm::ldrb, LlvmForm::ldrh, LlvmForm::ldrsw};
    unsigned seed = 1;
    for (const auto form : forms)
        for (const bool adrp : {false, true})
            for (const bool clobber : {false, true})
                for (unsigned cases : {2u, 5u, 16u}) {
                    const auto s = make_llvm_switch(seed++, r.program_base(), form, adrp, clobber, cases, 40);
                    const std::string label = std::string("llvm ") + (form == LlvmForm::ldrb ? "ldrb" : form == LlvmForm::ldrh ? "ldrh" : "ldrsw") +
                                              (adrp ? " adrp" : " adr") + (clobber ? " clobber " : " ") + std::to_string(cases);
                    FX_CHECK(r.run(s.words, r.context(1200 + seed), label));
                    if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);
                    if (cases_in_region()) FX_CHECK(r.last.dispatches <= 3u);
                }
}

// Bounds from the index itself: a byte load (256 entries) or a bit field (16), no compare.
FX_TEST(table_dispatch_llvm_index_bounds) {
    auto& r = runner();
    unsigned seed = 300;
    for (const auto bound : {LlvmBound::byte_load, LlvmBound::ubfx})
        for (const auto form : {LlvmForm::ldrb, LlvmForm::ldrsw})
            for (unsigned cases : {3u, 9u}) {
                const auto s = make_llvm_switch(seed++, r.program_base(), form, true, false, cases, 30, bound);
                const std::string label = std::string(bound == LlvmBound::byte_load ? "llvm ldrb-index " : "llvm ubfx-index ") +
                                          (form == LlvmForm::ldrb ? "ldrb " : "ldrsw ") + std::to_string(cases);
                FX_CHECK(r.run(s.words, r.context(1300 + seed), label));
                if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);
            }
}

// Computed goto through a label table: bounded by a mask, or sized from the
// table's contents; no lookup exits, runs like the reference.
FX_TEST(table_dispatch_label_tables) {
    auto& r = runner();
    unsigned seed = 600;
    for (const bool bounded : {true, false})
        for (const bool scaled : {true, false})
        for (unsigned cases : {2u, 4u, 8u}) {
            const auto s = make_label_switch(seed++, r.program_base(), bounded, cases, 40, scaled);
            const std::string label = std::string("label table ") + (bounded ? "bounded " : "sized ") +
                                      (scaled ? "" : "byte-offset ") + std::to_string(cases);
            FX_CHECK(r.run(s.words, r.context(1400 + seed), label));
            if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);
            if (cases_in_region()) FX_CHECK(r.last.dispatches <= 3u);
        }
    for (unsigned k = 0; k < 100; ++k) {
        Rng rng(91000 + k);
        const auto s = make_label_switch(91000 + k, r.program_base(), rng.chance(50), 2u << rng.below(3), 1 + rng.below(60),
                                         rng.chance(50));
        FX_CHECK(r.run(s.words, r.context(92000 + k), "label table fuzz " + std::to_string(k)));
    }
}

FX_TEST(table_dispatch_label_table_adjacent_code_pointers) {
    auto& r = runner();
    auto s = make_label_switch(4521, r.program_base(), false, 8, 48);
    const auto end = s.words.size();
    const auto far_pc = r.program_base() + 4 * (end + 512);
    s.words[s.table + 2 * s.entries] = static_cast<std::uint32_t>(far_pc);
    s.words[s.table + 2 * s.entries + 1] = static_cast<std::uint32_t>(far_pc >> 32);
    s.words.push_back(a64::b(513));
    s.words.resize(end + 512, 0);
    s.words.push_back(a64::movw(true, 2, 0, 123, 7));
    FX_REQUIRE(r.run(s.words, r.context(4531), "adjacent function pointer after label table"));
    if (cases_in_region()) {
        const BufferCode code(r.code_base(), r.program_base() + (s.words.size() + 1) * 4);
        core::Plan plan;
        core::build_plan(r.program_base(), code, {}, {}, plan);
        FX_REQUIRE(!plan.tables.empty());
        const auto& t = plan.tables.front();
        FX_CHECK_EQ(t.count, s.entries);
        for (unsigned k = 0; k < t.count; ++k) FX_CHECK(plan.table_targets[t.first + k] >= 0);
    }
    // The distant code pointer could be a valid case. The loaded target
    // must still win when it falls outside the dense dispatch table.
    s.words[s.br - 2] = a64::movw(true, 2, 0, s.entries, 14);   // replace ADD x14, x14, #0
    FX_CHECK(r.run(s.words, r.context(4532), "distant computed goto target"));
}

// A label table changed after translation (entries rotated, one pointing into
// the middle of a case) still sends the BR where the guest's load points.
FX_TEST(table_dispatch_label_table_changed) {
    auto& r = runner();
    const auto s = make_label_switch(4545, r.program_base(), true, 4, 1);
    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
    std::memcpy(program, s.words.data(), s.words.size() * 4);
    program[s.words.size()] = a64::brk(0xdead);
    const BufferCode code(r.code_base(), base + (s.words.size() + 1) * 4);
    r.machine.reset();
    auto ctx = r.context(4546);
    ctx.pc = base;
    auto res = r.machine.run(ctx, code, kReturnToHostPc);
    FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
    auto* table = reinterpret_cast<std::uint64_t*>(program + s.table);
    std::vector<std::uint64_t> entries(table, table + s.entries);
    for (unsigned k = 0; k < s.entries; ++k) table[k] = entries[(k + 1) % s.entries];
    table[3] = base + 4 * (s.case_at[0] + 1);   // not a case
    for (unsigned trial = 0; trial < 6; ++trial) {
        auto start = r.context(4600 + trial);
        start.x[14] = trial;
        start.x[12] = 1;
        start.pc = base + 4 * 3;   // dispatch (after the table setup)
        start.x[18] = base + 4 * s.table;
        auto expect = start;
        r.reset_memory();
        const auto stop = base + s.words.size() * 4;
        for (unsigned steps = 0; expect.pc != stop && steps < 100000; ++steps) {
            const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc));
            FX_REQUIRE(testing::oracle_step(expect, word));
        }
        r.reset_memory();
        auto got = start;
        res = r.machine.run(got, code, kReturnToHostPc);
        FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
        got.pc = stop;
        testing::compare_contexts(expect, got, "label table changed " + std::to_string(trial));
    }
    // An unaligned address inside the case span must not round to a
    // valid slot. Stop at the lookup exit before fetching the next word.
    const auto* host = r.machine.entry_for(base, code);
    FX_REQUIRE(host);
    for (unsigned delta : {1u, 2u, 3u}) {
        const auto target = entries[0] + delta;
        for (unsigned k = 0; k < s.entries; ++k) table[k] = target;
        auto start = r.context(4620 + delta);
        r.machine.prepare(start);
        start.pc = base;
        r.machine.enter(start, host);
        FX_CHECK(static_cast<ExitReason>(start.exit_reason) == ExitReason::lookup_miss);
        FX_CHECK_EQ(start.pc, target);
        FX_CHECK_EQ(start.x[9], target);
    }
}

// A BR through a dispatch table in memory takes the table shadow: the program
// runs like the reference for every index form (lsl #3, uxtw #3, indices past
// the shadow's slots), and on a second run every target is in the shadow
// already (one miss: the first BR makes the shadow the thread's again).
FX_TEST(table_dispatch_heap_table_shadow) {
    auto& r = runner();
    unsigned seed = 700;
    for (const unsigned offset : {0u, 1000u, 2000u})
        for (const bool uxtw : {false, true})
            for (unsigned cases : {2u, 5u, 8u}) {
                const bool copy = cases == 5;
                const auto s = make_heap_switch(seed++, r.program_base(), cases, 40, offset, uxtw, copy);
                auto start = r.context(1700 + seed);
                start.x[18] = r.program_base() + 4 * s.table;
                const std::string label = "heap table " + std::to_string(cases) + (uxtw ? " uxtw" : "") +
                                          (copy ? " copy" : "") + " +" + std::to_string(offset);
                FX_CHECK(r.run(s.words, start, label));
                if (!shadows_enabled() || offset + 16 > kTableShadowSlots) continue;
                FX_CHECK(r.last.shadow_misses >= 1u);
                FX_CHECK_EQ(r.last.lookups, 0u);
                // Again on the same translations and shadows.
                const BufferCode code(r.code_base(), r.program_base() + (s.words.size() + 1) * 4);
                r.reset_memory();
                auto again = start;
                again.pc = r.program_base();
                const auto res = r.machine.run(again, code, kReturnToHostPc);
                FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
                FX_CHECK_EQ(res.shadow_misses, 1u);
                FX_CHECK_EQ(res.lookups, 0u);
                FX_CHECK_EQ(res.translations, 0u);
                again.pc = r.expected.pc;
                testing::compare_contexts(r.expected, again, label + " again");
            }
    for (unsigned k = 0; k < 60; ++k) {
        Rng rng(93000 + k);
        const auto s = make_heap_switch(93000 + k, r.program_base(), 1 + rng.below(8), 1 + rng.below(60),
                                        rng.chance(80) ? 0u : 1020u, rng.chance(50), rng.chance(50));
        auto start = r.context(94000 + k);
        start.x[18] = r.program_base() + 4 * s.table;
        FX_CHECK(r.run(s.words, start, "heap table fuzz " + std::to_string(k)));
    }
}

// The table changed after its shadow was filled (entries rotated, one pointing
// into the middle of a case), and a second table at another base: the BR still
// goes where the guest's load points.
FX_TEST(table_dispatch_heap_table_changed) {
    auto& r = runner();
    const auto s = make_heap_switch(4747, r.program_base(), 4, 1, 0, false);
    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
    // The program, brk, then a copy of its table (another base).
    std::vector<std::uint32_t> words = s.words;
    words.push_back(a64::brk(0xdead));
    if (words.size() & 1) words.push_back(0);
    const auto copy = words.size();
    words.insert(words.end(), s.words.begin() + static_cast<std::ptrdiff_t>(s.table), s.words.end());
    std::memcpy(program, words.data(), words.size() * 4);
    const BufferCode code(r.code_base(), base + words.size() * 4);
    r.machine.reset();
    auto* table = reinterpret_cast<std::uint64_t*>(program + s.table);
    const std::vector<std::uint64_t> entries(table, table + s.entries);
    const auto run_one = [&](unsigned trial, std::uint64_t table_pc, const std::string& label) {
        auto start = r.context(4800 + trial);
        start.x[14] = trial;
        start.x[12] = 1;
        start.pc = base;
        start.x[18] = table_pc;
        auto expect = start;
        r.reset_memory();
        const auto end = base + s.words.size() * 4;
        for (unsigned steps = 0; expect.pc != end && steps < 100000; ++steps) {
            const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc));
            FX_REQUIRE(testing::oracle_step(expect, word));
        }
        r.reset_memory();
        auto got = start;
        const auto res = r.machine.run(got, code, kReturnToHostPc);
        FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
        got.pc = end;
        testing::compare_contexts(expect, got, label + " " + std::to_string(trial));
    };
    for (unsigned trial = 0; trial < 16; ++trial) run_one(trial, base + 4 * s.table, "heap table");
    for (unsigned k = 0; k < s.entries; ++k) table[k] = entries[(k + 1) % s.entries];
    table[3] = base + 4 * (s.case_at[0] + 1);   // not a case
    for (unsigned trial = 0; trial < 16; ++trial) run_one(trial, base + 4 * s.table, "heap table changed");
    for (unsigned trial = 0; trial < 16; ++trial) run_one(trial, base + 4 * copy, "heap table copy");
}

FX_TEST(table_dispatch_heap_shadow_cross_table_hit) {
    if (!shadows_enabled()) return;
    using namespace a64;
    DiffRunner r;
    const auto base = r.program_base();
    const auto handler = base + 8;
    const auto slot = 7u;
    const auto key = r.data_base();
    std::memcpy(reinterpret_cast<void*>(key + slot * 8), &handler, 8);
    for (unsigned g : {18u, 19u}) {   // context and convention register
        const std::uint32_t prog[]{ldst_reg(3, 1, 1, 2, true, g, 8), br(8), brk(17)};
        std::memcpy(reinterpret_cast<void*>(base), prog, sizeof prog);
        const BufferCode code(r.code_base(), base + sizeof prog);
        r.machine.reset();
        const auto* host = r.machine.entry_for(base, code);
        const auto* target = r.machine.entry_for(handler, code);
        FX_REQUIRE(host && target);
        for (bool hit : {true, false}) {
            auto ctx = r.context(4715);
            r.machine.prepare(ctx);
            ctx.pc = base;
            ctx.x[g] = key;
            ctx.x[1] = (1ull << 32) + slot;
            std::vector<std::uint64_t> shadow(2 + 2 * kTableShadowSlots);
            shadow[1] = ctx.table_shadow[-1];
            shadow[2 + 2 * slot] = hit ? handler : handler + (1ull << 32);
            shadow[3 + 2 * slot] = reinterpret_cast<std::uint64_t>(target);
            ctx.table_shadow = shadow.data() + 2;
            ctx.table_shadow_base = 0x1234;
            ctx.table_shadow_retry = 1;
            r.machine.enter(ctx, host);
            if (hit) {
                FX_CHECK(static_cast<ExitReason>(ctx.exit_reason) == ExitReason::brk);
                FX_CHECK_EQ(ctx.exit_arg, 17u);
                FX_CHECK_EQ(ctx.table_shadow_base, 0x1234u);
                FX_CHECK_EQ(ctx.table_shadow_retry, 1u);
            } else {
                FX_CHECK(static_cast<ExitReason>(ctx.exit_reason) == ExitReason::table_shadow);
                FX_CHECK_EQ(ctx.pc, handler);
                FX_CHECK_EQ(ctx.exit_arg, slot);
                FX_CHECK_EQ(ctx.table_shadow_base, key);
            }
        }
    }
}

// Random LLVM-form loops, as table_dispatch_differential.
FX_TEST(table_dispatch_llvm_differential) {
    auto& r = runner();
    for (unsigned k = 0; k < 300; ++k) {
        Rng rng(88000 + k);
        const auto form = static_cast<LlvmForm>(rng.below(3));
        const auto bound = static_cast<LlvmBound>(rng.below(3));
        const auto s = make_llvm_switch(88000 + k, r.program_base(), form, rng.chance(50), rng.chance(50),
                                        2 + rng.below(15), 1 + rng.below(60), bound);
        FX_CHECK(r.run(s.words, r.context(89000 + k), "llvm table fuzz " + std::to_string(k)));
    }
}

// The run-time check of target dispatch: table entries rewritten after
// translation still send the BR where the guest computes, including to pcs
// that are not cases (the fallback).
FX_TEST(table_dispatch_llvm_changed_table) {
    auto& r = runner();
    const auto s = make_llvm_switch(4343, r.program_base(), LlvmForm::ldrb, true, true, 6, 1);
    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
    std::memcpy(program, s.words.data(), s.words.size() * 4);
    program[s.words.size()] = a64::brk(0xdead);
    const BufferCode code(r.code_base(), base + (s.words.size() + 1) * 4);
    r.machine.reset();
    auto ctx = r.context(4344);
    ctx.pc = base;
    auto res = r.machine.run(ctx, code, kReturnToHostPc);
    FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
    // Byte entries rotated, and entry 5 pointing at the second instruction of case 0.
    auto* table = reinterpret_cast<std::uint8_t*>(program + s.table);
    std::uint8_t rotated[6];
    for (unsigned k = 0; k < 6; ++k) rotated[k] = table[(k + 1) % 6];
    std::memcpy(table, rotated, 6);
    table[5] = static_cast<std::uint8_t>(s.case_at[0] + 1 - s.base);
    for (unsigned trial = 0; trial < 6; ++trial) {
        auto start = r.context(4400 + trial);
        start.x[14] = trial + 15;   // the loop adds its step, then masks
        start.x[12] = 1;
        start.pc = base + 4 * 3;    // dispatch (after the table setup)
        start.x[18] = base + 4 * s.table;
        auto expect = start;
        r.reset_memory();
        const auto stop = base + s.words.size() * 4;
        for (unsigned steps = 0; expect.pc != stop && steps < 100000; ++steps) {
            const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc));
            FX_REQUIRE(testing::oracle_step(expect, word));
        }
        r.reset_memory();
        auto got = start;
        res = r.machine.run(got, code, kReturnToHostPc);
        FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
        got.pc = stop;
        testing::compare_contexts(expect, got, "llvm changed table " + std::to_string(trial));
    }
}

// A bytecode loop can have a 256-entry table with many different handlers
// spread over several KiB. Avoid replicating an exit per handler in each
// region that reaches the dispatch. Repeated entries alone are cheap.
FX_TEST(table_dispatch_wide_interpreter) {
    auto& r = runner();
    for (const unsigned cases : {8u, 160u}) {
        const auto s = make_switch(514, Form::ldrsw_base, Bound::uxtb, cases, 80);
        FX_CHECK(r.run(s.words, r.context(518), "wide switch " + std::to_string(cases)));
        const auto base = r.program_base();
        const BufferCode code(r.code_base(), base + s.words.size() * 4);
        core::Plan plan;
        core::PlanOverrides opts{};
        core::build_plan(base, code, {}, opts, plan);
        FX_CHECK_EQ(plan.tables.size(), cases == 8 ? 1u : 0u);
        FX_CHECK_EQ(plan.wide_switches.size(), cases == 8 ? 0u : 1u);
        opts.table_exits = true;
        core::build_plan(base, code, {}, opts, plan);
        FX_CHECK_EQ(plan.tables.size(), 1u);
        FX_CHECK_EQ(plan.wide_switches.size(), 0u);
    }
}

// Cases outside the region (formation limit): table entries become direct
// exits; the program still runs like the reference.
FX_TEST(table_dispatch_cases_outside_region) {
    auto& r = runner();
    const auto saved = r.machine.options.max_instructions;
    for (unsigned limit : {12u, 20u, 32u}) {
        r.machine.options.max_instructions = limit;
        const auto s = make_switch(500 + limit, Form::ldrsw_base, Bound::cmp_hi, 10, 30);
        FX_CHECK(r.run(s.words, r.context(510 + limit), "outside region " + std::to_string(limit)));
    }
    r.machine.options.max_instructions = saved;
}

// A load can destroy its own index or a hoisted base. Both original cases
// overwrite NZCV, but a rewrite can send the BR into the gap between them.
FX_TEST(table_dispatch_load_alias_and_live_fallback) {
    using namespace a64;
    auto& r = runner();
    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(base);
    for (const unsigned dest : {0u, 8u, 9u}) {
        for (const unsigned extend : {2u, 3u}) {   // W0, UXTW and X0, LSL
            const unsigned pad = dest == 9 ? 16 : 0;   // hoist ADR beyond the BR scan
            std::vector<std::uint32_t> words{
                adr(false, static_cast<int>(4 * (13 + pad)), 9),
            };
            words.insert(words.end(), pad, nop());
            words.insert(words.end(), {
                logic_imm(false, 0, 0, 0, 0, 0, 0),             // and w0, w0, #1
                adr(false, 5 * 4, 10),                           // adr x10, cases
                ldst_reg(0, 1, 0, extend, false, 9, dest),       // ldrb wD, [x9, w0, uxtw] or [x9, x0]
                add_imm(false, true, true, 31, 2, 0),            // cmp w2, #0
                add_shift(true, false, false, 0, dest, 2, 10, 11),
                br(11),
                add_imm(false, true, true, 31, 3, 0), brk(10),   // cases + 0
                csel(true, false, 4, 0, 0, 3, 5), brk(11),       // cases + 8: csel x5, x3, x4, eq
                add_imm(false, true, true, 31, 4, 0), brk(12),   // cases + 16
                4u,                                               // offsets {4, 0}, outside the index range
            });
            std::memcpy(program, words.data(), words.size() * 4);
            const BufferCode code(r.code_base(), base + words.size() * 4);
            if (tables_enabled()) {
                core::Plan plan;
                core::build_plan(base, code, {}, {}, plan);
                FX_REQUIRE(plan.tables.size() == 1);
                const auto& t = plan.tables.front();
                FX_CHECK_EQ(t.by_target, dest != 8);
                FX_CHECK(t.table_reg < 0);
                if (dest != 9) FX_CHECK(t.proven_bounded);
                for (const auto& pi : plan.insts)
                    if (pi.table >= 0) FX_CHECK(pi.flags_live_out);
            }
            r.machine.reset();
            const auto run = [&](unsigned index, unsigned cmp, unsigned stop, bool at_load = false) {
                auto ctx = r.context(7700 + dest);
                ctx.pc = at_load ? base + 4 * (3 + pad) : base;
                ctx.x[9] = base + 4 * (13 + pad);
                ctx.x[10] = base + 4 * (7 + pad);
                ctx.x[0] = index;
                ctx.x[2] = cmp;
                ctx.x[3] = 33;
                ctx.x[4] = 44;
                ctx.nzcv = cmp ? 0x40000000u : 0u;   // stale Z would select the wrong arm
                const auto result = r.machine.run(ctx, code, kReturnToHostPc);
                FX_CHECK(result.ok && result.reason == ExitReason::brk);
                FX_CHECK_EQ(result.arg, stop);
                if (stop == 11) FX_CHECK_EQ(ctx.x[5], cmp ? 44u : 33u);
            };
            run(0, 0, 12);
            run(1, 1, 10);
            program[words.size() - 1] = 0x00020002;   // keep the original translation
            run(0, 0, 11);
            run(0, 1, 11);
            run(2, 0, 11, true);   // enter at LDRB, bypassing the index mask
            r.machine.reset();               // rebuild from the changed table
            run(0, 0, 11);
        }
    }
}

// A second edge into the dispatch block can bypass a perfectly good CMP.
// The third byte is outside the recognized table, but the guest can load it.
FX_TEST(table_dispatch_edge_bypasses_bound) {
    using namespace a64;
    DiffRunner r;
    const auto base = r.program_base();
    r.machine.inline_lookup = false;
    for (const bool bypass : {false, true}) {
        const std::uint32_t words[]{
            bypass ? cbz(true, true, 3, 1) : nop(),
            add_imm(false, true, true, 31, 0, 2), bcond(2, 8),  // cmp w0, #2; b.hs default
            adr(false, 8 * 4, 9), adr(false, 4 * 4, 10),
            ldst_reg(0, 1, 0, 2, false, 9, 8),
            add_shift(true, false, false, 0, 8, 2, 10, 8), br(8),
            brk(10), brk(11), brk(12), 0x00020100,
        };
        std::memcpy(reinterpret_cast<void*>(base), words, sizeof words);
        const BufferCode code(base, base + sizeof words);
        core::Plan plan;
        core::build_plan(base, code, {}, {}, plan);
        FX_REQUIRE(plan.tables.size() == 1);
        FX_CHECK_EQ(plan.tables.front().count, 2u);
        FX_CHECK_EQ(plan.tables.front().proven_bounded, !bypass);
        r.machine.reset();
        for (unsigned index : {0u, 1u, 2u}) {
            auto ctx = r.context(7400 + index);
            ctx.pc = base;
            ctx.x[0] = 0xff00000000000000ull | index;   // only W0 is used
            ctx.x[1] = 1;
            const auto result = r.machine.run(ctx, code, kReturnToHostPc);
            FX_REQUIRE(result.ok && result.reason == ExitReason::brk);
            FX_CHECK_EQ(result.arg, 10u + index);
            if (tables_enabled() && bypass && index == 2) FX_CHECK(result.lookups != 0);
        }
    }
}

// The run-time check: a table rewritten after translation (no retranslation)
// still sends the BR where the guest's own computation points.
FX_TEST(table_dispatch_changed_table) {
    auto& r = runner();
    const auto s = make_switch(4242, Form::ldrsw_base, Bound::cmp_hi, 6, 1);
    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
    std::memcpy(program, s.words.data(), s.words.size() * 4);
    program[s.words.size()] = a64::brk(0xdead);
    const BufferCode code(r.code_base(), base + (s.words.size() + 1) * 4);
    const auto region = translate_region(base, code);
    if (cases_in_region()) {
        // One region holds the dispatch and every case: no exit targets a case.
        for (const auto at : s.case_at) {
            bool covered = false;
            for (const auto& [b, e] : region.guest_ranges) covered |= base + 4 * at >= b && base + 4 * at < e;
            FX_CHECK(covered);
            for (const auto& e : region.exits) FX_CHECK(e.target_pc != base + 4 * at);
            if (core::default_plan_overrides().tier2) {
                bool relocated = false;
                for (const auto& fixup : region.fixups)
                    relocated |= fixup.kind == FixupKind::guest_address_imm64 && fixup.value == base + 4 * at;
                FX_CHECK(relocated);
            }
        }
    }
    // Translate and run once with index 0 (x14 = 0 - step... set directly).
    r.machine.reset();
    auto ctx = r.context(4243);
    ctx.pc = base;
    auto res = r.machine.run(ctx, code, kReturnToHostPc);
    FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
    // Rotate the table entries (the program's code is unchanged; the
    // translation is kept), then run again: compare with the reference.
    std::vector<std::int32_t> entries(s.entries);
    std::memcpy(entries.data(), program + s.table, entries.size() * 4);
    for (std::size_t k = 0; k < entries.size(); ++k) {
        const auto v = entries[(k + 1) % entries.size()];
        std::memcpy(program + s.table + k, &v, 4);
    }
    for (unsigned trial = 0; trial < 6; ++trial) {
        auto start = r.context(4300 + trial);
        start.x[14] = trial;
        start.x[12] = 1;       // one dispatch: start after mov w12
        start.pc = base + 4;
        auto expect = start;
        r.reset_memory();
        const auto stop = base + s.words.size() * 4;
        for (unsigned steps = 0; expect.pc != stop && steps < 100000; ++steps) {
            const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc));
            FX_REQUIRE(testing::oracle_step(expect, word));
        }
        r.reset_memory();
        auto got = start;
        res = r.machine.run(got, code, kReturnToHostPc);
        FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
        got.pc = stop;
        testing::compare_contexts(expect, got, "changed table " + std::to_string(trial));
    }
}

// Apple ld64 relaxes ADRP+ADD into ADR+NOP before an LLVM 32-bit byte-offset
// switch table (`adr x8, table; nop; adr x9, base; ldrsw x10, [x8, x27, lsl #2];
// add x9, x9, x10; br x9`). The NOP must not break table or bound recognition.
FX_TEST(table_dispatch_adr_nop_llvm) {
    auto& r = runner();
    using namespace a64;
    std::vector<std::uint32_t> w;
    w.push_back(movw(false, 2, 0, 40, 12));                         // 0  movz w12, #40
    const auto dispatch = w.size();
    w.push_back(add_imm(false, false, false, 27, 27, 1));           // 1  add w27, w27, #1
    w.push_back(logic_imm(false, 0, 0, 0, 1, 27, 27));              // 2  and w27, w27, #3
    w.push_back(add_imm(false, true, true, 31, 27, 3));             // 3  cmp w27, #3
    const auto b_hi_at = w.size();
    w.push_back(bcond(8, 0));                                       // 4  b.hi default
    const auto adr_tab_at = w.size();
    w.push_back(adr(false, 0, 8));                                  // 5  adr x8, table
    w.push_back(nop());                                             // 6  nop (ld64 relaxation)
    const auto adr_base_at = w.size();
    w.push_back(adr(false, 0, 9));                                  // 7  adr x9, base (self)
    w.push_back(ldst_reg(2, 2, 27, 3, true, 8, 10));                // 8  ldrsw x10, [x8, x27, lsl #2]
    w.push_back(add_shift(true, false, false, 0, 10, 0, 9, 9));     // 9  add x9, x9, x10
    w.push_back(br(9));                                             // 10 br x9
    std::size_t case_at[4]{};
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < 4; ++k) {
        case_at[k] = w.size();
        w.push_back(add_imm(true, false, false, 0, 0, 10 + k * 7));
        to_tail.push_back(w.size());
        w.push_back(b(0));
    }
    const auto def_at = w.size();
    w.push_back(add_imm(true, false, false, 0, 0, 99));
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));             // subs w12, w12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    const auto tab_at = w.size();
    for (unsigned k = 0; k < 4; ++k) {
        const auto off = static_cast<std::int32_t>(4 * (static_cast<std::int64_t>(case_at[k]) - static_cast<std::int64_t>(adr_base_at)));
        w.push_back(static_cast<std::uint32_t>(off));
    }
    const auto end = w.size();
    w[b_hi_at] = bcond(8, static_cast<std::int32_t>(def_at) - static_cast<std::int32_t>(b_hi_at));
    w[adr_tab_at] = adr(false, static_cast<std::int32_t>(4 * (tab_at - adr_tab_at)), 8);
    for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
    w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));

    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
    std::memcpy(program, w.data(), w.size() * 4);
    program[w.size()] = brk(0xdead);
    const BufferCode code(r.code_base(), base + (w.size() + 1) * 4);
    const auto region = translate_region(base, code);
    if (cases_in_region()) {
        for (const auto at : case_at) {
            bool covered = false;
            for (const auto& [b0, e0] : region.guest_ranges) covered |= base + 4 * at >= b0 && base + 4 * at < e0;
            FX_CHECK(covered);
        }
    }
    auto ctx = r.context(9191);
    FX_CHECK(r.run(w, ctx, "adr+nop llvm table"));
}

// V8 15 JSDispatchTable pattern: stride-16 entries indexed by `handle >> 8`
// with in-place base advance (`add x20, x20, x2, lsl #4`) and overwritten
// index (`ldr x2, [x20]; mov x17, x2; br x17`). Must hit table_shadow.
FX_TEST(table_dispatch_stride16_shadow) {
    auto& r = runner();
    using namespace a64;
    std::vector<std::uint32_t> w;
    w.push_back(movw(false, 2, 0, 40, 12));                         // 0  movz w12, #40
    const auto dispatch = w.size();
    w.push_back(add_imm(true, false, false, 14, 14, 1));            // 1  add x14, x14, #1
    w.push_back(logic_imm(true, 0, 1, 0, 2, 14, 14));               // 2  and x14, x14, #7
    w.push_back(bitfield(true, 2, 56, 55, 14, 4));                  // 3  lsl x4, x14, #8 (dispatch handle)
    w.push_back(logic_shift(true, 1, 0, false, 18, 0, 31, 20));     // 4  mov x20, x18 (table base)
    w.push_back(bitfield(true, 2, 8, 63, 4, 2));                    // 5  lsr x2, x4, #8
    w.push_back(add_shift(true, false, false, 0, 2, 4, 20, 20));    // 6  add x20, x20, x2, lsl #4
    w.push_back(ldst_uimm(3, 1, 0, 20, 2));                         // 7  ldr x2, [x20]
    w.push_back(logic_shift(true, 1, 0, false, 2, 0, 31, 17));      // 8  mov x17, x2
    w.push_back(br(17));                                            // 9  br x17
    std::size_t case_at[4]{};
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < 4; ++k) {
        case_at[k] = w.size();
        w.push_back(add_imm(true, false, false, 0, 0, 3 + k * 5));
        to_tail.push_back(w.size());
        w.push_back(b(0));
    }
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    if (w.size() & 1) w.push_back(0);
    const auto tab_at = w.size();
    const auto base = r.program_base();
    for (unsigned k = 0; k < 8; ++k) {
        const auto target = base + 4 * case_at[k % 4];
        w.push_back(static_cast<std::uint32_t>(target));
        w.push_back(static_cast<std::uint32_t>(target >> 32));
        w.push_back(0x12345678u + k);   // second 8-byte metadata word of stride-16 entry
        w.push_back(0);
    }
    const auto end = w.size();
    for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
    w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));

    auto start = r.context(9292);
    start.x[18] = base + 4 * tab_at;
    FX_CHECK(r.run(w, start, "stride16 table dispatch"));

    // High indices (e.g. V8 JSDispatchTable handles >= kTableShadowSlots) with
    // adjusted base pointer must also execute identically to the oracle.
    const std::uint64_t high_idx = kTableShadowSlots + 37u;
    std::vector<std::uint32_t> w2 = w;
    // Replace `and x14, x14, #7` with `and x14, x14, #7; add x14, x14, #high_idx` via x15 holding high_idx.
    w2[2] = logic_imm(true, 0, 1, 0, 2, 14, 14);
    w2.insert(w2.begin() + 3, add_shift(true, false, false, 0, 15, 0, 14, 14));   // add x14, x14, x15
    // Re-patch branches shifted by +1 instruction (case_at and tail shifted by +1).
    for (unsigned k = 0; k < 4; ++k) w2[to_tail[k] + 1] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(to_tail[k]));
    w2[tail + 2] = bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(tail + 2));
    w2[to_end + 1] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));
    // Re-adjust table entries for the +1 shift (aligned to 8 bytes if needed).
    FX_REQUIRE(w2.size() == w.size() + 1);
    const std::size_t tab2 = tab_at + 1;
    // Ensure 8-byte alignment isn't needed (x64 unaligned ok), update targets by +4.
    for (unsigned k = 0; k < 8; ++k) {
        const auto target = base + 4 * (case_at[k % 4] + 1);
        w2[tab2 + 4 * k + 0] = static_cast<std::uint32_t>(target);
        w2[tab2 + 4 * k + 1] = static_cast<std::uint32_t>(target >> 32);
    }
    auto start2 = r.context(9393);
    start2.x[15] = high_idx;
    start2.x[18] = (base + 4 * tab2) - high_idx * 16u;
    FX_CHECK(r.run(w2, start2, "stride16 high-index dispatch"));
}

// Wave F1: Clang/LLVM switch with LSL #2 (`ldrsw x10, [x8, x11, lsl #2]`) and
// unmodified index whose case span exceeds kMaxTargetSpan (16 KiB) — Cycles
// SVM shader pattern. Must use indexed dispatch (not target-span rejected),
// AND must also recognize image-code switches whose cases exceed window_forward.
FX_TEST(table_dispatch_lsl_wide_span) {
    auto& r = runner();
    using namespace a64;
    std::vector<std::uint32_t> w;
    w.push_back(movw(false, 2, 0, 32, 12));                         // 0  movz w12, #32
    const auto dispatch = w.size();
    w.push_back(add_imm(false, false, false, 11, 11, 1));           // 1  add w11, w11, #1 (zero-extends x11)
    w.push_back(logic_imm(false, 0, 0, 0, 1, 11, 11));              // 2  and w11, w11, #3
    w.push_back(add_imm(false, true, true, 31, 11, 3));             // 3  cmp w11, #3
    const auto b_hi_at = w.size();
    w.push_back(bcond(8, 0));                                       // 4  b.hi default
    const auto adr_tab_at = w.size();
    w.push_back(adr(false, 0, 8));                                  // 5  adr x8, table
    const auto adr_base_at = w.size();
    w.push_back(adr(false, 0, 9));                                  // 6  adr x9, base
    w.push_back(ldst_reg(2, 2, 11, 3, true, 8, 10));                // 7  ldrsw x10, [x8, x11, lsl #2]
    w.push_back(add_shift(true, false, false, 0, 10, 0, 9, 9));     // 8  add x9, x9, x10
    w.push_back(br(9));                                             // 9  br x9
    std::size_t case_at[4]{};
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < 4; ++k) {
        case_at[k] = w.size();
        w.push_back(add_imm(true, false, false, 0, 0, 5 + k * 3));
        to_tail.push_back(w.size());
        w.push_back(b(0));
        // Pad > 4200 words (~16.8 KiB) after case 0 so hi_t - lo_t > kMaxTargetSpan (16 KiB).
        if (k == 0) w.insert(w.end(), 4200, nop());
    }
    const auto def_at = w.size();
    w.push_back(add_imm(true, false, false, 0, 0, 77));
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));             // subs w12, w12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    const auto tab_at = w.size();
    for (unsigned k = 0; k < 4; ++k) {
        const auto off = static_cast<std::int32_t>(4 * (static_cast<std::int64_t>(case_at[k]) - static_cast<std::int64_t>(adr_base_at)));
        w.push_back(static_cast<std::uint32_t>(off));
    }
    const auto end = w.size();
    w[b_hi_at] = bcond(8, static_cast<std::int32_t>(def_at) - static_cast<std::int32_t>(b_hi_at));
    w[adr_tab_at] = adr(false, static_cast<std::int32_t>(4 * (tab_at - adr_tab_at)), 8);
    for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
    w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));

    // 1. Full region (unbounded): indexed dispatch handles >16 KiB span with 0 lookups.
    FX_CHECK(r.run(w, r.context(0xf501), "lsl wide span"));
    if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);

    // 2. Synthetic window_forward = 8192 (Mach-O without .pdata): cases past
    //    8 KiB become linkable direct exits instead of rejecting the table.
    const auto saved_fwd = r.machine.options.window_forward;
    const auto saved_bwd = r.machine.options.window_backward;
    r.machine.options.window_forward = 8192;
    r.machine.options.window_backward = 2048;
    FX_CHECK(r.run(w, r.context(0xf502), "lsl wide span windowed"));
    if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);
    r.machine.options.window_forward = saved_fwd;
    r.machine.options.window_backward = saved_bwd;
}

// Wave M2 / O2: Explicit regression test for interleaved 16-byte table_shadow
// (kTableShadowSlots = 8192) even when no_shadows is enabled by default, plus
// Wave O1 wide-arm switch direct exits preserving live NZCV into a case.
FX_TEST(table_dispatch_interleaved_shadow_explicit) {
    auto& r = runner();
    core::PlanOverrides o = core::default_plan_overrides();
    o.no_shadows = false;
    core::set_overrides_for_testing(&o);
    struct Guard {
        ~Guard() { core::set_overrides_for_testing(nullptr); }
    } guard;
    for (const unsigned offset : {0u, 2000u, static_cast<unsigned>(kTableShadowSlots)}) {
        const auto s = make_heap_switch(8100 + offset, r.program_base(), 5, 32, offset, false, false);
        auto start = r.context(8200 + offset);
        start.x[18] = r.program_base() + 4 * s.table;
        FX_CHECK(r.run(s.words, start, "explicit shadow +" + std::to_string(offset)));
        if (offset + 16 <= kTableShadowSlots) {
            FX_CHECK(r.last.shadow_misses >= 1u);
            FX_CHECK_EQ(r.last.lookups, 0u);
        }
    }

    // Wave O1: Wide-gap C++ switch (> 256 B between cases -> linkable direct exits)
    // where case 0 reads incoming NZCV from the bounds CMP via CSEL (tests raw_ok
    // in e_table_branch + normalize_entry_flags on the target region).
    using namespace a64;
    std::vector<std::uint32_t> w;
    w.push_back(movw(false, 2, 0, 16, 12));                         // 0  mov w12, #16
    const auto dispatch = w.size();
    w.push_back(add_imm(false, false, false, 11, 11, 1));           // 1  add w11, w11, #1
    w.push_back(logic_imm(false, 0, 0, 0, 1, 11, 11));              // 2  and w11, w11, #3
    w.push_back(add_imm(false, true, true, 31, 11, 3));             // 3  cmp w11, #3 (sets NZCV!)
    const auto b_hi_at = w.size();
    w.push_back(bcond(8, 0));                                       // 4  b.hi default
    const auto adr_tab_at = w.size();
    w.push_back(adr(false, 0, 8));                                  // 5  adr x8, table
    const auto adr_base_at = w.size();
    w.push_back(adr(false, 0, 9));                                  // 6  adr x9, base
    w.push_back(ldst_reg(2, 2, 11, 3, true, 8, 10));                // 7  ldrsw x10, [x8, x11, lsl #2]
    w.push_back(add_shift(true, false, false, 0, 10, 0, 9, 9));     // 8  add x9, x9, x10
    w.push_back(br(9));                                             // 9  br x9
    std::size_t case_at[4]{};
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < 4; ++k) {
        case_at[k] = w.size();
        // Read NZCV from CMP w11, #3 right at case entry!
        w.push_back(csel(true, false, 1, 0, 0, 0, 0));              // csel x0, x0, x1, eq (true iff w11==3)
        w.push_back(add_imm(true, false, false, 0, 0, 1 + k * 2));
        to_tail.push_back(w.size());
        w.push_back(b(0));
        // 80 NOPs (320 B > 256 B) between cases so Wave O1 keeps cases as linkable direct exits.
        w.insert(w.end(), 80, nop());
    }
    const auto def_at = w.size();
    w.push_back(add_imm(true, false, false, 0, 0, 77));
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    const auto tab_at = w.size();
    for (unsigned k = 0; k < 4; ++k) {
        const auto off = static_cast<std::int32_t>(4 * (static_cast<std::int64_t>(case_at[k]) - static_cast<std::int64_t>(adr_base_at)));
        w.push_back(static_cast<std::uint32_t>(off));
    }
    const auto end = w.size();
    w[b_hi_at] = bcond(8, static_cast<std::int32_t>(def_at) - static_cast<std::int32_t>(b_hi_at));
    w[adr_tab_at] = adr(false, static_cast<std::int32_t>(4 * (tab_at - adr_tab_at)), 8);
    for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
    w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));
    FX_CHECK(r.run(w, r.context(8300), "wave o1 wide-gap switch raw nzcv"));
    if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);
}

// Wave T2a: Hoisted table pointer with dynamic target verification.
// Verifies 0 lookups on the fast path AND exact fallback when xT is switched to a
// different table dynamically at runtime.
FX_TEST(table_dispatch_hoisted_guarded) {
    auto& r = runner();
    using namespace a64;
    std::vector<std::uint32_t> w;
    w.push_back(movw(false, 2, 0, 24, 12));                         // 0  movz w12, #24
    const auto adr_tab1_at = w.size();
    w.push_back(adr(false, 0, 8));                                  // 1  adr x8, table1 (hoisted before loop!)
    const auto adr_tab2_at = w.size();
    w.push_back(adr(false, 0, 13));                                 // 2  adr x13, table2
    const auto dispatch = w.size();
    w.push_back(add_imm(false, false, false, 11, 11, 1));           // 3  add w11, w11, #1
    w.push_back(logic_imm(false, 0, 0, 0, 1, 11, 11));              // 4  and w11, w11, #3
    w.push_back(add_imm(false, true, true, 31, 11, 3));             // 5  cmp w11, #3
    const auto b_hi_at = w.size();
    w.push_back(bcond(8, 0));                                       // 6  b.hi default
    const auto adr_base_at = w.size();
    w.push_back(adr(false, 0, 9));                                  // 7  adr x9, base
    w.push_back(ldst_reg(2, 2, 11, 3, true, 8, 10));                // 8  ldrsw x10, [x8, x11, lsl #2]
    w.push_back(add_shift(true, false, false, 0, 10, 0, 9, 9));     // 9  add x9, x9, x10
    w.push_back(br(9));                                             // 10 br x9
    std::size_t case_at[4]{};
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < 4; ++k) {
        case_at[k] = w.size();
        w.push_back(add_imm(true, false, false, 0, 0, 10 + k * 7));
        to_tail.push_back(w.size());
        w.push_back(b(0));
    }
    // With tableexits, all four original destinations enter the lookup
    // cache before the swap. Only table2 can reach this fifth case.
    const auto new_case = w.size();
    w.push_back(add_imm(true, false, false, 0, 0, 73));
    to_tail.push_back(w.size());
    w.push_back(b(0));
    const auto def_at = w.size();
    w.push_back(add_imm(true, false, false, 0, 0, 99));
    const auto tail = w.size();
    // If x15 != 0 and w12 == 12, swap x8 to table2 to exercise the computed-target fallback.
    w.push_back(add_imm(false, true, true, 31, 12, 12));            // cmp w12, #12
    w.push_back(csel(true, false, 8, 0, 0, 13, 14));                // csel x14, x13, x8, eq (rn=13, rm=8)
    w.push_back(add_imm(true, true, true, 31, 15, 0));              // cmp x15, #0
    w.push_back(csel(true, false, 8, 1, 0, 14, 8));                 // csel x8, x14, x8, ne (rn=14, rm=8)
    w.push_back(add_imm(false, true, true, 12, 12, 1));             // subs w12, w12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
    const auto to_end = w.size();
    w.push_back(b(0));
    const auto tab1_at = w.size();
    for (unsigned k = 0; k < 4; ++k) {
        const auto off = static_cast<std::int32_t>(4 * (static_cast<std::int64_t>(case_at[k]) - static_cast<std::int64_t>(adr_base_at)));
        w.push_back(static_cast<std::uint32_t>(off));
    }
    const auto tab2_at = w.size();
    for (unsigned k = 0; k < 4; ++k) {
        const auto target = k == 0 ? new_case : case_at[3 - k];
        const auto off = static_cast<std::int32_t>(4 * (static_cast<std::int64_t>(target) - static_cast<std::int64_t>(adr_base_at)));
        w.push_back(static_cast<std::uint32_t>(off));
    }
    const auto end = w.size();
    w[b_hi_at] = bcond(8, static_cast<std::int32_t>(def_at) - static_cast<std::int32_t>(b_hi_at));
    w[adr_tab1_at] = adr(false, static_cast<std::int32_t>(4 * (tab1_at - adr_tab1_at)), 8);
    w[adr_tab2_at] = adr(false, static_cast<std::int32_t>(4 * (tab2_at - adr_tab2_at)), 13);
    for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
    w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));

    // 1. Fast path: x15 = 0 keeps x8 == table1 for all 24 iterations -> 0 lookups.
    auto ctx1 = r.context(0x72a1);
    ctx1.x[15] = 0;
    FX_CHECK(r.run(w, ctx1, "hoisted guarded fast path"));
    if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);

    // 2. Dynamic table swap: x15 = 1 switches x8 to table2 mid-loop -> guard falls back accurately.
    auto ctx2 = r.context(0x72a2);
    ctx2.x[15] = 1;
    FX_CHECK(r.run(w, ctx2, "hoisted guarded fallback swap"));
    if (tables_enabled()) FX_CHECK(r.last.lookups >= 1u);
}

// ---- switches too wide for a host table (Plan::wide_switches) ---------------------

namespace {

struct WideShape {
    bool absolute{};            // Go: a table of handler addresses; else CPython: (handler - base) / 4
    unsigned entries{}, handlers{};
    unsigned handler_words{};   // each handler is padded to this many words
    unsigned gap{};             // extra words after handler 9
    bool index_dead{};          // absolute only: the load overwrites its index
    bool hoisted{};             // absolute only: x1 is set up before the loop, tst x5, #1 in its place
};

struct WideProgram {
    std::vector<std::uint32_t> words;
    std::size_t load{}, br{}, deflt{}, table{};   // word indices
    std::vector<std::size_t> handler_at;
    WideShape shape;
    [[nodiscard]] std::size_t handler_of(unsigned entry) const { return handler_at[entry % shape.handlers]; }
};

// mov w12, #iterations
// dispatch, CPython 3.11 (_PyEval_EvalFrameDefault):
//   add w23, w23, #3; uxtb w23, w23
//   adr x11, table; ldrsw x8, [x11, w23, uxtw #2]; adr x11, base; add x8, x11, x8, lsl #2; br x8
// dispatch, Go:
//   add x5, x5, #7; and x0, x5, #511; cmp x0, #entries-1; b.hi default
//   adrp x1, table; add x1, x1, #lo12; ldr x27, [x1, x0, lsl #3]; br x27      (index_dead: ldr x0, ...; br x0)
// handler k: add x2, x2, #k+1; csel x3, x2, x3, ne; eor x4, x4, x2; b tail; nops
// default:   add x2, x2, #4000
// tail:      subs w12, w12, #1; b.ne dispatch; b end
// table:     entry k is handler k % handlers
WideProgram make_wide_switch(std::uint64_t program_base, const WideShape& shape, unsigned iterations, bool copies = false) {
    using namespace a64;
    WideProgram s;
    s.shape = shape;
    auto& w = s.words;
    const auto rel = [](std::size_t from, std::size_t to) {
        return static_cast<std::int32_t>(to) - static_cast<std::int32_t>(from);
    };
    w.push_back(movw(false, 2, 0, iterations, 12));
    std::size_t to_default = SIZE_MAX, table_def = w.size(), base_def = 0;
    if (shape.hoisted) w.insert(w.end(), 2, 0);                               // adrp x1; add x1 (patched)
    const auto dispatch = w.size();
    const auto copy_pins = [&] {
        if (!copies) return;
        for (const unsigned g : {26u, 25u, 10u, shape.absolute ? 28u : 27u, 9u, 24u})
            w.push_back(logic_shift(true, 1, 0, false, (g == 26 || g == 10 || g == 9) ? 20 : 19, 0, 31, g));
        w.push_back(bitfield(true, 0, 0, 31, 21, 22));                         // sxtw x22, w21
    };
    if (shape.absolute) {
        w.push_back(add_imm(true, false, false, 5, 5, 7));
        w.push_back(logic_imm(true, 0, 1, 0, 8, 5, 0));                       // and x0, x5, #511
        w.push_back(add_imm(true, true, true, 31, 0, shape.entries - 1));     // cmp x0, #entries-1
        to_default = w.size();
        w.push_back(0);                                                        // b.hi default (patched)
        copy_pins();
        if (shape.hoisted) {
            w.push_back(logic_imm(true, 3, 1, 0, 0, 5, 31));                   // tst x5, #1: read by the handlers only
        } else {
            table_def = w.size();
            w.insert(w.end(), 2, 0);                                           // adrp x1; add x1 (patched)
        }
        const unsigned target = shape.index_dead ? 0 : 27;
        s.load = w.size();
        w.push_back(ldst_reg(3, 1, 0, 3, true, 1, target));
        s.br = w.size();
        w.push_back(br(target));
    } else {
        w.push_back(add_imm(false, false, false, 23, 23, 3));
        w.push_back(bitfield(false, 2, 0, 7, 23, 23));                        // uxtb w23, w23
        copy_pins();
        table_def = w.size();
        w.push_back(0);                                                        // adr x11, table (patched)
        s.load = w.size();
        w.push_back(ldst_reg(2, 2, 23, 2, true, 11, 8));
        base_def = w.size();
        w.push_back(0);                                                        // adr x11, base (patched)
        w.push_back(add_shift(true, false, false, 0, 8, 2, 11, 8));
        s.br = w.size();
        w.push_back(br(8));
    }
    std::vector<std::size_t> to_tail;
    for (unsigned k = 0; k < shape.handlers; ++k) {
        s.handler_at.push_back(w.size());
        w.push_back(add_imm(true, false, false, 2, 2, k + 1));
        w.push_back(csel(true, false, 3, 1, 0, 2, 3));                        // reads the dispatch's flags
        w.push_back(logic_shift(true, 2, 0, false, 2, 0, 4, 4));
        to_tail.push_back(w.size());
        w.push_back(0);
        w.insert(w.end(), shape.handler_words - 4 + (k == 9 ? shape.gap : 0), nop());
    }
    s.deflt = w.size();
    w.push_back(add_imm(true, false, false, 2, 2, 4000));
    const auto tail = w.size();
    w.push_back(add_imm(false, true, true, 12, 12, 1));                       // subs w12, w12, #1
    w.push_back(bcond(1, rel(w.size(), dispatch)));
    const auto to_end = w.size();
    w.push_back(0);
    if (w.size() & 1) w.push_back(0);   // 8-byte aligned entries
    s.table = w.size();
    for (unsigned k = 0; k < shape.entries; ++k) {
        if (shape.absolute) {
            const auto target = program_base + 4 * s.handler_of(k);
            w.push_back(static_cast<std::uint32_t>(target));
            w.push_back(static_cast<std::uint32_t>(target >> 32));
        } else {
            w.push_back(static_cast<std::uint32_t>(rel(s.handler_at[0], s.handler_of(k))));
        }
    }
    for (const auto at : to_tail) w[at] = b(rel(at, tail));
    w[to_end] = b(rel(to_end, w.size()));
    if (shape.absolute) {
        const auto table_pc = program_base + 4 * s.table, def_pc = program_base + 4 * table_def;
        w[to_default] = bcond(8, rel(to_default, s.deflt));
        w[table_def] = adr(true, static_cast<std::int32_t>((table_pc >> 12) - (def_pc >> 12)), 1);
        w[table_def + 1] = add_imm(true, false, false, 1, 1, static_cast<unsigned>(table_pc & 0xfff));
    } else {
        w[table_def] = adr(false, 4 * rel(table_def, s.table), 11);
        w[base_def] = adr(false, 4 * rel(base_def, s.handler_at[0]), 11);
    }
    return s;
}

// 27 KiB of handlers, as CPython 3.11's switch.
constexpr WideShape kCPython{false, 256, 182, 37};

// The default knobs, whatever TRANSMUTE_FX_CORE says about tables.
struct WideKnobs {
    core::PlanOverrides overrides = core::default_plan_overrides();
    core::ScopedDispatchPolicyForTesting policy{""};
    explicit WideKnobs(bool no_wide_switch = false) {
        overrides.no_tables = overrides.table_exits = false;
        overrides.no_shadows = true;   // else a heap table's shadow can take the Go form
        overrides.no_wide_switch = no_wide_switch;
        core::set_overrides_for_testing(&overrides);
    }
    ~WideKnobs() { core::set_overrides_for_testing(nullptr); }
};

// Writes the program (and BRK) for a run without DiffRunner::run's reset.
BufferCode place(DiffRunner& r, const WideProgram& s) {
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, s.words.data(), s.words.size() * 4);
    program[s.words.size()] = a64::brk(0xdead);
    return BufferCode(r.code_base(), r.program_base() + (s.words.size() + 1) * 4);
}

// The program in memory from `start` (pc included) on the translations and
// shadows the machine has, against the oracle.
RunResult rerun(DiffRunner& r, const WideProgram& s, const BufferCode& code, const GuestContext& start, const std::string& label) {
    const auto end = r.program_base() + s.words.size() * 4;
    auto expect = start, got = start;
    r.reset_memory();
    for (unsigned steps = 0; expect.pc != end; ++steps) {
        std::uint32_t word = 0;
        if (steps == 200000 || !code.read(expect.pc, word) || !testing::oracle_step(expect, word)) {
            testing::report_failure(__FILE__, __LINE__, label + ": oracle failed");
            return {};
        }
    }
    r.reset_memory();
    const auto res = r.machine.run(got, code, kReturnToHostPc);
    FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
    got.pc = end;
    testing::compare_contexts(expect, got, label);
    return res;
}

const core::PlanInst* find_br(const core::Plan& plan, std::uint64_t pc) {
    for (const auto& pi : plan.insts)
        if (pi.pc == pc && !pi.segment) return &pi;
    return nullptr;
}

// The dispatch is planned as a wide switch and its region holds nothing per handler.
void check_wide_region(DiffRunner& r, const WideProgram& s, const core::PlanOverrides& overrides, const std::string& label) {
    const auto base = r.program_base();
    const auto code = place(r, s);
    core::Plan plan;
    core::build_plan(base, code, {}, overrides, plan);
    FX_CHECK(plan.tables.empty());
    FX_REQUIRE(plan.wide_switches.size() == 1);
    FX_CHECK_EQ(plan.wide_switches[0].table, base + 4 * s.table);
    FX_CHECK_EQ(plan.wide_switches[0].count, s.shape.entries);
    FX_CHECK_EQ(plan.wide_switches[0].handlers, s.shape.handlers);
    const auto* br = find_br(plan, base + 4 * s.br);
    FX_REQUIRE(br);
    FX_CHECK_EQ(br->wide_switch, 0);
    FX_CHECK_EQ(br->shadow_base, -1);
    FX_CHECK_EQ(br->shadow_index, s.shape.index_dead ? -1 : s.shape.absolute ? 0 : 23);
    const auto region = translate_region(base, code);
    for (const auto& e : region.exits) {
        FX_CHECK_EQ(e.ic_offset, 0u);
        for (const auto at : s.handler_at) FX_CHECK(e.target_pc != base + 4 * at);
    }
    if (region.code.size() > 1024)
        testing::report_failure(__FILE__, __LINE__, label + ": " + std::to_string(region.code.size()) + " bytes of code");
}

} // namespace

// CPython's bytecode switch: every entry goes through the table shadow, with
// no lookup, no inline cache and no exit per handler. A second run on the
// same translations misses once (its first BR makes the shadow the thread's).
FX_TEST(table_dispatch_wide_shadow_cpython) {
    auto& r = runner();
    const WideKnobs knobs;
    const auto s = make_wide_switch(r.program_base(), kCPython, 600);
    check_wide_region(r, s, knobs.overrides, "cpython switch");
    auto start = r.context(0xc311);
    start.pc = r.program_base();
    FX_CHECK(r.run(s.words, start, "cpython switch"));
    FX_CHECK_EQ(r.last.shadow_misses, s.shape.entries);
    FX_CHECK_EQ(r.last.lookups, 0u);
    FX_CHECK_EQ(r.last.ic_fills, 0u);
    const auto code = place(r, s);
    auto res = rerun(r, s, code, start, "cpython switch again");
    FX_CHECK_EQ(res.shadow_misses, 1u);
    FX_CHECK_EQ(res.lookups, 0u);
    FX_CHECK_EQ(res.translations, 0u);
    // The table rewritten under the translations: entries moved by one, and
    // one into the middle of a handler.
    auto* table = reinterpret_cast<std::int32_t*>(static_cast<std::uintptr_t>(r.program_base())) + s.table;
    for (unsigned k = 0; k < s.shape.entries; ++k)
        table[k] = static_cast<std::int32_t>(s.handler_of(k + 1)) - static_cast<std::int32_t>(s.handler_at[0]);
    table[7] = static_cast<std::int32_t>(s.handler_at[3] + 1) - static_cast<std::int32_t>(s.handler_at[0]);
    rerun(r, s, code, start, "cpython switch rewritten");
    rerun(r, s, code, start, "cpython switch rewritten again");
}

// Go's switches: a table of 300 handler addresses after `cmp; b.hi`, both
// under and over the span a dense host table can cover, also with a first
// cluster of cases far from the rest; few handlers very far apart; and the
// table address set up before the loop.
// Indices past the table take the default without touching the shadow.
FX_TEST(table_dispatch_wide_shadow_go) {
    auto& r = runner();
    const WideKnobs knobs;
    for (const WideShape& shape : {WideShape{true, 300, 300, 5}, WideShape{true, 300, 300, 16},
                                   WideShape{true, 300, 300, 5, 1000}, WideShape{true, 300, 300, 16, 1000},
                                   WideShape{true, 40, 40, 128}, WideShape{true, 300, 300, 16, 0, false, true}}) {
        const auto label = "go switch " + std::to_string(shape.handlers) + "x" + std::to_string(shape.handler_words) +
                           "+" + std::to_string(shape.gap) + (shape.hoisted ? " hoisted" : "");
        const auto s = make_wide_switch(r.program_base(), shape, 600);
        check_wide_region(r, s, knobs.overrides, label);
        auto start = r.context(0x6060);
        start.pc = r.program_base();
        FX_CHECK(r.run(s.words, start, label));
        FX_CHECK_EQ(r.last.shadow_misses, shape.entries);
        FX_CHECK_EQ(r.last.lookups, 0u);
        FX_CHECK_EQ(r.last.ic_fills, 0u);
        const auto code = place(r, s);
        const auto res = rerun(r, s, code, start, label + " again");
        FX_CHECK_EQ(res.shadow_misses, 1u);
        FX_CHECK_EQ(res.lookups, 0u);
        FX_CHECK_EQ(res.translations, 0u);
        // abiflags,brdeadflags: the handlers still get the dispatch's flags (no ADR in the hoisted form's block).
        core::set_p2_knobs_for_testing(core::codegen_p2_knob_bits() | core::knob_abi_flags | core::knob_br_flags_dead);
        const bool same = r.run(s.words, start, label + " brdeadflags");
        core::set_p2_knobs_for_testing(~0u);
        FX_CHECK(same);
    }
}

// Entered at the load, past the bound check: any 64-bit index stays inside
// the shadow (it is masked to a slot), and two entries that share a slot
// each reach their own handler.
FX_TEST(table_dispatch_wide_shadow_any_index) {
    auto& r = runner();
    const WideKnobs knobs;
    const auto s = make_wide_switch(r.program_base(), {true, 300, 300, 16}, 1);
    const auto code = place(r, s);
    r.machine.reset();
    core::Plan plan;
    core::build_plan(r.program_base() + 4 * s.load, code, {}, knobs.overrides, plan);
    const auto* br = find_br(plan, r.program_base() + 4 * s.br);
    FX_REQUIRE(br);
    FX_CHECK_EQ(br->shadow_index, 0);
    const auto run = [&](std::uint64_t index, unsigned entry) {
        auto start = r.context(0x9000 + entry);
        start.pc = r.program_base() + 4 * s.load;
        start.x[0] = index;
        start.x[1] = r.program_base() + 4 * s.table + 8 * entry - 8 * index;
        start.x[12] = 1;
        return rerun(r, s, code, start, "index " + std::to_string(index) + " entry " + std::to_string(entry));
    };
    FX_CHECK_EQ(run(5, 5).shadow_misses, 1u);
    FX_CHECK_EQ(run(kTableShadowSlots + 5, 5).lookups, 0u);
    for (const auto index : {std::uint64_t{5}, std::uint64_t{kTableShadowSlots} + 5, (std::uint64_t{1} << 40) + 5,
                             ~std::uint64_t{0}, std::uint64_t{1} << 63, std::uint64_t{kTableShadowSlots} - 1})
        for (const unsigned entry : {5u, 6u, 299u, 0u}) run(index, entry);
}

// One dispatch at a time on a shadow made by hand: the target is compared
// exactly (null, 1 and the inside of an instruction never match), a slot of
// another table's shadow that holds the target is as good as one's own, and
// a disabled slot or another table's shadow goes to the lookup.
FX_TEST(table_dispatch_wide_shadow_exact_target) {
    auto& r = runner();
    const WideKnobs knobs;
    const auto s = make_wide_switch(r.program_base(), {true, 300, 300, 16}, 1);
    const auto base = r.program_base();
    const auto code = place(r, s);
    r.machine.reset();
    const auto* host = r.machine.entry_for(base + 4 * s.load, code);
    const auto handler = base + 4 * s.handler_at[17];
    const auto* handler_host = r.machine.entry_for(handler, code);
    const auto other = base + 4 * s.handler_at[18];
    const auto* other_host = r.machine.entry_for(other, code);
    FX_REQUIRE(host && handler_host && other_host);
    constexpr std::uint64_t kSlot = 42;
    const auto key = base + 4 * s.table;
    std::vector<std::uint64_t> shadow(2 + 2 * kTableShadowSlots);
    // One BR to `target`; the slot holds {pc, entry} (null: the miss stub), in the shadow of `table`.
    const auto once = [&](std::uint64_t target, std::uint64_t pc, const void* entry, std::uint64_t table, unsigned retry) {
        r.reset_memory();
        auto ctx = r.context(0x4242);
        r.machine.prepare(ctx);
        const auto miss = ctx.table_shadow[-1];
        shadow[1] = miss;
        shadow[2 + 2 * kSlot] = pc;
        shadow[2 + 2 * kSlot + 1] = entry ? reinterpret_cast<std::uint64_t>(entry) : miss;
        ctx.table_shadow = shadow.data() + 2;
        ctx.table_shadow_base = table;
        ctx.table_shadow_retry = retry;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(r.data_base())), &target, 8);
        ctx.x[0] = kSlot;
        ctx.x[1] = r.data_base() - 8 * kSlot;
        ctx.x[2] = 0;
        ctx.x[12] = 1;
        ctx.pc = base + 4 * s.load;
        r.machine.enter(ctx, host);
        return ctx;
    };
    const auto reason = [](const GuestContext& ctx) { return static_cast<ExitReason>(ctx.exit_reason); };
    // Hits, in its own shadow and in another table's.
    for (const auto table : {key, std::uint64_t{0x1234}}) {
        const auto ctx = once(handler, handler, handler_host, table, 9);
        FX_CHECK_EQ(ctx.x[2], 18u);
        FX_CHECK_EQ(ctx.x[27], handler);
        FX_CHECK_EQ(ctx.table_shadow_retry, 9u);
    }
    // An empty slot, another target and a dead entry: the miss stub gets the target and the slot.
    for (const auto pc : {std::uint64_t{0}, other, handler}) {
        const auto ctx = once(handler, pc, pc == other ? other_host : nullptr, key, 9);
        FX_CHECK(reason(ctx) == ExitReason::table_shadow);
        FX_CHECK_EQ(ctx.pc, handler);
        FX_CHECK_EQ(ctx.exit_arg, kSlot);
        FX_CHECK_EQ(ctx.x[2], 0u);
    }
    // Targets that are no instruction, also against the marks of empty (0) and disabled (1) slots.
    for (const auto target : {std::uint64_t{0}, std::uint64_t{1}, handler + 1, handler + 2, handler + (std::uint64_t{1} << 32)})
        for (const auto pc : {std::uint64_t{0}, std::uint64_t{1}, handler}) {
            const auto ctx = once(target, pc, pc == handler ? handler_host : nullptr, key, 9);
            const bool lookup = pc == 1 && target != 1;   // disabled
            FX_CHECK(reason(ctx) == (lookup ? ExitReason::lookup_miss : ExitReason::table_shadow));
            FX_CHECK_EQ(ctx.pc, target);
            FX_CHECK_EQ(ctx.x[2], 0u);
        }
    // A disabled slot, and another table's shadow: the lookup finds the handler.
    auto ctx = once(handler, 1, nullptr, key, 9);
    FX_CHECK_EQ(ctx.x[2], 18u);
    ctx = once(handler, other, other_host, 0x1234, 9);
    FX_CHECK_EQ(ctx.x[2], 18u);
    FX_CHECK_EQ(ctx.table_shadow_base, std::uint64_t{0x1234});
    FX_CHECK_EQ(ctx.table_shadow_retry, 8u);
    // Often enough, and this table becomes the thread's.
    ctx = once(handler, other, other_host, 0x1234, 1);
    FX_CHECK(reason(ctx) == ExitReason::table_shadow);
    FX_CHECK_EQ(ctx.table_shadow_base, key);
    FX_CHECK_EQ(ctx.pc, handler);
    FX_CHECK_EQ(ctx.exit_arg, kSlot);
}

// Without its index at the BR (ldr x0, [x1, x0, lsl #3]) a wide switch goes
// straight to the lookup. A site's own ic<n>@<pc> still decides.
FX_TEST(table_dispatch_wide_index_overwritten) {
    auto& r = runner();
    const WideKnobs knobs;
    const auto s = make_wide_switch(r.program_base(), {true, 300, 300, 16, 0, true}, 600);
    check_wide_region(r, s, knobs.overrides, "index overwritten");
    FX_CHECK(r.run(s.words, r.context(0xdead), "index overwritten"));
    FX_CHECK_EQ(r.last.shadow_misses, 0u);
    FX_CHECK_EQ(r.last.ic_fills, 0u);
    if (knobs.overrides.no_inline_cache) return;
    char token[32];
    std::snprintf(token, sizeof token, "ic1@%llx", static_cast<unsigned long long>(r.program_base() + 4 * s.br));
    const core::ScopedDispatchPolicyForTesting policy(token);
    unsigned caches = 0;
    for (const auto& e : translate_region(r.program_base(), place(r, s)).exits) caches += e.ic_offset != 0;
    FX_CHECK_EQ(caches, 1u);
}

// nowideswitch: ordinary BRs again.
FX_TEST(table_dispatch_wide_switch_off) {
    auto& r = runner();
    const WideKnobs knobs(true);
    for (const WideShape& shape : {kCPython, WideShape{true, 300, 300, 16}, WideShape{true, 300, 300, 16, 0, true}}) {
        const auto s = make_wide_switch(r.program_base(), shape, 600);
        const auto code = place(r, s);
        core::Plan plan;
        core::build_plan(r.program_base(), code, {}, knobs.overrides, plan);
        FX_CHECK(plan.wide_switches.empty());
        FX_CHECK(plan.tables.empty());
        const auto* br = find_br(plan, r.program_base() + 4 * s.br);
        FX_REQUIRE(br);
        FX_CHECK(br->wide_switch < 0 && br->shadow_index < 0);
        FX_CHECK(r.run(s.words, r.context(0x0ff), "nowideswitch"));
        FX_CHECK_EQ(r.last.shadow_misses, 0u);
        if (!knobs.overrides.no_inline_cache) FX_CHECK(r.last.ic_fills > 0u);
    }
}

// ---- wide switches inside one function (Plan::whole_switch) -----------------------

namespace {

// place(), as a function with .pdata bounds: the program without its BRK.
BufferCode place_function(DiffRunner& r, const WideProgram& s) {
    auto code = place(r, s);
    code.fn_begin = r.program_base();
    code.fn_end = r.program_base() + 4 * s.words.size();
    return code;
}

// No translations, and these options for the machine while in scope.
struct WholeOptions {
    DiffRunner& r;
    WholeOptions(DiffRunner& runner, bool lazy) : r(runner) {
        r.machine.reset();
        r.machine.options.optimize = 1;
        if (!lazy) return;
        r.machine.options.lazy = true;
        r.machine.options.lazy_max_instructions = 64;
        r.machine.options.lazy_split_calls = true;
        r.machine.options.tier_threshold = 4;
    }
    ~WholeOptions() {
        r.machine.options = TranslateOptions{};
        r.machine.reset();
    }
};

bool has_entry_at(const TranslatedRegion& region, std::uint64_t pc) {
    for (const auto& e : region.entries)
        if (e.guest_pc == pc) return true;
    return false;
}

// Whatever the tier-2 region starts at, it is the whole function: each
// instruction once, none of the table's data, the switch as a table inside it,
// every handler an entry and none an exit.
void check_whole_region(DiffRunner& r, const WideProgram& s, const core::PlanOverrides& overrides, std::uint64_t start_pc,
                        const std::string& label) {
    const auto base = r.program_base();
    const auto code = place_function(r, s);
    TranslateOptions options;
    options.optimize = 1;
    core::Plan plan;
    core::build_plan(start_pc, code, options, overrides, plan);
    FX_CHECK(plan.optimize && plan.whole_switch && !plan.truncated);
    FX_CHECK(plan.wide_switches.empty());
    FX_REQUIRE(plan.tables.size() == 1);
    const auto& t = plan.tables[0];
    FX_CHECK(t.whole);
    FX_CHECK_EQ(t.by_target, s.shape.index_dead);
    FX_CHECK_EQ(t.count, s.shape.entries);
    const auto* br = find_br(plan, base + 4 * s.br);
    FX_REQUIRE(br);
    FX_CHECK(br->table == 0 && br->wide_switch < 0);
    for (unsigned k = 0; k < t.count; ++k) {
        const auto target = plan.table_targets[t.first + k];
        FX_REQUIRE(target >= 0);
        FX_CHECK_EQ(plan.insts[static_cast<std::size_t>(target)].pc, base + 4 * s.handler_of(k));
    }
    std::vector<unsigned> seen(s.words.size());
    for (const auto& pi : plan.insts) {
        const auto at = static_cast<std::size_t>((pi.pc - base) / 4);
        FX_REQUIRE(at < s.table);
        ++seen[at];
    }
    for (const auto n : seen) FX_CHECK(n <= 1);
    // The handlers' accumulators are used once per iteration: in host registers from handler to handler.
    for (const unsigned g : {2u, 4u, 12u}) FX_CHECK(plan.pin_host[g] >= 0);

    const auto region = translate_region(start_pc, code, options);
    FX_CHECK_EQ(region.tier, 1u);
    FX_CHECK_EQ(region.guest_start, start_pc);
    FX_CHECK(has_entry_at(region, base));
    for (const auto at : s.handler_at) FX_CHECK(has_entry_at(region, base + 4 * at));
    // (Where a call before the table would return to is an exit: the table's address.)
    for (const auto& e : region.exits) FX_CHECK(e.target_pc < code.fn_begin || e.target_pc >= base + 4 * s.table);
    // Per handler: its four instructions, the jump to the tail and an entry that moves up to 14 pins; per table entry two offsets.
    if (const auto limit = 1024 + 160 * s.shape.handlers + 8 * s.shape.entries; region.code.size() > limit)
        testing::report_failure(__FILE__, __LINE__, label + ": " + std::to_string(region.code.size()) + " bytes of code");
}

// Translations that start inside the program's function.
unsigned function_regions(const DiffRunner& r, const BufferCode& code) {
    unsigned n = 0;
    for (const auto& region : r.machine.regions) n += region.guest_start >= code.fn_begin && region.guest_start < code.fn_end;
    return n;
}

constexpr WideShape kGoFunction{true, 300, 300, 16};

} // namespace

// CPython's eval function in tier 2: one region holds the dispatch and all 182
// handlers, and all 256 bytecodes run without leaving it.
FX_TEST(table_dispatch_whole_function_cpython) {
    auto& r = runner();
    const WideKnobs knobs;
    const auto s = make_wide_switch(r.program_base(), kCPython, 600);
    for (const auto at : {std::size_t{0}, s.load, s.handler_at[0], s.handler_at[91], s.deflt})
        check_whole_region(r, s, knobs.overrides, r.program_base() + 4 * at, "cpython function from " + std::to_string(at));
    const WholeOptions options(r, false);
    const auto code = place_function(r, s);
    auto start = r.context(0xc312);
    start.pc = r.program_base();
    auto res = rerun(r, s, code, start, "cpython function");
    FX_CHECK_EQ(res.shadow_misses, 0u);
    FX_CHECK_EQ(res.lookups, 0u);
    FX_CHECK_EQ(res.ic_fills, 0u);
    FX_CHECK_EQ(function_regions(r, code), 1u);
    // Every bytecode first, each in a run of its own, and entered at its handler.
    const auto one = make_wide_switch(r.program_base(), kCPython, 1);
    place_function(r, one);
    r.machine.reset();
    for (unsigned k = 0; k < one.shape.entries; ++k) {
        start = r.context(0xc400 + k);
        start.pc = r.program_base();
        start.x[23] = k - 3;
        res = rerun(r, one, code, start, "bytecode " + std::to_string(k));
        FX_CHECK(res.shadow_misses == 0 && res.lookups == 0 && (k == 0 || res.translations == 0));
        start.pc = r.program_base() + 4 * one.handler_of(k);
        start.x[12] = 3;
        res = rerun(r, one, code, start, "entered at the handler of " + std::to_string(k));
        FX_CHECK(res.shadow_misses == 0 && res.lookups == 0 && res.translations == 0);
    }
    FX_CHECK_EQ(function_regions(r, code), 1u);
}

// The table rewritten under the translation: each dispatch still goes where
// the guest computes, to another handler or into the middle of one.
FX_TEST(table_dispatch_whole_function_changed_table) {
    auto& r = runner();
    const WideKnobs knobs;
    const WholeOptions options(r, false);
    const auto s = make_wide_switch(r.program_base(), kCPython, 600);
    const auto code = place_function(r, s);
    auto start = r.context(0xc313);
    start.pc = r.program_base();
    rerun(r, s, code, start, "cpython function");
    FX_CHECK_EQ(function_regions(r, code), 1u);
    auto* table = reinterpret_cast<std::int32_t*>(static_cast<std::uintptr_t>(r.program_base())) + s.table;
    const auto entry = [&](std::size_t at) { return static_cast<std::int32_t>(at) - static_cast<std::int32_t>(s.handler_at[0]); };
    for (unsigned k = 0; k < s.shape.entries; ++k) table[k] = entry(s.handler_of(k + 1));
    const auto res = rerun(r, s, code, start, "cpython function, entries moved by one");
    FX_CHECK_EQ(res.translations, 0u);   // the handlers are entries: the lookup finds them
    table[7] = entry(s.handler_at[3] + 1);
    table[9] = entry(s.deflt);
    rerun(r, s, code, start, "cpython function, an entry into a handler");
    rerun(r, s, code, start, "cpython function, an entry into a handler again");
}

// Pin copies are true only on the checked edge. Arbitrary external entries,
// a second predecessor, and a patched table must retain independent values.
FX_TEST(table_dispatch_whole_function_carried_copies) {
    using namespace a64;
    auto& r = runner();
    const WideKnobs knobs;
    const WholeOptions options(r, false);
    const auto base = r.program_base();
    auto s = make_wide_switch(base, kCPython, 1, true);
    const auto h = s.handler_at[1];
    s.words[h] = add_shift(true, false, false, 0, 22, 0, 24, 2);  // add x2, x24, x22
    s.words[h + 1] = ldst_uimm(3, 1, 0, 16, 26);                 // kill just one copy
    s.words[h + 2] = add_imm(true, false, false, 19, 19, 8);    // other copies retain the old owner
    s.words[s.handler_at[0]] = b(static_cast<std::int32_t>(h - s.handler_at[0]));
    const auto code = place_function(r, s);
    core::Plan plan;
    core::build_plan(base, code, r.machine.options, knobs.overrides, plan);
    FX_REQUIRE(plan.tables.size() == 1 && plan.tables[0].carry);
    const auto& handler = plan.insts[plan.table_targets[1]];
    FX_REQUIRE(handler.entry);
    FX_REQUIRE(handler.preds == 2);
    FX_REQUIRE(handler.switch_prefix == 3);
    for (unsigned k : {0u, 1u, 182u, 255u}) {
        auto start = r.context(0x6320 + k);
        start.pc = base;
        start.x[21] = 0xabc0000080000001ull;
        start.x[23] = k - 3;
        const auto res = rerun(r, s, code, start, "internal handler " + std::to_string(k));
        FX_CHECK_EQ(res.lookups, 0u);
        start.pc = base + 4 * s.handler_of(k);
        start.x[12] = 1;
        FX_CHECK_EQ(rerun(r, s, code, start, "external handler " + std::to_string(k)).translations, 0u);
    }
    // Both the alternate handler and a non-entry in its middle see the
    // dispatched register state, even on a cold miss.
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
    for (const auto dest : {h, h + 1}) {
        program[s.table + 7] = static_cast<std::uint32_t>(dest - s.handler_at[0]);
        auto start = r.context(0x6330 + dest);
        start.pc = base;
        start.x[23] = 4;
        rerun(r, s, code, start, "changed table with dirty copies");
    }
    // The first tier may get hot at the handler, making that handler
    // entry zero. Its first iteration has no switch-established identities.
    r.machine.reset();
    place_function(r, s);
    auto start = r.context(0x6331);
    start.pc = base + 4 * h;
    start.x[12] = 2;
    start.x[23] = 254;
    rerun(r, s, code, start, "entry zero at a handler");
    FX_CHECK_EQ(function_regions(r, code), 1u);
}

FX_TEST(table_dispatch_whole_function_scratch_and_fallback_modes) {
    auto& r = runner();
    const auto base = r.program_base();
    const auto s = make_wide_switch(base, kCPython, 8, true);
    for (unsigned mode = 0; mode < 4; ++mode) {
        WideKnobs knobs;
        const WholeOptions options(r, false);
        auto& o = knobs.overrides;
        o.no_pins = mode == 0;
        o.no_fault_maps = mode == 1;
        o.no_carry = mode == 2;
        o.no_write_back = mode == 3;
        const auto code = place_function(r, s);
        core::Plan plan;
        core::build_plan(base, code, r.machine.options, o, plan);
        FX_REQUIRE(plan.tables.size() == 1);
        FX_CHECK_EQ(plan.tables[0].carry, mode == 0);
        auto start = r.context(0x6400 + mode);
        start.pc = base;
        start.x[23] = 4;
        rerun(r, s, code, start, "whole switch configuration " + std::to_string(mode));
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
        program[s.table + 7] = 1;
        rerun(r, s, code, start, "whole switch miss configuration " + std::to_string(mode));
    }
}

FX_TEST(table_dispatch_whole_function_carried_go_call) {
    using namespace a64;
    auto& r = runner();
    WideKnobs knobs;
    knobs.overrides.no_inline = true;
    const auto base = r.program_base();
    for (const auto shape : {kGoFunction, WideShape{true, 300, 300, 8, 0, true}}) {
        const WholeOptions options(r, false);
        auto s = make_wide_switch(base, shape, 1, true);
        const auto h = s.handler_at[0];
        s.words[h] = add_imm(true, false, false, 2, 24, 2);
        s.words[h + 1] = bl(3);
        s.words[h + 4] = add_shift(true, false, false, 0, 22, 0, 26, 3);
        s.words[h + 5] = ret();
        const auto code = place_function(r, s);
        core::Plan plan;
        core::build_plan(base, code, r.machine.options, knobs.overrides, plan);
        FX_REQUIRE(plan.tables.size() == 1 && plan.tables[0].carry);
        FX_CHECK_EQ(plan.tables[0].by_target, shape.index_dead);
        FX_CHECK_EQ(plan.insts[plan.table_targets[0]].switch_prefix, 1u);
        auto start = r.context(0x6560);
        start.pc = base;
        start.x[5] = 505;   // (505 + 7) & 511 == 0
        rerun(r, s, code, start, "absolute table and call");
        start.pc = base + 4 * h;
        start.x[12] = 1;
        FX_CHECK_EQ(rerun(r, s, code, start, "absolute table secondary entry and call").translations, 0u);
    }
}

// Entered at the load, past the UXTB or the bound check, with an index that is
// not the entry's: the handler is the one the guest loads.
FX_TEST(table_dispatch_whole_function_any_index) {
    auto& r = runner();
    const WideKnobs knobs;
    for (const WideShape& shape : {kCPython, kGoFunction}) {
        const WholeOptions options(r, false);
        const auto s = make_wide_switch(r.program_base(), shape, 1);
        const auto code = place_function(r, s);
        const auto table = r.program_base() + 4 * s.table;
        for (const auto index : {std::uint64_t{5}, std::uint64_t{255}, std::uint64_t{256}, std::uint64_t{261}, std::uint64_t{299},
                                 std::uint64_t{300}, std::uint64_t{0x7fffffff}, std::uint64_t{0xffffffff},
                                 (std::uint64_t{1} << 32) + 5, (std::uint64_t{1} << 63) + 261, ~std::uint64_t{0}})
            for (const unsigned entry : {5u, 0u, 181u, shape.entries - 1}) {
                auto start = r.context(0x9100 + entry);
                start.pc = r.program_base() + 4 * s.load;
                start.x[12] = 3;
                if (shape.absolute) {
                    start.x[0] = index;
                    start.x[1] = table + 8 * entry - 8 * index;
                } else {
                    start.x[23] = index;
                    start.x[11] = table + 4 * entry - 4 * (index & 0xffffffff);   // uxtw #2
                }
                const auto res = rerun(r, s, code, start, "index " + std::to_string(index) + " entry " + std::to_string(entry));
                FX_CHECK_EQ(res.lookups, 0u);
            }
        FX_CHECK_EQ(function_regions(r, code), 1u);
    }
}

// Go's switches, a table of addresses: with the index still there at any
// distance, without it within a dense table's span. Indices past the table
// take the default.
FX_TEST(table_dispatch_whole_function_go) {
    auto& r = runner();
    const WideKnobs knobs;
    for (const WideShape& shape : {kGoFunction, WideShape{true, 300, 300, 5}, WideShape{true, 300, 300, 16, 1000},
                                   WideShape{true, 300, 300, 5, 0, true}, WideShape{true, 300, 300, 16, 0, false, true}}) {
        const auto label = "go function " + std::to_string(shape.handler_words) + "+" + std::to_string(shape.gap) +
                           (shape.index_dead ? " index overwritten" : "") + (shape.hoisted ? " hoisted" : "");
        const auto s = make_wide_switch(r.program_base(), shape, 600);
        check_whole_region(r, s, knobs.overrides, r.program_base(), label);
        check_whole_region(r, s, knobs.overrides, r.program_base() + 4 * s.handler_at[150], label + " from a handler");
        const WholeOptions options(r, false);
        const auto code = place_function(r, s);
        auto start = r.context(0x6061);
        start.pc = r.program_base();
        const auto res = rerun(r, s, code, start, label);
        FX_CHECK_EQ(res.shadow_misses, 0u);
        FX_CHECK_EQ(res.lookups, 0u);
        FX_CHECK_EQ(function_regions(r, code), 1u);
    }
}

// First tier: the switch stays behind the table shadow, but every region that
// reaches it is counted. The first hot one brings the whole function in, and
// that serves the handlers the other regions were made for.
FX_TEST(table_dispatch_whole_function_tier_up) {
    auto& r = runner();
    const WideKnobs knobs;
    const WholeOptions options(r, true);
    const auto s = make_wide_switch(r.program_base(), kCPython, 4000);
    const auto code = place_function(r, s);
    core::Plan plan;
    core::build_plan(r.program_base() + 4 * s.handler_at[20], code, r.machine.options, knobs.overrides, plan);
    FX_CHECK(plan.whole_switch && plan.truncated && !plan.optimize && plan.tables.empty());
    FX_CHECK_EQ(plan.wide_switches.size(), 1u);
    FX_CHECK_EQ(translate_region(r.program_base() + 4 * s.handler_at[20], code, r.machine.options).tier, 0u);
    auto start = r.context(0xc314);
    start.pc = r.program_base();
    auto res = rerun(r, s, code, start, "cpython function, tier-up");
    FX_CHECK_EQ(res.tier_ups, 1u);
    res = rerun(r, s, code, start, "cpython function, after tier-up");
    FX_CHECK_EQ(res.tier_ups, 0u);
    FX_CHECK_EQ(res.shadow_misses, 0u);
    unsigned whole = 0;
    for (const auto& region : r.machine.regions) whole += has_entry_at(region, r.program_base() + 4 * s.handler_at[181]) &&
                                                          has_entry_at(region, r.program_base() + 4 * s.handler_at[0]);
    FX_CHECK_EQ(whole, 1u);
}

// CPython's table follows a call that does not return: what the call would
// return to is data, not part of the function's code.
FX_TEST(table_dispatch_whole_function_table_after_call) {
    auto& r = runner();
    const WideKnobs knobs;
    auto s = make_wide_switch(r.program_base(), kCPython, 600);
    const auto to_end = static_cast<std::int32_t>(s.words.size() - (s.table - 1));
    FX_REQUIRE(s.words[s.table - 1] == a64::b(to_end));
    s.words[s.table - 1] = a64::bl(to_end);
    check_whole_region(r, s, knobs.overrides, r.program_base(), "table after a call");
}

// Where it does not apply the switch stays behind the shadow: no bounds, a
// function too large, a handler outside it, tier 2 off, nowholeswitch.
FX_TEST(table_dispatch_whole_function_limits) {
    auto& r = runner();
    const WideKnobs knobs;
    const auto check = [&](const WideShape& shape, bool expect, const char* label, auto&& change) {
        const auto s = make_wide_switch(r.program_base(), shape, 600);
        auto code = place_function(r, s);
        TranslateOptions options;
        options.optimize = 1;
        auto overrides = knobs.overrides;
        change(s, code, options, overrides);
        core::Plan plan;
        core::build_plan(r.program_base(), code, options, overrides, plan);
        if (plan.whole_switch != expect || plan.wide_switches.size() != (expect ? 0u : 1u) || plan.tables.size() != (expect ? 1u : 0u))
            testing::report_failure(__FILE__, __LINE__, label);
    };
    check(kCPython, true, "in bounds", [](auto&, auto&, auto&, auto&) {});
    check(kCPython, false, "no bounds", [](auto&, auto& code, auto&, auto&) { code.fn_begin = code.fn_end = 0; });
    check(kCPython, false, "last handler outside",
          [&](auto& s, auto& code, auto&, auto&) { code.fn_end = r.program_base() + 4 * s.handler_at[181]; });
    check(kCPython, false, "tier 2 off", [](auto&, auto&, auto& options, auto&) { options.optimize = 0; });
    check(kCPython, false, "small regions", [](auto&, auto&, auto& options, auto&) { options.max_instructions = 512; });
    check(kCPython, false, "nowholeswitch", [](auto&, auto&, auto&, auto& overrides) { overrides.no_whole_switch = true; });
    check(WideShape{false, 256, 182, 43}, true, "just below the limit", [](auto&, auto&, auto&, auto&) {});
    check(WideShape{false, 256, 182, 44}, false, "over 8192 instructions", [](auto&, auto&, auto&, auto&) {});
    check(WideShape{true, 300, 300, 16, 0, true}, false, "too far for the target form", [](auto&, auto&, auto&, auto&) {});
}

// ---- switches in code without .pdata (TranslateOptions::window_forward) -----------

namespace {

// Translations that start inside the program.
unsigned program_regions(const DiffRunner& r, const WideProgram& s) {
    unsigned n = 0;
    for (const auto& region : r.machine.regions)
        n += region.guest_start >= r.program_base() && region.guest_start < r.program_base() + 4 * s.words.size();
    return n;
}

} // namespace

// An interpreter: the window stands in for the function if it holds every
// handler. With one of them outside, the switch stays behind the shadow.
FX_TEST(table_dispatch_window_whole_switch) {
    auto& r = runner();
    const WideKnobs knobs;
    const auto base = r.program_base();
    const auto s = make_wide_switch(base, WideShape{false, 256, 100, 12}, 600);
    const auto code = place(r, s);
    core::Plan plan;
    const auto whole = [&](std::size_t start, std::size_t forward_words) {
        TranslateOptions options;
        options.optimize = 1;
        options.window_forward = static_cast<std::uint32_t>(4 * forward_words);
        options.window_backward = 2048;
        core::build_plan(base + 4 * start, code, options, knobs.overrides, plan);
        FX_CHECK_EQ(plan.tables.size(), plan.whole_switch ? 1u : 0u);
        FX_CHECK_EQ(plan.table_targets.size(), plan.whole_switch ? 256u : 0u);
        for (const auto target : plan.table_targets) FX_CHECK(target >= 0 && plan.insts[target].entry);
        // No data: the table is between the code and the BRK it jumps to.
        for (const auto& pi : plan.insts) FX_CHECK(pi.pc < base + 4 * s.table || pi.pc == base + 4 * s.words.size());
        return plan.whole_switch;
    };
    FX_CHECK(whole(0, 2048));
    FX_CHECK_EQ(plan.insts.front().pc, base);
    FX_CHECK(whole(s.handler_at[20], 2048));
    FX_CHECK_EQ(plan.insts.front().pc, base + 4);        // the dispatch; nothing jumps to the start
    FX_CHECK(whole(0, s.handler_at[99] + 1));
    FX_CHECK(!whole(0, s.handler_at[99]));               // the last handler is past the window
    FX_CHECK_EQ(plan.wide_switches.size(), 1u);
    FX_CHECK(!whole(s.handler_at[60], 2048));            // the dispatch is before it
    FX_CHECK(plan.wide_switches.empty());

    const WholeOptions options(r, false);
    r.machine.options.window_backward = 2048;
    auto start = r.context(0xc316);
    start.pc = base;
    for (const std::size_t forward : {std::size_t{2048}, s.handler_at[99] + 1}) {
        r.machine.reset();
        r.machine.options.window_forward = static_cast<std::uint32_t>(4 * forward);
        const auto res = rerun(r, s, code, start, "interpreter in a window of " + std::to_string(forward));
        FX_CHECK_EQ(res.shadow_misses, 0u);
        FX_CHECK_EQ(res.lookups, 0u);
        if (forward == 2048) FX_CHECK_EQ(program_regions(r, s), 1u);
    }
    // First tier: counted, then replaced by the whole window. The program's
    // start is no entry of that, so its own translation still dispatches once.
    const WholeOptions lazy(r, true);
    r.machine.options.window_forward = 8192;
    r.machine.options.window_backward = 2048;
    const auto res = rerun(r, s, code, start, "interpreter in a window, tier-up");
    FX_CHECK(res.tier_ups >= 1u);
    FX_CHECK(rerun(r, s, code, start, "interpreter in a window, after tier-up").shadow_misses <= 1u);
}

// An ordinary switch with long cases. They are part of the region, in both
// tiers, if the window holds them all; else each is an exit, and a region of
// its own that repeats the code after the switch.
FX_TEST(table_dispatch_window_long_cases) {
    if (!cases_in_region()) return;
    auto& r = runner();
    const WideKnobs knobs;
    const auto base = r.program_base();
    for (const WideShape& shape : {WideShape{false, 256, 6, 80}, WideShape{true, 300, 6, 80}}) {
        const auto label = std::string(shape.absolute ? "go" : "cpython") + " switch with long cases";
        const auto s = make_wide_switch(base, shape, 200);
        const auto code = place(r, s);
        core::Plan plan;
        const auto inside = [&](bool lazy, unsigned budget, std::size_t forward_words) {
            TranslateOptions options;
            options.optimize = lazy ? -1 : 1;
            options.lazy = lazy;
            options.lazy_max_instructions = budget;
            options.window_forward = static_cast<std::uint32_t>(4 * forward_words);
            options.window_backward = 2048;
            core::build_plan(base, code, options, knobs.overrides, plan);
            FX_CHECK(!plan.whole_switch);
            FX_CHECK_EQ(plan.tables.size(), 1u);
            unsigned n = 0;
            for (const auto target : plan.table_targets) n += target >= 0;
            return n;
        };
        for (const bool lazy : {false, true}) {
            FX_CHECK_EQ(inside(lazy, 4096, 2048), shape.entries);
            FX_CHECK(!plan.truncated);
            FX_CHECK_EQ(inside(lazy, 4096, s.handler_at[5] + 1), shape.entries);
            FX_CHECK_EQ(inside(lazy, 4096, s.handler_at[5]), 0u);
        }
        FX_CHECK_EQ(inside(true, 128, 2048), 0u);   // a small first-tier budget (JIT code) is not spent on cases

        auto start = r.context(0x6062);
        start.pc = base;
        for (const bool lazy : {false, true}) {
            const WholeOptions options(r, lazy);
            r.machine.options.lazy_max_instructions = 4096;
            r.machine.options.window_forward = 8192;
            r.machine.options.window_backward = 2048;
            const auto res = rerun(r, s, code, start, label);
            FX_CHECK_EQ(res.lookups, 0u);
            if (!lazy) FX_CHECK_EQ(program_regions(r, s), 1u);
            r.machine.reset();
            r.machine.options.window_forward = static_cast<std::uint32_t>(4 * s.handler_at[5]);
            rerun(r, s, code, start, label + " outside the window");
            FX_CHECK(program_regions(r, s) > 1u);
        }
    }
}

// A cached branch target may share RAX with the NZCV materializer. Exercise
// the first fill, both hits and the lookup after the site fills, with and
// without live host flags. The destination consumes the flags immediately.
FX_TEST(core_br_cached_target_and_flags) {
    using namespace a64;
    DiffRunner r;
    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(base);
    const BufferCode code(base, base + 9 * 4);
    r.machine.inline_lookup = false;
    r.machine.options.optimize = 1;
    for (bool compare : {false, true}) {
        for (unsigned target : {2u, 9u, 16u}) {
            program[0] = compare ? add_imm(true, true, true, 31, 0, 0) : nop();
            program[1] = ldst_uimm(3, 1, 0, 1, target);
            program[2] = br(target);
            for (unsigned i = 0; i < 3; ++i) {
                program[3 + i * 2] = csel(true, false, 4, 0, 0, 3, 5);
                program[4 + i * 2] = brk(20 + i);
            }
            r.machine.reset();
            for (unsigned i : {0u, 1u, 0u, 1u, 2u, 2u}) {
                const auto pc = base + (3 + i * 2) * 4;
                auto ctx = r.context(4620 + i);
                ctx.pc = base;
                ctx.x[0] = i;
                ctx.x[1] = r.data_base();
                ctx.x[3] = 33;
                ctx.x[4] = 44;
                ctx.nzcv = i ? 0x40000000u : 0;
                std::memcpy(reinterpret_cast<void*>(ctx.x[1]), &pc, sizeof pc);
                const auto res = r.machine.run(ctx, code, kReturnToHostPc);
                FX_REQUIRE(res.ok && res.reason == ExitReason::brk && res.arg == 20 + i);
                FX_CHECK_EQ(ctx.x[target], pc);
                FX_CHECK_EQ(ctx.x[5], (compare ? !i : i != 0) ? 33u : 44u);
            }
        }
    }
}

// One imported binding uses one slot unless the site explicitly requests more.
FX_TEST(core_inline_import_cache_width) {
    using namespace a64;
    DiffRunner r;
    const auto base = r.program_base();
    const std::uint32_t prog[]{
        bl(2), brk(7), adr(true, 1, 16), ldst_uimm(3, 1, 4, 16, 16), br(16),
    };
    std::memcpy(reinterpret_cast<void*>(base), prog, sizeof prog);
    const BufferCode code(r.code_base(), base + sizeof prog);
    TranslateOptions options;
    options.optimize = 1;
    core::Plan plan;
    core::build_plan(base, code, options, core::default_plan_overrides(), plan);
    if (!plan.inlined_calls || plan.inline_cache_entries < 2) return;
    const auto slots = [&](const char* knobs) {
        const core::ScopedDispatchPolicyForTesting policy(knobs);
        const auto region = translate_region(base, code, options);
        unsigned count = 0;
        for (const auto& e : region.exits)
            if (e.ic_offset) ++count;
        return count;
    };
    FX_CHECK_EQ(slots(""), 1u);
    char override_site[40];
    std::snprintf(override_site, sizeof override_site, "ic2@%llx", static_cast<unsigned long long>(base + 16));
    FX_CHECK_EQ(slots(override_site), 2u);
}

// A two-load vtable call can have several targets. Mutate the slot between
// invocations without retranslating or resetting the cache. With the lookup
// disabled, an extra dispatch exposes both missing hits and incorrect fills.
FX_TEST(core_blr_polymorphic_vtable) {
    using namespace a64;
    DiffRunner r;
    const auto base = r.program_base();
    auto* program = reinterpret_cast<std::uint32_t*>(base);
    program[0] = ldst_uimm(3, 1, 0, 16, 8);
    program[3] = brk(29);
    const BufferCode code(base, base + 14 * 4);
    r.machine.inline_lookup = false;
    std::uint64_t table[2]{};
    const auto object = reinterpret_cast<std::uint64_t>(table);
    const auto& overrides = core::default_plan_overrides();
    const auto probe = [&](unsigned target, bool call) {
        program[1] = ldst_uimm(3, 1, 1, 8, target);
        program[2] = call ? blr(target) : br(target);
        for (unsigned i = 0; i < 5; ++i) {
            program[4 + 2 * i] = movw(true, 2, 0, i + 1, 0);
            program[5 + 2 * i] = call ? ret() : brk(29);
        }
        for (int tier : {0, 1, 2}) {
            const core::ScopedDispatchPolicyForTesting policy(tier == 1 ? "adaptiveic" : "");
            r.machine.reset();
            r.machine.options.optimize = tier == 2 ? 1 : 0;
            const auto width = overrides.no_inline_cache ? 0u : overrides.inline_cache_one ? 1u :
                               !tier ? 2u : tier == 2 && call ? 4u : 3u;
            for (unsigned i : {0u, 0u, 1u, 2u, 3u, 4u, 4u, 3u, 2u, 1u, 0u}) {
                table[1] = base + (4 + 2 * i) * 4;
                auto ctx = r.context(6789 + i);
                ctx.pc = base;
                ctx.x[16] = reinterpret_cast<std::uint64_t>(&object);
                const auto before = r.machine.regions.size();
                const auto res = r.machine.run(ctx, code, kReturnToHostPc);
                FX_REQUIRE(res.ok && res.reason == ExitReason::brk && res.arg == 29);
                FX_CHECK_EQ(ctx.x[0], i + 1);
                if (call) FX_CHECK_EQ(ctx.x[30], base + 12);
                if (!call || target != 30) FX_CHECK_EQ(ctx.x[target], table[1]);
                const bool first = r.machine.regions.size() != before;
                FX_CHECK_EQ(res.ic_fills, first && i < width ? 1u : 0u);
                if (!call || (!first && core::codegen_on(core::knob_hw_rsb)))
                    FX_CHECK_EQ(res.lookups, i < width ? 0u : 1u);
            }
            unsigned slots = 0;
            for (const auto& e : r.machine.regions.front().exits) {
                if (!e.ic_offset) continue;
                FX_CHECK_EQ(e.rel32_offset % 4, 0u);
                FX_CHECK_EQ(e.ic_offset % 16, (slots % 2) * kInlineCacheStride);
                ++slots;
            }
            FX_CHECK_EQ(slots, width);
        }
    };
    // Convention host, local register and LR. BLR x30 must probe with
    // the old LR even when the new one is in its convention register.
    for (const auto target : {8u, 9u, 30u}) {
        probe(target, false);
        probe(target, true);
    }
}

// Every DispatchPolicy token that changes the code changes the persistent
// cache's fingerprint; the defaults keep it.
FX_TEST(table_dispatch_policy_fingerprint) {
    const auto fingerprint = [](std::string_view knobs) {
        const core::ScopedDispatchPolicyForTesting policy(knobs);
        return translator_family_fingerprint();
    };
    const auto normal = fingerprint("");
    FX_CHECK_EQ(fingerprint("nosharedtail,noliverefill,ic1@3,ic3@140001000"), normal);   // as without a runtime; not sites
    std::vector<std::uint64_t> seen{normal};
    for (const auto* knobs : {"adaptiveic", "noedgecmp", "adaptiveic,noedgecmp", "ic0@140001000", "ic1@140001000",
                              "ic2@140001000", "ic1@140001004", "ic1@240001000", "ic1@140001000,ic1@140001004",
                              "ic1@140001000,adaptiveic"}) {
        const auto h = fingerprint(knobs);
        FX_CHECK_EQ(fingerprint(knobs), h);
        for (const auto other : seen) FX_CHECK(h != other);
        seen.push_back(h);
    }
    const auto with_runtime = [](std::string_view knobs) {
        const core::ScopedDispatchPolicyForTesting policy(knobs, true);
        return translator_family_fingerprint();
    };
    FX_CHECK(with_runtime("nosharedtail") != with_runtime("noliverefill"));
}

// Wave U2: 32-bit `CMP wI, #3; B.HI` guarding 64-bit `LDRSW xO, [xT, xI, LSL #2]`
// when xI is NOT proven zero-extended in the region (Cycles Blender+0x2e48e0c):
// indexed host table with `cmp rdx, count; jae generic` guard.
// Tests both non-hoisted and hoisted table pointers, fast path (upper 32 bits == 0
// -> 0 lookups) AND non-zero upper 32 bits ((0x40000000ULL << 32) | k -> LSL #2
// wraps identically to 4*k while tripping `cmp rdx, 4; jae generic` -> exact fallback).
FX_TEST(table_dispatch_lsl_guard_index64) {
    auto& r = runner();
    using namespace a64;
    for (const bool hoisted : {false, true}) {
        std::vector<std::uint32_t> w;
        w.push_back(movw(false, 2, 0, 16, 12));                         // movz w12, #16
        std::size_t adr_tab_at = 0;
        if (hoisted) {
            adr_tab_at = w.size();
            w.push_back(adr(false, 0, 8));                              // adr x8, table (hoisted!)
        }
        const auto dispatch = w.size();
        // 64-bit arithmetic on x11 so ext_zero32 is NOT proven!
        w.push_back(add_imm(true, false, false, 11, 11, 1));            // add x11, x11, #1
        w.push_back(logic_shift(true, 0, 0, false, 14, 0, 11, 11));     // and x11, x11, x14 (mask keeps upper bits!)
        w.push_back(add_imm(false, true, true, 31, 11, 3));             // cmp w11, #3 (32-bit bound!)
        const auto b_hi_at = w.size();
        w.push_back(bcond(8, 0));                                       // b.hi default
        if (!hoisted) {
            adr_tab_at = w.size();
            w.push_back(adr(false, 0, 8));                              // adr x8, table
        }
        const auto adr_base_at = w.size();
        w.push_back(adr(false, 0, 9));                                  // adr x9, base
        w.push_back(ldst_reg(2, 2, 11, 3, true, 8, 10));                // ldrsw x10, [x8, x11, lsl #2]
        w.push_back(add_shift(true, false, false, 0, 10, 0, 9, 9));     // add x9, x9, x10
        w.push_back(br(9));                                             // br x9
        std::size_t case_at[4]{};
        std::vector<std::size_t> to_tail;
        for (unsigned k = 0; k < 4; ++k) {
            case_at[k] = w.size();
            w.push_back(add_imm(true, false, false, 0, 0, 13 + k * 5));
            to_tail.push_back(w.size());
            w.push_back(b(0));
        }
        const auto def_at = w.size();
        w.push_back(add_imm(true, false, false, 0, 0, 88));
        const auto tail = w.size();
        w.push_back(add_imm(false, true, true, 12, 12, 1));             // subs w12, w12, #1
        w.push_back(bcond(1, static_cast<std::int32_t>(dispatch) - static_cast<std::int32_t>(w.size())));
        const auto to_end = w.size();
        w.push_back(b(0));
        const auto tab_at = w.size();
        for (unsigned k = 0; k < 4; ++k) {
            const auto off = static_cast<std::int32_t>(
                4 * (static_cast<std::int64_t>(case_at[k]) - static_cast<std::int64_t>(adr_base_at)));
            w.push_back(static_cast<std::uint32_t>(off));
        }
        const auto end = w.size();
        w[b_hi_at] = bcond(8, static_cast<std::int32_t>(def_at) - static_cast<std::int32_t>(b_hi_at));
        w[adr_tab_at] = adr(false, static_cast<std::int32_t>(4 * (tab_at - adr_tab_at)), 8);
        for (const auto at : to_tail) w[at] = b(static_cast<std::int32_t>(tail) - static_cast<std::int32_t>(at));
        w[to_end] = b(static_cast<std::int32_t>(end) - static_cast<std::int32_t>(to_end));

        // 1. Fast path: upper 32 bits of x11 == 0 -> dense 4-byte table with 0 lookups.
        auto ctx1 = r.context(hoisted ? 0x7301 : 0x7300);
        ctx1.x[11] = 0;
        ctx1.x[14] = 3;
        FX_CHECK(r.run(w, ctx1, hoisted ? "u2 guard_index64 hoisted fast" : "u2 guard_index64 fast"));
        if (tables_enabled()) FX_CHECK_EQ(r.last.lookups, 0u);

        // 2. Non-zero upper 32 bits: x11 has bit 62 set (0x40000000_0000000k).
        //    `w11 <= 3` passes CMP w11, #3; `x11 << 2 == 4*k` wraps cleanly so the
        //    guest LDRSW reads valid table[k]; `cmp rdx, 4; jae generic` trips exact fallback!
        auto ctx2 = r.context(hoisted ? 0x7311 : 0x7310);
        ctx2.x[11] = 0x4000000000000000ULL;
        ctx2.x[14] = 0x4000000000000003ULL;
        FX_CHECK(r.run(w, ctx2, hoisted ? "u2 guard_index64 hoisted fallback" : "u2 guard_index64 fallback"));
        if (tables_enabled()) FX_CHECK(r.last.lookups >= 1u);
    }
}
