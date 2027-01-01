// Tier 2 (the optimizing tier, region_alloc.cpp): differential tests of
// random loop nests in optimized and plain translations against the reference
// interpreter, the guest state at faults inside tier-2 code, tier-up from hot
// loops, and the dropped interrupt checks (owner: translator core). Built
// with the real families (vector instructions are translated).
#include "fx/testing/test.hpp"
#include "fx/testing/harness.hpp"
#include "fx/common/cpu_features.hpp"
#include "fx/translator/core_test_encode.hpp"
#include "fx/translator/core_test_gen.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/region_emitter.hpp"
#include "fx/translator/region_plan.hpp"
#include "fx/translator/translator.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::coretest;

namespace {

void register_families() {
    static bool done = false;
    if (done) return;
    done = true;
    register_fp_emitters();
    register_neon_emitters();
    register_system_emitters();
}

// Integer vector operations only: FP results would differ from the
// interpreter in NaN encodings (docs/FX_ENGINE.md), random inputs make NaNs.
constexpr std::uint32_t mov16b(unsigned d, unsigned n) { return 0x4ea01c00u | (n << 16) | (n << 5) | d; }
constexpr std::uint32_t add4s(unsigned d, unsigned n, unsigned m) { return 0x4ea08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t sub4s(unsigned d, unsigned n, unsigned m) { return 0x6ea08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t eor16b(unsigned d, unsigned n, unsigned m) { return 0x6e201c00u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t add_d(unsigned d, unsigned n, unsigned m) { return 0x5ee08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t dup4s(unsigned d, unsigned rn) { return 0x4e040c00u | (rn << 5) | d; }
constexpr std::uint32_t umov_d(unsigned rd, unsigned vn) { return 0x4e083c00u | (vn << 5) | rd; }
constexpr std::uint32_t ldr_q(unsigned rt, unsigned rn, unsigned offset) { return 0x3dc00000u | ((offset / 16) << 10) | (rn << 5) | rt; }
constexpr std::uint32_t str_q(unsigned rt, unsigned rn, unsigned offset) { return 0x3d800000u | ((offset / 16) << 10) | (rn << 5) | rt; }
// tbl vd.16b, {vn.16b..vn+len.16b}, vm.16b
constexpr std::uint32_t tbl(unsigned d, unsigned n, unsigned len, unsigned m) {
    return 0x4e000000u | (m << 16) | (len << 13) | (n << 5) | d;
}
// mov xd, xn (orr xd, xzr, xn)
constexpr std::uint32_t mov_x(unsigned d, unsigned n) { return a64::logic_shift(true, 1, 0, false, n, 0, 31, d); }
// ldr xt, [x9], #8 (post-index: the faulting access of the fault tests)
constexpr std::uint32_t ldr_post9(unsigned rt) { return a64::ldst_imm9(3, 1, 8, 1, 9, rt); }

// Copies, rotations (the noise_fbm pattern), loop-carried values and memory
// over a few registers, so that pins, the cache, aliases and lending all
// meet; x9, x12 and x18 are the generator's (fault pointer, loop counters).
class Tier2Gen {
public:
    explicit Tier2Gen(Rng& rng) : r_(rng), g_(rng) {}
    unsigned xreg() {   // data registers (never x9, x12, x14 (an index), x16, x17, x18, x30, SP)
        static constexpr unsigned regs[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 13, 15, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};
        static constexpr unsigned low[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 13, 15};
        static constexpr unsigned high[] = {19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};
        return phase_ == 0 ? r_.pick(low) : phase_ == 1 ? r_.pick(high) : r_.pick(regs);
    }
    // -1: any register; 0 / 1: only low / high data registers and no other
    // core instructions (the other half, SP and x30 are then unused there:
    // a loop of one phase lends the pins of the other).
    int phase_ = -1;
    bool tbl_ok_ = false;   // v30/v31 hold TBL indices
    // v30 and v31 are TBL index registers, written only before the loops
    // (tier 2 then precomputes TBL's adjusted indices: EmitContext::vec_derived).
    unsigned vreg() {
        const unsigned v = wide_ ? r_.below(32) : base_ + r_.below(6);
        return v >= 30 ? v - 4 : v;
    }
    void body(std::vector<std::uint32_t>& w, unsigned n) {
        for (unsigned i = 0; i < n; ++i) {
            const auto c = r_.below(100);
            if (c < 14) {
                w.push_back(mov_x(xreg(), xreg()));
            } else if (c < 22) {
                w.push_back(mov16b(vreg(), vreg()));
            } else if (c < 26) {   // rotation and back (the copy back leaves one copy)
                const unsigned a = vreg(), b = (a + 1) & 31u, t = vreg();
                w.push_back(mov16b(t, b));
                w.push_back(mov16b(b, a));
                w.push_back(add4s(a, vreg(), vreg()));
                w.push_back(mov16b(a, b));
                w.push_back(mov16b(b, t));
            } else if (c < 34) {
                w.push_back(add4s(vreg(), vreg(), vreg()));
            } else if (c < 38) {
                w.push_back(eor16b(vreg(), vreg(), vreg()));
            } else if (c < 41) {
                w.push_back(sub4s(vreg(), vreg(), vreg()));
            } else if (c < 44) {
                w.push_back(add_d(vreg(), vreg(), vreg()));
            } else if (c < 46 && tbl_ok_) {
                const unsigned len = r_.below(4);
                w.push_back(tbl(vreg(), r_.below(29 - len), len, 30 + r_.below(2)));
            } else if (c < 46) {
                w.push_back(dup4s(vreg(), xreg()));
            } else if (c < 48) {
                w.push_back(umov_d(xreg(), vreg()));
            } else if (c < 52) {
                w.push_back(ldr_q(vreg(), 16, 16 * r_.below(16)));
            } else if (c < 55) {
                w.push_back(str_q(vreg(), 17, 16 * r_.below(16)));
            } else if (c < 60) {   // a loop-carried accumulator
                const auto a = xreg();
                w.push_back(a64::add_shift(true, false, false, 0, xreg(), 0, a, a));
            } else if (phase_ >= 0) {
                w.push_back(a64::add_shift(true, r_.chance(50), false, 0, xreg(), r_.below(4), xreg(), xreg()));
            } else {
                auto word = g_.data_or_memory();
                core::Inst d;   // keep the generator's registers (x9, x12, x18) intact
                core::decode(word, 0x1000, d);
                if (core::usage(d).write & ((1u << 9) | (1u << 12) | (1u << 18))) word = a64::nop();
                w.push_back(word);
            }
        }
    }
    void reset_regs() {
        wide_ = r_.chance(40);
        base_ = r_.below(26);
    }

private:
    Rng& r_;
    InstGen g_;
    bool wide_{};
    unsigned base_{};
};

struct Program {
    std::vector<std::uint32_t> words;
    std::size_t fault_word = ~std::size_t{0};   // the ldr [x9], #8 (fault programs)
};

// Two nested loops (counters x12, x18), sometimes a header falling into
// another header (Embree's traversal shape: one interrupt check covers both),
// forward branches inside the bodies and an early exit out of the inner loop.
Program generate(std::uint64_t seed, bool with_fault, unsigned outer_count = 0) {
    Rng rng(seed);
    Tier2Gen gen(rng);
    gen.reset_regs();
    Program p;
    auto& w = p.words;
    gen.body(w, rng.below(4));
    if (rng.chance(50)) {   // TBL index registers, defined once before the loops
        w.push_back(ldr_q(30, 16, 16 * rng.below(16)));
        w.push_back(ldr_q(31, 17, 16 * rng.below(16)));
        gen.tbl_ok_ = true;
    }
    w.push_back(a64::movw(false, 2, 0, outer_count ? outer_count : 1 + rng.below(3), 12));   // mov w12, #n
    const auto outer = w.size();
    gen.body(w, rng.below(3));
    w.push_back(a64::movw(false, 2, 0, 1 + rng.below(4), 18));        // mov w18, #m
    const bool shared_header = rng.chance(50);                         // inner header right after the outer one
    const bool phased = rng.chance(50);                                // inner and outer code use disjoint registers
    if (phased) gen.phase_ = 1;
    if (!shared_header) gen.body(w, 1 + rng.below(3));
    const auto inner = w.size();
    if (phased) gen.phase_ = 0;
    gen.body(w, 1 + rng.below(6) + (phased ? 8u : 0u));   // phased: enough registers for pressure
    if (with_fault) {
        p.fault_word = w.size();
        w.push_back(ldr_post9(gen.xreg()));
    }
    std::size_t early = ~std::size_t{0};
    if (rng.chance(30)) {   // early exit out of the inner loop (patched below)
        early = w.size();
        w.push_back(a64::cbz(true, false, 0, gen.xreg()));
    }
    gen.body(w, rng.below(5) + (phased ? 4u : 0u));
    if (phased) gen.phase_ = 1;
    w.push_back(a64::add_imm(true, true, true, 18, 18, 1));           // subs x18, x18, #1
    w.push_back(a64::bcond(1, static_cast<std::int32_t>(inner) - static_cast<std::int32_t>(w.size())));
    const auto after_inner = w.size();
    if (phased) {   // a sibling loop over the other registers: each lends the other's pins
        w.push_back(a64::movw(false, 2, 0, 1 + rng.below(4), 18));    // mov w18, #m
        const auto second = w.size();
        gen.body(w, 8 + rng.below(6));
        w.push_back(a64::add_imm(true, true, true, 18, 18, 1));       // subs x18, x18, #1
        w.push_back(a64::bcond(1, static_cast<std::int32_t>(second) - static_cast<std::int32_t>(w.size())));
    }
    gen.body(w, rng.below(4));
    w.push_back(a64::add_imm(true, true, true, 12, 12, 1));           // subs x12, x12, #1
    w.push_back(a64::bcond(1, static_cast<std::int32_t>(outer) - static_cast<std::int32_t>(w.size())));
    gen.phase_ = -1;
    gen.tbl_ok_ = false;
    gen.body(w, rng.below(3));
    if (early != ~std::size_t{0})
        w[early] |= (static_cast<std::uint32_t>(after_inner - early) & 0x7ffffu) << 5;
    // Forward conditional branches of the bodies (none generated) stay as is.
    return p;
}

std::string hex(const std::vector<std::uint32_t>& words) {
    std::string s;
    char buf[16];
    for (const auto x : words) {
        std::snprintf(buf, sizeof buf, " %08x", x);
        s += buf;
    }
    return s;
}

struct Config {
    const char* name;
    int optimize;
    bool lend;
    bool no_alloc;
    bool no_galias;
};
constexpr Config kConfigs[] = {
    {"tier2", 1, false, false, false},
    {"tier2+lend", 1, true, false, false},
    {"tier2 one pass, no gpr aliases", 1, false, true, true},
    {"plain", 0, false, false, false},
};

void apply(const Config& c, core::PlanOverrides& o) {
    o = core::default_plan_overrides();
    o.t2_lend = c.lend;
    o.t2_no_alloc = c.no_alloc;
    o.t2_no_galias = c.no_galias;
    core::set_overrides_for_testing(&o);
}

// ---- state at a fault --------------------------------------------------------------------
struct FaultCapture {
    const TranslatedRegion* region{};
    std::uintptr_t host{};
    const void* resume{};
    bool hit{};
    std::uint64_t guest_pc{};
    FlagsLocation flags{};
    std::uint64_t x[32]{}, v[32][2]{};
    std::uint32_t in_host{}, vin_host{};
} g_capture;

LONG CALLBACK capture_fault(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !g_capture.region) return EXCEPTION_CONTINUE_SEARCH;
    const auto rip = static_cast<std::uintptr_t>(info->ContextRecord->Rip);
    if (rip < g_capture.host || rip >= g_capture.host + g_capture.region->code.size()) return EXCEPTION_CONTINUE_SEARCH;
    const auto off = static_cast<std::uint32_t>(rip - g_capture.host);
    const DWORD64* regs = &info->ContextRecord->Rax;
    const M128A* xmm = &info->ContextRecord->Xmm0;
    for (const auto& f : g_capture.region->faults) {
        if (off < f.host_begin || off >= f.host_end) continue;
        g_capture.hit = true;
        g_capture.guest_pc = f.guest_pc;
        g_capture.flags = f.flags;
        for_each_fault_register(g_capture.region->pins, f, g_capture.region->fault_maps, g_capture.region->fault_map_regs,
                                [&](unsigned guest, unsigned host, bool vector) {
                                    if (vector) {
                                        g_capture.v[guest & 31][0] = xmm[host & 15].Low;
                                        g_capture.v[guest & 31][1] = static_cast<std::uint64_t>(xmm[host & 15].High);
                                        g_capture.vin_host |= 1u << (guest & 31);
                                    } else {
                                        g_capture.x[guest & 31] = regs[host & 15];
                                        g_capture.in_host |= 1u << (guest & 31);
                                    }
                                });
    }
    info->ContextRecord->Rip = reinterpret_cast<DWORD64>(g_capture.resume);
    return EXCEPTION_CONTINUE_EXECUTION;
}

} // namespace

// Random loop nests: every configuration against the interpreter (full guest
// state and memory), no interpreted instructions.
FX_TEST(core_tier2_loop_nests_differential) {
    register_families();
    static DiffRunner r;
    core::PlanOverrides o;
    unsigned failures = 0;
    for (std::uint64_t seed = 1; seed <= 1500 && failures < 6; ++seed) {
        const auto p = generate(seed, false);
        for (const auto& c : kConfigs) {
            apply(c, o);
            r.machine.options.optimize = static_cast<std::int8_t>(c.optimize);
            auto ctx = r.context(seed * 7 + 1);
            for (unsigned g = 0; g < 32; ++g)
                if (g != 16 && g != 17 && g != 31 && g != 30 && g != 9 && g != 12 && g != 18) ctx.x[g] &= 0xffff;
            if (!r.run(p.words, ctx, std::string("tier2 loop nest seed ") + std::to_string(seed) + " (" + c.name + ")" + hex(p.words))) {
                ++failures;
                break;
            }
            if (r.last.interprets != 0) {
                testing::report_failure(__FILE__, __LINE__, "interpreted instructions: seed " + std::to_string(seed));
                ++failures;
                break;
            }
        }
    }
    core::set_overrides_for_testing(nullptr);
    r.machine.options.optimize = -1;
}

// CPython's Unicode dictionary iterator scans empty entries before returning
// a key. The pointer and index remain live across both exits of the scan loop.
FX_TEST(core_tier2_dictionary_scan_differential) {
    register_families();
    DiffRunner r;
    r.machine.options.optimize = 1;
    using namespace a64;
    std::vector<std::uint32_t> prog = {
        movw(true, 2, 0, 0, 9),
        ldst_uimm(0, 0, 9, 11, 9),                      // keys->log2_index_bytes = 0
        movw(true, 2, 0, 1, 9),
        ldst_uimm(0, 0, 10, 11, 9),                     // Unicode entries
        movw(true, 2, 0, 12, 9),
        ldst_uimm(3, 0, 3, 11, 9),                      // keys->nentries = 12
    };
    for (unsigned i = 0; i < 12; ++i) {
        prog.push_back(ldst_imm9(3, 0, 33 + 16 * i, 0, 11, 16));
        prog.push_back(movw(true, 2, 0, i == 10 ? 1 : 0, 9));
        prog.push_back(ldst_imm9(3, 0, 41 + 16 * i, 0, 11, 9));
    }
    const std::vector<std::uint32_t> scan = {
        0xf9400d6a,  // ldr x10, [x11, #24]
        0x39402569,  // ldrb w9, [x11, #9]
        0x3940296c,  // ldrb w12, [x11, #10]
        0xeb0a011f,  // cmp x8, x10
        0x340001ac,  // cbz w12, empty
        0xd280002c,  // mov x12, #1
        0x9ac9218c,  // lsl x12, x12, x9
        0x91000909,  // add x9, x8, #2
        0x8b091189,  // add x9, x12, x9, lsl #4
        0x8b0b0129,  // add x9, x9, x11
        0x540000ea,  // b.ge empty
        0xf940052b,  // loop: ldr x11, [x9, #8]
        0xb50000eb,  // cbnz x11, found
        0x91000508,  // add x8, x8, #1
        0xeb0a011f,  // cmp x8, x10
        0x91004129,  // add x9, x9, #16
        0x54ffff6b,  // b.lt loop
        0xd2800000,  // empty: mov x0, #0
        0x14000002,  // b end
        0xf9400120,  // found: ldr x0, [x9]
    };
    prog.insert(prog.end(), scan.begin(), scan.end());
    for (unsigned start : {0u, 9u, 10u, 11u, 12u}) {
        auto ctx = r.context(42);
        ctx.x[11] = r.data_base() + 8192;
        ctx.x[8] = start;
        FX_REQUIRE(r.run(prog, ctx, "dictionary scan from " + std::to_string(start)));
    }
}

// Late, repeated calls to a tiny leaf can still be copied after a large
// interpreter region has filled its normal budget. Bound the extra copies
// and leave both first-tier and explicitly disabled policies unchanged.
FX_TEST(core_tier2_late_tiny_calls) {
    using namespace a64;
    DiffRunner r;
    const auto base = r.program_base();
    auto* words = reinterpret_cast<std::uint32_t*>(base);
    constexpr int calls = 644;
    for (int i = 0; i < calls; ++i) words[i] = bl(calls + 1 - i);
    words[calls] = brk(42);
    words[calls + 1] = add_imm(true, false, false, 0, 0, 1);
    words[calls + 2] = ret();
    const BufferCode code(base, base + 4 * (calls + 3));
    core::Plan plan;
    core::PlanOverrides overrides;
    TranslateOptions options;
    options.optimize = 1;
    for (bool lazy : {true, false}) {
        options.lazy = lazy;
        core::build_plan(base, code, options, overrides, plan);
        const unsigned copied = lazy ? 512 : 640;
        FX_CHECK_EQ(plan.inlined_calls, copied);
        FX_CHECK_EQ(plan.inlined_insts, 2 * copied);
        FX_REQUIRE(plan.insts.size() == calls + 1 + 2 * copied);
        FX_CHECK(plan.insts[3 * copied - 1].inline_ret);
        FX_CHECK_EQ(plan.insts[3 * copied - 1].link_pc, base + 4 * copied);
        FX_CHECK(!plan.insts[3 * copied].inline_call);
    }
    overrides.no_loop_inline = true;
    core::build_plan(base, code, options, overrides, plan);
    FX_CHECK_EQ(plan.inlined_calls, 512u);
    r.machine.options = options;
    auto ctx = r.context(4620);
    ctx.pc = base;
    ctx.x[0] = 0;
    const auto res = r.machine.run(ctx, code, kReturnToHostPc);
    FX_REQUIRE(res.ok && res.reason == ExitReason::brk && res.arg == 42);
    FX_CHECK_EQ(ctx.x[0], static_cast<std::uint64_t>(calls));
    FX_CHECK_EQ(ctx.x[30], base + 4 * calls);
}

FX_TEST(core_tier2_inline_return_link_paths) {
    using namespace a64;
    register_families();
    DiffRunner r;
    r.machine.options.optimize = 1;
    const auto base = r.program_base();
    for (bool merge : {false, true}) {
        const std::vector<std::uint32_t> prog{
            ldst_uimm(3, 0, 0, 1, 2), bl(5),  // store the replacement LR, then call
            movw(false, 2, 0, 1, 3), b(7),    // normal return
            movw(false, 2, 0, 2, 3), b(5),    // replacement return
            cbz(true, true, 2, 0), ret(),      // first path keeps LR
            ldst_uimm(3, 1, 0, 1, 30), merge ? b(-2) : ret(),
        };
        std::memcpy(reinterpret_cast<void*>(base), prog.data(), prog.size() * 4);
        const BufferCode code(base, base + prog.size() * 4);
        core::Plan plan;
        core::build_plan(base, code, r.machine.options, {}, plan);
        FX_REQUIRE(plan.inlined_calls == 1);
        unsigned returns = 0;
        for (const auto& pi : plan.insts) {
            if (!pi.inline_ret) continue;
            ++returns;
            // A backward edge from the reload makes the shared RET checked
            // even though the planner saw its unchanged-LR path first.
            FX_CHECK_EQ(pi.flow == core::Flow::cond, merge || pi.pc == base + 9 * 4);
        }
        FX_CHECK_EQ(returns, merge ? 1u : 2u);
        for (unsigned k = 0; k < 4; ++k) {
            auto ctx = r.context(4600 + k);
            ctx.x[0] = k & 1;
            ctx.x[1] = r.data_base() + 64;
            ctx.x[2] = base + (k & 2 ? 4 : 2) * 4;
            FX_REQUIRE(r.run(prog, ctx, "inline LR path and merge"));
            FX_CHECK_EQ(r.actual.x[3], k == 3 ? 2u : 1u);
        }
    }
}

FX_TEST(core_tier2_branch_forwarding_width_and_flags) {
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    for (bool wide : {false, true}) {
        for (bool nz : {false, true}) {
            for (unsigned k = 0; k < 8; ++k) {
                auto ctx = r.context(4800 + k);
                ctx.x[8] = (k & 1 ? 1ull << 63 : 0) | (k & 2 ? 1ull << 31 : 0) | (k & 4 ? 8ull : 0);
                const auto check = [&](std::uint32_t producer, std::uint32_t branch) {
                    const std::vector<std::uint32_t> prog{
                        producer, branch, add_imm(true, false, false, 1, 1, 1),
                        csel(true, false, 2, 0, 0, 1, 3),   // consume producer Z
                    };
                    FX_CHECK(r.run(prog, ctx, "branch operand width and live NZCV"));
                };
                check(logic_shift(wide, 3, 0, false, 8, 0, 8, 0), tbz(nz, wide ? 63 : 31, 2, 0));
                check(logic_imm(wide, 3, wide, wide ? 61 : 29, 0, 8, 0), tbz(nz, 3, 2, 0));
                check(add_imm(wide, true, true, 0, 8, 0), cbz(!wide, nz, 2, 0));
            }
        }
    }
}

FX_TEST(core_tier2_compare_switch_zero_arm) {
    using namespace a64;
    register_families();
    DiffRunner r;
    r.machine.options.optimize = 1;
    for (bool wide : {false, true}) {
        for (bool nz : {false, true}) {
            for (unsigned imm : {0u, 1u, 2u}) {
                for (unsigned variant = 0; variant < 4; ++variant) {
                    // The zero arm observes the original compare. Test a
                    // width change and an intervening input write as well.
                    const auto overwrite = add_imm(true, false, false, 8, 8, 1);
                    const std::vector<std::uint32_t> prog{
                        add_imm(wide, true, true, 31, 8, imm),
                        variant == 2 ? overwrite : nop(),
                        bcond(12, 4),   // GT
                        cbz(variant == 1 ? !wide : wide, nz, 2, 8),
                        nz || variant == 3 ? nop() : add_imm(true, true, true, 31, 9, 3),
                        csel(true, false, 2, 0, 0, 1, 3),
                        csel(true, false, 5, 2, 0, 4, 6),
                    };
                    for (auto v : {0ull, 1ull, 2ull, 1ull << 32, (1ull << 63), ~0ull}) {
                        auto ctx = r.context(4710 + variant);
                        ctx.x[8] = v;
                        FX_REQUIRE(r.run(prog, ctx, "CMP + B.GT + zero branch"));
                    }
                }
            }
        }
    }
}

FX_TEST(core_tier2_branch_operand_remains_dirty_until_tested) {
    DiffRunner r;
    r.machine.options.optimize = 1;
    core::PlanOverrides o = core::default_plan_overrides();
    o.no_pins = true;
    o.no_extra_pins = true;
    core::set_overrides_for_testing(&o);
    using namespace a64;
    for (unsigned kind = 0; kind < 2; ++kind) {
        for (unsigned g = 0; g < 30; ++g) {
            if (g == 16 || g == 17) continue;
            for (unsigned value : {0u, 1u}) {
                std::vector<std::uint32_t> prog;
                // Fill the six earlier scratch hosts so the tested value lands
                // in RAX, which materializing live NZCV evicts before the test.
                for (unsigned other = 0, filled = 0; filled < 6; ++other) {
                    if (other == g) continue;
                    prog.push_back(movw(true, 2, 0, 100 + other, other));
                    ++filled;
                }
                const std::vector<std::uint32_t> tail = {
                    movw(true, 2, 0, value, g),
                    add_shift(true, true, true, 0, 31, 0, 31, 31),  // cmp xzr, xzr
                    kind ? tbz(false, 0, 4, g) : cbz(true, false, 4, g),
                    movw(true, 2, 0, 42, g),
                    movw(true, 2, 0, 1, 16),
                    b(3),
                    movw(true, 2, 0, 42, g),
                    movw(true, 2, 0, 2, 16),
                    bcond(0, 2),
                    add_imm(true, false, false, 16, 16, 10),
                };
                prog.insert(prog.end(), tail.begin(), tail.end());
                auto ctx = r.context(5);
                ctx.x[g] = !value;
                FX_CHECK(r.run(prog, ctx, "dead branch operand " + std::to_string(g)));
            }
        }
    }
    core::set_overrides_for_testing(nullptr);
}

// A load faults in the k-th iteration of the inner loop of tier-2 code: the
// state rebuilt from pins, fault maps (dirty cache entries, copy aliases,
// lent pins) and the context equals the interpreter's before that load.
FX_TEST(core_tier2_fault_state_differential) {
    register_families();
    static DiffRunner r;
    auto* pages = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    FX_REQUIRE(pages);
    for (unsigned k = 0; k < 4096; ++k) pages[k] = static_cast<std::uint8_t>(k * 29 + 3);
    DWORD old = 0;
    VirtualProtect(pages + 4096, 4096, PAGE_NOACCESS, &old);
    core::PlanOverrides o;
    unsigned failures = 0, faults = 0, lent_sites = 0;
    for (std::uint64_t seed = 1; seed <= 600 && failures < 6; ++seed) {
        const auto p = generate(seed + 50000, true);
        const auto fault_pc = r.program_base() + 4 * p.fault_word;
        // The interpreter's state when the load is about to touch the page.
        Rng rng(seed);
        const unsigned before = 1 + rng.below(6);   // successful loads first
        auto start = r.context(seed * 11 + 5);
        start.x[9] = reinterpret_cast<std::uint64_t>(pages) + 4096 - 8ull * before;
        auto expect = start;
        expect.pc = r.program_base();
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, p.words.data(), p.words.size() * 4);
        program[p.words.size()] = 0xd4200000u | (0xdeadu << 5);
        r.reset_memory();
        bool reached = false;
        for (unsigned steps = 0; steps < 200000; ++steps) {
            if (expect.pc == fault_pc && expect.x[9] >= reinterpret_cast<std::uint64_t>(pages) + 4096) {
                reached = true;
                break;
            }
            if (expect.pc == r.program_base() + 4 * p.words.size()) break;
            FX_REQUIRE(testing::oracle_step(expect, *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc))));
        }
        if (!reached) continue;   // an early exit left the loop first
        for (const auto& c : kConfigs) {
            if (c.optimize == 0) continue;
            apply(c, o);
            r.machine.options.optimize = static_cast<std::int8_t>(c.optimize);
            const BufferCode code(r.code_base(), r.program_base() + (p.words.size() + 1) * 4);
            r.reset_memory();
            auto ctx = start;
            r.machine.reset();
            r.machine.prepare(ctx);
            const auto* host = r.machine.entry_for(r.program_base(), code);
            FX_REQUIRE(host != nullptr);
            FX_REQUIRE(r.machine.regions.size() == 1);
            g_capture = {};
            g_capture.region = &r.machine.regions.back();
            g_capture.host = reinterpret_cast<std::uintptr_t>(host) - r.machine.regions.back().entries[0].offset;
            g_capture.resume = ctx.stub_dispatch_exit;
            auto* handler = AddVectoredExceptionHandler(1, capture_fault);
            ctx.pc = r.program_base();
            r.machine.enter(ctx, host);
            RemoveVectoredExceptionHandler(handler);
            const std::string label = std::string("tier2 fault seed ") + std::to_string(seed) + " (" + c.name + ")" + hex(p.words);
            if (!g_capture.hit) {
                testing::report_failure(__FILE__, __LINE__, label + ": no fault");
                ++failures;
                break;
            }
            ++faults;
            if (c.lend)   // lent pins appear in fault maps as "in the context"
                for (const auto& reg : r.machine.regions.back().fault_map_regs) lent_sites += reg.host == kFaultMapContext;
            auto state = ctx;
            for (unsigned g = 0; g < 32; ++g) {
                if ((g_capture.in_host >> g) & 1u) state.x[g] = g_capture.x[g];
                if ((g_capture.vin_host >> g) & 1u) {
                    state.v[g][0] = g_capture.v[g][0];
                    state.v[g][1] = g_capture.v[g][1];
                }
            }
            state.pc = g_capture.guest_pc;
            // NZCV: not compared. Dead flags (overwritten before any read, e.g.
            // by the loop's next SUBS) are not materialized for faults, in plain
            // translations as well; host EFLAGS would need the runtime's conversion.
            state.nzcv = expect.nzcv;
            if (state.pc != fault_pc) {
                testing::report_failure(__FILE__, __LINE__, label + ": wrong fault pc");
                ++failures;
                break;
            }
            testing::compare_contexts(expect, state, label + " (state at the fault)");
        }
    }
    VirtualFree(pages, 0, MEM_RELEASE);
    core::set_overrides_for_testing(nullptr);
    r.machine.options.optimize = -1;
    std::printf("    faults checked: %u; lent pins in fault maps: %u\n", faults, lent_sites);
    FX_CHECK(faults > 200);
    FX_CHECK(lent_sites > 0);
}

// With all nine scratch GPRs and all sixteen XMMs dirty, a fresh load
// destination would force an observable spill. The fault must still see
// the old value, including when LDR overwrites its own address register.
FX_TEST(core_tier2_full_scratch_fault_maps) {
    using namespace a64;
    register_families();
    core::ScopedDispatchPolicyForTesting policy("");
    DiffRunner r;
    r.machine.options.optimize = 1;
    core::PlanOverrides o{};
    o.no_pins = true;
    o.vector_pin_limit = 0;
    const auto base = r.program_base();
    struct Case { std::uint32_t access; bool overflow; };
    for (const auto [access, overflow] : {Case{ldst_uimm(3, 1, 0, 1, 1), false}, Case{ldr_q(0, 1, 0), false},
                                         Case{ldst_uimm(3, 0, 0, 1, 4), false}, Case{str_q(4, 1, 0), false},
                                         Case{ldr_q(0, 1, 0), true}}) {
        std::vector<std::uint32_t> prog;
        for (unsigned v = 0; v < 15; ++v) prog.push_back(ldr_q(v, 16, 16 * v));
        // v15 starts as a copy of a context slot. At the next guest access
        // one XMM is still free. Only a second copy must go to the context.
        prog.push_back(mov16b(15, 20));
        if (overflow) prog.push_back(mov16b(16, 21));
        prog.push_back(str_q(3, 16, 256));
        prog.push_back(add_imm(true, false, false, 1, 17, 8));
        prog.push_back(add_imm(true, false, false, 2, 16, 512));
        for (unsigned g = 3; g <= 9; ++g) prog.push_back(movw(true, 2, 0, 100 + g, g));
        prog.push_back(ldst_uimm(3, 0, 0, 2, 3));
        prog.push_back(str_q(3, 2, 16));
        const auto fault_pc = base + 4 * prog.size();
        prog.push_back(access);
        auto start = r.context(0x99a);
        core::set_overrides_for_testing(&o);
        const bool ok = r.run(prog, start, "full scratch successful access");
        core::set_overrides_for_testing(nullptr);
        FX_REQUIRE(ok && r.machine.regions.size() == 1 && r.last.interprets == 0);
        const BufferCode code(base, base + 4 * (prog.size() + 1));
        const auto* host = r.machine.entry_for(base, code);
        FX_REQUIRE(host && r.machine.regions.size() == 1);
        const auto& region = r.machine.regions.front();
        FX_REQUIRE(region.pins.empty());
        start.x[17] = 0;   // fault at address 8 after the successful stores
        start.pc = base;
        auto expect = start;
        for (std::size_t i = 0; i + 1 < prog.size(); ++i)
            FX_REQUIRE(testing::oracle_step(expect, prog[i]));
        auto ctx = start;
        r.machine.prepare(ctx);
        g_capture = {};
        g_capture.region = &region;
        g_capture.host = reinterpret_cast<std::uintptr_t>(host) - region.entries[0].offset;
        g_capture.resume = ctx.stub_dispatch_exit;
        auto* handler = AddVectoredExceptionHandler(1, capture_fault);
        FX_REQUIRE(handler);
        r.machine.enter(ctx, host);
        RemoveVectoredExceptionHandler(handler);
        FX_REQUIRE(g_capture.hit);
        FX_CHECK_EQ(g_capture.guest_pc, fault_pc);
        FX_CHECK_EQ(g_capture.in_host, 0x3feu);
        FX_CHECK_EQ(g_capture.vin_host, 0xffffu);
        // Check for premature writeback independently of fault recovery.
        if (overflow) std::memcpy(start.v[16], expect.v[16], sizeof(start.v[16]));
        FX_CHECK(std::memcmp(ctx.x, start.x, sizeof(ctx.x)) == 0);
        FX_CHECK(std::memcmp(ctx.v, start.v, sizeof(ctx.v)) == 0);
        for (unsigned g = 0; g < 32; ++g) {
            if ((g_capture.in_host >> g) & 1u) ctx.x[g] = g_capture.x[g];
            if ((g_capture.vin_host >> g) & 1u) std::memcpy(ctx.v[g], g_capture.v[g], sizeof(ctx.v[g]));
        }
        ctx.pc = g_capture.guest_pc;
        testing::compare_contexts(expect, ctx, "full scratch state at fault");
    }
    g_capture = {};
}

// The same faulting load is reached through two different register maps.
// The table path still owns copies of x19/x20 and the sign-extended value,
// while the secondary entry has independent values for all of them.
FX_TEST(core_tier2_whole_switch_fault_state) {
    using namespace a64;
    register_families();
    DiffRunner r;
    r.machine.options.optimize = 1;
    const auto base = r.program_base();
    auto* w = reinterpret_cast<std::uint32_t*>(base);
    constexpr unsigned first = 13, table = first + 256 * 3;
    w[0] = bitfield(false, 2, 0, 7, 23, 23);
    w[1] = mov_x(26, 20);
    w[2] = mov_x(25, 19);
    w[3] = mov_x(10, 20);
    w[4] = mov_x(27, 19);
    w[5] = mov_x(9, 20);
    w[6] = mov_x(24, 19);
    w[7] = bitfield(true, 0, 0, 31, 21, 22);
    w[8] = adr(false, 4 * (table - 8), 11);
    w[9] = ldst_reg(2, 2, 23, 2, true, 11, 8);
    w[10] = adr(false, 4 * (first - 10), 11);
    w[11] = add_shift(true, false, false, 0, 8, 2, 11, 8);
    w[12] = br(8);
    for (unsigned k = 0; k < 256; ++k) {
        const auto h = first + 3 * k;
        w[h] = ldst_uimm(3, 1, 0, 16, 24);   // fault before overwriting x24
        w[h + 1] = add_imm(true, false, false, 2, 22, k);
        w[h + 2] = brk(0xdead);
        w[table + k] = 3 * k;
    }
    BufferCode code(base, base + 4 * (table + 256));
    code.fn_begin = base;
    code.fn_end = base + 4 * (table + 256);
    auto start = r.context(0x6400);
    start.x[16] = 0;
    start.x[21] = 0xbeef000080000123ull;
    start.x[23] = 0x12ff;
    const auto fault_pc = base + 4 * (first + 3 * 255);
    r.machine.prepare(start);
    const auto* host = r.machine.entry_for(base, code);
    FX_REQUIRE(host && r.machine.regions.size() == 1);
    const auto& region = r.machine.regions.front();
    for (const auto pc : {base, fault_pc}) {
        auto ctx = start;
        ctx.pc = pc;
        auto expect = ctx;
        for (unsigned i = 0; expect.pc != fault_pc && i < first; ++i)
            FX_REQUIRE(testing::oracle_step(expect, *reinterpret_cast<const std::uint32_t*>(expect.pc)));
        FX_REQUIRE(expect.pc == fault_pc);
        const auto* entry = r.machine.entry_for(pc, code);
        FX_REQUIRE(entry && r.machine.regions.size() == 1);
        g_capture = {};
        g_capture.region = &region;
        g_capture.host = reinterpret_cast<std::uintptr_t>(host) - region.entries[0].offset;
        g_capture.resume = ctx.stub_dispatch_exit;
        auto* handler = AddVectoredExceptionHandler(1, capture_fault);
        r.machine.enter(ctx, entry);
        RemoveVectoredExceptionHandler(handler);
        FX_REQUIRE(g_capture.hit);
        FX_CHECK_EQ(g_capture.guest_pc, fault_pc);
        for (unsigned g = 0; g < 32; ++g)
            if ((g_capture.in_host >> g) & 1u) ctx.x[g] = g_capture.x[g];
        ctx.pc = g_capture.guest_pc;
        testing::compare_contexts(expect, ctx, pc == base ? "table edge fault" : "external handler fault");
        if (pc == base) {
            const auto carried = (1u << 24) | (1u << 25) | (1u << 26) | (1u << 27) | (1u << 22) | (1u << 23);
            FX_CHECK_EQ(g_capture.in_host & carried, carried);
        }
    }
    g_capture = {};
}

FX_TEST(core_adjacent_pdata_branch_keeps_whole_function) {
    DiffRunner r;
    constexpr unsigned body = 8239;
    const auto base = r.program_base();
    auto* words = reinterpret_cast<std::uint32_t*>(base);
    words[0] = a64::b(1);
    for (unsigned i = 1; i <= body; ++i) words[i] = a64::add_imm(true, false, false, 1, 1, 1);
    words[body + 1] = a64::ret();   // readable, outside the unwind range
    BufferCode code(base, base + 4 * (body + 2));
    code.fn_begin = base + 4;
    code.fn_end = base + 4 * (body + 1);
    TranslateOptions options;
    options.max_instructions = 1024;
    options.window_forward = 64;
    core::Plan plan;
    core::PlanOverrides overrides;
    const auto build = [&] { core::build_plan(base, code, options, overrides, plan); };
    build();
    FX_REQUIRE(plan.insts.size() == body + 1);
    FX_CHECK_EQ(plan.insts.front().pc, base);
    FX_CHECK_EQ(plan.insts.front().taken, 1);
    FX_CHECK_EQ(plan.insts.back().pc, code.fn_end - 4);
    FX_CHECK_EQ(plan.insts.back().fall, -1);
    FX_CHECK_EQ(plan.entries.size(), 1u);
    FX_CHECK_EQ(plan.entries.front().index, 0);
    if (!core::default_plan_overrides().old_cap) {
        const auto region = translate_region(base, code, options);
        FX_REQUIRE(!region.guest_ranges.empty());
        FX_CHECK_EQ(region.guest_ranges.front().first, base);
        FX_CHECK_EQ(region.guest_ranges.front().second, code.fn_end);
    }

    code.covered.push_back(code.fn_begin);
    build();
    FX_CHECK_EQ(plan.insts.size(), 1u);
    FX_CHECK_EQ(plan.insts.front().taken, -1);
    code.covered.clear();
    options.lazy = true;
    options.lazy_max_instructions = 8;
    build();
    FX_CHECK_EQ(plan.insts.size(), 8u);
    FX_CHECK(plan.truncated);
    options.lazy = false;
    overrides.old_cap = true;
    build();
    FX_CHECK_EQ(plan.insts.size(), 16u);
    overrides.old_cap = false;
    code.image = false;
    build();
    FX_CHECK_EQ(plan.insts.size(), 16u);
    code.image = true;
    words[0] = a64::b(2);   // interior target
    build();
    FX_CHECK_EQ(plan.insts.size(), 15u);
    words[0] = a64::bcond(14, 1);   // B.AL is also classified as a jump
    build();
    FX_CHECK_EQ(plan.insts.size(), 16u);
    words[0] = words[1];  // ordinary fallthrough
    build();
    FX_CHECK_EQ(plan.insts.size(), 16u);
}

// A loop of several blocks in code without .pdata: one region, whatever block
// of it is entered first, that ends at the function's own end. Blocks outside
// the window are exits.
FX_TEST(core_window_multi_block_loop_is_one_region) {
    register_families();
    DiffRunner r;
    using namespace a64;
    const std::vector<std::uint32_t> prog = {
        movw(true, 2, 0, 40, 12),                 //  0 x12 = 40
        cbz(true, false, 5, 5),                   //  1 loop: cbz x5, 6
        add_imm(true, false, false, 2, 2, 3),     //  2
        tbz(true, 1, 3, 2),                       //  3 tbnz x2, #1, 6
        logic_shift(true, 2, 0, false, 2, 5, 4, 4),   //  4 eor x4, x4, x2, lsl #5
        b(3),                                     //  5 b 8
        add_imm(true, true, true, 31, 2, 77),     //  6 cmp x2, #77
        csel(true, false, 4, 8, 0, 2, 4),         //  7 csel x4, x2, x4, hi
        add_imm(true, false, false, 5, 5, 1),     //  8
        logic_shift(true, 0, 0, false, 12, 0, 5, 5),  //  9 and x5, x5, x12
        add_imm(true, true, true, 12, 12, 1),     // 10 subs x12, x12, #1
        bcond(1, -10),                            // 11 b.ne 1
        b(3),                                     // 12 b 15 (the end)
        0,                                        // 13 udf: between functions
        add_imm(true, false, false, 7, 7, 1),     // 14 another function
    };
    const auto base = r.program_base();
    auto* words = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(base));
    std::memcpy(words, prog.data(), prog.size() * 4);
    words[prog.size()] = brk(1);
    const BufferCode code(base, base + 4 * (prog.size() + 1));
    TranslateOptions options;
    options.optimize = 1;
    core::Plan plan;
    const auto build = [&](std::size_t start, std::size_t forward, std::size_t backward) {
        options.window_forward = static_cast<std::uint32_t>(4 * forward);
        options.window_backward = static_cast<std::uint32_t>(4 * backward);
        core::build_plan(base + 4 * start, code, options, core::default_plan_overrides(), plan);
        std::vector<unsigned> at;
        for (const auto& pi : plan.insts) at.push_back(static_cast<unsigned>((pi.pc - base) / 4));
        return at;
    };
    const std::vector<unsigned> loop = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 15};
    auto all = loop;
    all.insert(all.begin(), 0u);
    FX_CHECK(build(0, 2048, 512) == all);
    for (std::size_t start = 1; start <= 11; ++start) {
        FX_CHECK(build(start, 2048, 512) == loop);
        FX_CHECK(plan.has_back_edges);
    }
    FX_CHECK((build(8, 2048, 7) == loop));
    FX_CHECK((build(8, 2048, 6) == std::vector<unsigned>{8, 9, 10, 11, 12, 15}));   // the header is before the window
    FX_CHECK((build(0, 11, 512) == std::vector<unsigned>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}));   // the latch is after it

    r.machine.options.window_forward = 8192;
    r.machine.options.window_backward = 2048;
    for (const int optimize : {0, 1}) {
        r.machine.options.optimize = static_cast<std::int8_t>(optimize);
        FX_CHECK(r.run(prog, r.context(0xf600 + optimize), "loop in a window"));
        FX_CHECK_EQ(r.machine.regions.size(), 1u);
    }
}

// Tier-up from a loop: a counted first-tier region exits with tier_up_loop
// after 16 x threshold iterations, its start is retranslated optimized and the
// loop resumes at its header (a region of its own from there); results match.
FX_TEST(core_tier2_loop_tier_up) {
    register_families();
    DiffRunner r;
    r.machine.options.lazy = true;
    r.machine.options.optimize = 1;
    r.machine.options.tier_threshold = 1;   // 16 iterations
    unsigned tier_ups = 0;
    for (std::uint64_t seed = 1; seed <= 60; ++seed) {
        const auto p = generate(seed + 90000, false, 40);   // a long outer loop
        auto ctx = r.context(seed * 3);
        for (unsigned g = 0; g < 32; ++g)
            if (g != 16 && g != 17 && g != 31 && g != 30 && g != 9 && g != 12 && g != 18) ctx.x[g] &= 0xffff;
        FX_REQUIRE(r.run(p.words, ctx, "tier-up from a loop seed " + std::to_string(seed) + hex(p.words)));
        tier_ups += r.last.tier_ups;
    }
    FX_CHECK(tier_ups >= 60u);
    // A region without loops is final (no counter, tier 1).
    const std::vector<std::uint32_t> straight = {a64::add_imm(true, false, false, 0, 0, 1), a64::ret()};
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, straight.data(), straight.size() * 4);
    const BufferCode code(r.code_base(), r.program_base() + straight.size() * 4);
    const auto t = translate_region(r.program_base(), code, r.machine.options);
    FX_CHECK_EQ(t.tier, 1u);
    r.machine.options = TranslateOptions{};
}

FX_TEST(core_tier2_logic_after_work) {
    register_families();
    DiffRunner r;
    r.machine.options.optimize = 1;
    using namespace a64;
    for (unsigned variant = 0; variant < 5; ++variant) {
        std::vector<std::uint32_t> words{
            add_imm(true, false, false, 12, 12, 1),
            logic_imm(true, 3, 1, 0, 7, 12, 12),   // ands x12,x12,#255
            logic_imm(true, 2, 1, 0, 7, 4, 4),     // eor x4,x4,#255
            bcond(1, -3)};
        if (variant == 1) words[1] = 0x6a0b018cu;  // ands w12,w12,w11
        if (variant == 2) words[2] = add_imm(true, false, false, 12, 12, 1);
        if (variant == 3) words[2] = 0xf9400204u;  // ldr x4,[x16]
        if (variant == 4) words[2] = 0x9a9f17e4u;  // cset x4,eq
        auto ctx = r.context(2460 + variant);
        ctx.x[11] = 255;
        ctx.x[12] = variant == 2 ? 249 : 248;
        FX_REQUIRE(r.run(words, ctx, "logic across loop work " + std::to_string(variant)));
        if (variant < 2 && !core::codegen_knob_bits()) {
            const auto& code = r.machine.regions.front().code;
            bool fused = false;
            for (std::size_t k = 0; k + 3 < code.size(); ++k) {
                if (code[k] == 0x85 && code[k + 1] >= 0xc0)
                    fused |= code[k + 2] == 0x75 || (code[k + 2] == 0x0f && code[k + 3] == 0x85);
            }
            FX_CHECK(fused);
        }
    }
}

FX_TEST(core_tier2_compare_after_work) {
    register_families();
    DiffRunner r;
    r.machine.options.optimize = 1;
    using namespace a64;
    for (unsigned variant = 0; variant < 4; ++variant) {
        std::vector<std::uint32_t> words{
            add_imm(true, false, false, 12, 12, 1),
            add_imm(true, true, true, 31, 12, 293), // cmp x12,#293
            add4s(3, 3, 2),
            logic_imm(true, 0, 1, 0, 7, 4, 4),    // and x4,x4,#255
            bcond(1, -4)};
        if (variant == 1) words[3] = add_imm(true, false, false, 12, 12, 1);
        if (variant == 2) words[3] = 0xf9400204u;  // ldr x4,[x16]
        if (variant == 3) words[3] = 0x9a9f17e4u;  // cset x4,eq
        auto ctx = r.context(2420 + variant);
        ctx.x[12] = 280;
        FX_REQUIRE(r.run(words, ctx, "compare across loop work " + std::to_string(variant)));
        if (!variant && !core::codegen_knob_bits()) {
            const auto& code = r.machine.regions.front().code;
            bool fused = false;
            for (std::size_t k = 0; k + 7 < code.size(); ++k) {
                if (code[k] == 0x81 && (code[k + 1] & 0xf8) == 0xf8 && code[k + 2] == 0x25 &&
                    code[k + 3] == 1 && !code[k + 4] && !code[k + 5])
                    fused |= code[k + 6] == 0x75 || (code[k + 6] == 0x0f && code[k + 7] == 0x85);
            }
            FX_CHECK(fused);
        }
    }
}

// Embree's traversal shape: a loop header that falls into another loop's
// header keeps no interrupt check of its own in tier 2 (every cycle through
// it passes the other one), and an interrupt requested before any iteration
// is still taken.
FX_TEST(core_tier2_interrupt_checks) {
    register_families();
    DiffRunner r;
    using namespace a64;
    const std::vector<std::uint32_t> prog = {
        movw(false, 2, 0, 3, 12),                        // mov w12, #3
        movw(false, 2, 0, 2, 18),                        // L1: mov w18, #2
        add_imm(true, false, false, 0, 0, 1),            // L2: add x0, x0, #1
        add_imm(true, true, true, 18, 18, 1),            // subs x18, x18, #1
        bcond(1, -2),                                    // b.ne L2
        add_imm(true, true, true, 12, 12, 1),            // subs x12, x12, #1
        bcond(1, -5),                                    // b.ne L1
    };
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, prog.data(), prog.size() * 4);
    BufferCode code(r.code_base(), r.program_base() + prog.size() * 4);
    code.image = true;
    const auto count_checks = [](const TranslatedRegion& t) {   // cmp dword [r15 + disp32(interrupt_pending)], 0
        const auto disp = static_cast<std::int32_t>(offsetof(GuestContext, interrupt_pending)) - static_cast<std::int32_t>(kContextBias);
        unsigned n = 0;
        for (std::size_t k = 0; k + 8 <= t.code.size(); ++k) {
            std::int32_t d;
            std::memcpy(&d, t.code.data() + k + 3, 4);
            n += t.code[k] == 0x41 && t.code[k + 1] == 0x83 && t.code[k + 2] == 0xbf && d == disp;
        }
        return n;
    };
    TranslateOptions plain, opt;
    plain.optimize = 0;
    opt.optimize = 1;
    const auto a = translate_region(r.program_base(), code, plain);
    const auto b = translate_region(r.program_base(), code, opt);
    FX_CHECK_EQ(count_checks(a), 3u);   // region start, L1, L2
    FX_CHECK_EQ(count_checks(b), 2u);   // region start, L2
    const auto optimized_checks = [&](std::vector<std::uint32_t> words) {
        std::memcpy(program, words.data(), words.size() * 4);
        BufferCode buf(r.code_base(), r.program_base() + words.size() * 4);
        buf.image = true;
        return count_checks(translate_region(r.program_base(), buf, opt));
    };
    // The inner shift terminates, but the outer loop may run forever.
    // Dropping L2's check must not also drop the one at L1.
    FX_CHECK_EQ(optimized_checks({movw(false, 2, 0, 3, 18),
                                  add_shift(true, false, true, 0, 18, 0, 18, 18),
                                  bcond(1, -1), cbz(true, true, -3, 4), ret()}), 2u);
    std::vector<std::uint32_t> counted{
        movw(false, 2, 0, 37, 12), add_imm(true, false, false, 12, 12, 1),
        add_imm(true, true, true, 31, 12, 293), bcond(1, -2), ret()};
    FX_CHECK_EQ(optimized_checks(counted), 1u);   // exactly 256 iterations
    counted[0] = movw(false, 2, 0, 36, 12);
    FX_CHECK_EQ(optimized_checks(counted), 2u);   // too long
    counted[0] = movw(false, 2, 0, 293, 12);
    FX_CHECK_EQ(optimized_checks(counted), 2u);   // wraps before reaching 293
    counted[0] = movw(false, 2, 0, 37, 12);
    counted.insert(counted.begin(), cbz(true, true, 2, 4));
    FX_CHECK_EQ(optimized_checks(counted), 2u);   // skips initialization
    r.machine.options.optimize = 1;
    auto ctx = r.context(5);
    ctx.interrupt_pending = 1;
    FX_REQUIRE(r.run(prog, ctx, "interrupt in a tier-2 loop nest"));
    FX_CHECK(r.last.interrupts >= 1u);
    r.machine.options.optimize = -1;
}

// Compare the planner's loop boundaries with direct reachability. Layout
// back edges include side paths, self-edges and several returns to one
// header. Only a source reachable from its target can close a cycle.
FX_TEST(core_loop_header_reachability) {
    register_families();
    DiffRunner r;
    using namespace a64;
    Rng rng(0x518a9);
    for (unsigned trial = 0; trial < 96; ++trial) {
        std::vector<std::uint32_t> words;
        const auto count = static_cast<std::int32_t>(4 + rng.below(96));
        for (std::int32_t i = 0; i < count; ++i) {
            const auto target = static_cast<std::int32_t>(rng.below(count));
            words.push_back(rng.chance(25) ? b(target - i) : cbz(true, true, target - i, rng.below(16)));
        }
        words.push_back(ret());
        std::memcpy(reinterpret_cast<void*>(r.program_base()), words.data(), words.size() * 4);
        const BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
        TranslateOptions options;
        options.optimize = static_cast<std::int8_t>(trial % 2);
        core::Plan plan;
        core::build_plan(r.program_base(), code, options, {}, plan);
        const auto n = static_cast<std::int32_t>(plan.insts.size());
        for (std::int32_t h = 0; h < n; ++h) {
            std::vector<bool> seen(n);
            std::vector<std::int32_t> work{h};
            seen[h] = true;
            std::int32_t last = -1;
            while (!work.empty()) {
                const auto u = work.back();
                work.pop_back();
                plan.for_each_successor(u, [&](std::int32_t v) {
                    if (v == h && u >= h && u > last) last = u;
                    if (!seen[v]) {
                        seen[v] = true;
                        work.push_back(v);
                    }
                });
            }
            FX_CHECK_EQ(plan.insts[h].loop_end, last);
            FX_CHECK_EQ(plan.insts[h].loop_header, last >= 0);
        }
    }
}

// An interpreter's shape (fxbench interp_switch): a case falls into the
// shared tail, which falls into the dispatch, and each of the three is a
// loop header of its own. Every cycle passes the dispatch, so tier 2 keeps
// only its check; deciding the headers first to last kept the tail's too.
FX_TEST(core_tier2_interrupt_checks_header_chain) {
    register_families();
    DiffRunner r;
    using namespace a64;
    const std::vector<std::uint32_t> prog = {
        movw(false, 2, 0, 40, 12),                       // 0 mov w12, #40
        b(3),                                            // 1 b dispatch (4)
        add_imm(true, false, false, 0, 0, 1),            // 2 case: add x0, x0, #1
        add_imm(true, false, false, 1, 1, 3),            // 3 tail: add x1, x1, #3
        add_imm(false, true, true, 12, 12, 1),           // 4 dispatch: subs w12, w12, #1
        bcond(0, 5),                                     // 5 b.eq end (10)
        tbz(true, 0, -4, 12),                            // 6 tbnz w12, #0, case (2)
        tbz(true, 1, -4, 12),                            // 7 tbnz w12, #1, tail (3)
        b(-4),                                           // 8 b dispatch (4)
        nop(),                                           // 9
        nop(),                                           // 10 end
    };
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, prog.data(), prog.size() * 4);
    BufferCode code(r.code_base(), r.program_base() + prog.size() * 4);
    code.image = true;
    const auto disp = static_cast<std::int32_t>(offsetof(GuestContext, interrupt_pending)) - static_cast<std::int32_t>(kContextBias);
    const auto count_checks = [&](const TranslatedRegion& t) {
        unsigned n = 0;
        for (std::size_t k = 0; k + 8 <= t.code.size(); ++k) {
            std::int32_t d;
            std::memcpy(&d, t.code.data() + k + 3, 4);
            n += t.code[k] == 0x41 && t.code[k + 1] == 0x83 && t.code[k + 2] == 0xbf && d == disp;
        }
        return n;
    };
    TranslateOptions plain, opt;
    plain.optimize = 0;
    opt.optimize = 1;
    FX_CHECK_EQ(count_checks(translate_region(r.program_base(), code, plain)), 4u);   // start, case, tail, dispatch
    FX_CHECK_EQ(count_checks(translate_region(r.program_base(), code, opt)), 2u);     // start, dispatch
    for (const int optimize : {0, 1}) {
        r.machine.options.optimize = static_cast<std::int8_t>(optimize);
        FX_CHECK(r.run(prog, r.context(7), "header chain"));
        auto ctx = r.context(8);
        ctx.interrupt_pending = 1;
        FX_REQUIRE(r.run(prog, ctx, "interrupt in a header chain"));
        FX_CHECK(r.last.interrupts >= 1u);
    }
    r.machine.options.optimize = -1;
}

// Count mov r64, [r15 + disp8] for an unpinned guest slot.
static unsigned slot_loads(const TranslatedRegion& region, unsigned g, std::size_t begin, std::size_t end) {
    unsigned loads = 0;
    const auto& bytes = region.code;
    for (auto i = begin; i + 3 < end; ++i)
        if ((bytes[i] & 0xfb) == 0x49 && bytes[i + 1] == 0x8b && (bytes[i + 2] & 0xc7) == 0x47 &&
            bytes[i + 3] == static_cast<std::uint8_t>(x_disp(g))) ++loads;
    return loads;
}

FX_TEST(core_tier2_short_header_invariants) {
    register_families();
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    core::PlanOverrides o{};
    o.no_pins = true;   // make retention depend solely on the cache
    std::vector<std::uint32_t> w{movw(false, 2, 0, 9, 5), cbz(false, false, 0, 5)};
    w.insert(w.end(), 40, nop());   // beyond the old header's 32-word window
    w.push_back(ldst_reg(3, 1, 12, 3, false, 16, 0));   // ldr x0, [x16, x12]
    w.push_back(ldst_reg(3, 1, 13, 3, false, 16, 1));
    w.push_back(add_shift(true, false, false, 0, 1, 0, 0, 2));
    w.push_back(add_imm(false, true, false, 5, 5, 1));
    w.push_back(b(1 - static_cast<int>(w.size())));
    w[1] = cbz(false, false, static_cast<int>(w.size()) - 1, 5);
    w.push_back(nop());
    auto ctx = r.context(0xb301);
    ctx.x[12] = 8;
    ctx.x[13] = 32;
    std::vector<core::InstructionMapEntry> map;
    core::set_overrides_for_testing(&o);
    core::instruction_map_sink() = &map;
    const bool ok = r.run(w, ctx, "short loop header with invariant offsets");
    core::instruction_map_sink() = nullptr;
    core::set_overrides_for_testing(nullptr);
    FX_REQUIRE(ok && r.last.interprets == 0 && r.machine.regions.size() == 1 && map.size() >= 2);
    FX_REQUIRE(map[1].pc == r.program_base() + 4 && map[1].leader);
    const auto& region = r.machine.regions.front();
    for (const unsigned g : {12u, 13u}) {
        FX_CHECK_EQ(slot_loads(region, g, 0, map[1].label), 1u);
        FX_CHECK_EQ(slot_loads(region, g, map[1].label, region.stats.hot_bytes), 0u);
    }
}

// Neither the preheader nor the full pass-1 latch cache supplies the
// offsets. The two back edges target adjacent headers, so a reload moved
// from the indexed loads to either header would still run in the loop.
FX_TEST(core_tier2_loop_hoist_under_pressure) {
    register_families();
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    core::PlanOverrides o{};
    o.no_pins = true;
    std::vector<std::uint32_t> w{
        movw(false, 2, 0, 9, 5), nop(), cbz(false, false, 0, 5),
        ldst_reg(3, 1, 12, 3, false, 16, 0), ldst_reg(3, 1, 13, 3, false, 16, 1),
        add_shift(true, false, false, 0, 1, 0, 0, 2),
    };
    // Fill every scratch host with a distinct observable result in pass 1.
    for (unsigned g : {3u, 4u, 6u, 7u, 8u, 9u, 10u, 11u, 14u, 15u})
        w.push_back(add_imm(true, false, false, g, 2, g));
    w.push_back(add_imm(false, true, false, 5, 5, 1));
    w.push_back(tbz(false, 0, 1 - static_cast<int>(w.size()), 5));
    w.push_back(b(2 - static_cast<int>(w.size())));
    w[2] = cbz(false, false, static_cast<int>(w.size()) - 2, 5);
    w.push_back(nop());
    auto ctx = r.context(0xb401);
    ctx.x[12] = 8;
    ctx.x[13] = 32;
    std::vector<core::InstructionMapEntry> map;
    core::set_overrides_for_testing(&o);
    core::instruction_map_sink() = &map;
    const bool ok = r.run(w, ctx, "clean invariant offsets across both loop headers");
    core::instruction_map_sink() = nullptr;
    core::set_overrides_for_testing(nullptr);
    FX_REQUIRE(ok && r.last.interprets == 0 && r.machine.regions.size() == 1 && map.size() >= 3);
    FX_REQUIRE(map[1].leader && map[2].leader && map[1].pc == r.program_base() + 4);
    const auto& region = r.machine.regions.front();
    for (const unsigned g : {12u, 13u}) {
        FX_CHECK_EQ(slot_loads(region, g, 0, map[1].label), 1u);
        // Include out-of-line edge stubs so a reload on a taken latch fails too.
        FX_CHECK_EQ(slot_loads(region, g, map[1].label, region.code.size()), 0u);
    }

    // IC IALLU emits a pure helper call. Even with precise guest read/write
    // masks the host cache is lost. Translate only, without invoking it.
    w[6] = 0xd508751fu;
    std::memcpy(reinterpret_cast<void*>(r.program_base()), w.data(), w.size() * 4);
    BufferCode code(r.code_base(), r.program_base() + w.size() * 4);
    core::set_overrides_for_testing(&o);
    core::instruction_map_sink() = &map;
    const auto helper = translate_region(r.program_base(), code, r.machine.options);
    core::instruction_map_sink() = nullptr;
    core::set_overrides_for_testing(nullptr);
    FX_REQUIRE(map.size() >= 3 && map[1].leader && map[2].leader && !helper.stats.interpreted_instructions);
    for (const unsigned g : {12u, 13u}) {
        FX_CHECK_EQ(slot_loads(helper, g, 0, map[2].label), 0u);
        FX_CHECK_EQ(slot_loads(helper, g, map[2].label, helper.stats.hot_bytes), 1u);
    }
}

// The latch and both arms of the diamond run at different cache
// pressures. The join needs the dirty results and the invariant operands
// even if the first pass didn't find those operands in either arm.
FX_TEST(core_tier2_long_loop_scratch_carry) {
    register_families();
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    core::PlanOverrides o{};
    o.no_pins = true;
    o.vector_pin_limit = 0;
    std::vector<std::uint32_t> w{
        movw(false, 2, 0, 6, 5), tbz(false, 0, 4, 5),
        ldst_uimm(3, 1, 0, 16, 0), ldr_q(0, 16, 16), b(3),
        ldst_uimm(3, 1, 1, 16, 0), ldr_q(0, 16, 32),
        sub4s(1, 29, 0), ldst_reg(3, 1, 12, 3, false, 16, 2),
        add_shift(true, false, false, 0, 2, 0, 0, 3),
    };
    w.insert(w.end(), 192, nop());   // force a full scan past the old bound
    for (unsigned g = 2; g < 23; ++g) w.push_back(add4s(g, 1, 1));
    for (unsigned g = 6; g < 12; ++g) w.push_back(add_imm(true, false, false, g, 3, g));
    w.push_back(add_imm(false, true, true, 5, 5, 1));
    w.push_back(bcond(1, 1 - static_cast<int>(w.size())));
    w.push_back(nop());
    auto ctx = r.context(0xb505);
    ctx.x[12] = 8;
    std::vector<core::InstructionMapEntry> map;
    core::set_overrides_for_testing(&o);
    core::instruction_map_sink() = &map;
    const bool ok = r.run(w, ctx, "long loop with GPR and vector invariants");
    core::instruction_map_sink() = nullptr;
    core::set_overrides_for_testing(nullptr);
    FX_REQUIRE(ok && r.last.interprets == 0 && r.machine.regions.size() == 1);
    FX_REQUIRE(map.size() >= 8 && map[1].leader && map[7].leader);
    const auto& region = r.machine.regions.front();
    const auto& code = region.code;
    FX_CHECK_EQ(slot_loads(region, 12, 0, map[1].label), 1u);
    FX_CHECK_EQ(slot_loads(region, 12, map[1].label, code.size()), 0u);
    unsigned preloads = 0, stores = 0;
    for (std::size_t i = 0; i + 8 <= code.size(); ++i) {
        // (v)movups xmm,[r15+disp32] or its store form, including stubs.
        const bool vex = code[i] == 0xc4 && (code[i + 1] & 0x7f) == 0x41 && code[i + 2] == 0x78;
        const bool sse = (code[i] & 0xfb) == 0x41 && code[i + 1] == 0x0f;
        if (!vex && !sse) continue;
        const auto op = i + (vex ? 3 : 2);
        if (op + 6 > code.size() || (code[op] & 0xfe) != 0x10 || (code[op + 1] & 0xc7) != 0x87) continue;
        std::int32_t disp;
        std::memcpy(&disp, code.data() + op + 2, 4);
        FX_CHECK(vex == cpu_features().avx);
        if (code[op] == 0x11) {
            ++stores;
            if (disp == v_disp(0)) FX_CHECK(i >= map[7].label);
        } else if (disp == v_disp(29)) {
            FX_CHECK(i < map[1].label);
            ++preloads;
        }
    }
    FX_CHECK_EQ(preloads, 1u);
    FX_CHECK(stores > 0);
}

FX_TEST(core_tier2_vector_diamond_swap) {
    register_families();
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    core::PlanOverrides o{};
    o.vector_pin_limit = 0;
    o.no_merge_hosts = true;   // else both arms load into the merge's registers
    // Both arms produce dirty v0 and v1, in opposite host order. The
    // subtract makes the permutation observable on each arm.
    const std::vector<std::uint32_t> w{
        movw(false, 2, 0, 10, 12), tbz(false, 0, 4, 12),
        ldr_q(0, 16, 0), ldr_q(1, 16, 16), b(3),
        ldr_q(1, 16, 32), ldr_q(0, 16, 48),
        sub4s(2, 0, 1), add4s(3, 3, 2),
        add_imm(false, true, true, 12, 12, 1), bcond(1, -9), nop(),
    };
    core::set_overrides_for_testing(&o);
    const bool ok = r.run(w, r.context(0xb302), "opposite XMM placements at a loop merge");
    core::set_overrides_for_testing(nullptr);
    FX_REQUIRE(ok && r.last.interprets == 0 && r.machine.regions.size() == 1);
    const auto& bytes = r.machine.regions.front().code;
    bool swap = false;
    const bool avx = cpu_features().avx;
    const unsigned len = avx ? 4u : 3u;
    for (std::size_t i = 0; i + 3 * len <= bytes.size(); ++i) {
        // (v)movaps tmp,a / a,b / b,tmp (all low XMMs here).
        const auto move = [&](unsigned k) {
            const auto* p = bytes.data() + i + k * len;
            return (avx ? p[0] == 0xc5 && p[1] == 0xf8 : p[0] == 0x0f) &&
                   p[len - 2] == 0x28 && p[len - 1] >= 0xc0;
        };
        if (!move(0) || !move(1) || !move(2)) continue;
        const auto ab = bytes[i + 2 * len - 1], bt = bytes[i + 3 * len - 1];
        const auto tmp = (bytes[i + len - 1] >> 3) & 7, a = bytes[i + len - 1] & 7, b = ab & 7;
        swap |= a != b && tmp != a && tmp != b && ((ab >> 3) & 7) == a &&
                ((bt >> 3) & 7) == b && (bt & 7) == tmp;
    }
    FX_CHECK(swap);
}

// Tier-2 in-loop forward diamond merge presets (Wave F2): both arms of an
// if/else diamond inside a hot loop hold the same dirty unpinned registers in
// matching hosts before converging at the merge block that reads them.
FX_TEST(core_tier2_in_loop_diamond_merge) {
    register_families();
    DiffRunner r;
    using namespace a64;
    const std::vector<std::uint32_t> prog = {
        movw(false, 2, 0, 30, 12),                       // 0  mov w12, #30 (loop count)
        // loop header (1):
        add_imm(true, false, false, 4, 4, 1),            // 1  add x4, x4, #1
        add_imm(true, false, false, 5, 5, 3),            // 2  add x5, x5, #3
        add_imm(true, false, false, 6, 6, 5),            // 3  add x6, x6, #5
        add_imm(true, false, false, 7, 7, 7),            // 4  add x7, x7, #7
        tbz(false, 0, 4, 12),                            // 5  tbz w12, #0, arm2 (9)
        // arm1 (6..8): modifies x4, x5, x6, x7
        add_imm(true, false, false, 4, 4, 2),            // 6
        add_imm(true, false, false, 5, 5, 4),            // 7
        b(3),                                            // 8  b merge (11)
        // arm2 (9..10): modifies x4, x5, x6, x7
        add_imm(true, false, false, 4, 4, 6),            // 9
        add_imm(true, false, false, 5, 5, 8),            // 10
        // merge (11): reads all 4 unpinned regs immediately
        add_shift(true, false, false, 0, 5, 0, 4, 0),    // 11 add x0, x4, x5
        add_shift(true, false, false, 0, 7, 0, 6, 1),    // 12 add x1, x6, x7
        add_shift(true, false, false, 0, 1, 0, 0, 0),    // 13 add x0, x0, x1
        add_imm(false, true, true, 12, 12, 1),           // 14 subs w12, w12, #1
        bcond(1, -14),                                   // 15 b.ne header (1)
        nop(),                                           // 16
    };
    for (const int optimize : {0, 1}) {
        r.machine.options.optimize = static_cast<std::int8_t>(optimize);
        for (unsigned k = 0; k < 6; ++k)
            FX_CHECK(r.run(prog, r.context(0xf400 + k), "tier2 diamond " + std::to_string(optimize) + "/" + std::to_string(k)));
    }
    // Rebuild the loop and merge presets in reused translator scratch.
    // The guest PC and options stay fixed, so emission must be deterministic.
    const BufferCode code(r.code_base(), r.program_base() + (prog.size() + 1) * 4);
    const auto first = translate_region(r.program_base(), code, r.machine.options);
    for (unsigned repeat = 0; repeat < 4; ++repeat) {
        const auto next = translate_region(r.program_base(), code, r.machine.options);
        FX_CHECK(next.code == first.code);
    }
    r.machine.options.optimize = -1;
}

// Wave S: large loop-free lazy regions (>= 48 instructions) get a 64-byte
// cache-line-isolated selective entry counter (threshold 16 * tier_threshold)
// so hot loop-free shaders/builtins can tier up to Tier 2 without SMC stalls.
FX_TEST(core_tier2_selective_entry_counter) {
    register_families();
    DiffRunner r;
    using namespace a64;
    std::vector<std::uint32_t> prog;
    for (unsigned i = 0; i < 56; ++i)
        prog.push_back(add_imm(true, false, false, i & 7u, i & 7u, 1));
    prog.push_back(nop());
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, prog.data(), prog.size() * 4);
    const BufferCode code(r.code_base(), r.program_base() + prog.size() * 4);

    TranslateOptions lazy_opt;
    lazy_opt.lazy = true;
    lazy_opt.optimize = 1;
    lazy_opt.tier_threshold = 4;
    const auto reg = translate_region(r.program_base(), code, lazy_opt);
    FX_CHECK_EQ(reg.tier, 0u);
    FX_CHECK(reg.tier_counter != 0u);
    FX_CHECK(reg.tier_counter_slot >= 64u);
    FX_CHECK(reg.tier_counter_slot + 64u <= reg.code.size());
    std::uint32_t init_count = 0;
    std::memcpy(&init_count, reg.code.data() + reg.tier_counter_slot, 4);
    FX_CHECK_EQ(init_count, 64u);   // 16 * tier_threshold
    // Differential execution check at both lazy (tier 0) and optimized (tier 2).
    for (const int optimize : {0, 1}) {
        r.machine.options.optimize = static_cast<std::int8_t>(optimize);
        FX_CHECK(r.run(prog, r.context(0xf500 + optimize), "selective entry counter"));
    }
    r.machine.options.optimize = -1;
}

FX_TEST(core_tier2_entry_counter_policy_boundary) {
    register_families();
    DiffRunner r;
    auto* program = reinterpret_cast<std::uint32_t*>(r.program_base());
    for (unsigned n : {47u, 48u}) {
        for (unsigned i = 0; i + 1 < n; ++i) program[i] = a64::add_imm(true, false, false, 0, 0, 1);
        program[n - 1] = a64::ret();
        const BufferCode code(r.code_base(), r.program_base() + 4 * n);
        for (unsigned threshold : {4u, 64u, 1u << 30}) {
            TranslateOptions opt;
            opt.lazy = true;
            opt.optimize = 1;
            opt.tier_threshold = threshold;
            for (const bool fast : {false, true}) {
                opt.fast_tier0 = fast;
                const auto reg = translate_region(r.program_base(), code, opt);
                if (n == 47 && !fast) {
                    FX_CHECK_EQ(reg.tier, 1u);
                    FX_CHECK_EQ(reg.tier_counter_slot, 0u);
                    continue;
                }
                FX_REQUIRE(reg.tier == 0 && reg.tier_counter && reg.tier_counter_slot + 8 <= reg.code.size());
                FX_CHECK_EQ(reg.tier_counter_slot & 3u, 0u);
                std::uint32_t count, scale;
                std::memcpy(&count, reg.code.data() + reg.tier_counter_slot, 4);
                std::memcpy(&scale, reg.code.data() + reg.tier_counter_slot + 4, 4);
                FX_CHECK_EQ(scale, fast ? 1u : 16u);
                FX_CHECK_EQ(count, fast ? threshold : threshold > 0x07ffffffu ? 0x7fffffffu : 16u * threshold);
            }
        }
    }
}

// A RET polls for interrupts where it can run from a continuation without
// having raised SP (PlanInst::return_poll): only such returns can follow each
// other forever. Every program is main up to its first RET, then a leaf.
FX_TEST(core_return_poll_needs_a_popped_frame) {
    using namespace a64;
    register_families();
    DiffRunner r;
    const auto push = ldst_pair(2, 3, false, -2, 30, 31, 29);   // stp x29, x30, [sp, #-16]!
    const auto pop = ldst_pair(2, 1, true, 2, 30, 31, 29);      // ldp x29, x30, [sp], #16
    const auto save = mov_x(19, 30), restore = mov_x(30, 19);
    struct Case {
        const char* label;
        std::vector<std::uint32_t> main;
        bool poll;
    };
    const std::vector<Case> cases = {
        {"frame", {push, blr(12), pop, ret()}, false},
        {"frame, str/ldr", {ldst_imm9(3, 0, -16, 3, 31, 30), blr(12), ldst_imm9(3, 1, 16, 1, 31, 30), ret()}, false},
        {"frame, sub/add", {add_imm(true, true, false, 31, 31, 32), save, blr(12), restore, add_imm(true, false, false, 31, 31, 32), ret()}, false},
        {"frame, ldp d8, d9", {save, 0x6dbf27e8, blr(12), restore, 0x6cc127e8, ret()}, false},
        {"both paths pop", {push, blr(12), cbz(true, false, 3, 0), pop, ret(), pop, ret()}, false},
        {"no frame", {save, blr(12), restore, ret()}, true},
        {"balanced after the call", {save, blr(12), restore, push, pop, ret()}, true},
        {"one path pops", {push, pop, save, blr(12), restore, cbz(true, true, 3, 31), push, pop, ret()}, true},
        {"sp from a register", {push, add_imm(true, false, false, 29, 31, 0), blr(12), add_imm(true, false, false, 31, 29, 0), pop, ret()}, true},
        {"a loop lowers sp", {save, movw(true, 2, 0, 3, 20), blr(12), restore, add_imm(true, true, false, 31, 31, 16),
                              add_imm(true, true, false, 20, 20, 1), cbz(true, true, -2, 20), add_imm(true, false, false, 31, 31, 48), ret()}, true},
    };
    for (const auto& c : cases) {
        auto prog = c.main;
        const auto leaf = prog.size();
        prog.push_back(ret());
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(r.program_base())), prog.data(), prog.size() * 4);
        const BufferCode code(r.code_base(), r.program_base() + prog.size() * 4);
        core::Plan plan;
        core::build_plan(r.program_base(), code, {}, core::default_plan_overrides(), plan);
        const auto last = plan.find(r.program_base() + 4 * (leaf - 1));
        FX_REQUIRE(last >= 0 && plan.entries.size() > 1);
        if (plan.insts[last].return_poll != c.poll) std::fprintf(stderr, "    %s\n", c.label);
        FX_CHECK_EQ(plan.insts[last].return_poll, c.poll);
        for (unsigned k = 0; k < 4; ++k) {
            auto ctx = r.context(0xf700 + k);
            ctx.x[0] = k & 1;
            ctx.x[12] = r.program_base() + 4 * leaf;
            r.machine.options.optimize = static_cast<std::int8_t>(k >> 1);
            FX_CHECK(r.run(prog, ctx, c.label));
        }
    }
    r.machine.options.optimize = -1;
}

// target_flags_dead looks through a callee's own first calls: what runs next
// is their target. All of it is a dependency of the region.
FX_TEST(core_dead_target_scan_follows_calls) {
    using namespace a64;
    register_families();
    DiffRunner r;
    const auto base = r.program_base();
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const auto use = csel(true, false, 6, 0, 0, 5, 7);              // csel x7, x5, x6, eq
    const auto push = ldst_pair(2, 3, false, -2, 30, 31, 29);
    const auto dead = [&](const std::vector<std::uint32_t>& words, bool image = true) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(base)), words.data(), words.size() * 4);
        BufferCode code(r.code_base(), base + words.size() * 4);
        code.image = image;
        core::Plan plan;
        const bool result = core::target_flags_dead(code, base, plan);
        const std::vector<std::pair<std::uint64_t, std::uint64_t>> scanned = {{base, base + 8}, {base + 16, base + 20}};
        if (result) FX_CHECK(plan.dependency_ranges == scanned);
        else FX_CHECK(plan.dependency_ranges.empty());
        return result;
    };
    FX_CHECK(dead({push, bl(3), use, ret(), cmp, ret()}));
    FX_CHECK(!dead({push, bl(3), cmp, ret(), use, ret()}));           // the callee reads first
    FX_CHECK(!dead({push, bl(3), cmp, ret(), ret(), cmp}));           // it returns with the caller's flags
    FX_CHECK(!dead({push, blr(8), cmp, ret(), cmp, ret()}));          // an unknown callee
    FX_CHECK(!dead({push, bl(3), use, ret(), cmp, ret()}, false));
    FX_CHECK(!dead({push, bl(3), use, ret(), bl(1), bl(1), cmp}));    // too many
}

// Fast Tier-0 mode for volatile/non-image JIT code: skips multi-pass liveness,
// pin-weight selection, cross-block carry, and Belady lookahead while keeping
// global convention pins intact, counting both small acyclic and cyclic regions
// for Tier-2 promotion, and preserving exact guest state across tier-up.
FX_TEST(core_fast_tier0_acyclic_and_loop) {
    register_families();
    DiffRunner r;
    using namespace a64;

    // 1. Small acyclic region (< 48 insts) still gets tier 0 + entry counter.
    {
        const std::vector<std::uint32_t> prog{
            add_imm(true, false, false, 0, 0, 7),
            add_imm(true, false, false, 19, 19, 3),
            add_shift(true, false, false, 0, 19, 0, 0, 0),
            nop(),
        };
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, prog.data(), prog.size() * 4);
        const BufferCode code(r.code_base(), r.program_base() + prog.size() * 4);
        TranslateOptions opt;
        opt.lazy = true;
        opt.fast_tier0 = true;
        opt.optimize = 1;
        opt.tier_threshold = 4;
        const auto reg = translate_region(r.program_base(), code, opt);
        FX_CHECK_EQ(reg.tier, 0u);
        FX_CHECK(reg.tier_counter != 0u);
        // fast_tier0 uses 1x tier_threshold directly (no 16x selective multiplier).
        std::uint32_t init_count = 0;
        std::memcpy(&init_count, reg.code.data() + reg.tier_counter_slot, 4);
        FX_CHECK_EQ(init_count, 4u);
        r.machine.options = opt;
        FX_CHECK(r.run(prog, r.context(0xf601), "fast_tier0 acyclic"));
    }

    // 1b. Pure acyclic RET-X30-only leaf (non-tier0) elides entry interrupt check.
    {
        const std::vector<std::uint32_t> leaf{
            add_imm(true, false, false, 0, 0, 11),
            ret(30),
        };
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, leaf.data(), leaf.size() * 4);
        const BufferCode code(r.code_base(), r.program_base() + leaf.size() * 4);
        TranslateOptions opt;
        opt.lazy = false;
        opt.interrupt_checks = true;
        const auto reg = translate_region(r.program_base(), code, opt);
        const auto disp = static_cast<std::int32_t>(offsetof(GuestContext, interrupt_pending)) - 128;
        std::uint8_t needle[8] = {0x41, 0x83, 0xbf, 0, 0, 0, 0, 0x00};
        std::memcpy(needle + 3, &disp, 4);
        bool has_check = false;
        for (std::size_t i = 0; i + sizeof(needle) <= reg.code.size(); ++i)
            if (std::memcmp(reg.code.data() + i, needle, sizeof(needle)) == 0) { has_check = true; break; }
        FX_CHECK(!has_check);
        r.machine.options = opt;
        FX_CHECK(r.run(leaf, r.context(0xf603), "pure leaf ret elides interrupt check"));
    }

    // 2. Cyclic region modifying convention pins (x19, x20) tiers up cleanly.
    {
        const std::vector<std::uint32_t> prog{
            movw(true, 2, 0, 200, 1),
            add_imm(true, false, false, 19, 19, 5),      // loop header
            add_imm(true, false, false, 20, 20, 1),
            add_shift(true, false, false, 0, 19, 0, 0, 0),
            add_shift(true, false, false, 0, 20, 0, 0, 0),
            add_imm(true, true, true, 1, 1, 1),
            bcond(1, -5),
            nop(),
        };
        r.machine.options = {};
        r.machine.options.lazy = true;
        r.machine.options.fast_tier0 = true;
        r.machine.options.optimize = 1;
        r.machine.options.tier_threshold = 4;
        FX_CHECK(r.run(prog, r.context(0xf602), "fast_tier0 loop"));
        FX_CHECK(r.last.tier_ups >= 1u);
    }

    // 3. Keep both read-only pins without evicting a global. With x8 in
    // r12, the first two available hosts are r11 and r10.
    {
        const std::vector<std::uint32_t> prog{
            add_shift(true, false, false, 0, 28, 0, 0, 0),
            add_shift(true, false, false, 0, 26, 0, 1, 1),
            add_shift(true, false, false, 0, 28, 0, 0, 0),
            add_shift(true, false, false, 0, 26, 0, 1, 1),
            add_shift(true, false, false, 0, 28, 0, 1, 0),
            add_shift(true, false, false, 0, 26, 0, 0, 0),
            ret(30),
        };
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, prog.data(), prog.size() * 4);
        const BufferCode code(r.code_base(), r.program_base() + prog.size() * 4);
        TranslateOptions opt;
        opt.lazy = true;
        opt.fast_tier0 = true;
        opt.optimize = 1;
        const auto reg = translate_region(r.program_base(), code, opt);
        const auto& conv = translator_register_convention();
        std::uint32_t globals = 0, occupied = 0;
        int x28 = -1, x26 = -1;
        for (const auto& p : reg.pins) {
            if (p.vector) continue;
            FX_CHECK(!(occupied & (1u << p.host)));
            occupied |= 1u << p.host;
            if (conv.host[p.guest] == p.host) globals |= 1u << p.guest;
            if (p.guest == 28) x28 = p.host;
            if (p.guest == 26) x26 = p.host;
        }
        FX_CHECK_EQ(globals, conv.guest_mask);
        FX_CHECK(x28 >= 0 && x26 >= 0);
        constexpr unsigned six = (1u << 31) | (1u << 19) | (1u << 20) | (1u << 29) | (1u << 30) | 1u;
        if ((conv.guest_mask & ~(1u << 8)) == six) {
            FX_CHECK_EQ(x28, conv.host[8] == 12 ? 11 : 12);
            FX_CHECK_EQ(x26, conv.host[8] == 12 ? 10 : 11);
        }
        r.machine.options = opt;
        FX_CHECK(r.run(prog, r.context(0xf604), "fast_tier0 read-only pins x28/x26"));
    }

    // 4. Bypassable cold loop in a Tier-2 function with a fast exit keeps
    // convention globals (sp, fp, lr, x19, x20) pinned on the fast path.
    {
        const std::vector<std::uint32_t> prog{
            cbz(true, false, 6, 0),                        // fast path: if x0 == 0 goto fast_ret
            add_imm(true, false, false, 9, 0, 1),          // slow-path loop setup: x9 = x0 + 1
            add_shift(true, false, false, 0, 9, 0, 10, 10),// slow-path loop header: x10 += x9
            add_shift(true, false, false, 0, 10, 0, 11, 11),
            add_imm(true, true, true, 9, 9, 1),
            bcond(1, -3),
            // fast_ret (pc + 24): uses x19, x20, fp, lr, sp and returns
            add_shift(true, false, false, 0, 20, 0, 19, 0),
            add_shift(true, false, false, 0, 29, 0, 0, 0),
            add_imm(true, false, false, 0, 0, 17),
            ret(30),
        };
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, prog.data(), prog.size() * 4);
        const BufferCode code(r.code_base(), r.program_base() + prog.size() * 4);
        TranslateOptions opt;
        opt.lazy = false;
        opt.optimize = 1;
        const auto reg = translate_region(r.program_base(), code, opt);
        const auto& conv = translator_register_convention();
        for (unsigned g : {19u, 20u, 29u, 30u, 31u}) {
            if (!((conv.guest_mask >> g) & 1u)) continue;
            bool kept = false;
            for (const auto& p : reg.pins)
                if (!p.vector && p.guest == g && p.host == static_cast<std::uint8_t>(conv.host[g])) kept = true;
            FX_CHECK(kept);
        }
        r.machine.options = opt;
        auto ctx_fast = r.context(0xf605);
        ctx_fast.x[0] = 0;
        FX_CHECK(r.run(prog, ctx_fast, "bypassable cold loop fast path"));
        auto ctx_slow = r.context(0xf606);
        ctx_slow.x[0] = 5;
        FX_CHECK(r.run(prog, ctx_slow, "bypassable cold loop slow path"));
    }
    r.machine.options = {};
}
