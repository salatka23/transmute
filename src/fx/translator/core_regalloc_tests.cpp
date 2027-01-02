// Register cache under pressure. Run with the real NEON family.
#include "fx/host/fault.hpp"
#include "fx/host/vm.hpp"
#include "fx/testing/harness.hpp"
#include "fx/testing/test.hpp"
#include "fx/translator/core_test_encode.hpp"
#include "fx/translator/core_test_gen.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/region_emitter.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

using namespace transmute::fx;
using namespace transmute::fx::coretest;

namespace {

void register_families() {
    register_fp_emitters();
    register_neon_emitters();
    register_system_emitters();
}

struct ScratchOnly {
    core::PlanOverrides options{};
    ScratchOnly() {
        register_families();
        options.no_pins = true;
        options.vector_pin_limit = 0;
        core::set_overrides_for_testing(&options);
    }
    ~ScratchOnly() {
        core::set_overrides_for_testing(nullptr);
    }
};

constexpr std::uint32_t add4s(unsigned d, unsigned n, unsigned m) {
    return 0x4ea08400u | (m << 16) | (n << 5) | d;
}

constexpr std::uint32_t mov16b(unsigned d, unsigned n) { return 0x4ea01c00u | (n << 16) | (n << 5) | d; }
constexpr std::uint32_t ldr_q(unsigned t, unsigned n) { return 0x3dc00000u | (n << 5) | t; }
constexpr std::uint32_t str_q(unsigned t, unsigned n) { return 0x3d800000u | (n << 5) | t; }

// The fault site of an access violation in `region`, and every guest
// register there, rebuilt as the runtime does.
struct Probe {
    const TranslatedRegion* region;
    std::uintptr_t base;
    const void* resume;
    const GuestContext* ctx;
    const FaultSite* site{};
    GuestContext state{};
};
thread_local Probe* active{};

host::FaultAction observe_fault(host::FaultRecord& record, host::CpuContext& c) {
    if (!active || record.code != host::kFaultAccessViolation) return host::FaultAction::pass;
    auto& p = *active;
    const auto offset = host::rip(c) - p.base;
    for (const auto& f : p.region->faults) {
        if (offset < f.host_begin || offset >= f.host_end) continue;
        p.site = &f;
        p.state = *p.ctx;
        recover_fault_registers(p.state, p.region->pins, f, p.region->fault_maps, p.region->fault_map_regs,
                                [&](unsigned reg) { return host::gpr(c, reg); },
                                [&](unsigned reg) { return host::xmm(c, reg); });
        p.state.pc = f.guest_pc;
        host::rip(c) = reinterpret_cast<std::uint64_t>(p.resume);
        return host::FaultAction::resume;
    }
    return host::FaultAction::pass;
}

// Enters the only region of `r` at its start. False: no access in it faulted.
bool run_to_fault(DiffRunner& r, const void* host, GuestContext& ctx, Probe& probe) {
    static const bool installed = host::install_fault_handler(observe_fault);
    if (!installed) return false;
    const auto& region = r.machine.regions.front();
    ctx.pc = r.program_base();
    r.machine.prepare(ctx);
    probe = {&region, reinterpret_cast<std::uintptr_t>(host) - region.entries.front().offset, ctx.stub_dispatch_exit, &ctx};
    active = &probe;
    r.machine.enter(ctx, host);
    active = nullptr;
    probe.ctx = nullptr;   // the caller's
    return probe.site != nullptr;
}

// The context slot that holds V`v` at the fault, as its map has it (-1: none).
int fault_slot(const Probe& p, unsigned v) {
    for (const auto& e : fault_map_entries(*p.site, p.region->fault_maps, p.region->fault_map_regs))
        if (e.vector && e.guest == v && is_fault_map_slot(e.host)) return e.host & 31;
    return -1;
}

// Runs the straight-line `w` against the reference, then again with X17 = 0,
// which makes its access through X17 fault, and compares every guest
// register at the fault with the reference stopped at the same pc.
bool check_fault(DiffRunner& r, const std::vector<std::uint32_t>& w, GuestContext start, const std::string& label,
                 Probe& probe) {
    if (!r.run(w, start, label)) return false;
    const auto base = r.program_base();
    const BufferCode code(base, base + 4 * (w.size() + 1));
    const auto* host = r.machine.entry_for(base, code);
    start.x[17] = 0;
    start.pc = base;
    auto ctx = start;
    if (!host || r.machine.regions.size() != 1 || r.last.interprets || !run_to_fault(r, host, ctx, probe)) {
        testing::report_failure(__FILE__, __LINE__, label + ": no fault in one translated region");
        return false;
    }
    for (const auto word : w)
        if (start.pc == probe.site->guest_pc || !testing::oracle_step(start, word)) break;
    return testing::compare_contexts(start, probe.state, label + " (state at the fault)");
}

} // namespace

// A load spanning two pages must leave even live pinned destinations
// intact when either end faults. Include unaligned splits and writeback.
FX_TEST(core_regalloc_structure_load_fault) {
    register_families();
    DiffRunner r;
    r.machine.options.optimize = 1;
    const auto boundary = r.data_base() + 4096;
    for (const auto word : {0x4c404c20u, 0x4c400c20u, 0x4cdf4c20u, 0x4cdf0c20u}) { // LD3/4.2D [X1], +/- post
        auto start = r.context(101);
        start.x[1] = boundary - 16;
        FX_REQUIRE(r.run({word}, start, "structure load"));
        const auto base = r.program_base();
        const auto* host = r.machine.entry_for(base, BufferCode(base, base + 8));
        FX_REQUIRE(host && !r.last.interprets && r.machine.regions.size() == 1);
        const unsigned bytes = (word & 0x4000u) ? 48 : 64;
        for (const unsigned split : {1u, 16u, 32u, bytes - 1}) {
            for (const auto address : {boundary - 4096, boundary}) {
                start.x[1] = boundary - split;
                start.pc = base;
                auto ctx = start;
                Probe probe{};
                auto* page = reinterpret_cast<void*>(address);
                FX_REQUIRE(host::vm::protect(page, 4096, host::vm::kNoAccess));
                const bool faulted = run_to_fault(r, host, ctx, probe);
                FX_REQUIRE(host::vm::protect(page, 4096, host::vm::kReadWrite));
                FX_REQUIRE(faulted);
                FX_CHECK(testing::compare_contexts(start, probe.state, "structure load fault"));
            }
        }
    }
}

// Keep other dirty values live past the access. X9 is dead after it,
// but its previous dirty value is observable at the folded producer's PC.
FX_TEST(core_regalloc_folded_address_pressure) {
    using namespace a64;
    register_families();
    core::ScopedDispatchPolicyForTesting policy("");
    for (const bool page : {false, true}) {
        DiffRunner r;
        r.machine.options.optimize = 1;
        for (unsigned variant = 0; variant < (page ? 2u : 3u); ++variant) {
            const std::vector<unsigned> live = page ? std::vector<unsigned>{1,2,3,4,5,6,7,10,11,12}
                                                    : std::vector<unsigned>{3,4,5,6,7,10,11,12,14};
            std::vector<std::uint32_t> w;
            const auto dirty = page && variant == 1 ? add_imm(true, false, false, 9, 1, 0x123)
                                                    : movw(true, 2, 0, page ? 0xbeef : 0xcafe, 9);
            if (!page) w.push_back(dirty);
            for (auto g : live) w.push_back(movw(true, 2, 0, (g >= 10 ? 0x2006 : 0x1000) + g, g));
            if (page) w.push_back(dirty);
            else if (variant != 1) w.push_back(movw(false, 2, 0, 12, 2));
            const auto base = r.program_base();
            const auto pc = base + w.size() * 4;
            w.push_back(page ? adr(true, 1, 9) : dp3(true, 1, false, 2, 17, 1, 9));
            w.push_back(!page && variant == 2 ? ldr_q(0, 9) : ldst_uimm(3, 1, page ? 2 : 0, 9, 13));
            w.push_back(movw(true, 2, 0, 0x77, 9));
            for (auto g : live) w.push_back(add_shift(true, false, false, 0, g, 0, 13, 13));
            auto start = r.context(303 + variant);
            start.x[1] = 0;
            start.x[2] = 0x13;
            Probe probe{};
            if (!page) {
                FX_REQUIRE(check_fault(r, w, start, "SMADDL folded address", probe));
            } else {
                FX_REQUIRE(r.run(w, start, "ADRP folded address"));
                const auto* host = r.machine.entry_for(base, BufferCode(base, base + (w.size() + 1) * 4));
                FX_REQUIRE(host && !r.last.interprets && r.machine.regions.size() == 1);
                auto* target = reinterpret_cast<void*>(base + 4096);
                auto ctx = start;
                FX_REQUIRE(host::vm::protect(target, 4096, host::vm::kNoAccess));
                const bool faulted = run_to_fault(r, host, ctx, probe);
                FX_REQUIRE(host::vm::protect(target, 4096, host::vm::kReadWrite));
                FX_REQUIRE(faulted);
                start.pc = base;
                for (std::size_t i = 0; i < (pc - base) / 4; ++i) FX_REQUIRE(testing::oracle_step(start, w[i]));
                FX_CHECK(testing::compare_contexts(start, probe.state, "ADRP fault"));
            }
            FX_CHECK_EQ(probe.state.pc, pc);
        }
    }
}

FX_TEST(core_regalloc_vector_copy_consumers) {
    using namespace a64;
    register_families();
    core::ScopedDispatchPolicyForTesting policy("");
    core::PlanOverrides options{};
    options.vector_pin_limit = 10;
    core::set_overrides_for_testing(&options);
    struct Reset { ~Reset() { core::set_overrides_for_testing(nullptr); } } reset;
    for (unsigned kind = 0; kind < 3; ++kind) {
        DiffRunner r;
        r.machine.options.optimize = 1;
        std::vector<std::uint32_t> w{movw(false, 2, 0, 4, 12)};
        if (kind < 2) w.push_back(kind == 0 ? mov16b(10, 11) : mov16b(20, 21));
        const auto loop = static_cast<std::int32_t>(w.size());
        if (kind < 2) {
            // Hoist the lane broadcast for FMUL or the TBL index mask
            // directly after the copy that defines the invariant operand.
            w.push_back(kind == 0 ? 0x4f8a9020u : 0x4e140020u);
            w.push_back(add4s(1, 1, 0));
        } else {
            // Ten pinned vectors leave just six scratch registers for ST4.
            for (unsigned v = 0; v < 10; ++v) w.push_back(add4s(v, v, (v + 1) % 10));
            w.push_back(mov16b(21, 25));
            w.push_back(mov16b(23, 26));
            w.push_back(add_imm(true, false, false, 9, 17, 16));
            w.push_back(0x4c000134u);   // ST4 {V20.16B-V23.16B}, [X9]
            w.push_back(movw(true, 2, 0, 0, 9));
            for (unsigned v = 0; v < 10; ++v) w.push_back(add4s(v, v, (v + 3) % 10));
        }
        w.push_back(add_imm(true, true, true, 12, 12, 1));
        w.push_back(bcond(1, loop - static_cast<std::int32_t>(w.size())));
        const auto retries = core::core_counters().retries.load();
        FX_REQUIRE(r.run(w, r.context(404 + kind), "vector copy consumer"));
        FX_CHECK_EQ(r.last.interprets, 0u);
        FX_CHECK_EQ(core::core_counters().retries.load(), retries);
    }
}

FX_TEST(core_regalloc_rematerialize_at_fault) {
    using namespace a64;
    ScratchOnly config;
    DiffRunner r;
    r.machine.options.optimize = 1;
    const auto check = [&](std::uint32_t literal, bool intervening_load) {
        const bool vec = literal == 0x6e211c20u || literal == 0x4f00e400u;
        std::vector<std::uint32_t> w;
        if (vec) {
            for (unsigned v = 1; v < 16; ++v) w.push_back(0x3dc00200u | (v << 10) | v);  // LDR Qv,[X16,#16*v]
        } else {
            for (unsigned g = 1; g < 9; ++g) w.push_back(movw(true, 2, 0, g, g));
        }
        w.push_back(literal);
        // All scratch hosts are dirty and each other value is read
        // sooner than the literal. A fresh destination needs one host.
        w.push_back(vec ? add4s(16, 1, 2) : extr(true, 2, 3, 1, 9));
        for (unsigned g = 3; g < (vec ? 16u : 9u); ++g)
            w.push_back(vec ? add4s(16, 16, g) : extr(true, g, 3, 9, 9));
        const auto fault_pc = r.program_base() + 4 * w.size();
        if (intervening_load) w.push_back(ldst_uimm(3, 1, 0, 17, 14));  // LDR X14,[X17]
        w.push_back(vec ? 0x3d800220u : ldst_uimm(3, 0, 0, 17, 0));  // STR Q0/X0,[X17]
        auto start = r.context(471);
        FX_REQUIRE(r.run(w, start, "dirty constant under pressure"));
        FX_REQUIRE(!r.last.interprets && r.machine.regions.size() == 1);
        const auto base = r.program_base();
        const BufferCode code(base, base + 4 * (w.size() + 1));
        const auto* host = r.machine.entry_for(base, code);
        FX_REQUIRE(host && r.machine.regions.size() == 1);
        const auto& region = r.machine.regions.front();
        FX_REQUIRE(region.pins.empty());
        if (literal == adr(true, 7, 0)) {
            unsigned fixups = 0;
            for (const auto& f : region.fixups)
                if (f.kind == FixupKind::guest_address_imm64 && f.value == r.expected.x[0]) ++fixups;
            FX_CHECK_EQ(fixups, intervening_load ? 1u : 2u);
        }
        auto ctx = start;
        ctx.x[17] = 0;
        Probe probe{};
        FX_REQUIRE(run_to_fault(r, host, ctx, probe));
        FX_CHECK_EQ(probe.state.pc, fault_pc);
        bool in_host = false;
        for_each_fault_register(region.pins, *probe.site, region.fault_maps, region.fault_map_regs,
                                [&](unsigned g, unsigned, bool vector) { in_host |= g == 0 && vector == vec; });
        // An intervening fault must see the literal, whether spilled
        // or still mapped. Without one it must never have been spilled.
        if (!intervening_load || in_host) {
            FX_REQUIRE(in_host);
            FX_CHECK_EQ(ctx.x[0], start.x[0]);
            FX_CHECK(std::memcmp(ctx.v[0], start.v[0], sizeof(ctx.v[0])) == 0);
        }
        if (vec) FX_CHECK(std::memcmp(probe.state.v[0], r.expected.v[0], sizeof(ctx.v[0])) == 0);
        else FX_CHECK_EQ(probe.state.x[0], r.expected.x[0]);
    };
    for (const auto literal : {movw(true, 2, 0, 0, 0), movw(true, 2, 1, 123, 0), adr(true, 7, 0),
                               0x6e211c20u, 0x4f00e400u}) {   // EOR V0,V1,V1 and MOVI V0.16B,#0
        check(literal, false);
        check(literal, true);
    }
}

// MOV Vd, Vs with Vs only in its context slot emits nothing. An ADD folded
// into the access after it does not fault itself, so the copies are still
// alive at the access, and its fault map names their slots.
FX_TEST(core_regalloc_slot_copies_at_fault) {
    using namespace a64;
    core::ScopedDispatchPolicyForTesting policy("");
    ScratchOnly config;
    DiffRunner r;
    r.machine.options.optimize = 1;
    struct Case {
        const char* label;
        std::vector<std::uint32_t> copies;
        std::vector<std::pair<unsigned, int>> slots;   // register, slot in the fault map
    };
    const Case cases[]{
        {"copies of one slot", {mov16b(15, 20), mov16b(16, 15)}, {{15, 20}, {16, 20}}},
        // V20's new value is in a register, its slot still has the copied one.
        {"newer source", {mov16b(15, 20), add4s(20, 1, 2)}, {{15, 20}, {20, -1}}},
        {"swapped slots", {mov16b(15, 20), mov16b(20, 21), mov16b(21, 15)}, {{15, 20}, {20, 21}, {21, 20}}},
        {"rotated slots", {mov16b(15, 20), mov16b(20, 21), mov16b(21, 22), mov16b(22, 15)},
                          {{15, 20}, {20, 21}, {21, 22}, {22, 20}}},
        {"chained slots", {mov16b(22, 15), mov16b(15, 20)}, {{22, 15}, {15, 20}}},
        {"copy back", {mov16b(15, 20), mov16b(20, 21), mov16b(20, 15)}, {{15, 20}, {20, -1}}},
    };
    for (const auto& c : cases) {
        for (const auto access : {ldr_q(3, 1), str_q(4, 1), ldst_uimm(3, 1, 0, 1, 3), ldst_uimm(3, 0, 0, 1, 4)}) {
            auto w = c.copies;
            w.push_back(add_imm(true, false, false, 1, 17, 16));
            const auto fault_pc = r.program_base() + 4 * (w.size() - 1);
            w.push_back(access);
            w.push_back(movw(true, 2, 0, 7, 1));   // X1 is dead after the access
            for (const unsigned v : {15u, 16u, 20u, 21u, 22u}) w.push_back(add4s(23, 23, v));
            Probe probe{};
            FX_REQUIRE(check_fault(r, w, r.context(480), c.label, probe));
            FX_CHECK_EQ(probe.state.pc, fault_pc);   // folded: the ADD's pc
            for (const auto& [v, slot] : c.slots) FX_CHECK_EQ(fault_slot(probe, v), slot);
        }
    }
}

FX_TEST(core_regalloc_slot_rotation_with_full_cache) {
    ScratchOnly config;
    DiffRunner r;
    r.machine.options.optimize = 1;
    // All sixteen XMMs hold dirty guest values when the rotation is
    // materialized at the exit. The saved source must survive on the stack.
    std::vector<std::uint32_t> words;
    for (unsigned v = 0; v < 16; ++v) words.push_back(ldr_q(v, 16) | (v << 10));
    words.insert(words.end(), {mov16b(23, 20), mov16b(20, 21), mov16b(21, 22), mov16b(22, 23)});
    const auto retries = core::core_counters().retries.load();
    FX_REQUIRE(r.run(words, r.context(483), "slot rotation with no spare XMM"));
    FX_CHECK_EQ(r.last.interprets, 0u);
    FX_CHECK_EQ(core::core_counters().retries.load(), retries);
}

// The load needs a register and evicts V20's newer value into slot 20, which
// V15 still reads: V15 must be copied out first, and the map must follow.
FX_TEST(core_regalloc_slot_copy_source_evicted_at_fault) {
    using namespace a64;
    core::ScopedDispatchPolicyForTesting policy("");
    ScratchOnly config;
    DiffRunner r;
    r.machine.options.optimize = 1;
    // Every XMM is dirty at the load, V20's the oldest and read last.
    std::vector<std::uint32_t> w{add4s(1, 1, 2), add4s(2, 1, 2), mov16b(15, 20), add4s(20, 1, 2)};
    for (unsigned v = 3; v < 15; ++v) w.push_back(add4s(v, 1, 2));
    w.insert(w.end(), {add4s(16, 1, 2), add_imm(true, false, false, 1, 17, 16), ldr_q(23, 1), movw(true, 2, 0, 7, 1)});
    for (unsigned v = 1; v < 17; ++v) w.push_back(add4s(23, 23, v));
    w.push_back(add4s(23, 23, 20));
    Probe probe{};
    FX_REQUIRE(check_fault(r, w, r.context(481), "evicted source of a slot copy", probe));
    bool in_host = false;
    for_each_fault_register(probe.region->pins, *probe.site, probe.region->fault_maps, probe.region->fault_map_regs,
                            [&](unsigned g, unsigned, bool vector) { in_host |= vector && g == 20; });
    FX_CHECK(!in_host);   // V20 was stored before the access
    FX_CHECK_EQ(fault_slot(probe, 15), -1);
}

// A pin whose first use is a write is not loaded at the entry. When that
// write is an ADD folded into an access that faults, the pin still holds
// what the host register had, and X1's value is in the context.
FX_TEST(core_regalloc_folded_first_write_at_fault) {
    using namespace a64;
    core::ScopedDispatchPolicyForTesting policy("");
    ScratchOnly config;
    config.options = {};
    DiffRunner r;
    r.machine.options.optimize = 1;
    for (const auto access : {ldr_q(3, 1), str_q(3, 1), ldst_uimm(3, 1, 0, 1, 3)}) {
        std::vector<std::uint32_t> w{add_imm(true, false, false, 1, 17, 16), access, movw(true, 2, 0, 7, 1)};
        for (unsigned g = 2; g < 12; ++g) w.push_back(add_shift(true, false, false, 0, 1, 0, 1, g));
        Probe probe{};
        FX_REQUIRE(check_fault(r, w, r.context(482), "folded first write of a pin", probe));
        FX_CHECK_EQ(probe.state.pc, r.program_base());
        bool pinned = false;
        for (const auto& p : probe.region->pins) pinned |= !p.vector && p.guest == 1;
        FX_CHECK(pinned);
    }
}

FX_TEST(core_regalloc_slot_copies_fault_differential) {
    using namespace a64;
    core::ScopedDispatchPolicyForTesting policy("");
    DiffRunner r;
    r.machine.options.optimize = 1;
    unsigned with_slots = 0;
    for (unsigned seed = 0; seed < 400; ++seed) {
        // Half the programs without pins, to have every vector in the cache.
        ScratchOnly config;
        if (seed & 1) config.options = {};
        Rng rng(0x51a7 + seed);
        const auto v = [&] { return rng.below(26); };
        std::vector<std::uint32_t> w;
        const auto faulting = rng.below(3);
        for (unsigned k = 0; k < 3; ++k) {
            for (unsigned n = 3 + rng.below(14); n; --n) {
                const auto kind = rng.below(10);
                if (kind < 6) w.push_back(mov16b(v(), v()));
                else if (kind < 9) w.push_back(add4s(v(), v(), v()));
                else w.push_back(add_shift(true, false, false, 0, 2 + rng.below(8), 1, 2 + rng.below(8), 2 + rng.below(8)));
            }
            w.push_back(add_imm(true, false, false, 1, k == faulting ? 17 : 16, 16 * rng.below(8)));
            const auto x = 2 + rng.below(8);
            const std::uint32_t accesses[]{ldr_q(v(), 1), str_q(v(), 1), ldst_uimm(3, 1, 0, 1, x), ldst_uimm(3, 0, 0, 1, x)};
            w.push_back(accesses[rng.below(4)]);
            w.push_back(movw(true, 2, 0, k, 1));
        }
        Probe probe{};
        FX_REQUIRE(check_fault(r, w, r.context(500 + seed), "slot copies, seed " + std::to_string(seed), probe));
        bool slots = false;
        for (unsigned g = 0; g < 32; ++g) slots |= fault_slot(probe, g) >= 0;
        with_slots += slots;
    }
    std::printf("    faults with slot copies: %u of 400\n", with_slots);
    FX_CHECK(with_slots > 50);
}

// V0-V3 cross calls, returns and links in host registers (RegisterConvention).
// main: a loop around BL f. f: a frame, BL g, RET. All three have random vector
// code that mostly uses V0-V3; the reference gives every register at the end.
FX_TEST(core_regalloc_vector_convention_calls) {
    using namespace a64;
    core::ScopedDispatchPolicyForTesting policy("");
    DiffRunner r;
    for (unsigned variant = 0; variant < 32; ++variant) {
        ScratchOnly config;
        config.options = {};
        r.machine.link = (variant & 1) == 0;
        r.machine.inline_lookup = (variant & 2) == 0;
        r.machine.options.optimize = (variant & 4) ? 1 : 0;
        if (variant & 8) config.options.vector_pin_limit = 0;   // V0-V3 in the context inside regions
        config.options.t2_lend = (variant & 16) != 0;
        for (unsigned seed = 0; seed < 40; ++seed) {
            Rng rng(0x7c00 + seed);
            std::vector<std::uint32_t> w;
            const auto v = [&] { return rng.chance(70) ? rng.below(4) : rng.below(32); };
            const auto body = [&] {
                for (unsigned n = 1 + rng.below(8); n; --n) {
                    const auto kind = rng.below(10);
                    if (kind < 3) w.push_back(mov16b(v(), v()));
                    else if (kind < 7) w.push_back(add4s(v(), v(), v()));
                    else if (kind < 9) w.push_back(ldr_q(v(), 16) | (rng.below(8) << 10));
                    else w.push_back(str_q(v(), 17) | (rng.below(8) << 10));
                }
            };
            const auto to = [&](std::size_t from) { return static_cast<std::int32_t>(w.size() - from); };
            w.push_back(movw(false, 2, 0, 2 + rng.below(3), 12));
            const auto loop = w.size();
            body();
            const auto call_f = w.size();
            w.push_back(0);
            body();
            w.push_back(add_imm(true, true, true, 12, 12, 1));
            w.push_back(bcond(1, -to(loop)));
            const auto to_end = w.size();
            w.push_back(0);
            w[call_f] = bl(to(call_f));
            w.push_back(ldst_pair(2, 3, false, -2, 30, 31, 29));   // stp x29, x30, [sp, #-16]!
            body();
            const auto call_g = w.size();
            w.push_back(0);
            body();
            w.push_back(ldst_pair(2, 1, true, 2, 30, 31, 29));     // ldp x29, x30, [sp], #16
            w.push_back(ret());
            w[call_g] = bl(to(call_g));
            body();
            w.push_back(ret());
            w[to_end] = b(to(to_end));
            body();
            FX_REQUIRE(r.run(w, r.context(700 + seed), "vector convention " + std::to_string(variant) + "/" + std::to_string(seed)));
            FX_CHECK(!r.last.interprets && r.machine.regions.size() > 1);
        }
    }
}

FX_TEST(core_regalloc_loop_forward_join) {
    using namespace a64;
    ScratchOnly config;
    DiffRunner r;
    r.machine.options.optimize = 1;
    // Both arms supply an accumulator and a scalar in different orders.
    // The following load observes both values before either is reused.
    const std::vector<std::uint32_t> w{
        movw(false, 2, 0, 12, 12), tbz(false, 0, 4, 12),
        add4s(0, 1, 2), add_imm(true, false, false, 4, 12, 7), b(3),
        add_imm(true, false, false, 4, 12, 9), add4s(0, 2, 3),
        ldst_uimm(3, 1, 0, 16, 8), add4s(1, 1, 0), add_shift(true, false, false, 0, 4, 0, 8, 8),
        add_imm(false, true, true, 12, 12, 1), bcond(1, -10), nop(),
    };
    FX_REQUIRE(r.run(w, r.context(472), "loop forward join with dirty XMM and GPR"));
    FX_REQUIRE(!r.last.interprets && r.machine.regions.size() == 1);
    const auto& region = r.machine.regions.front();
    bool gpr = false, vec = false;
    for (const auto& f : region.faults) {
        if (f.guest_pc != r.program_base() + 7 * 4) continue;
        for_each_fault_register(region.pins, f, region.fault_maps, region.fault_map_regs,
            [&](unsigned g, unsigned, bool vector) {
                gpr |= !vector && g == 4;
                vec |= vector && g == 0;
            });
    }
    FX_CHECK(gpr && vec);
}
