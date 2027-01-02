// Cross-region register convention tests (owner: translator core). The
// convention registers (SP, x19, x20, FP, LR, x0, x8 and v0-v3 by default)
// stay in host registers across region boundaries; a region with
// hotter registers evicts some of them (stored at entries, reloaded at
// exits). Checked here: pin selection (convention pins, eviction), and
// differential execution of programs that cross regions through calls,
// returns, links, unlinked exits and lookups while evicting convention
// registers, plus the exact guest state at a fault in a region that evicted
// them.
#include "fx/host/fault.hpp"
#include "fx/host/vm.hpp"
#include "fx/testing/harness.hpp"
#include "fx/testing/test.hpp"
#include "fx/translator/core_decode.hpp"
#include "fx/translator/core_test_encode.hpp"
#include "fx/translator/core_test_gen.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/region_emitter.hpp"
#include "fx/translator/region_plan.hpp"
#include "fx/translator/translator.hpp"

#include <cstdio>
#include <cstdlib>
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

const RegisterConvention& conv() { return translator_register_convention(); }

// main: a counted loop (x12) whose body uses x0..x11 heavily (hot enough to
// evict convention registers), BL f; then B end.
// f: a non-leaf frame (stp x29, x30; stp x19, x20; stp x21, x22), changes
// x19..x22 and x29, calls g (BL), restores, RET. g: random data, RET.
std::vector<std::uint32_t> program(std::uint64_t seed, std::size_t& f_at) {
    using namespace a64;
    Rng rng(seed);
    InstGen gen(rng);
    // Random data that leaves SP, FP, LR and x19-x22 alone (the frames below
    // must unwind like the reference).
    const auto data = [&] {
        for (;;) {
            const auto word = gen.data_or_memory();
            core::Inst d;
            core::decode(word, 0x1000, d);
            const auto u = core::usage(d);
            if (((u.write | u.read) & ((1u << 31) | (1u << 30) | (1u << 29) | (0xfu << 19))) == 0) return word;
        }
    };
    std::vector<std::uint32_t> w;
    w.push_back(movw(false, 2, 0, 5 + rng.below(20), 12));       // mov w12, #n
    const auto loop = w.size();
    for (unsigned k = 0; k < 12; ++k) {
        const unsigned d = k, s1 = (k + 1) % 12, s2 = (k + 5) % 12;
        w.push_back(add_shift(true, false, false, 0, s2, rng.below(4), s1, d));   // add xd, xs1, xs2, lsl #n
        if (rng.chance(30)) w.push_back(data());
    }
    w.push_back(add_imm(true, true, true, 12, 12, 1));            // subs x12, x12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(loop) - static_cast<std::int32_t>(w.size())));
    const auto call_f = w.size();
    w.push_back(bl(0));
    w.push_back(add_shift(true, false, false, 0, 19, 0, 0, 0));   // add x0, x0, x19 (callee-saved after the call)
    w.push_back(add_shift(true, false, false, 0, 22, 0, 0, 0));   // add x0, x0, x22
    const auto to_end = w.size();
    w.push_back(b(0));
    f_at = w.size();
    w.push_back(ldst_pair(2, 3, false, -2, 30, 31, 29));          // stp x29, x30, [sp, #-16]!
    w.push_back(add_imm(true, false, false, 29, 31, 0));          // mov x29, sp
    w.push_back(ldst_pair(2, 3, false, -2, 20, 31, 19));          // stp x19, x20, [sp, #-16]!
    w.push_back(ldst_pair(2, 3, false, -2, 22, 31, 21));          // stp x21, x22, [sp, #-16]!
    w.push_back(add_imm(true, false, false, 19, 0, 3));           // add x19, x0, #3
    w.push_back(add_imm(true, false, false, 22, 1, 7));           // add x22, x1, #7
    const auto call_g = w.size();
    w.push_back(bl(0));
    w.push_back(add_shift(true, false, false, 0, 19, 0, 22, 2));  // add x2, x22, x19
    w.push_back(ldst_pair(2, 1, true, 2, 22, 31, 21));            // ldp x21, x22, [sp], #16
    w.push_back(ldst_pair(2, 1, true, 2, 20, 31, 19));            // ldp x19, x20, [sp], #16
    w.push_back(ldst_pair(2, 1, true, 2, 30, 31, 29));            // ldp x29, x30, [sp], #16
    w.push_back(ret());
    const auto g_at = w.size();
    for (unsigned k = 0, n = 2 + rng.below(6); k < n; ++k) w.push_back(data());
    w.push_back(ret());
    const auto end = w.size();
    w[call_f] = bl(static_cast<std::int32_t>(f_at - call_f));
    w[call_g] = bl(static_cast<std::int32_t>(g_at - call_g));
    w[to_end] = b(static_cast<std::int32_t>(end - to_end));
    return w;
}

} // namespace

// Convention registers are pinned in their hosts unless evicted; a hot loop
// over twelve other registers evicts some.
FX_TEST(convention_pin_selection) {
    if (!std::getenv("TRANSMUTE_FX_GLOBALS") && !std::getenv("TRANSMUTE_FX_CORE")) {
        FX_CHECK_EQ(conv().host[0], 14);
        FX_CHECK_EQ(conv().host[8], 12);
    }
    if (conv().guest_mask == 0) return;   // TRANSMUTE_FX_CORE=noglobals
    auto& r = runner();
    std::size_t f_at = 0;
    const auto words = program(1, f_at);
    auto* p = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(p, words.data(), words.size() * 4);
    const BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
    core::Plan plan;
    core::build_plan(r.program_base(), code, TranslateOptions{}, core::PlanOverrides{}, plan);
    FX_CHECK_EQ(plan.globals | plan.evicted, conv().guest_mask);
    FX_CHECK_EQ(plan.globals & plan.evicted, 0u);
    for (unsigned g = 0; g < 32; ++g)
        if ((plan.globals >> g) & 1u) FX_CHECK_EQ(plan.pin_host[g], conv().host[g]);
    FX_CHECK(plan.evicted != 0);   // the loop's registers took convention hosts
    // Every host holds at most one pin.
    std::uint32_t hosts = 0;
    for (unsigned g = 0; g < 32; ++g) {
        if (plan.pin_host[g] < 0) continue;
        FX_CHECK(((hosts >> plan.pin_host[g]) & 1u) == 0);
        hosts |= 1u << plan.pin_host[g];
    }
    // The callee region (frame of x19..x22, FP, LR) keeps them all.
    core::build_plan(r.program_base() + 4 * f_at, code, TranslateOptions{}, core::PlanOverrides{}, plan);
    FX_CHECK_EQ(plan.evicted & ((1u << 19) | (1u << 20) | (1u << 29) | (1u << 30) | (1u << 31)), 0u);
}

// V0-V3 are pinned in distinct XMM registers that Win64 callees keep, or all
// evicted in a region without vector pins.
FX_TEST(convention_vector_pin_selection) {
    if (!std::getenv("TRANSMUTE_FX_GLOBALS") && !std::getenv("TRANSMUTE_FX_CORE")) FX_CHECK_EQ(conv().vector_mask, 0xfu);
    std::uint32_t hosts = 0;
    for (unsigned v = 0; v < 32; ++v) {
        if (!((conv().vector_mask >> v) & 1u)) {
            FX_CHECK_EQ(conv().vector_host[v], -1);
            continue;
        }
        FX_REQUIRE(conv().vector_host[v] >= 6 && conv().vector_host[v] < 16);
        FX_CHECK(((hosts >> conv().vector_host[v]) & 1u) == 0);
        hosts |= 1u << conv().vector_host[v];
    }
    auto& r = runner();
    std::size_t f_at = 0;
    const auto words = program(1, f_at);
    std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(r.program_base())), words.data(), words.size() * 4);
    const BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
    core::Plan plan;
    core::PlanOverrides overrides{};
    core::build_plan(r.program_base(), code, TranslateOptions{}, overrides, plan);
    FX_CHECK_EQ(plan.vglobals, conv().vector_mask);
    FX_CHECK_EQ(plan.vevicted, 0u);
    FX_CHECK_EQ(plan.vpinned & conv().vector_mask, conv().vector_mask);
    FX_CHECK_EQ(plan.vpin_hosts & hosts, hosts);
    for (unsigned v = 0; v < 32; ++v)
        if ((conv().vector_mask >> v) & 1u) FX_CHECK_EQ(plan.vpin_host[v], conv().vector_host[v]);
    overrides.vector_pin_limit = 0;
    core::build_plan(r.program_base(), code, TranslateOptions{}, overrides, plan);
    FX_CHECK_EQ(plan.vglobals | plan.vpinned | plan.vpin_hosts, 0u);
    FX_CHECK_EQ(plan.vevicted, conv().vector_mask);
}

// Tier 2: a loop that may be skipped or run once evicts no convention register
// (a store and a reload per call); the same body two loops deep evicts some.
FX_TEST(convention_tier2_loop_evictions) {
    using namespace a64;
    if (conv().guest_mask == 0 || std::getenv("TRANSMUTE_FX_CORE")) return;
    auto& r = runner();
    TranslateOptions options;
    options.optimize = 1;
    constexpr unsigned regs[] = {1, 2, 3, 4, 5, 6, 7, 9, 10, 11};
    for (const bool nested : {false, true}) {
        std::vector<std::uint32_t> w;
        w.push_back(0);                                           // cbz x12, end
        const auto outer = w.size();
        w.push_back(movw(false, 2, 0, 9, 13));                    // mov w13, #9
        const auto inner = w.size();
        for (unsigned k = 0; k < 10; ++k) w.push_back(add_shift(true, false, false, 0, regs[(k + 1) % 10], 0, regs[k], regs[k]));
        w.push_back(add_imm(true, true, true, 13, 13, 1));        // subs x13, x13, #1
        w.push_back(bcond(1, static_cast<std::int32_t>(inner) - static_cast<std::int32_t>(w.size())));
        if (nested) {
            w.push_back(add_imm(true, true, true, 12, 12, 1));    // subs x12, x12, #1
            w.push_back(bcond(1, static_cast<std::int32_t>(outer) - static_cast<std::int32_t>(w.size())));
        }
        w[0] = cbz(true, false, static_cast<std::int32_t>(w.size()), 12);
        w.push_back(ret());
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(r.program_base())), w.data(), w.size() * 4);
        const BufferCode code(r.code_base(), r.program_base() + w.size() * 4);
        core::Plan plan;
        core::build_plan(r.program_base(), code, options, core::PlanOverrides{}, plan);
        FX_CHECK_EQ(plan.evicted != 0, nested);
    }
}

FX_TEST(convention_fault_reuse_fingerprint) {
    const auto fingerprint = [](const char* knobs) {
        core::ScopedDispatchPolicyForTesting policy(knobs);
        return translator_family_fingerprint();
    };
    FX_CHECK(fingerprint("") != fingerprint("nofaultreuse"));
}

FX_TEST(convention_pinned_source_copies) {
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    const auto copy = [](unsigned d, unsigned n) { return logic_shift(true, 1, 0, false, n, 0, 31, d); };
    const std::vector<std::uint32_t> w{
        copy(26, 20), copy(25, 19), copy(10, 20), copy(27, 19), copy(9, 20), copy(24, 19),
        copy(11, 26),                                // transitive copy
        add_shift(true, false, false, 0, 25, 0, 10, 0),
        add_imm(true, false, false, 20, 20, 7),      // copies must retain old x20
        copy(19, 9),                                 // overwrite the other owner from a copy
        add_shift(true, false, false, 0, 11, 0, 24, 1),
    };
    std::vector<core::InstructionMapEntry> map;
    core::instruction_map_sink() = &map;
    const bool ok = r.run(w, r.context(0xb303), "pinned dispatch copies and owner writes");
    core::instruction_map_sink() = nullptr;
    FX_REQUIRE(ok && r.last.interprets == 0 && !r.machine.regions.empty());
    if (!std::getenv("TRANSMUTE_FX_CORE") && (conv().guest_mask & (3u << 19)) == (3u << 19)) {
        std::uint32_t pins = 0;
        for (const auto& p : r.machine.regions.front().pins)
            if (!p.vector) pins |= 1u << p.guest;
        FX_REQUIRE(map.size() >= 7 && (pins & (3u << 19)) == (3u << 19));
        unsigned aliases = 0;
        for (unsigned i = 0; i < 6; ++i) {
            if ((pins >> (w[i] & 31)) & 1u) continue;
            FX_CHECK_EQ(map[i].begin, map[i + 1].begin);   // no scratch MOV or spill
            ++aliases;
        }
        FX_CHECK(aliases >= 2);
    }
    // A pin has no cache owner to promote. BLR must take its input
    // before replacing LR, including when LR itself owns the copy.
    for (const auto transfer : {br(9), blr(9), ret(9)}) {
        auto ctx = r.context(0xb304);
        ctx.x[30] = r.program_base() + 12;
        FX_CHECK(r.run({copy(9, 30), transfer, movw(true, 2, 0, 42, 0), add_imm(true, false, false, 1, 1, 1)},
                       ctx, "indirect through LR copy"));
        FX_CHECK_EQ(r.last.interprets, 0u);
    }
}

// Like pymalloc's CMP / B.cond / CCMP join: the taken edge can know
// Z=1, while the other merely has subtraction flags. The fault map and
// CSEL after the join must see the actual producer on either path.
FX_TEST(convention_flags_at_forward_join) {
    using namespace a64;
    DiffRunner r;
    for (const bool compatible : {true, false}) {
        const std::vector<std::uint32_t> w{
            add_imm(true, true, true, 31, 19, 7), bcond(0, 3),
            add_imm(true, true, true, 31, 20, 1),
            ccmp(true, compatible, true, 2, 10, 20, 4),  // CCMP or CCMN, GE
            ldst_uimm(3, 1, 0, 16, 8),
            add_imm(true, false, false, 9, 8, 1),
            csel(true, false, 8, 2, 0, 9, 0),          // CS: check carry polarity
            csel(true, false, 9, 0, 0, 8, 1),          // EQ: check Z
            add_imm(true, true, true, 31, 0, 1),       // previous NZCV dead
        };
        for (unsigned i = 0; i < 5; ++i) {
            auto ctx = r.context(0xb510 + i);
            ctx.x[19] = i == 0 ? 7 : 6;
            ctx.x[20] = i - 1u;
            FX_REQUIRE(r.run(w, ctx, "flags across forward merge"));
            FX_REQUIRE(r.last.interprets == 0 && r.machine.regions.size() == 1);
            const auto& faults = r.machine.regions.front().faults;
            FX_REQUIRE(faults.size() == 1 && faults.front().guest_pc == r.program_base() + 16);
            FX_CHECK(faults.front().flags == (compatible ? FlagsLocation::host_sub : FlagsLocation::context));
        }
    }
}

// A region cut immediately after the last consumer. For image code
// the plan can see that both exit targets overwrite NZCV.
FX_TEST(convention_dead_flags_at_region_cut) {
    using namespace a64;
    DiffRunner r;
    const std::uint32_t w[]{
        add_imm(true, true, true, 31, 19, 7), bcond(1, 2),
        add_imm(true, true, true, 31, 20, 1),
        add_imm(true, true, true, 31, 21, 2), ret(),
    };
    std::memcpy(reinterpret_cast<void*>(r.program_base()), w, sizeof w);
    BufferCode code(r.code_base(), r.program_base() + sizeof w);
    TranslateOptions options;
    options.max_instructions = 2;
    for (const bool image : {true, false}) {
        code.image = image;
        const auto t = translate_region(r.program_base(), code, options);
        FX_CHECK_EQ(t.stats.guest_instructions, 2u);
        FX_CHECK_EQ(t.exits.size(), 2u);
        const bool dead = image && core::codegen_on(core::knob_no_dead_targets);
        for (const auto& exit : t.exits) FX_CHECK_EQ(exit.skip_rel32_offset == 0, dead);
    }
}

FX_TEST(convention_cbnz_preserves_live_arm_flags) {
    using namespace a64;
    DiffRunner r;
    for (const bool wide : {false, true}) {
        const std::vector<std::uint32_t> w{
            add_imm(true, true, true, 31, 19, 7),
            cbz(wide, true, 3, 20),
            add_imm(true, true, true, 31, 21, 1), b(3),   // overwrite on zero
            ldst_uimm(3, 1, 0, 16, 8),
            csel(true, false, 8, 2, 0, 19, 0),
            ret(),                                        // exact NZCV on both paths
        };
        for (const auto value : {0ull, 1ull, 1ull << 32}) {
            auto ctx = r.context(0xb520);
            ctx.x[19] = 4;
            ctx.x[20] = value;
            FX_REQUIRE(r.run(w, ctx, "CBNZ with live NZCV only on taken edge"));
            FX_REQUIRE(r.last.interprets == 0 && r.machine.regions.size() == 1);
            const auto& faults = r.machine.regions.front().faults;
            FX_REQUIRE(faults.size() == 1);
            FX_CHECK(faults.front().flags == FlagsLocation::host_sub);
        }
    }
}

// Fill R8..R11, then put a dirty, high-half-only X4 in RCX. CBNZ W4
// must ignore the high bits without destroying X4. Testing another
// register instead must preserve the displaced X4 on both edges.
FX_TEST(convention_cbnz_occupied_rcx) {
    using namespace a64;
    DiffRunner r;
    core::PlanOverrides o{};
    o.no_pins = o.no_extra_pins = true;
    for (const unsigned reg : {4u, 20u}) {
        std::vector<std::uint32_t> w;
        for (unsigned g = 0; g < 4; ++g) w.push_back(movw(true, 2, 0, 100 + g, g));
        w.insert(w.end(), {
            movw(true, 2, 2, 1, 4),
            add_imm(true, true, true, 31, 19, 7),
            cbz(false, true, 3, reg),
            add_imm(true, true, true, 31, 21, 1), b(3),
            ldst_uimm(3, 1, 0, 16, 8),
            csel(true, false, 8, 2, 0, 4, 0),
            ret(),
        });
        for (const auto value : {0ull, 1ull}) {
            auto ctx = r.context(0xb521);
            ctx.x[20] = value;
            core::set_overrides_for_testing(&o);
            const bool ok = r.run(w, ctx, "CBNZ with dirty RCX");
            core::set_overrides_for_testing(nullptr);
            FX_REQUIRE(ok && r.last.interprets == 0 && r.machine.regions.size() == 1);
            const auto& faults = r.machine.regions.front().faults;
            FX_REQUIRE(faults.size() == 1);
            FX_CHECK(faults.front().flags == FlagsLocation::host_sub);
        }
    }
}

// Calls and returns between regions that evict different convention
// registers: linked and unlinked exits, inline lookups on and off, inlining
// on and off (the default inlines nothing here: f calls g).
FX_TEST(convention_cross_region_differential) {
    auto& r = runner();
    for (unsigned variant = 0; variant < 4; ++variant) {
        r.machine.link = (variant & 1) == 0;
        r.machine.inline_lookup = (variant & 2) == 0;
        for (unsigned k = 0; k < 150; ++k) {
            std::size_t f_at = 0;
            const auto words = program(1000 + k, f_at);
            FX_CHECK(r.run(words, r.context(2000 + k), "convention " + std::to_string(variant) + "/" + std::to_string(k)));
        }
    }
    r.machine.link = true;
    r.machine.inline_lookup = true;
}

namespace {
struct {
    const TranslatedRegion* region{};
    std::uintptr_t host{};
    std::uint64_t guest_pc{};
    std::uint64_t values[32]{};
    std::uint32_t in_host{};
    bool hit{};
    const void* resume{};
} g_cf;

host::FaultAction convention_fault_handler(host::FaultRecord& record, host::CpuContext& c) {
    if (record.code != host::kFaultAccessViolation || !g_cf.region) return host::FaultAction::pass;
    const auto rip = static_cast<std::uintptr_t>(host::rip(c));
    if (rip < g_cf.host || rip >= g_cf.host + g_cf.region->code.size()) return host::FaultAction::pass;
    const auto off = static_cast<std::uint32_t>(rip - g_cf.host);
    for (const auto& f : g_cf.region->faults) {
        if (off < f.host_begin || off >= f.host_end) continue;
        g_cf.hit = true;
        g_cf.guest_pc = f.guest_pc;
        for_each_fault_register(g_cf.region->pins, f, g_cf.region->fault_maps, g_cf.region->fault_map_regs,
                                [&](unsigned guest, unsigned host, bool vector) {
                                    if (vector) return;
                                    g_cf.values[guest & 31] = host::gpr(c, host);
                                    g_cf.in_host |= 1u << (guest & 31);
                                });
    }
    host::rip(c) = reinterpret_cast<std::uint64_t>(g_cf.resume);
    return host::FaultAction::resume;
}
} // namespace

static void check_convention_fault(DiffRunner& r, const std::vector<std::uint32_t>& w, std::size_t fault_at) {
    using namespace a64;
    static const bool installed = host::install_fault_handler(convention_fault_handler);
    FX_REQUIRE(installed);
    auto* guard = static_cast<std::uint8_t*>(host::vm::allocate(nullptr, 4096, host::vm::kNoAccess));
    FX_REQUIRE(guard);
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, w.data(), w.size() * 4);
    program[w.size()] = brk(0xdead);
    const BufferCode code(r.code_base(), r.program_base() + (w.size() + 1) * 4);
    r.machine.reset();
    auto ctx = r.context(3100);
    ctx.x[13] = reinterpret_cast<std::uint64_t>(guard);
    const auto initial = ctx;
    r.machine.prepare(ctx);
    const auto* host = r.machine.entry_for(r.program_base(), code);
    FX_REQUIRE(host != nullptr);
    g_cf = {};
    g_cf.region = &r.machine.regions.back();
    g_cf.host = reinterpret_cast<std::uintptr_t>(host) - g_cf.region->entries[0].offset;
    g_cf.resume = ctx.stub_dispatch_exit;   // exit_reason 0: stores nothing (see TestMachine)
    ctx.pc = r.program_base();
    ctx.exit_reason = 0;
    r.machine.enter(ctx, host);
    host::vm::release(guard);
    FX_REQUIRE(g_cf.hit);
    FX_CHECK_EQ(g_cf.guest_pc, r.program_base() + 4 * fault_at);
    auto expect = initial;
    expect.pc = r.program_base();
    for (unsigned steps = 0; expect.pc != g_cf.guest_pc && steps < 10000; ++steps) {
        const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc));
        FX_REQUIRE(testing::oracle_step(expect, word));
    }
    for (unsigned g = 0; g < 32; ++g) {
        if (g == 18) continue;
        const auto value = ((g_cf.in_host >> g) & 1u) ? g_cf.values[g] : ctx.x[g];
        if (value != expect.x[g]) std::fprintf(stderr, "    x%u = %llx, reference %llx\n", g,
                                               static_cast<unsigned long long>(value), static_cast<unsigned long long>(expect.x[g]));
        FX_CHECK_EQ(value, expect.x[g]);
    }
}

// A fault map's slot entries name the slots as the fault left them: every
// one is read before any register is stored, whatever the order of the map.
FX_TEST(convention_recover_slot_copies) {
    GuestContext initial{};
    std::uint64_t gpr[16]{}, xmm[16][2]{};
    for (unsigned i = 0; i < 32; ++i) {
        initial.x[i] = 0x1000 + i;
        initial.v[i][0] = 0x2000 + i;
        initial.v[i][1] = 0x3000 + i;
    }
    for (unsigned h = 0; h < 16; ++h) gpr[h] = xmm[h][0] = xmm[h][1] = 0x4000 + h;
    const std::vector<PinnedRegister> pins{{19, 6, false}, {20, 7, false}, {8, 9, true}};
    std::vector<PinnedRegister> map{
        {1, fault_map_slot(2), false}, {2, fault_map_slot(1), false},     // swapped slots
        {3, fault_map_slot(4), false}, {4, 10, false},                    // the source's newer value is in r10
        {5, fault_map_slot(3), false},                                    // chained: slot 3, not X3's value
        {6, fault_map_slot(19), false},                                   // a pin's slot, not the pin
        {20, fault_map_slot(31), false},                                  // overrides a pin
        {19, kFaultMapContext, false},
        {1, fault_map_slot(2), true}, {2, fault_map_slot(1), true},       // the same numbers, other file
        {31, fault_map_slot(8), true}, {7, 11, true},
    };
    auto expect = initial;
    for (const auto [d, s] : {std::pair{1, 2}, {2, 1}, {3, 4}, {5, 3}, {6, 19}, {20, 31}}) expect.x[d] = initial.x[s];
    expect.x[4] = gpr[10];
    for (const auto [d, s] : {std::pair{1, 2}, {2, 1}, {31, 8}}) std::memcpy(expect.v[d], initial.v[s], 16);
    std::memcpy(expect.v[7], xmm[11], 16);
    std::memcpy(expect.v[8], xmm[9], 16);
    FaultSite site{};
    site.map = 1;
    for (unsigned k = 0; k < map.size(); ++k) {
        auto ctx = initial;
        recover_fault_registers(ctx, pins, site, {{0, static_cast<std::uint32_t>(map.size())}}, map,
                                [&](unsigned h) { return gpr[h]; }, [&](unsigned h) { return xmm[h]; });
        FX_CHECK(testing::compare_contexts(expect, ctx, "map rotated by " + std::to_string(k)));
        map.push_back(map.front());
        map.erase(map.begin());
    }
    // A caller that only knows host registers is never given a slot as one.
    for_each_fault_register(pins, site, {{0, static_cast<std::uint32_t>(map.size())}}, map,
                            [&](unsigned, unsigned h, bool) { FX_CHECK(h < 16); });
}

// A region that evicts convention registers and writes x19 / x29 in a loop.
FX_TEST(convention_fault_with_evictions) {
    using namespace a64;
    std::vector<std::uint32_t> w;
    w.push_back(movw(false, 2, 0, 9, 12));                        // mov w12, #9
    const auto loop = w.size();
    for (unsigned k = 0; k < 12; ++k) w.push_back(add_shift(true, false, false, 0, (k + 3) % 12, 1, (k + 1) % 12, k));
    w.push_back(add_imm(true, false, false, 19, 19, 1));          // add x19, x19, #1
    w.push_back(add_imm(true, false, false, 29, 29, 2));          // add x29, x29, #2
    w.push_back(add_imm(true, true, true, 12, 12, 1));            // subs x12, x12, #1
    w.push_back(bcond(1, static_cast<std::int32_t>(loop) - static_cast<std::int32_t>(w.size())));
    const auto fault_at = w.size();
    w.push_back(ldst_uimm(3, 1, 0, 13, 15));                      // ldr x15, [x13]  -> faults
    w.push_back(add_imm(true, false, false, 0, 0, 1));
    check_convention_fault(runner(), w, fault_at);
}

FX_TEST(convention_pinned_source_fault) {
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    const auto copy = [](unsigned d, unsigned n) { return logic_shift(true, 1, 0, false, n, 0, 31, d); };
    for (bool flush : {false, true}) {
        core::PlanOverrides o{};
        o.no_fault_maps = flush;
        core::set_overrides_for_testing(&o);
        check_convention_fault(r, {copy(9, 19), copy(10, 20), copy(11, 9), ldst_uimm(3, 1, 0, 13, 15)}, 3);
        core::set_overrides_for_testing(nullptr);
        FX_REQUIRE(g_cf.hit && !r.machine.regions.empty());
        if (flush) {
            FX_CHECK_EQ(g_cf.in_host & (7u << 9), 0u);
        } else if (!std::getenv("TRANSMUTE_FX_CORE") && (conv().guest_mask & (3u << 19)) == (3u << 19)) {
            std::uint32_t shared = 0;
            for (const auto& reg : r.machine.regions.front().fault_map_regs)
                if (!reg.vector && reg.host == conv().host[reg.guest == 10 ? 20 : 19]) shared |= 1u << reg.guest;
            FX_CHECK_EQ(shared & (7u << 9), 7u << 9);
        }
    }
    // The faulting instruction itself is trying to overwrite the owner.
    check_convention_fault(r, {copy(9, 19), copy(10, 9), ldst_uimm(3, 1, 0, 13, 19)}, 2);
}

FX_TEST(convention_recycled_hosts_at_fault) {
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    core::PlanOverrides o{};
    o.no_pins = true;
    std::vector<std::uint32_t> w;
    for (unsigned g = 0; g < 9; ++g) w.push_back(movw(true, 2, 0, 100 + g, g));
    w.push_back(ldst_uimm(3, 1, 0, 13, 15));
    core::set_overrides_for_testing(&o);
    check_convention_fault(r, w, 9);
    core::set_overrides_for_testing(nullptr);
    FX_REQUIRE(g_cf.hit && !r.machine.regions.empty());
    std::uint32_t hosts = 0;
    for (const auto& reg : r.machine.regions.front().fault_map_regs)
        if (!reg.vector && reg.host < 16) hosts |= 1u << reg.host;
    FX_CHECK_EQ(hosts & 0x5000u, 0x5000u);   // r12 and r14, both holding dirty guests
}

FX_TEST(convention_pressure_lending) {
    using namespace a64;
    DiffRunner r;
    r.machine.options.optimize = 1;
    std::vector<std::uint32_t> w;
    // Keep SP, FP and LR hot enough outside the loop to survive region
    // pin selection. Only x19/x20 are referenced inside it.
    for (unsigned i = 0; i < 40; ++i) {
        w.push_back(add_ext(true, false, false, 29, 3, 0, 31, 29));
        w.push_back(add_shift(true, false, false, 0, 30, 0, 20, 20));
    }
    w.push_back(movw(false, 2, 0, 9, 12));
    const auto loop = w.size();
    for (unsigned i = 0; i < 12; ++i)
        w.push_back(add_shift(true, false, false, 0, i, 0, 19 + (i & 1), 19 + (i & 1)));
    w.push_back(add_imm(true, true, true, 12, 12, 1));
    w.push_back(bcond(1, static_cast<int>(loop) - static_cast<int>(w.size())));
    w.push_back(add_shift(true, false, false, 0, 30, 0, 29, 0));   // both must have been restored
    for (const bool may_fault : {false, true}) {
        if (may_fault) w[loop] = ldst_uimm(3, 1, 0, 16, 0);
        core::PlanOverrides o{};
        o.t2_lend = true;
        core::set_overrides_for_testing(&o);
        const bool ok = r.run(w, r.context(0xb305), "FP and LR after a high-pressure leaf loop");
        core::set_overrides_for_testing(nullptr);
        FX_REQUIRE(ok && r.last.interprets == 0 && r.machine.regions.size() == 1);
        if ((conv().guest_mask >> 29) != 7u) continue;
        const auto& region = r.machine.regions.front();
        for (const unsigned g : {29u, 30u, 31u}) {
            const auto h = static_cast<unsigned>(conv().host[g]);
            bool kept = false, saved = false, restored = false;
            for (const auto& p : region.pins) kept |= !p.vector && p.guest == g && p.host == h;
            FX_CHECK(kept);
            for (std::size_t i = 0; i + 3 < region.stats.hot_bytes; ++i) {
                const auto* p = region.code.data() + i;
                if (p[0] != (h < 8 ? 0x49 : 0x4d) || p[2] != (0x47 | ((h & 7) << 3)) ||
                    p[3] != static_cast<std::uint8_t>(x_disp(g))) continue;
                saved |= p[1] == 0x89;
                restored |= p[1] == 0x8b;
            }
            FX_CHECK_EQ(saved, !may_fault && g != 31);
            FX_CHECK_EQ(restored, !may_fault && g != 31);
        }
    }
}
