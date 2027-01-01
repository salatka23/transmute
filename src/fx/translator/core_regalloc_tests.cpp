// Register cache under pressure. Run with the real NEON family.
#include "fx/testing/test.hpp"
#include "fx/translator/core_test_encode.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/region_emitter.hpp"

#include <windows.h>

#include <cstring>

using namespace transmute::fx;
using namespace transmute::fx::coretest;

namespace {

struct ScratchOnly {
    core::PlanOverrides options{};
    ScratchOnly() {
        register_fp_emitters();
        register_neon_emitters();
        register_system_emitters();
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

// Inspect the dirty register at the actual faulting instruction.
struct Probe {
    const TranslatedRegion* region;
    std::uintptr_t base;
    const void* resume;
    bool vec;
    bool hit{};
    std::uint64_t pc{}, lo{}, hi{};
};
thread_local Probe* active{};

LONG CALLBACK capture_literal(EXCEPTION_POINTERS* info) {
    if (!active || info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    auto& p = *active;
    const auto offset = info->ContextRecord->Rip - p.base;
    for (const auto& f : p.region->faults) {
        if (offset < f.host_begin || offset >= f.host_end) continue;
        p.pc = f.guest_pc;
        for_each_fault_register(p.region->pins, f, p.region->fault_maps, p.region->fault_map_regs,
            [&](unsigned guest, unsigned host, bool vec) {
                if (guest != 0 || p.vec != vec) return;
                p.hit = true;
                if (vec) {
                    const auto& x = (&info->ContextRecord->Xmm0)[host];
                    p.lo = x.Low;
                    p.hi = static_cast<std::uint64_t>(x.High);
                } else {
                    p.lo = (&info->ContextRecord->Rax)[host];
                }
            });
        info->ContextRecord->Rip = reinterpret_cast<DWORD64>(p.resume);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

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
        ctx.pc = base;
        ctx.x[17] = 0;
        r.machine.prepare(ctx);
        Probe probe{&region, reinterpret_cast<std::uintptr_t>(host) - region.entries.front().offset,
                    ctx.stub_dispatch_exit, vec};
        auto* handler = AddVectoredExceptionHandler(1, capture_literal);
        FX_REQUIRE(handler);
        active = &probe;
        r.machine.enter(ctx, host);
        active = nullptr;
        RemoveVectoredExceptionHandler(handler);
        FX_CHECK_EQ(probe.pc, fault_pc);
        // An intervening fault must see the literal, whether spilled
        // or still mapped. Without one it must never have been spilled.
        if (intervening_load && !probe.hit) {
            probe.lo = vec ? ctx.v[0][0] : ctx.x[0];
            probe.hi = ctx.v[0][1];
        } else {
            FX_REQUIRE(probe.hit);
            FX_CHECK_EQ(ctx.x[0], start.x[0]);
            FX_CHECK(std::memcmp(ctx.v[0], start.v[0], sizeof(ctx.v[0])) == 0);
        }
        FX_CHECK_EQ(probe.lo, vec ? r.expected.v[0][0] : r.expected.x[0]);
        if (vec) FX_CHECK_EQ(probe.hi, r.expected.v[0][1]);
    };
    for (const auto literal : {movw(true, 2, 0, 0, 0), movw(true, 2, 1, 123, 0), adr(true, 7, 0),
                               0x6e211c20u, 0x4f00e400u}) {   // EOR V0,V1,V1 and MOVI V0.16B,#0
        check(literal, false);
        check(literal, true);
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
