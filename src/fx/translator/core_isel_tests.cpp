// Instruction-selection tests (owner: translator core): address folding
// (ADD/SUB + LDR/STR/LDP/STP), zero/sign-extension facts, MOVK constants and
// cached three-operand sources (core_isel.hpp), differential against the
// reference interpreter, plus exact guest state at faults of folded accesses.
#include "fx/common/cpu_features.hpp"
#include "fx/testing/harness.hpp"
#include "fx/testing/test.hpp"
#include "fx/translator/core_decode.hpp"
#include "fx/translator/core_isel.hpp"
#include "fx/translator/core_test_encode.hpp"
#include "fx/translator/core_test_gen.hpp"
#include "fx/translator/core_test_machine.hpp"
#include "fx/translator/emit_context.hpp"
#include "fx/translator/region_emitter.hpp"
#include "fx/translator/translator.hpp"

#include <windows.h>

#include <algorithm>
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

std::string hex_words(const std::vector<std::uint32_t>& words) {
    std::string s;
    char buf[16];
    for (const auto w : words) {
        std::snprintf(buf, sizeof buf, " %08x", w);
        s += buf;
    }
    return s;
}

constexpr unsigned kTemp[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 15, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};

// Index register setups: x13 with known (or deliberately unknown) extension.
enum class Index { ctx14, movz, movn, sxtb, garbage_upper, ldrb };

struct FoldProgram {
    std::vector<std::uint32_t> words;
    unsigned add_at{};      // word index of the producer
    bool expect_fold{};     // knob on: the producer and the access fold
};

// Producer Xd = f(base, index) + adjacent access [Xd, #off], then Xd is
// rewritten by the load itself, overwritten later (dead) or read (live).
FoldProgram make_fold_program(Rng& rng) {
    using namespace a64;
    FoldProgram p;
    auto& w = p.words;
    const unsigned xd = rng.pick(kTemp);
    static constexpr unsigned kBases[] = {16, 17, 31};
    unsigned base = rng.pick(kBases);
    const unsigned producer = rng.below(4);   // 0 add imm, 1 sub imm, 2 add lsl, 3 add ext
    if (producer == 2 && base == 31) base = 16;   // Rn 31 is XZR for shifted ADD
    // Index setup (into x13 unless ctx14).
    auto mode = static_cast<Index>(rng.below(6));
    unsigned index = 13;
    switch (mode) {
    case Index::ctx14: index = 14; break;
    case Index::movz: w.push_back(movw(rng.chance(50), 2, 0, rng.below(256), 13)); break;
    case Index::movn: w.push_back(movw(false, 0, 0, rng.below(128), 13)); break;            // w13 = ~k: negative as SXTW
    case Index::sxtb: w.push_back(bitfield(true, 0, 0, 7, 14, 13)); break;                  // sxtb x13, w14
    case Index::garbage_upper: w.push_back(logic_imm(true, 1, 1, 32, 31, 14, 13)); break;   // orr x13, x14, #0xffffffff00000000
    case Index::ldrb: w.push_back(ldst_uimm(0, 1, rng.below(64), 17, 13)); break;           // ldrb w13, [x17, #o]
    }
    if (rng.chance(30)) w.push_back(add_imm(true, false, false, 2, 3, 1));   // unrelated filler
    // Extension options valid for the index value (the address must stay in the data buffer).
    unsigned option = 3;
    switch (mode) {
    case Index::ctx14:
    case Index::movz:
    case Index::ldrb: { static constexpr unsigned o[] = {2, 3, 6, 7}; option = rng.pick(o); break; }
    case Index::movn: option = 6; break;
    case Index::sxtb: { static constexpr unsigned o[] = {3, 6, 7}; option = rng.pick(o); break; }
    case Index::garbage_upper: { static constexpr unsigned o[] = {2, 6}; option = rng.pick(o); break; }
    }
    const unsigned amount = rng.below(4);
    p.add_at = static_cast<unsigned>(w.size());
    switch (producer) {
    case 0: w.push_back(add_imm(true, false, false, xd, base, rng.below(512))); break;
    case 1: w.push_back(add_imm(true, true, false, xd, base, rng.below(512))); break;
    case 2:
        // LSL needs a 64-bit index value that is small: x14 or a non-negative x13.
        if (mode == Index::movn || mode == Index::garbage_upper || mode == Index::sxtb) index = 14;
        w.push_back(add_shift(true, false, false, 0, index, amount, base, xd));
        break;
    default: w.push_back(add_ext(true, false, false, index, option, amount, base, xd)); break;
    }
    // The access through Xd.
    const unsigned shape = rng.below(3);   // 0 self (load into Xd), 1 dead later, 2 live
    const bool pair = rng.chance(30);
    bool load = shape == 0 || rng.chance(50);
    unsigned rt = shape == 0 ? xd : rng.pick(kTemp);
    if (rt == xd && shape != 0) rt = xd == 0 ? 1 : 0;
    if (!pair) {
        unsigned size = rng.below(4), opc = load ? 1 : 0;
        if (load && size < 3 && rng.chance(40)) opc = size == 2 ? 2 : 2 + rng.below(2);   // LDRSB/H/W
        if (load && size == 2 && opc == 3) opc = 2;
        w.push_back(ldst_uimm(size, opc, rng.below(32), xd, rt));
    } else {
        unsigned opc = rng.chance(50) ? 2u : 0u;
        if (load && rng.chance(20)) opc = 1;   // LDPSW
        unsigned rt2 = rng.pick(kTemp);
        if (shape == 0 && rng.chance(50)) std::swap(rt, rt2);   // Xd as the second destination
        if (rt2 == rt) rt2 = rt == 1 ? 2 : 1;
        if (shape != 0 && rt2 == xd) rt2 = xd == 3 ? 4 : 3;
        w.push_back(ldst_pair(opc, 2, load, static_cast<std::int32_t>(rng.below(16)) - 4, rt2, xd, rt));
    }
    const bool store_uses_xd = !load && (rt == xd);
    p.expect_fold = shape == 0 && load;
    if (shape == 1) {
        // Non-faulting fillers that do not read Xd, then the overwrite.
        const unsigned fillers = rng.below(3);
        const unsigned other = xd == 9 ? 10 : 9;   // a source that is not Xd
        bool faulting_filler = false;
        for (unsigned f = 0; f < fillers; ++f) {
            if (rng.chance(25)) {
                w.push_back(ldst_uimm(3, 1, rng.below(8), 16, xd == 5 ? 6 : 5));   // may fault: Xd stays live
                faulting_filler = true;
            } else {
                w.push_back(add_imm(true, false, false, xd == 7 ? 8 : 7, other, 3));
            }
        }
        if (rng.chance(50)) w.push_back(movw(true, 2, 0, 0x77, xd));
        else w.push_back(add_imm(true, false, false, xd, other, 5));
        p.expect_fold = !faulting_filler && !store_uses_xd;
    } else if (shape == 2) {
        w.push_back(add_imm(true, false, false, 0, xd, 1));   // reads Xd
        p.expect_fold = false;
    }
    if (rng.chance(30)) w.push_back(add_shift(true, false, false, 0, xd, 0, 2, 3));   // add x3, x2, xd
    return p;
}

} // namespace

// Random fold-shaped programs: translated == reference, and the expected
// pairs fold (the folded access's fault site reports the producer's pc).
FX_TEST(isel_address_folding_differential) {
    auto& r = runner();
    Rng rng(4242);
    unsigned folded = 0, expected = 0, failures = 0;
    for (unsigned i = 0; i < 3000 && failures < 8; ++i) {
        const auto p = make_fold_program(rng);
        const auto ctx = r.context(777000 + i);
        if (!r.run(p.words, ctx, "fold" + hex_words(p.words))) {
            ++failures;
            continue;
        }
        const auto add_pc = r.program_base() + 4ull * p.add_at;
        bool fold = false;
        for (const auto& region : r.machine.regions)
            for (const auto& f : region.faults) fold |= f.guest_pc == add_pc;
        expected += p.expect_fold;
        folded += fold;
        if (core::isel_on(core::isel_no_fold) && p.expect_fold && !fold) {
            testing::report_failure(__FILE__, __LINE__, "expected a fold:" + hex_words(p.words));
            ++failures;
        }
        if (!core::isel_on(core::isel_no_fold) && fold) {
            testing::report_failure(__FILE__, __LINE__, "fold with TRANSMUTE_FX_CORE=nofold:" + hex_words(p.words));
            ++failures;
        }
    }
    std::printf("    folded %u of %u programs (%u expected)\n", folded, 3000u, expected);
    if (core::isel_on(core::isel_no_fold)) FX_CHECK(folded >= expected && expected > 500);
}

// Known extensions: UXTW/SXTW register offsets, extended ADD/SUB and
// SMADDL/UMADDL operands after producers with known and unknown upper bits.
FX_TEST(isel_extension_facts_differential) {
    using namespace a64;
    auto& r = runner();
    Rng rng(4343);
    unsigned failures = 0;
    for (unsigned i = 0; i < 2500 && failures < 8; ++i) {
        std::vector<std::uint32_t> w;
        const unsigned src = rng.pick(kTemp);
        const unsigned x = rng.below(64);
        // A producer of Xsrc with known (or unknown) extension.
        switch (rng.below(14)) {
        case 0: w.push_back(movw(rng.chance(50), rng.chance(50) ? 2 : 0, rng.below(2), rng.below(65536), src)); break;
        case 1: w.push_back(add_imm(false, rng.chance(50), false, src, 9, rng.below(4096))); break;   // W add
        case 2: w.push_back(ldst_uimm(2, 1, x, 17, src)); break;          // ldr w
        case 3: w.push_back(ldst_uimm(2, 2, x, 17, src)); break;          // ldrsw
        case 4: w.push_back(ldst_uimm(1, 3, x, 17, src)); break;          // ldrsh w
        case 5: w.push_back(ldst_uimm(0, 2, x, 17, src)); break;          // ldrsb x
        case 6: w.push_back(bitfield(true, 0, 0, 31, 9, src)); break;     // sxtw
        case 7: w.push_back(bitfield(true, 2, 0, 15, 9, src)); break;     // ubfx #0, #16
        case 8: w.push_back(bitfield(true, 2, 40, 63, 9, src)); break;    // lsr #40
        case 9: w.push_back(bitfield(true, 0, 33, 63, 9, src)); break;    // asr #33
        case 10: w.push_back(logic_imm(true, 0, 1, 0, 30, 9, src)); break;   // and x, x9, #0x7fffffff
        case 11: w.push_back(logic_imm(true, 1, 1, 32, 31, 9, src)); break;  // orr: upper garbage
        case 12: w.push_back(ldst_pair(1, 2, true, 0, src == 1 ? 2 : 1, 17, src)); break;   // ldpsw
        default: w.push_back(add_shift(true, false, false, 0, 10, 0, 9, src)); break;      // 64-bit add: unknown
        }
        if (rng.chance(30)) w.push_back(add_imm(true, false, false, src == 2 ? 3 : 2, 4, 1));   // filler
        const unsigned dst = rng.pick(kTemp);
        switch (rng.below(5)) {
        case 0: {   // register-offset access with UXTW/SXTW of Xsrc (masked first: small index)
            w.push_back(logic_imm(false, 0, 0, 0, 7, src, 13));   // and w13, wsrc, #0xff (known zext)
            static constexpr unsigned o[] = {2, 6};
            w.push_back(ldst_reg(3, 1, rng.chance(50) ? 13u : 14u, rng.pick(o), rng.chance(50), 16, dst));
            break;
        }
        case 1:   // ADD/SUB extended (UXTW/SXTW #0..4)
            w.push_back(add_ext(true, rng.chance(50), rng.chance(30), src, rng.chance(50) ? 2 : 6, rng.below(5), 9, dst));
            break;
        case 2:   // SMADDL / UMADDL / SMSUBL / UMSUBL
            w.push_back(dp3(true, rng.chance(50) ? 1 : 5, rng.chance(30), rng.chance(50) ? src : 10u, 11,
                            rng.chance(50) ? src : 9u, dst));
            break;
        case 3:   // with live flags (cmp before, b.cond-free consumer: csel after)
            w.push_back(add_shift(true, true, true, 0, 2, 0, 1, 31));   // cmp x1, x2
            w.push_back(dp3(true, rng.chance(50) ? 1 : 5, false, src, 11, 9, dst));
            w.push_back(csel(true, false, 3, rng.below(14), 0, 4, 5));
            break;
        default:   // extended register offset through a folded ADD
            w.push_back(logic_imm(false, 0, 0, 0, 7, src, 13));
            w.push_back(add_ext(true, false, false, 13, rng.chance(50) ? 2 : 6, rng.below(4), 16, 8));
            w.push_back(ldst_uimm(3, 1, rng.below(16), 8, 8));
            break;
        }
        if (!r.run(w, r.context(888000 + i), "ext" + hex_words(w))) ++failures;
    }
}

// MOVK of a register with a known constant; cached sources of LEA/MOVSX/RORX
// forms (bitfield, extract, add/sub immediate, CSINC) right after a write.
FX_TEST(isel_constants_and_cached_sources_differential) {
    using namespace a64;
    auto& r = runner();
    Rng rng(4444);
    InstGen g(rng);
    unsigned failures = 0;
    for (unsigned i = 0; i < 3000 && failures < 8; ++i) {
        std::vector<std::uint32_t> w;
        const unsigned t = rng.pick(kTemp);
        const bool sf = rng.chance(50);
        if (rng.chance(50)) {
            w.push_back(movw(sf, rng.chance(70) ? 2 : 0, rng.below(sf ? 4 : 2), rng.below(65536), t));
            for (unsigned k = rng.below(3); k > 0; --k) w.push_back(g.data_or_memory());
            if (rng.chance(30)) w.push_back(movw(sf, 3, rng.below(sf ? 4 : 2), rng.below(65536), t));
            w.push_back(movw(sf, 3, rng.below(sf ? 4 : 2), rng.below(65536), t));
            w.push_back(add_shift(true, false, false, 0, t, 0, 1, 2));   // add x2, x1, xt
        } else {
            w.push_back(add_imm(true, false, false, t, 9, rng.below(64)));   // cached, dirty
            const unsigned d = rng.pick(kTemp);
            switch (rng.below(6)) {
            case 0: w.push_back(add_imm(rng.chance(50), rng.chance(50), false, d, t, rng.below(4096))); break;
            case 1: w.push_back((g.bitfield() & ~(31u << 5)) | (t << 5)); break;
            case 2: w.push_back(extr(sf, t, rng.below(sf ? 64 : 32), t, d)); break;
            case 3: w.push_back(csel(sf, false, t, rng.below(14), 1, rng.chance(50) ? t : 10u, d)); break;
            case 4: w.push_back(add_shift(sf, false, false, 0, t, rng.below(4), rng.chance(50) ? t : 10u, d)); break;
            default: w.push_back(add_shift(sf, rng.chance(50), false, rng.below(3), t, rng.below(sf ? 64 : 32), 10, d)); break;
            }
            if (rng.chance(50)) w.push_back(add_shift(true, true, true, 0, 2, 0, d, 31));   // cmp xd, x2: flags live across
        }
        if (!r.run(w, r.context(999000 + i), "src" + hex_words(w))) ++failures;
    }
}

// ---- exact guest state at faults of folded accesses ----------------------------

namespace {
struct FoldFault {
    const TranslatedRegion* region{};
    std::uintptr_t host{};
    bool hit{};
    std::uintptr_t address{};
    std::uint32_t eflags{};
    std::uint64_t guest_pc{};
    FlagsLocation flags{};
    std::uint64_t values[32]{};
    std::uint32_t in_host{};
    const void* resume{};
} g_ff;

LONG CALLBACK fold_fault_handler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !g_ff.region) return EXCEPTION_CONTINUE_SEARCH;
    const auto rip = static_cast<std::uintptr_t>(info->ContextRecord->Rip);
    if (rip < g_ff.host || rip >= g_ff.host + g_ff.region->code.size()) return EXCEPTION_CONTINUE_SEARCH;
    const auto off = static_cast<std::uint32_t>(rip - g_ff.host);
    const DWORD64* regs = &info->ContextRecord->Rax;
    for (const auto& f : g_ff.region->faults) {
        if (off < f.host_begin || off >= f.host_end) continue;
        g_ff.hit = true;
        g_ff.address = info->ExceptionRecord->ExceptionInformation[1];
        g_ff.eflags = info->ContextRecord->EFlags;
        g_ff.guest_pc = f.guest_pc;
        g_ff.flags = f.flags;
        for_each_fault_register(g_ff.region->pins, f, g_ff.region->fault_maps, g_ff.region->fault_map_regs,
                                [&](unsigned guest, unsigned host, bool vector) {
                                    if (vector) return;
                                    g_ff.values[guest & 31] = regs[host & 15];
                                    g_ff.in_host |= 1u << (guest & 31);
                                });
    }
    info->ContextRecord->Rip = reinterpret_cast<DWORD64>(g_ff.resume);
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Runs `prog` with x9 pointing at a PAGE_NOACCESS page: the access faults.
// Checks the reported pc and that the reconstructed guest state, resumed at
// that pc with the page made readable, finishes exactly like the reference
// interpreter run from the start.
void check_fold_fault(const std::vector<std::uint32_t>& prog, unsigned fault_word, const char* label,
                      bool folded = true, unsigned x9_offset = 0, unsigned protect_from = 0, unsigned prior_visits = 0,
                      int fault_offset = -1, std::uint8_t* adr_page = nullptr) {
    auto& r = runner();
    auto* page = adr_page ? adr_page : static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    FX_REQUIRE(page);
    for (unsigned k = 0; k < 8192; ++k) page[k] = static_cast<std::uint8_t>(k * 37 + 11);
    DWORD old = 0;
    VirtualProtect(page + protect_from, 8192 - protect_from, PAGE_NOACCESS, &old);
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, prog.data(), prog.size() * 4);
    program[prog.size()] = a64::brk(0xdead);
    const BufferCode code(r.code_base(), r.program_base() + (prog.size() + 1) * 4);
    auto ctx = r.context(55000 + fault_word);
    ctx.x[9] = reinterpret_cast<std::uint64_t>(page) + x9_offset;
    ctx.x[10] = 3;
    ctx.x[11] = 0xfffffffeu;   // SXTW: -2
    const auto initial = ctx;

    r.machine.reset();
    r.machine.prepare(ctx);
    const auto* host = r.machine.entry_for(r.program_base(), code);
    FX_REQUIRE(host != nullptr);
    g_ff = {};
    g_ff.region = &r.machine.regions.back();
    g_ff.host = reinterpret_cast<std::uintptr_t>(host) - r.machine.regions.back().entries[0].offset;
    g_ff.resume = ctx.stub_dispatch_exit;
    auto* handler = AddVectoredExceptionHandler(1, fold_fault_handler);
    ctx.pc = r.program_base();
    r.machine.enter(ctx, host);
    RemoveVectoredExceptionHandler(handler);
    VirtualProtect(page + protect_from, 8192 - protect_from, old, &old);
    if (!g_ff.hit) {
        testing::report_failure(__FILE__, __LINE__, std::string(label) + ": no access fault" + hex_words(prog));
        if (!adr_page) VirtualFree(page, 0, MEM_RELEASE);
        return;
    }
    // Snapshot retired stores before replaying any instructions on the oracle.
    std::vector<std::uint8_t> fault_page(page, page + 8192);
    if (fault_offset >= 0) FX_CHECK_EQ(g_ff.address, reinterpret_cast<std::uintptr_t>(page + fault_offset));
    const bool fold = folded && core::isel_on(core::isel_no_fold);
    auto expected_word = fold ? fault_word : fault_word + 1;
    if (folded && !fold) {
        // A disabled three-word fold (UBFIZ + ADD or MOVZ + MOVK)
        // faults on the access, not on the second producer.
        core::Inst next;
        if (core::decode(prog[expected_word], r.program_base() + 4ull * expected_word, next) &&
            (next.kind == core::Kind::add_sub_imm || next.kind == core::Kind::move_wide))
            ++expected_word;
    }
    const auto want_pc = r.program_base() + 4ull * expected_word;
    FX_CHECK_EQ(g_ff.guest_pc, want_pc);

    // Guest state at the fault: context, then host registers (pins, fault map).
    auto state = ctx;
    for (unsigned g = 0; g < 32; ++g)
        if ((g_ff.in_host >> g) & 1u) state.x[g] = g_ff.values[g];
    // Match the integer flag locations used by the runtime fault handler.
    if (fault_offset < 0) FX_CHECK(g_ff.flags == FlagsLocation::context);   // original context-only probes
    if (g_ff.flags != FlagsLocation::context) {
        const auto f = g_ff.eflags;
        state.nzcv = ((f & 0xc0u) << 24);
        if (g_ff.flags == FlagsLocation::host_add || g_ff.flags == FlagsLocation::host_sub) {
            const bool carry = ((f & 1u) != 0) != (g_ff.flags == FlagsLocation::host_sub);
            state.nzcv |= (carry ? 1u << 29 : 0) | ((f & 0x800u) << 17);
        } else FX_CHECK(g_ff.flags == FlagsLocation::host_logic);
    }
    state.pc = g_ff.guest_pc;
    // Every register except the folded producer's destination equals the
    // reference state before the faulting guest instruction.
    auto before = initial;
    before.pc = r.program_base();
    const bool first_visit = prior_visits == 0;
    while (before.pc != g_ff.guest_pc || prior_visits != 0) {
        if (before.pc == g_ff.guest_pc) --prior_visits;
        const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(before.pc));
        FX_REQUIRE(testing::oracle_step(before, word));
    }
    for (unsigned g = 0; g < 32; ++g) FX_CHECK_EQ(state.x[g], before.x[g]);
    // At a loop back edge NZCV can be dead until the next CMP, and the
    // context then retains the entry flags. Check the exact incoming flags
    // for the single-pass cases, plus resumed state for every case below.
    if (first_visit) FX_CHECK_EQ(state.nzcv, before.nzcv);

    // Resume at the reported pc with the page readable: same result as the
    // reference from the start.
    for (unsigned k = 0; k < 8192; ++k) page[k] = static_cast<std::uint8_t>(k * 37 + 11);
    auto expect = initial;
    expect.pc = r.program_base();
    const auto stop = r.program_base() + prog.size() * 4;
    for (unsigned steps = 0; expect.pc != stop && steps < 1000; ++steps) {
        const auto word = *reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(expect.pc));
        FX_REQUIRE(testing::oracle_step(expect, word));
    }
    std::vector<std::uint8_t> expect_page(page, page + 8192);
    std::memcpy(page, fault_page.data(), fault_page.size());
    r.machine.reset();
    const auto res = r.machine.run(state, code, kReturnToHostPc);
    FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
    expect.pc = state.pc;
    testing::compare_contexts(expect, state, label);
    FX_CHECK(std::memcmp(expect_page.data(), page, 8192) == 0);
    if (!adr_page) VirtualFree(page, 0, MEM_RELEASE);
}
} // namespace

FX_TEST(isel_folded_access_faults_are_exact) {
    using namespace a64;
    // x9 = inaccessible page, x10 = 3, x11 = -2 (as W).
    struct Case {
        const char* label;
        std::vector<std::uint32_t> prog;
        unsigned fault_word;   // index of the producer (folded) / the access is the next word
    };
    const std::vector<Case> cases = {
        {"add lsl + ldr self",
         {add_imm(true, false, false, 19, 19, 5), add_shift(true, false, false, 0, 10, 3, 9, 8), ldst_uimm(3, 1, 2, 8, 8),
          add_imm(true, false, false, 0, 8, 1)},
         1},
        {"add imm + ldrb, dead later",
         {add_imm(true, false, false, 20, 20, 7), add_imm(true, false, false, 8, 9, 0x40), ldst_uimm(0, 1, 3, 8, 0),
          add_imm(true, false, false, 2, 3, 1), movw(true, 2, 0, 9, 8)},
         1},
        {"sub imm + str",
         {add_imm(true, true, false, 8, 9, 0x10), ldst_uimm(3, 0, 6, 8, 1), movw(true, 2, 0, 5, 8)},
         0},
        {"add sxtw + ldr w self",
         {add_ext(true, false, false, 11, 6, 2, 9, 8), ldst_uimm(2, 1, 4, 8, 8)},
         0},
        {"add uxtw + ldp self",
         {movw(false, 2, 0, 3, 12), add_ext(true, false, false, 12, 2, 3, 9, 8), ldst_pair(2, 2, true, 2, 8, 8, 1)},
         1},
        {"add + stp, dead",
         {add_shift(true, false, false, 0, 10, 0, 9, 8), ldst_pair(2, 2, false, 2, 3, 8, 2), add_imm(true, false, false, 8, 3, 1)},
         0},
        {"add lsl + ldrsw, pinned producer dest",
         {add_imm(true, false, false, 21, 21, 1), add_imm(true, false, false, 21, 21, 1), add_imm(true, false, false, 21, 21, 1),
          add_shift(true, false, false, 0, 10, 2, 9, 21), ldst_uimm(2, 2, 1, 21, 21), add_imm(true, false, false, 21, 21, 1),
          add_imm(true, false, false, 21, 21, 1)},
         3},
        {"ubfiz #2,#11 + sub + ldr self (V8 LoadIC)",
         {add_imm(true, false, false, 10, 10, 0x800),   // upper bits masked off by #11
          bitfield(true, 2, 62, 10, 10, 10),           // ubfiz x10, x10, #2, #11
          add_imm(true, true, false, 10, 10, 1),       // sub x10, x10, #1
          ldst_reg(2, 1, 10, 3, false, 9, 10),         // ldr w10, [x9, x10]
          add_imm(true, false, false, 0, 10, 1)},
         1},
        {"ubfiz #2,#8 + add + ldr dead",
         {bitfield(true, 2, 62, 7, 10, 8),             // ubfiz x8, x10, #2, #8 (movzx)
          add_imm(true, false, false, 8, 8, 4),        // add x8, x8, #4
          ldst_reg(2, 1, 8, 3, false, 9, 0),           // ldr w0, [x9, x8]
          movw(true, 2, 0, 9, 8)},
         0},
        {"ubfiz #3,#11 + ldr 2-insn self",
         {bitfield(true, 2, 61, 10, 10, 8),            // ubfiz x8, x10, #3, #11
          ldst_reg(3, 1, 8, 3, false, 9, 8),           // ldr x8, [x9, x8]
          add_imm(true, false, false, 0, 8, 1)},
         0},
        {"movz + str dead (disp8)",
         {add_imm(true, false, false, 20, 20, 3),
          movw(false, 2, 0, 0x1234, 8),                // movz w8, #0x1234
          ldst_uimm(2, 0, 4, 9, 8),                    // str w8, [x9, #16]
          movw(false, 2, 0, 9, 8)},
         1},
        {"movz + movk + str dead (disp8)",
         {movw(false, 2, 0, 0x5678, 8),                // movz w8, #0x5678
          movw(false, 3, 1, 0x1234, 8),                // movk w8, #0x1234, lsl #16
          ldst_uimm(2, 0, 2, 9, 8),                    // str w8, [x9, #8]
          movw(false, 2, 0, 7, 8)},
         0},
    };
    for (const auto& c : cases) check_fold_fault(c.prog, c.fault_word, c.label);
    // LDP with a pinned first and an unpinned second destination loads the
    // second word first: the second word faults (next page), the first does
    // not; no destination may change. fault_word + 1 = the LDP.
    std::vector<std::uint32_t> pinned_first;
    for (unsigned k = 0; k < 6; ++k) pinned_first.push_back(add_imm(true, false, false, 21, 21, 1));   // x21 hot: pinned
    pinned_first.push_back(ldst_pair(2, 2, true, 0, 1, 9, 21));                                       // ldp x21, x1, [x9]
    pinned_first.push_back(add_imm(true, false, false, 21, 21, 1));
    pinned_first.push_back(add_imm(true, false, false, 2, 1, 1));
    check_fold_fault(pinned_first, 5, "ldp pinned first, second faults", false, 4096 - 8, 4096);
    std::vector<std::uint32_t> pinned_first_w = pinned_first;
    pinned_first_w[6] = ldst_pair(0, 2, true, 0, 1, 9, 21);                                           // ldp w21, w1, [x9]
    check_fold_fault(pinned_first_w, 5, "ldp w pinned first, second faults", false, 4096 - 4, 4096);
    std::vector<std::uint32_t> pinned_first_b = pinned_first;
    check_fold_fault(pinned_first_b, 5, "ldp pinned first, first faults", false, 4096, 4096);
}

// ---- flags at call and return exits ---------------------------------------------

namespace {
bool contains(const TranslatedRegion& region, const std::vector<std::uint8_t>& bytes) {
    return std::search(region.code.begin(), region.code.end(), bytes.begin(), bytes.end()) != region.code.end();
}
std::vector<std::uint8_t> with_disp32(std::vector<std::uint8_t> bytes, std::int32_t disp, std::vector<std::uint8_t> tail = {}) {
    for (unsigned k = 0; k < 4; ++k) bytes.push_back(static_cast<std::uint8_t>(static_cast<std::uint32_t>(disp) >> (8 * k)));
    bytes.insert(bytes.end(), tail.begin(), tail.end());
    return bytes;
}
constexpr std::int32_t kNzcv = ctx_disp(offsetof(GuestContext, nzcv));
// imul eax, eax, 0x10210000: the EFLAGS -> NZCV conversion.
const std::vector<std::uint8_t> kImul = {0x69, 0xc0, 0x00, 0x00, 0x21, 0x10};
// mov word ptr [r15 + nzcv], ax: an exit's raw flags.
const std::vector<std::uint8_t> kRawStore = with_disp32({0x66, 0x41, 0x89, 0x87}, kNzcv);
// cmp byte ptr [r15 + nzcv + 1], 0: an entry's raw-form check.
const std::vector<std::uint8_t> kRawCheck = with_disp32({0x41, 0x80, 0xbf}, kNzcv + 1, {0x00});

// A flags materialization, as the ARM layout or an exit's raw form.
bool materializes_flags(const TranslatedRegion& region) { return contains(region, kImul) || contains(region, kRawStore); }

TranslatedRegion translate_words(const std::vector<std::uint32_t>& words, bool abi_flags) {
    auto& r = runner();
    auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
    std::memcpy(program, words.data(), words.size() * 4);
    const BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
    TranslateOptions options;
    options.abi_flags = abi_flags;
    return translate_region(r.program_base(), code, options);
}
} // namespace

FX_TEST(core_dispatch_site_width_and_table_policy) {
    using namespace a64;
    auto& r = runner();
    const auto count = [](const TranslatedRegion& region) {
        unsigned slots = 0;
        for (const auto& e : region.exits) {
            if (!e.ic_offset) continue;
            FX_CHECK_EQ(e.rel32_offset % 4, 0u);
            FX_CHECK_EQ(e.ic_offset % 8, 0u);
            ++slots;
        }
        return slots;
    };
    const auto& overrides = core::default_plan_overrides();
    const unsigned limit = overrides.no_inline_cache ? 0u : overrides.inline_cache_one ? 1u : 2u;
    for (unsigned width = 0; width <= 2; ++width) {
        char knobs[96];
        std::snprintf(knobs, sizeof knobs, "ic%u@0x%llx,ic0@xyz", width,
                      static_cast<unsigned long long>(r.program_base() + 4));
        const core::ScopedDispatchPolicyForTesting policy(knobs);
        const std::vector<std::uint32_t> prog{adr(false, 12, 9), br(9), brk(1), nop()};
        const auto entries = std::min(limit, width);
        FX_CHECK_EQ(count(translate_words(prog, false)), entries);
        FX_CHECK_EQ(count(translate_words({nop(), blr(9), ret()}, false)), entries);
        FX_CHECK_EQ(count(translate_words({br(9)}, false)), limit);   // another PC
        FX_CHECK(r.run(prog, r.context(4711 + width), "per-site BR width"));
        FX_CHECK_EQ(r.last.ic_fills, entries ? 1u : 0u);
    }
    const core::ScopedDispatchPolicyForTesting policy("adaptiveic");
    const auto table = translate_words({ldst_reg(3, 1, 10, 3, true, 16, 9), br(9)}, false);
    FX_CHECK_EQ(count(table), 0u);
    FX_REQUIRE(!table.faults.empty());
    FX_CHECK_EQ(table.faults[0].guest_pc, r.program_base());
    FX_CHECK_EQ(count(translate_words({ldst_uimm(3, 1, 2, 16, 9), blr(9), ret()}, false)), limit);
}

FX_TEST(core_inline_miss_passes_live_index) {
    // RET x9 bypasses both the PIC and the software return cache. Inspect
    // the real-runtime ABI without executing it in the standalone machine.
    const auto emit = [](std::string_view knobs) {
        const core::ScopedDispatchPolicyForTesting policy(knobs, true);
        return translate_words({a64::ret(9)}, false);
    };
    const auto live = emit("");
    const auto legacy = emit("noliverefill");
    x64::Assembler jump;
    jump.jmp(x64::ptr(x64::Gp::r15, ctx_disp(offsetof(GuestContext, stub_reserved))));
    FX_CHECK(contains(live, jump.bytes()));
    FX_CHECK(!contains(legacy, jump.bytes()));
    FX_CHECK_EQ(legacy.code.size(), live.code.size() + 7);   // removed mov [ctx.pc], rcx
}

FX_TEST(core_delayed_compare_adjacent_to_jcc) {
    using namespace a64;
    auto& r = runner();
    const core::ScopedDispatchPolicyForTesting policy("");
    for (const bool tst : {false, true}) {
        const auto producer = tst ? logic_shift(true, 3, 0, false, 20, 0, 19, 31)
                                  : add_shift(true, true, true, 0, 20, 0, 19, 31);
        // The unrelated ADD and its eventual spill must precede CMP/TEST.
        const std::vector<std::uint32_t> prog{
            producer, add_imm(true, false, false, 4, 4, 7), bcond(0, 2), movw(true, 2, 0, 42, 3),
            csel(true, false, 6, 2, 0, 5, 7)};
        const auto region = translate_words(prog, false);
        x64::Gp lhs = x64::Gp::none, rhs = x64::Gp::none;
        for (const auto& p : region.pins) {
            if (!p.vector && p.guest == 19) lhs = x64::gp(p.host);
            if (!p.vector && p.guest == 20) rhs = x64::gp(p.host);
        }
        if (core::default_plan_overrides().tier2 && core::isel_on(core::isel_no_fold) &&
            lhs != x64::Gp::none && rhs != x64::Gp::none) {
            x64::Assembler expected;
            if (tst) expected.test(64, lhs, rhs);
            else expected.cmp(64, lhs, rhs);
            expected.db(0x0f);
            expected.db(0x84);   // forward JE rel32
            FX_CHECK(contains(region, expected.bytes()));
            const core::ScopedDispatchPolicyForTesting baseline("noedgecmp");
            FX_CHECK(!contains(translate_words(prog, false), expected.bytes()));
        }
        for (const auto value : {0ull, 1ull, 0x8000000000000000ull, ~0ull}) {
            auto ctx = r.context(911);
            ctx.x[19] = value;
            ctx.x[20] = 1;
            FX_CHECK(r.run(prog, ctx, "delayed register compare"));
            auto changed = prog;
            changed[1] = add_imm(true, false, false, 20, 20, 1);   // RHS clobbered
            FX_CHECK(r.run(changed, ctx, "cannot delay across source write"));
            changed[1] = ldst_uimm(3, 1, 0, 16, 4);   // must preserve NZCV at the load
            FX_CHECK(r.run(changed, ctx, "cannot delay across guest access"));
        }
        // The loop header reads incoming flags. Exercise edge_cache before
        // the inverted Jcc and the materialization on the taken path.
        auto loop = r.context(912);
        loop.x[19] = 4;
        loop.x[20] = tst ? ~0ull : 0;
        FX_CHECK(r.run({csel(true, false, 6, 2, 0, 5, 7),
                        add_imm(true, true, false, 19, 19, 1), producer,
                        add_imm(true, false, false, 4, 4, 7), bcond(1, -4)},
                       loop, "delayed compare on flags-live backedge"));
    }
}

// TranslateOptions::abi_flags: NZCV is dead at BL/BLR and RET, so flags a
// compare left in EFLAGS are not converted into the context there; strict
// flags (and BR, which keeps them live) still convert them.
FX_TEST(core_abi_flags_not_materialized_at_calls_and_returns) {
    using namespace a64;
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    struct Case { const char* label; std::vector<std::uint32_t> words; bool live_with_abi; };
    const Case cases[] = {
        {"cmp; bl", {cmp, bl(64)}, false},
        {"cmp; blr", {cmp, blr(9)}, false},
        {"cmp; ret", {cmp, ret()}, false},
        {"cmp; br", {cmp, br(9)}, true},
        {"cmp; b.eq; bl", {cmp, bcond(0, 2), bl(64), ret()}, false},
    };
    core::set_p2_knobs_for_testing(0);   // BR keeps NZCV live by default (brdeadflags: core_br_flags_dead_knob)
    for (const auto& c : cases) {
        if (!materializes_flags(translate_words(c.words, false)))
            testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": strict flags not materialized");
        if (materializes_flags(translate_words(c.words, true)) != c.live_with_abi)
            testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": abi flags");
    }
    // TRANSMUTE_FX_CORE=abiflags: the same model without TranslateOptions::abi_flags.
    core::set_p2_knobs_for_testing(core::knob_abi_flags);
    for (const auto& c : cases)
        if (materializes_flags(translate_words(c.words, false)) != c.live_with_abi)
            testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": abiflags knob");
    core::set_p2_knobs_for_testing(~0u);
}

FX_TEST(core_constant_zero_register_move) {
    core::Plan plan;
    plan.insts.resize(2);
    auto& p = plan.insts[0];
    p.writes = 1u << 17;
    for (bool wide : {false, true}) {
        std::uint64_t value = ~0ull;
        FX_REQUIRE(core::decode(a64::logic_shift(wide, 1, 0, false, 31, 0, 31, 17), 0, p.inst));
        FX_REQUIRE(core::known_constant(plan, 1, 17, value));
        FX_CHECK_EQ(value, 0ull);
        FX_REQUIRE(core::decode(a64::logic_shift(wide, 1, 0, false, 10, 0, 31, 17), 0, p.inst));
        FX_CHECK(!core::known_constant(plan, 1, 17, value));
    }
}

FX_TEST(core_clz_index_walk) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    const std::vector<std::uint32_t> loop = {
        dp1(false, 4, 19, 17),                          // clz w17, w19
        add_shift(false, false, false, 0, 20, 0, 17, 20),
        add_ext(true, false, false, 20, 2, 2, 9, 0),
        ldst_uimm(2, 1, 32, 0, 0),                     // ldr w0, [x0, #128]
        logic_shift(false, 2, 0, false, 0, 0, 21, 21),
        add_imm(false, false, false, 20, 20, 1),
        dp2(false, 8, 17, 19, 19),                     // lsl w19, w19, w17
        bitfield(false, 2, 31, 30, 19, 19),             // lsl w19, w19, #1
        cbz(false, true, -8, 19), nop(),
    };
    auto from_zero = loop;
    from_zero.insert(from_zero.begin(), {movw(false, 2, 0, 0, 20), nop()});
    auto alternate_entry = from_zero;
    alternate_entry.insert(alternate_entry.begin(), cbz(false, true, 3, 19));
    for (auto mask : {0ull, 1ull, 0x80000000ull, 0xfeed1234ull, 0x55555555ull, ~0ull}) {
        auto ctx = r.context(77013);
        ctx.x[9] = r.data_base();
        ctx.x[19] = mask;
        ctx.x[20] = 0xabcdef0100000007ull;
        FX_CHECK(r.run(from_zero, ctx, "clz walk from zero"));
        FX_CHECK(r.run(alternate_entry, ctx, "clz walk bypassing zero initializer"));
        FX_CHECK(r.run(loop, ctx, "clz index walk"));
    }
    const auto& cpu = cpu_features();
    if (cpu.avx && cpu.gfni && cpu.bmi1 && cpu.bmi2 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
        FX_CHECK(contains(r.machine.regions.front(), {1, 2, 4, 8, 16, 32, 64, 128}));

    for (unsigned bit = 0; bit < 32; ++bit) {
        auto ctx = r.context(77020 + bit);
        ctx.x[9] = r.data_base();
        ctx.x[19] = 0xdeadbeef00000000ull | (1ull << bit);
        FX_REQUIRE(r.run(from_zero, ctx, "clz walk one hot"));
        // The first position wraps to zero in W20, then the low bit
        // (when distinct) must use the distance from that position.
        ctx.x[19] |= 1;
        ctx.x[20] = 0u - (31u - bit);
        FX_REQUIRE(r.run(loop, ctx, "clz walk wrapped start"));
    }

    auto fault = loop;
    fault.insert(fault.begin(), {movw(false, 2, 0, 0, 20), movw(false, 2, 1, 0xc000, 19)});
    check_fold_fault(fault, 4, "clz first load");
    check_fold_fault(fault, 4, "clz second load", true, 4092 - 128, 4096, 1);
    // The Windows compiler schedules the shifts and increment before LDR,
    // then reuses the CLZ destination for the word. The address stays live.
    const std::vector<std::uint32_t> early_shift = {
        movw(false, 2, 0, 0, 20), movw(false, 2, 1, 0xc000, 19),
        loop[0], loop[1], loop[6], loop[2], loop[5], loop[7],
        ldst_uimm(2, 1, 32, 0, 17), logic_shift(true, 2, 0, false, 21, 0, 17, 21),
        loop[8], nop(),
    };
    check_fold_fault(early_shift, 7, "clz scheduled second load", false, 4092 - 128, 4096, 1);
    auto from_offset = early_shift;
    from_offset[0] = movw(false, 2, 0, 7, 20);
    check_fold_fault(from_offset, 7, "clz scheduled nonzero origin", false, 4092 - 128 - 7 * 4, 4096, 1);
    // The address temporary can hold the current bit position while the
    // running index already points at the following bit.
    const auto position = add_shift(false, false, false, 0, 17, 0, 20, 0);
    const auto increment = add_imm(false, false, false, 20, 0, 1);
    const auto address = add_ext(true, false, false, 0, 2, 2, 9, 0);
    for (unsigned order = 0; order < 3; ++order) {
        std::vector<std::uint32_t> split = {fault[0], fault[1], loop[0], position};
        if (order == 0) split.insert(split.end(), {increment, address, loop[3], loop[4], loop[6], loop[7]});
        if (order == 1) split.insert(split.end(), {loop[6], increment, address, loop[7], loop[3], loop[4]});
        if (order == 2) split.insert(split.end(), {increment, address, loop[6], loop[7], loop[3], loop[4]});
        split.insert(split.end(), {loop[8], nop()});
        for (auto bits : {0u, 1u, 0x8021u, 0xffffu}) {
            split[1] = movw(false, 2, 0, bits, 19);
            auto ctx = r.context(77017);
            ctx.x[9] = r.data_base();
            FX_REQUIRE(r.run(split, ctx, "clz split position"));
        }
        if (cpu.avx && cpu.gfni && cpu.bmi1 && cpu.bmi2 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
            FX_CHECK(contains(r.machine.regions.front(), {1, 2, 4, 8, 16, 32, 64, 128}));
        split[1] = movw(false, 2, 1, 0x9801, 19);
        check_fold_fault(split, order == 0 ? 5 : 7, "clz split fourth load", order == 0, 4096 - 128 - 15 * 4, 4096, 3);
        split[0] = from_offset[0];
        check_fold_fault(split, order == 0 ? 5 : 7, "clz split from offset", order == 0, 4096 - 128 - 22 * 4, 4096, 3);
        // The position stays live here, distinct from the address.
        split[3] = add_shift(false, false, false, 0, 17, 0, 20, 1);
        split[order == 1 ? 5 : 4] = add_imm(false, false, false, 20, 1, 1);
        split[order == 1 ? 6 : 5] = add_ext(true, false, false, 1, 2, 2, 9, 0);
        auto ctx = r.context(77018);
        ctx.x[9] = r.data_base();
        FX_REQUIRE(r.run(split, ctx, "clz distinct position and address"));
    }
    // Bits at indices 0, 3, 4 and 15. The last access crosses the page.
    auto scheduled = early_shift;
    for (auto* words : {&fault, &scheduled}) {
        (*words)[1] = movw(false, 2, 1, 0x9801, 19);
        const bool late = words == &fault;
        check_fold_fault(*words, late ? 4 : 7, "clz sparse fourth load", late, 4096 - 128 - 15 * 4, 4096, 3);
        (*words)[1] = movw(false, 0, 0, 0, 19);  // movn w19, #0
        check_fold_fault(*words, late ? 4 : 7, "clz final bit fault", late, 4096 - 128 - 31 * 4, 4096, 31);
        for (auto bits : {0u, 1u, 0x8021u, 0xffffu}) {
            (*words)[1] = movw(false, 2, 0, bits, 19);
            auto ctx = r.context(77014);
            ctx.x[9] = r.data_base();
            FX_REQUIRE(r.run(*words, ctx, "clz walk through bit zero"));
        }
    }
    r.machine.options = saved;
}

FX_TEST(core_byte_compare_loop) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    const std::vector<std::uint32_t> loop = {
        ldst_imm9(0, 1, 1, 1, 9, 8), ldst_imm9(0, 1, 1, 1, 10, 7),
        add_shift(false, true, true, 0, 7, 0, 8, 31), bcond(1, 3),
        add_imm(true, true, true, 2, 2, 1), bcond(1, -5), nop(),
    };
    for (unsigned n : {1u, 15u, 16u, 17u, 32u, 39u}) {
        auto ctx = r.context(77015);
        ctx.x[9] = ctx.x[10] = r.data_base() + 3;
        ctx.x[2] = n;
        FX_REQUIRE(r.run(loop, ctx, "equal byte buffers"));
        ctx.x[10] += 1;
        FX_REQUIRE(r.run(loop, ctx, "overlapping byte buffers"));
    }
    if (cpu_features().sse41 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
        FX_CHECK(contains(r.machine.regions.front(), {0x0f, 0x74}));   // PCMPEQB
    for (unsigned at = 0; at <= 40; ++at) {
        auto ctx = r.context(77016);
        ctx.x[9] = r.data_base() + 3;
        ctx.x[10] = r.data_base() + 4113;
        ctx.x[2] = 40;
        ctx.x[12] = 0xab;
        std::vector<std::uint32_t> words;
        for (unsigned i = 0; i < 5; ++i)
            for (unsigned base : {9u, 10u}) words.push_back(ldst_uimm(3, 0, i, base, 31));
        words.push_back(ldst_uimm(0, 0, at, 10, 12));
        words.insert(words.end(), loop.begin(), loop.end());
        FX_REQUIRE(r.run(words, ctx, "first unequal byte"));
    }
    for (bool second : {false, true}) {
        auto fault = loop;
        if (second) std::swap(fault[0], fault[1]);
        fault.insert(fault.begin(), {add_imm(true, true, false, 10, 9, 256), movw(true, 2, 0, 48, 2)});
        for (unsigned before : {0u, 3u, 16u, 31u})
            check_fold_fault(fault, 1 + second, "byte comparison page fault", false, 4096 - before, 4096, before);
    }
    r.machine.options = saved;
}

FX_TEST(core_byte_scan_loop) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    const std::vector<std::uint32_t> loop = {
        ldst_reg(0, 1, 8, 3, false, 9, 7), add_imm(true, false, false, 8, 8, 1), cbz(false, true, -2, 7), nop(),
    };
    for (unsigned at = 0; at <= 48; ++at) {
        auto ctx = r.context(77017);
        ctx.x[9] = r.data_base() + 3;
        ctx.x[8] = 5;
        ctx.x[12] = 0xffffffffffffffffull;
        std::vector<std::uint32_t> words;
        for (unsigned i = 0; i < 7; ++i) words.push_back(ldst_uimm(3, 0, i, 9, 12));
        words.push_back(ldst_uimm(0, 0, 5 + at, 9, 31));
        words.insert(words.end(), loop.begin(), loop.end());
        FX_REQUIRE(r.run(words, ctx, "scan through first zero byte"));
    }
    if (cpu_features().sse41 && cpu_features().bmi1 && !core::codegen_knob_bits() && core::isel_on(core::isel_no_fold))
        FX_CHECK(contains(r.machine.regions.front(), {0x0f, 0x74}));
    auto fault = loop;
    fault.insert(fault.begin(), movw(true, 2, 0, 0, 8));
    for (unsigned before : {0u, 3u, 16u, 31u})
        check_fold_fault(fault, 0, "byte scan page fault", false, 4096 - before, 4096, before);
    r.machine.options = saved;
}

FX_TEST(core_byte_mask_after_join) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    r.machine.options.optimize = 1;
    for (unsigned first : {0u, 255u, 256u}) {
        std::vector<std::uint32_t> prog = {
            cbz(true, true, 3, 0), movw(false, 2, 0, first, 14), b(2),
            movw(true, 2, 0, 31, 14), add_imm(true, false, false, 9, 9, 8),
            logic_imm(false, 0, 0, 0, 7, 14, 14),
        };
        for (auto path : {0u, 1u}) {
            auto ctx = r.context(77018);
            ctx.x[0] = path;
            ctx.x[9] = r.data_base();
            FX_REQUIRE(r.run(prog, ctx, "byte mask at join"));
            if (!core::codegen_knob_bits() && !(core::codegen_layout_bits() & 16u) && core::isel_on(core::isel_no_zext))
                FX_CHECK_EQ(contains(r.machine.regions.front(), {0x0f, 0xb6}), first > 255);
            auto from_load = prog;
            from_load[3] = ldst_uimm(0, 1, 0, 9, 14);
            FX_REQUIRE(r.run(from_load, ctx, "byte load at join"));
            from_load[3] = ldst_uimm(1, 1, 0, 9, 14);
            FX_REQUIRE(r.run(from_load, ctx, "halfword load at byte mask"));
        }
    }
    r.machine.options = saved;
}

FX_TEST(core_unsigned_lower_edge_flags) {
    using namespace a64;
    auto& r = runner();
    for (bool wide : {false, true}) {
        for (unsigned cond : {2u, 3u}) {   // B.HS / B.LO
            const auto cmp = add_imm(wide, true, true, 31, 1, 2);
            const std::vector<std::uint32_t> prog = {
                cmp, bcond(cond, 3), adc(true, false, false, 4, 3, 9), b(2),
                csel(true, false, 6, 6, 0, 5, 7),
            };
            for (auto v : {0ull, 1ull, 2ull, 3ull, 1ull << 31, 1ull << 63, ~0ull}) {
                auto ctx = r.context(9210 + cond);
                ctx.x[1] = v;
                FX_CHECK(r.run(prog, ctx, "CMP immediate borrow"));
            }
            if (core::codegen_on(core::knob_no_raw_flags)) {
                const auto edge = translate_words({cmp, bcond(cond, 3), ret(), nop(), ret()}, false);
                FX_CHECK(contains(edge, with_disp32({0x66, 0x41, 0xc7, 0x87}, kNzcv, {0, 0x82})));
            }
        }
    }
}

FX_TEST(core_equal_edge_flags) {
    using namespace a64;
    auto& r = runner();
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);
    const auto tst = logic_imm(true, 3, 1, 0, 3, 1, 31);
    const auto adds = add_shift(true, false, true, 0, 2, 0, 1, 31);
    const auto clobber = logic_shift(true, 2, 0, false, 5, 0, 4, 3);
    for (unsigned cond : {0u, 1u}) {
        for (auto producer : {cmp, tst, adds}) {
            // Both paths clobber EFLAGS. At the join, consume V and C as
            // well as checking all four flags against the interpreter.
            const std::vector<std::uint32_t> prog = {
                producer, bcond(cond, 3), clobber, b(2), clobber,
                csel(true, false, 6, 6, 0, 5, 7), adc(true, false, false, 4, 3, 9),
            };
            for (auto v : {0ull, 1ull, 16ull, 1ull << 63, ~0ull}) {
                auto ctx = r.context(9100 + cond);
                ctx.x[1] = v;
                ctx.x[2] = v;
                FX_CHECK(r.run(prog, ctx, "equal edge flags"));
                ctx.x[2] = v + 1;
                FX_CHECK(r.run(prog, ctx, "unequal edge flags"));
            }
            const auto code = translate_words(prog, false);
            const auto store = with_disp32({0x49, 0xc7, 0x87}, kNzcv, {0, 0, 0, 0x60});
            FX_CHECK_EQ(contains(code, store), producer == cmp);
            const auto logic_store = with_disp32({0x49, 0xc7, 0x87}, kNzcv, {0, 0, 0, 0x40});
            FX_CHECK_EQ(contains(code, logic_store), producer == tst);
        }
    }
}

// ---- raw flags at region exits ------------------------------------------------------

// A direct exit with NZCV live stores the raw lahf/seto form (no conversion;
// TRANSMUTE_FX_CORE=norawflags converts), and an entry whose code reads NZCV
// first converts a raw form (cmp byte [nzcv + 1], 0); flags that only pass
// through the region to an exit stay raw. Behaviour: regions cut
// after one to three instructions pass the flags of a CMP through raw exits
// to the B.cond / CSEL reading them.
FX_TEST(core_raw_flags_at_exits) {
    using namespace a64;
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const std::vector<std::uint32_t> exit_words = {cmp, b(64)};        // b out of the code: a direct exit
    const std::vector<std::uint32_t> reader_words = {bcond(0, 2), nop(), nop()};
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_raw_flags)}) {
        core::set_p2_knobs_for_testing(knob);
        const auto exit = translate_words(exit_words, false);
        FX_CHECK_EQ(contains(exit, kRawStore), knob == 0);
        FX_CHECK_EQ(contains(exit, kImul), knob != 0);
        FX_CHECK_EQ(contains(translate_words(reader_words, false), kRawCheck), knob == 0);
        FX_CHECK(!contains(translate_words({cmp, bcond(0, 2), nop(), nop()}, false), kRawCheck));   // writes first
        // A clobber (EOR) between the CMP and a call that keeps NZCV live (exact
        // flags): only the raw form, as at the exit.
        const auto clobbered = translate_words({cmp, logic_shift(true, 2, 0, false, 5, 0, 4, 3), bl(64)}, false);
        FX_CHECK_EQ(contains(clobbered, kImul), knob != 0);
        // Flags that only pass through to the exit (a leaf like eor; ret): no check.
        FX_CHECK(!contains(translate_words({logic_shift(true, 2, 0, false, 1, 1, 0, 0), ret()}, false), kRawCheck));
    }
    auto& r = runner();
    const auto saved = r.machine.options;
    const std::vector<std::uint32_t> prog = {cmp,
                                             add_imm(true, false, false, 3, 10, 1),
                                             csel(true, false, 6, 0, 0, 5, 7),   // csel x7, x5, x6, eq
                                             bcond(11, 2),                        // b.lt
                                             add_imm(true, false, false, 8, 10, 2),
                                             adc(true, false, false, 4, 3, 9)};   // adc x9, x3, x4
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_raw_flags)}) {
        core::set_p2_knobs_for_testing(knob);
        for (unsigned len = 1; len <= 3; ++len) {
            r.machine.options.max_instructions = len;
            for (unsigned k = 0; k < 4; ++k) r.run(prog, r.context(7300 + k), "raw flags " + std::to_string(len));
        }
    }
    r.machine.options = saved;
    core::set_p2_knobs_for_testing(~0u);
}

// Exits into targets that write NZCV before reading it (target_flags_dead:
// such an exit's flags are dead even under exact flags, and the flags the
// target computes are what later code reads). Regions cut after one to three
// instructions turn the B and the BL into exits; the result must match the
// reference with and without TRANSMUTE_FX_CORE=nodeadtargets.
FX_TEST(core_dead_target_exits) {
    using namespace a64;
    const auto cmp12 = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const auto cmp34 = add_shift(true, true, true, 0, 4, 0, 3, 31);   // cmp x3, x4
    const auto csel = a64::csel(true, false, 6, 0, 0, 5, 7);          // csel x7, x5, x6, eq
    const std::vector<std::vector<std::uint32_t>> progs = {
        // cmp; b T; nop; T: cmp; csel
        {cmp12, b(2), nop(), cmp34, csel},
        // cmp; bl f; csel; b end; f: cmp; ret
        {cmp12, bl(3), csel, b(3), cmp34, ret()},
        // cmp; b.ne T; csel; T: cmp; csel (the fall-through reads, the target writes first)
        {cmp12, bcond(1, 2), csel, cmp34, csel},
    };
    auto& r = runner();
    const auto saved = r.machine.options;
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_dead_targets)}) {
        core::set_p2_knobs_for_testing(knob);
        for (std::size_t k = 0; k < progs.size(); ++k)
            for (unsigned len = 1; len <= 3; ++len) {
                r.machine.options.max_instructions = len;
                for (unsigned c = 0; c < 3; ++c)
                    r.run(progs[k], r.context(7400 + 16 * k + c), "dead target " + std::to_string(k) + " " + std::to_string(len));
            }
    }
    r.machine.options = saved;
    core::set_p2_knobs_for_testing(~0u);
}

// The scan behind core_dead_target_exits (target_flags_dead): a B or BL out
// of a region cut after two instructions, into image code that writes NZCV
// first, stores no flags, and the region lists the scanned target words in
// guest_ranges (a write there kills it). A target that reads first, or code
// that is not image code (the guest's JIT memory), keeps the raw store.
FX_TEST(core_dead_target_scan_codegen) {
    using namespace a64;
    const auto cmp12 = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const auto cmp34 = add_shift(true, true, true, 0, 4, 0, 3, 31);   // cmp x3, x4
    const auto csel = a64::csel(true, false, 6, 0, 0, 5, 7);          // csel x7, x5, x6, eq
    auto& r = runner();
    const auto translate = [&](const std::vector<std::uint32_t>& words, bool image) {
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, words.data(), words.size() * 4);
        BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
        code.image = image;
        TranslateOptions options;
        options.max_instructions = 2;
        return translate_region(r.program_base(), code, options);
    };
    const auto lists = [&](const TranslatedRegion& region, std::uint64_t begin, std::uint64_t end) {
        for (const auto& range : region.guest_ranges)
            if (range.first == begin && range.second == end) return true;
        return false;
    };
    const auto target = r.program_base() + 12;   // word 3
    const bool on = core::codegen_on(core::knob_no_dead_targets);
    for (const auto jump : {b(2), bl(2)}) {
        const auto dead = translate({cmp12, jump, nop(), cmp34, csel}, true);
        FX_CHECK_EQ(contains(dead, kRawStore), !on);
        FX_CHECK_EQ(lists(dead, target, target + 4), on);
        FX_CHECK(contains(translate({cmp12, jump, nop(), csel, cmp34}, true), kRawStore));     // reads first
        FX_CHECK(contains(translate({cmp12, jump, nop(), nop(), csel}, true), kRawStore));     // reads after a nop
        FX_CHECK(contains(translate({cmp12, jump, nop(), cmp34, csel}, false), kRawStore));    // not image code
    }
}

// ---- dirty cache across branches into single-predecessor blocks ------------------

// x1 and x2 are written (dirty in the register cache) before a CBZ/TBNZ whose
// successors each have it as their only predecessor; both successors fault.
// The values cross the branch unstored (dirty_crosses_branch), so the fault
// map must describe them, and resuming at the reported pc must finish like
// the reference. TRANSMUTE_FX_CORE=nobranchdirty stores them first.
FX_TEST(core_dirty_cache_crosses_branches_exact_at_faults) {
    using namespace a64;
    for (const bool taken : {false, true}) {
        for (const bool test_bit : {false, true}) {
            const std::vector<std::uint32_t> prog = {
                add_imm(true, false, false, 1, 1, 5),             // 0 add x1, x1, #5
                add_imm(true, false, false, 2, 1, 7),             // 1 add x2, x1, #7
                movw(true, 2, 0, taken ? 0 : 1, 3),               // 2 movz x3, #(0|1)
                test_bit ? tbz(false, 0, 3, 3) : cbz(true, false, 3, 3),   // 3 tbz x3, #0 / cbz x3 -> 6
                ldst_uimm(3, 1, 0, 9, 4),                         // 4 ldr x4, [x9] (faults)
                b(3),                                             // 5 b 8
                ldst_uimm(3, 1, 1, 9, 5),                         // 6 ldr x5, [x9, #8] (faults)
                add_imm(true, false, false, 6, 5, 1),             // 7 add x6, x5, #1
                add_imm(true, false, false, 7, 2, 3),             // 8 add x7, x2, #3
            };
            const std::string label = std::string(test_bit ? "tbz" : "cbz") + (taken ? " taken" : " not taken");
            check_fold_fault(prog, taken ? 5 : 3, label.c_str(), false);
            if (core::codegen_on(core::knob_no_branch_dirty))
                FX_CHECK((g_ff.in_host & 6u) == 6u);   // x1, x2 still in registers at the fault
        }
    }
}

// TRANSMUTE_FX_CORE=brdeadflags (opt-in): a BR to a register target (tail
// call, veneer, interpreter dispatch) is flag-dead under abi_flags; a BR
// whose block builds its target from an ADR/ADRP (a switch table, a computed
// goto) keeps NZCV live, and strict flags keep every BR live.
FX_TEST(core_br_flags_dead_knob) {
    using namespace a64;
    const auto cmp = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const std::vector<std::uint32_t> reg_target = {cmp, br(9)};
    const std::vector<std::uint32_t> computed_goto = {
        adr(false, 16, 10),                     // adr x10, table
        ldst_reg(3, 1, 11, 3, true, 10, 9),     // ldr x9, [x10, x11, lsl #3]
        cmp,
        br(9),
    };
    const std::vector<std::uint32_t> switch_table = {
        add_imm(false, true, true, 31, 14, 3),   // cmp w14, #3
        bcond(8, 6),                            // b.hi default
        adr(false, 20, 9),                      // adr x9, table
        ldst_reg(0, 1, 14, 2, false, 9, 8),     // ldrb w8, [x9, w14, uxtw]
        add_shift(true, false, false, 0, 8, 2, 9, 8),   // add x8, x9, x8, lsl #2
        br(8),
        ret(),                                  // default
        0x00000000u,                            // table
    };
    struct Case { const char* label; const std::vector<std::uint32_t>* words; bool dead_with_knob; };
    const Case cases[] = {
        {"register target", &reg_target, true},
        {"computed goto", &computed_goto, false},
        {"switch table", &switch_table, false},
    };
    for (const auto knob : {0u, static_cast<std::uint32_t>(core::knob_br_flags_dead)}) {
        core::set_p2_knobs_for_testing(knob);
        for (const auto& c : cases) {
            const bool dead = knob != 0 && c.dead_with_knob;
            if (!materializes_flags(translate_words(*c.words, false)))
                testing::report_failure(__FILE__, __LINE__, std::string(c.label) + ": strict flags not materialized");
            if (materializes_flags(translate_words(*c.words, true)) == dead)
                testing::report_failure(__FILE__, __LINE__, std::string(c.label) + (knob ? ": knob on" : ": knob off"));
        }
    }
    core::set_p2_knobs_for_testing(~0u);
}

// ---- pins written before they are observed ---------------------------------------

// x5 and x6 are hot in the loop (pinned) and written by MOVZ before anything
// reads them or may fault: the region entry does not load them
// (pins_dead_at_entry; TRANSMUTE_FX_CORE=nodeadpinloads loads every pin). The
// result matches the reference either way; without the loads the code is smaller.
FX_TEST(core_dead_pin_loads_skipped_at_entries) {
    using namespace a64;
    auto& r = runner();
    const std::vector<std::uint32_t> prog = {
        movw(true, 2, 0, 7, 5),                     // 0 movz x5, #7
        movw(true, 2, 0, 100, 6),                   // 1 movz x6, #100
        add_shift(true, false, false, 0, 5, 1, 5, 5),   // 2 L: add x5, x5, x5, lsl #1
        add_imm(true, false, false, 5, 5, 3),       // 3 add x5, x5, #3
        add_imm(true, true, true, 6, 6, 1),         // 4 subs x6, x6, #1
        bcond(1, -3),                               // 5 b.ne L
        add_imm(true, false, false, 7, 5, 1),       // 6 add x7, x5, #1
    };
    std::size_t sizes[2]{};
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_dead_pin_loads)}) {
        core::set_p2_knobs_for_testing(knob);
        sizes[knob ? 1 : 0] = translate_words(prog, true).code.size();
        for (unsigned k = 0; k < 4; ++k) r.run(prog, r.context(77000 + k), "dead pin loads " + std::to_string(knob));
    }
    core::set_p2_knobs_for_testing(~0u);
    if (std::getenv("TRANSMUTE_FX_CORE")) return;
    FX_CHECK(sizes[0] < sizes[1]);
}

// ---- flags kept in EFLAGS around a clobbering instruction --------------------------

// A flags producer, one or two instructions that must clobber EFLAGS but not
// read or write NZCV (EOR/ORR/AND without S, shifts, bitfields, REV, ...),
// then a reader (CSEL family, CCMP, ADC, B.cond): save_flags_around keeps
// the flags in host form across the clobber (lahf/seto ... add al/sahf).
// Differential against the reference, NZCV included, with and without it.
FX_TEST(core_flags_saved_around_clobbers) {
    using namespace a64;
    auto& r = runner();
    Rng rng(0x5a7ef1a9);
    InstGen g(rng);
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_flag_save)}) {
        core::set_p2_knobs_for_testing(knob);
        int failures = 0;
        for (unsigned i = 0; i < 400 && failures < 6; ++i) {
            std::vector<std::uint32_t> w;
            switch (rng.below(3)) {   // producer
            case 0: w.push_back(add_shift(rng.chance(60), rng.chance(50), true, rng.below(3), g.src(), rng.below(8), g.src(), g.dest())); break;
            case 1: w.push_back(add_imm(rng.chance(60), rng.chance(50), true, g.dest(), g.src_sp(), rng.below(4096))); break;
            default: w.push_back(logic_shift(rng.chance(60), 3, rng.below(4), false, g.src(), rng.below(8), g.src(), g.dest())); break;
            }
            for (unsigned k = 0, n = 1 + rng.below(2); k < n; ++k) {
                switch (rng.below(5)) {   // clobbers without touching NZCV
                case 0: w.push_back(logic_shift(rng.chance(60), rng.below(3), rng.below(4), rng.chance(30), g.src(), rng.below(16), g.src(), g.dest())); break;
                case 1: { auto x = g.logic_imm(); if (((x >> 29) & 3) == 3) x &= ~(1u << 29); w.push_back(x); break; }   // not ANDS
                case 2: w.push_back(g.bitfield()); break;
                case 3: w.push_back(g.dp1()); break;
                default: w.push_back(g.dp2()); break;
                }
            }
            switch (rng.below(4)) {   // reader
            case 0: w.push_back(g.csel()); break;
            case 1: w.push_back(g.ccmp()); break;
            case 2: w.push_back(g.adc()); break;
            default:
                w.push_back(bcond(rng.below(14), 2));
                w.push_back(add_imm(true, false, false, 3, 3, 1));
                break;
            }
            const auto ctx = r.context(0x4242 + i);
            if (!r.run(w, ctx, "flags saved " + std::to_string(knob) + hex_words(w))) ++failures;
        }
    }
    // subs; eor; csel; ret: the flags stay in EFLAGS (no conversion to ctx->nzcv) unless noflagsave.
    const std::vector<std::uint32_t> fixed = {
        add_shift(true, true, true, 1, 10, 1, 15, 15),        // subs x15, x15, x10, lsr #1
        logic_shift(true, 2, 0, false, 11, 0, 16, 17),        // eor x17, x16, x11
        csel(true, false, 16, 6, 0, 17, 17),                  // csel x17, x17, x16, vs
        ret(),
    };
    core::set_p2_knobs_for_testing(0);
    FX_CHECK(!materializes_flags(translate_words(fixed, true)));
    core::set_p2_knobs_for_testing(core::knob_no_flag_save);
    FX_CHECK(materializes_flags(translate_words(fixed, true)));
    core::set_p2_knobs_for_testing(~0u);
}

// ---- CCMP fused with its only reader -----------------------------------------------

// CMP/CMN; CCMP/CCMN (any condition and immediate NZCV); up to two fillers (a
// flag-free ADD, or an EOR that clobbers EFLAGS: the answer is parked); B.cond
// or a CSEL-family reader; then, half of the time, a compare that makes NZCV dead after the
// reader (the fusion's condition). Differential against the reference with
// and without the fusion; the fused form is branchless (smaller code).
FX_TEST(core_ccmp_fused_with_reader) {
    using namespace a64;
    auto& r = runner();
    Rng rng(0xcc3f05e);
    InstGen g(rng);
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_ccmp_fusion)}) {
        core::set_p2_knobs_for_testing(knob);
        int failures = 0;
        for (unsigned i = 0; i < 600 && failures < 6; ++i) {
            std::vector<std::uint32_t> w;
            const bool sf = rng.chance(60);
            if (rng.chance(70)) w.push_back(add_shift(sf, true, true, 0, g.src(), 0, g.src(), 31));   // cmp
            else w.push_back(add_imm(sf, rng.chance(50), true, 31, g.src_sp(), rng.below(16)));       // cmp/cmn #imm
            w.push_back(g.ccmp());
            for (unsigned k = 0, n = rng.below(3); k < n; ++k) {   // fillers: flag-free ADD, or EOR (parks the answer)
                if (rng.chance(50)) w.push_back(add_imm(true, false, false, g.dest(), g.src_sp(), rng.below(64)));
                else w.push_back(logic_shift(true, 2, 0, false, g.src(), 0, g.src(), g.dest()));
            }
            if (rng.chance(50)) {
                w.push_back(g.csel());
            } else {
                w.push_back(bcond(rng.below(14), 2));
                w.push_back(add_imm(true, false, false, 3, 3, 1));
            }
            if (rng.chance(50)) w.push_back(add_shift(true, true, true, 0, 2, 0, 1, 31));   // cmp x1, x2: NZCV dead before
            const auto ctx = r.context(0x7777 + i);
            if (!r.run(w, ctx, "ccmp fusion " + std::to_string(knob) + hex_words(w))) ++failures;
        }
    }
    const std::vector<std::uint32_t> fixed = {
        add_imm(true, false, true, 31, 16, 1),                // cmn x16, #1
        ccmp(false, true, true, 2, 4, 12, 1),                 // ccmp w1, #2, #4, gt
        add_imm(true, false, false, 16, 17, 11),              // add x16, x17, #11 (between, flag-free)
        csel(true, false, 16, 1, 0, 17, 16),                  // csel x16, x17, x16, ne
        add_shift(true, true, true, 0, 8, 0, 0, 31),          // cmp x0, x8
        ret(),
    };
    core::set_p2_knobs_for_testing(0);
    const auto fused = translate_words(fixed, true).code.size();
    core::set_p2_knobs_for_testing(core::knob_no_ccmp_fusion);
    const auto branchy = translate_words(fixed, true).code.size();
    core::set_p2_knobs_for_testing(~0u);
    FX_CHECK(fused < branchy);
}

// ---- GPR results reuse the destination's cached host ------------------------------

// Random straight-line and diamond code (data processing, loads, compares and
// branches): differential with and without reusable_gpr, and with the
// opt-in mergedirty (dirty values into merge points). A max(x8, 3)
// diamond keeps x8 in one host on both arms, so the merge needs no reload.
FX_TEST(core_gpr_dest_reuse) {
    using namespace a64;
    auto& r = runner();
    Rng rng(0x6e05e);
    InstGen g(rng);
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_gpr_reuse), static_cast<unsigned>(core::knob_no_merge_dirty),
                                static_cast<unsigned>(core::knob_no_merge_dirty | core::knob_no_gpr_reuse)}) {
        core::set_p2_knobs_for_testing(knob);
        int failures = 0;
        for (unsigned i = 0; i < 300 && failures < 6; ++i) {
            std::vector<std::uint32_t> w;
            for (unsigned k = 0, n = 3 + rng.below(6); k < n; ++k) {
                switch (rng.below(7)) {
                case 0: w.push_back(g.add_sub_imm()); break;
                case 1: w.push_back(g.logic_shift()); break;
                case 2: w.push_back(g.move_wide()); break;
                case 3: w.push_back(g.csel()); break;
                case 4: w.push_back(g.bitfield()); break;
                case 5: w.push_back(g.load_store()); break;
                default:
                    w.push_back(add_shift(true, true, true, 0, g.src(), 0, g.src(), 31));   // cmp
                    w.push_back(bcond(rng.below(14), 2));
                    w.push_back(g.add_sub_imm());
                    break;
                }
            }
            const auto ctx = r.context(0x9191 + i);
            if (!r.run(w, ctx, "gpr reuse " + std::to_string(knob) + hex_words(w))) ++failures;
        }
    }
    const std::vector<std::uint32_t> diamond = {
        add_imm(true, true, true, 31, 8, 3),        // cmp x8, #3
        bcond(10, 2),                               // b.ge L
        movw(true, 2, 0, 3, 8),                     // mov x8, #3
        add_imm(true, false, false, 8, 8, 1),       // L: add x8, x8, #1
        add_imm(true, false, false, 9, 8, 2),       // add x9, x8, #2
        ret(),
    };
    core::set_p2_knobs_for_testing(0);
    const auto reuse = translate_words(diamond, true).code.size();
    core::set_p2_knobs_for_testing(core::knob_no_gpr_reuse);
    const auto fresh = translate_words(diamond, true).code.size();
    core::set_p2_knobs_for_testing(~0u);
    FX_CHECK(reuse <= fresh);
}

// ---- BR/BLR targets already in rcx --------------------------------------------------

// The target of BR/BLR computed into rcx by the register cache (add x9, x10,
// #4) is used in place: no reload of x9 from its context slot after the exit's
// stores (take_value). Behaviour: core_calls_returns_rsb.
FX_TEST(core_indirect_target_not_reloaded) {
    using namespace a64;
    // mov rcx, qword ptr [r15 + x_disp(9)] (disp8 -56): 49 8b 4f c8
    static constexpr std::uint8_t kReload[] = {0x49, 0x8b, 0x4f, 0xc8};
    for (const auto branch : {br(9), blr(9)}) {
        // x1-x4 take r8-r11 (dirty), so x9 lands in rcx, the indirect jump's register.
        const std::vector<std::uint32_t> words = {add_imm(true, false, false, 1, 10, 1), add_imm(true, false, false, 2, 10, 2),
                                                  add_imm(true, false, false, 3, 10, 3), add_imm(true, false, false, 4, 10, 5),
                                                  add_imm(true, false, false, 9, 10, 4), branch};
        const auto region = translate_words(words, true);
        FX_CHECK(std::search(region.code.begin(), region.code.end(), std::begin(kReload), std::end(kReload)) == region.code.end());
    }
    // A target that is a tier-2 copy alias (ldr x2, [x21, x4, lsl #3]; mov x17,
    // x2; br x17: V8's dispatch keeps the handler address in two registers)
    // with no register spare: promoted to its host's entry, not stored and
    // reloaded (galias_promote; fx perf lead's jitless profile). x3-x7 fill
    // the other cache registers.
    // mov rcx, qword ptr [r15 + x_disp(17)] (disp8 8): 49 8b 4f 08
    static constexpr std::uint8_t kReload17[] = {0x49, 0x8b, 0x4f, 0x08};
    core::PlanOverrides o = core::default_plan_overrides();
    o.t2_no_alloc = true;   // x17 a cache entry, not a tier-2 pin
    core::set_overrides_for_testing(&o);
    for (const auto branch : {br(17), blr(17), ret(17)}) {
        const std::vector<std::uint32_t> words = {movw(true, 2, 0, 1, 3), movw(true, 2, 0, 2, 4), movw(true, 2, 0, 3, 5),
                                                  movw(true, 2, 0, 4, 6), movw(true, 2, 0, 5, 7), ldst_reg(3, 1, 4, 3, true, 21, 2),
                                                  logic_shift(true, 1, 0, false, 2, 0, 31, 17), branch};
        for (const unsigned knob : {static_cast<unsigned>(core::knob_no_alias_target), 0u}) {
            core::set_p2_knobs_for_testing(knob);
            const auto region = translate_words(words, true);
            const bool reloads = std::search(region.code.begin(), region.code.end(), std::begin(kReload17), std::end(kReload17)) !=
                                 region.code.end();
            FX_CHECK_EQ(reloads, knob != 0);
        }
    }
    // Behaviour: adr x2, T; mov x17, x2; x3-x7; br/blr x17; T: add x8, x17, #1.
    auto& r = runner();
    for (const auto branch : {br(17), blr(17)}) {
        const std::vector<std::uint32_t> prog = {adr(false, 32, 2), logic_shift(true, 1, 0, false, 2, 0, 31, 17), movw(true, 2, 0, 1, 3),
                                                 movw(true, 2, 0, 2, 4), movw(true, 2, 0, 3, 5), movw(true, 2, 0, 4, 6),
                                                 movw(true, 2, 0, 5, 7), branch, add_imm(true, false, false, 8, 17, 1)};
        for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_alias_target)}) {
            core::set_p2_knobs_for_testing(knob);
            for (unsigned k = 0; k < 3; ++k) r.run(prog, r.context(7100 + k), "alias target " + std::to_string(knob));
        }
    }
    core::set_p2_knobs_for_testing(~0u);
    core::set_overrides_for_testing(nullptr);
}

// Regression (round-4 deep fuzz, seed 40027669 variant 0): a CCMP fused with a
// later reader across an EXTR and an SMULH. park_bool held the scratch it
// parked the answer with; when that was rax or rdx, SMULH's take() threw
// "register in use". Translation must succeed and match the reference, with
// and without the fusion.
FX_TEST(core_ccmp_fusion_parks_without_holding_a_register) {
    auto& r = runner();
    const std::vector<std::uint32_t> prog = {
        0x139d339bu, 0xba5bab6du, 0x94000007u, 0xf10007ffu, 0x8b8e349au, 0x38c407ebu, 0xd3407ec6u, 0xfa4c9221u, 0x1400000au,
        0x31001c82u, 0xb81f263au, 0xb10472ffu, 0xfa59a0eeu, 0x93c389c0u, 0x9b4e7d34u, 0x9ba25560u, 0xda8305c0u, 0xd65f03c0u,
    };
    for (const unsigned knob : {0u, static_cast<unsigned>(core::knob_no_ccmp_fusion)}) {
        core::set_p2_knobs_for_testing(knob);
        for (const bool abi : {false, true}) (void)translate_words(prog, abi);
        for (unsigned k = 0; k < 4; ++k) r.run(prog, r.context(40027669u + k), "ccmp fusion park " + std::to_string(knob));
    }
    core::set_p2_knobs_for_testing(~0u);
}

// Wave D: in-place RMW ALU reuse (ORR x6, x28, x6), BFI zero32 mask skip,
// in-place RBIT+CLZ pair, and ALU->CBZ/CBNZ zero-flag forwarding.
FX_TEST(core_wave_d_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. In-place RMW ORR x6, x28, x6 & ADD x4/x5, x28, #imm + ORR -> CBZ/CBNZ ZF reuse.
    const std::vector<std::uint32_t> rmw_and_zf = {
        add_imm(true, false, false, 4, 28, 0x2d),            // add x4, x28, #0x2d
        add_imm(true, false, false, 5, 28, 0x11),            // add x5, x28, #0x11
        add_imm(true, false, false, 6, 4, 0x4),              // add x6, x4, #4
        logic_shift(true, 1, 0, false, 6, 0, 28, 6),         // orr x6, x28, x6 (in-place RMW!)
        logic_shift(false, 1, 0, false, 7, 0, 8, 7),         // orr w7, w8, w7 -> sets ZF
        cbz(false, false, 2, 7),                             // cbz w7, +2 (reuses ZF)
        add_imm(true, false, false, 9, 6, 1),                // add x9, x6, #1
        logic_imm(false, 0, 0, 0, 3, 7, 7),                  // and w7, w7, #0xf -> sets ZF
        cbz(false, true, 2, 7),                              // cbnz w7, +2 (reuses ZF)
        add_imm(true, false, false, 10, 5, 3),               // add x10, x5, #3
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xd100 + k);
        if (k % 2 == 0) ctx.x[7] = ctx.x[8] = 0;
        else if (k % 4 == 1) { ctx.x[7] = 0x10; ctx.x[8] = 0; }
        r.run(rmw_and_zf, ctx, "wave d rmw/zf " + std::to_string(k));
    }

    // 2. BFI X9, X8, #32, #32 after W-register write (ext_zero32 skips `and x9, 0xffffffff`).
    // BFI X9, X8, #32, #32: sf=1, opc=01, N=1, immr=32, imms=31 -> 0xb3607d09
    const std::vector<std::uint32_t> bfi_z32 = {
        add_imm(false, false, false, 9, 10, 5),              // add w9, w10, #5 (ext_zero32!)
        0xb3607d09u,                                         // bfi x9, x8, #32, #32
        ret(),
    };
    for (unsigned k = 0; k < 4; ++k) r.run(bfi_z32, r.context(0xd200 + k), "wave d bfi z32 " + std::to_string(k));

    // 3. In-place RBIT X11, X11; CLZ X0, X11 followed by a faulting store (RBIT cannot be elided,
    //    but TZCNT breaks the dependency chain while leaving X11 bit-reversed!).
    // RBIT X11, X11: 0xdac0016b; CLZ X0, X11: 0xdac01160; STR X0, [SP]: 0xf90003e0
    const std::vector<std::uint32_t> rbit_inplace = {
        0xdac0016bu,                                         // rbit x11, x11
        0xdac01160u,                                         // clz  x0, x11
        0xf90003e0u,                                         // str  x0, [sp]
        ret(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xd300 + k);
        if (k == 0) ctx.x[11] = 0;
        else if (k == 1) ctx.x[11] = 1ull << 63;
        else if (k == 2) ctx.x[11] = 1ull << 31;
        r.run(rbit_inplace, ctx, "wave d rbit+clz inplace " + std::to_string(k));
    }
}

// Wave E: direct MUL (pinned/unpinned/in-place/commutative), SBFX SmiUntag
// (movsxd+sar), shift->CBZ/CBNZ ZF forwarding, and single-reader boolean flag
// parking across long ALU chains (ANDS -> 10 ALU ops -> B.EQ / CSEL).
FX_TEST(core_wave_e_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. Direct MUL (32-bit & 64-bit, in-place rn/rm, fresh dst, square x*x)
    //    + SBFX Xd, Xn, #1, #31 (SmiUntag) + LSL/LSR -> CBZ/CBNZ.
    // MUL Wd, Wn, Wm = MADD Wd, Wn, Wm, WZR: 0x1b007c00 | (rm<<16) | (rn<<5) | rd
    // MUL Xd, Xn, Xm = MADD Xd, Xn, Xm, XZR: 0x9b007c00 | (rm<<16) | (rn<<5) | rd
    const auto mul32 = [](unsigned rd, unsigned rn, unsigned rm) { return 0x1b007c00u | (rm << 16) | (rn << 5) | rd; };
    const auto mul64 = [](unsigned rd, unsigned rn, unsigned rm) { return 0x9b007c00u | (rm << 16) | (rn << 5) | rd; };
    const std::vector<std::uint32_t> mul_sbfx_zf = {
        mul32(19, 19, 20),                                   // mul w19, w19, w20 (pinned in-place rn)
        mul32(20, 19, 20),                                   // mul w20, w19, w20 (pinned in-place rm)
        mul32(21, 19, 20),                                   // mul w21, w19, w20 (pinned fresh dst)
        mul32(8, 8, 9),                                      // mul w8, w8, w9 (unpinned in-place rn)
        mul32(9, 8, 9),                                      // mul w9, w8, w9 (unpinned in-place rm)
        mul32(10, 8, 9),                                     // mul w10, w8, w9 (unpinned fresh dst)
        mul64(11, 11, 11),                                   // mul x11, x11, x11 (square)
        bitfield(true, 0, 1, 31, 10, 12),                    // sbfx x12, x10, #1, #31 (SmiUntag -> movsxd + sar)
        cbz(true, false, 2, 12),                             // cbz x12, +2 (reuses sar ZF)
        add_imm(true, false, false, 13, 12, 7),              // add x13, x12, #7
        bitfield(false, 2, 31, 30, 8, 8),                    // lsl w8, w8, #1 (sets ZF)
        cbz(false, true, 2, 8),                              // cbnz w8, +2 (reuses shl ZF)
        add_imm(false, false, false, 14, 9, 3),              // add w14, w9, #3
        bitfield(false, 2, 1, 31, 9, 9),                     // lsr w9, w9, #1 (sets ZF)
        cbz(false, false, 2, 9),                             // cbz w9, +2 (reuses shr ZF)
        add_imm(false, false, false, 15, 10, 5),             // add w15, w10, #5
        nop(),
    };
    for (unsigned k = 0; k < 10; ++k) {
        auto ctx = r.context(0xe100 + k);
        if (k == 0) { ctx.x[8] = 0x80000000u; ctx.x[9] = 1; ctx.x[10] = 0; }
        else if (k == 1) { ctx.x[8] = 0xffffffffu; ctx.x[9] = 0x80000001u; }
        r.run(mul_sbfx_zf, ctx, "wave e mul/sbfx/zf " + std::to_string(k));
    }

    // 2. Single-reader boolean flag parking across 8 clobbering ALU ops (Sobol pattern).
    // ANDS W11, W11, W8 -> 8 EOR/MUL/ADD ops -> B.EQ (NZCV dead after B.EQ).
    const std::vector<std::uint32_t> long_flag_park = {
        logic_shift(false, 3, 0, false, 8, 0, 11, 11),       // ands w11, w11, w8
        mul32(12, 12, 13),                                   // clobbers EFLAGS -> triggers park_single_reader_bool
        logic_shift(false, 2, 0, false, 12, 0, 14, 14),      // eor w14, w14, w12
        add_imm(false, false, false, 14, 14, 0x123),         // add w14, w14, #0x123
        mul32(14, 14, 15),                                   // mul w14, w14, w15
        logic_shift(false, 2, 0, false, 14, 0, 15, 15),      // eor w15, w15, w14
        bitfield(false, 2, 16, 31, 15, 15),                  // lsr w15, w15, #16
        bcond(0, 2),                                         // b.eq +2 (consumes parked bool)
        add_imm(false, false, false, 0, 14, 1),              // add w0, w14, #1
        add_imm(true, true, true, 31, 0, 0),                 // cmp x0, #0 (kills NZCV)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xe200 + k);
        if (k % 2 == 0) { ctx.x[8] = 0; ctx.x[11] = 0x55; }
        else { ctx.x[8] = 0xff; ctx.x[11] = 0x55; }
        r.run(long_flag_park, ctx, "wave e flag park " + std::to_string(k));
    }
}

// Wave F: indexed-register offset folding (ADD+LDR [base, idx] and
// UBFIZ/LSL+ADD+LDR [base, idx]), ORR/AND/EOR -> TST Xd, Xd flag forwarding,
// and dead-temp LDR literal + CMP fusion.
FX_TEST(core_wave_f_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. FixedArray-style indexed offset folding:
    //    - ADD x11, x11, #7; LDR w11, [x16, x11] (2-insn self-load)
    //    - UBFIZ x11, x10, #2, #32; ADD x11, x11, #7; LDR w11, [x16, x11] (3-insn self-load)
    //    - LSL x12, x13, #3; ADD x12, x12, #8; LDR x14, [x16, x12]; MOV x12, #1 (3-insn dead-after)
    //    - UBFIZ x15, x10, #2, #32; ADD x15, x15, #4; STR w8, [x17, x15]; MOV x15, #2 (3-insn store dead-after)
    const std::vector<std::uint32_t> indexed_folds = {
        add_imm(true, false, false, 11, 11, 7),              // add x11, x11, #7
        ldst_reg(2, 1, 11, 3, false, 16, 11),                // ldr w11, [x16, x11]
        bitfield(true, 2, 62, 31, 10, 11),                   // ubfiz x11, x10, #2, #32 (garbage upper 32 of x10!)
        add_imm(true, false, false, 11, 11, 7),              // add x11, x11, #7
        ldst_reg(2, 1, 11, 3, false, 16, 11),                // ldr w11, [x16, x11]
        add_imm(false, false, false, 10, 10, 1),             // add w10, w10, #1 (ext_zero32!)
        bitfield(true, 2, 62, 31, 10, 12),                   // ubfiz x12, x10, #2, #32
        add_imm(true, false, false, 12, 12, 7),              // add x12, x12, #7
        ldst_reg(2, 1, 12, 3, false, 16, 12),                // ldr w12, [x16, x12]
        bitfield(true, 2, 61, 60, 13, 14),                   // lsl x14, x13, #3
        add_imm(true, false, false, 14, 14, 8),              // add x14, x14, #8
        ldst_reg(3, 1, 14, 3, false, 16, 15),                // ldr x15, [x16, x14]
        movw(true, 2, 0, 1, 14),                             // mov x14, #1 (kills x14)
        bitfield(true, 2, 62, 31, 10, 14),                   // ubfiz x14, x10, #2, #32
        add_imm(true, false, false, 14, 14, 4),              // add x14, x14, #4
        ldst_reg(2, 0, 14, 3, false, 17, 8),                 // str w8, [x17, x14]
        movw(true, 2, 0, 2, 14),                             // mov x14, #2 (kills x14)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xf100 + k);
        ctx.x[11] = (k * 4u) & 63u;
        ctx.x[10] = (0xdeadbeefULL << 32) | ((k * 3u) & 31u);   // non-zero upper 32 bits!
        ctx.x[13] = k & 15u;
        r.run(indexed_folds, ctx, "wave f indexed fold " + std::to_string(k));
    }

    // 2. ORR/AND/EOR -> TST Xd, Xd exact NZCV forwarding (N, Z, C=0, V=0).
    const std::vector<std::uint32_t> logic_tst = {
        logic_shift(false, 1, 0, false, 9, 0, 8, 8),         // orr w8, w8, w9
        logic_shift(false, 3, 0, false, 8, 0, 8, 31),        // tst w8, w8 (elided!)
        csel(false, false, 10, 0, 0, 11, 0),                 // csel w0, w11, w10, eq
        csel(false, false, 10, 4, 0, 11, 1),                 // csel w1, w11, w10, mi (tests N!)
        logic_imm(true, 0, 1, 0, 3, 12, 12),                 // and x12, x12, #0xf
        logic_shift(true, 3, 0, false, 12, 0, 12, 31),       // tst x12, x12 (elided!)
        bcond(0, 2),                                         // b.eq +2
        add_imm(true, false, false, 2, 2, 9),                // add x2, x2, #9
        logic_shift(true, 2, 0, false, 13, 0, 14, 14),       // eor x14, x14, x13
        logic_shift(true, 3, 0, false, 14, 0, 14, 31),       // tst x14, x14 (elided!)
        csel(true, false, 10, 4, 0, 11, 3),                  // csel x3, x11, x10, mi
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0xf200 + k);
        if (k == 0) { ctx.x[8] = ctx.x[9] = 0; ctx.x[12] = 0; ctx.x[13] = ctx.x[14] = 0; }
        else if (k == 1) { ctx.x[8] = 0x80000000u; ctx.x[9] = 0; ctx.x[13] = 1ull << 63; ctx.x[14] = 0; }
        else if (k == 2) { ctx.x[8] = 0x7fffffffu; ctx.x[9] = 0; ctx.x[12] = 0x10; }
        r.run(logic_tst, ctx, "wave f logic->tst " + std::to_string(k));
    }

    // 3. LDR Wt/Xt, =literal; CMP Wn/Xn, Wt/Xt fusion when Wt/Xt is dead after CMP.
    const std::vector<std::uint32_t> lit_cmp = {
        ldr_literal(0, -10, 16),                             // ldr w16, [pc - 40]
        add_shift(false, true, true, 0, 16, 0, 8, 31),       // cmp w8, w16 (fused!)
        movw(false, 2, 0, 0x42, 16),                         // mov w16, #0x42 (kills w16)
        csel(false, false, 10, 0, 0, 11, 0),                 // csel w0, w11, w10, eq
        ldr_literal(1, -20, 17),                             // ldr x17, [pc - 80]
        add_shift(true, true, true, 0, 17, 0, 9, 31),        // cmp x9, x17 (fused!)
        movw(true, 2, 0, 0x99, 17),                          // mov x17, #0x99 (kills x17)
        csel(true, false, 10, 11, 0, 11, 1),                 // csel x1, x11, x10, lt
        nop(),
    };
    const auto* pool32 = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base() - 40));
    const auto* pool64 = reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(r.program_base() + 16 - 80));
    for (unsigned k = 0; k < 6; ++k) {
        auto ctx = r.context(0xf300 + k);
        if (k == 0) { ctx.x[8] = *pool32; ctx.x[9] = *pool64; }
        else if (k == 1) { ctx.x[8] = *pool32 - 1; ctx.x[9] = *pool64 + 1; }
        r.run(lit_cmp, ctx, "wave f ldr+cmp " + std::to_string(k));
    }
}

// Wave H: CSET/CSETM -> CBZ/CBNZ direct flag branch, generalized masked 2/3-insn
// UBFIZ+[ADD/SUB]+LDR/STR folding, commutative shifted logic, TBZ/CBZ gpr_read_soon
// cache load, SUBS/ADDS -> CBZ/CBNZ preserving live flags, and Tier-1 dead-store
// elimination + GPR copy aliases on complete lazy regions.
FX_TEST(core_wave_h_peepholes) {
    using namespace a64;
    auto& r = runner();

    // 1. CSET / CSETM -> CBZ / CBNZ (32-bit, 64-bit, cross-width, live NZCV after branch).
    // CSINC Wd, WZR, WZR, inv_cond = CSET Wd, cond; CSINV = CSETM.
    const std::vector<std::uint32_t> cset_cbz = {
        add_imm(false, true, true, 31, 8, 2),                // cmp w8, #2
        csel(false, false, 31, 1, 1, 31, 11),                // cset w11, eq (csinc w11, wzr, wzr, ne)
        cbz(false, true, 2, 11),                             // cbnz w11, +2 (branches on eq; NZCV stays live!)
        add_imm(false, false, false, 0, 0, 1),               // add w0, w0, #1
        csel(false, false, 10, 0, 0, 9, 1),                  // csel w1, w9, w10, eq (reads preserved NZCV!)
        add_shift(true, true, true, 0, 13, 0, 12, 31),       // cmp x12, x13
        csel(true, true, 31, 11, 0, 31, 14),                 // csetm x14, ge (csinv x14, xzr, xzr, lt)
        cbz(false, false, 2, 14),                            // cbz w14, +2 (cross-width 64->32!)
        add_imm(true, false, false, 2, 2, 5),                // add x2, x2, #5
        csel(true, false, 10, 10, 0, 9, 3),                  // csel x3, x9, x10, ge (reads preserved NZCV!)
        nop(),
    };
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x10100 + k);
        ctx.x[8] = k % 3;
        ctx.x[12] = static_cast<std::uint64_t>(static_cast<std::int64_t>(k) - 6);
        ctx.x[13] = 0;
        r.run(cset_cbz, ctx, "wave h cset->cbz " + std::to_string(k));
    }

    // 2. Generalized 3-insn masked UBFIZ + ADD/SUB + LDR/STR & 2-insn UBFIZ/LSL + LDR/STR,
    //    including LoadIC self-load (rn == rd), len=8/16 (movzx) and len=11 (and), plus live flags!
    const std::vector<std::uint32_t> ubfiz_folds = {
        bitfield(true, 2, 62, 10, 10, 10),                   // ubfiz x10, x10, #2, #11 (self-load!)
        add_imm(true, true, false, 10, 10, 1),               // sub x10, x10, #1
        ldst_reg(2, 1, 10, 3, false, 16, 10),                // ldr w10, [x16, x10]
        bitfield(true, 2, 62, 7, 11, 12),                    // ubfiz x12, x11, #2, #8 (movzx!)
        add_imm(true, false, false, 12, 12, 4),              // add x12, x12, #4
        ldst_reg(2, 1, 12, 3, false, 16, 12),                // ldr w12, [x16, x12]
        add_imm(true, true, true, 31, 8, 5),                 // cmp x8, #5 (flags live across fold!)
        bitfield(true, 2, 62, 10, 11, 13),                   // ubfiz x13, x11, #2, #11 (must NOT clobber flags!)
        add_imm(true, false, false, 13, 13, 4),              // add x13, x13, #4
        ldst_reg(2, 1, 13, 3, false, 16, 13),                // ldr w13, [x16, x13]
        csel(true, false, 10, 0, 0, 12, 0),                  // csel x0, x12, x10, eq (checks flags intact!)
        bitfield(true, 2, 63, 7, 11, 14),                    // ubfiz x14, x11, #1, #8 (2-insn movzx!)
        ldst_reg(1, 1, 14, 3, false, 16, 14),                // ldrh w14, [x16, x14]
        bitfield(true, 2, 61, 60, 15, 1),                    // lsl x1, x15, #3 (2-insn LSL!)
        ldst_reg(3, 1, 1, 3, false, 16, 1),                  // ldr x1, [x16, x1]
        bitfield(true, 2, 62, 15, 11, 2),                    // ubfiz x2, x11, #2, #16 (movzx 16!)
        add_imm(true, false, false, 2, 2, 8),                // add x2, x2, #8
        ldst_reg(2, 0, 2, 3, false, 17, 10),                 // str w10, [x17, x2]
        movw(true, 2, 0, 7, 2),                              // mov x2, #7 (kills x2)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x10200 + k);
        ctx.x[10] = 0xffff'ffff'ffff'f800ULL | (1u + (k & 7u));   // upper bits must be masked!
        ctx.x[11] = 0xdead'beef'0001'0000ULL | (k & 7u);
        ctx.x[15] = k & 7u;
        ctx.x[8] = (k % 2 == 0) ? 5u : 6u;
        r.run(ubfiz_folds, ctx, "wave h ubfiz fold " + std::to_string(k));
    }

    // 3. Commutative shifted logic (EOR/ORR/AND/ANDS), TBZ/CBZ + LDR, SUBS/ADDS -> CBNZ loop with live NZCV.
    const std::vector<std::uint32_t> logic_br_loop = {
        logic_shift(true, 2, 1, false, 11, 12, 11, 12),      // eor x12, x11, x11, lsr #12 (LoadIC hash!)
        logic_shift(true, 1, 0, false, 12, 3, 11, 12),       // orr x12, x11, x12, lsl #3 (in-place rm == rd!)
        logic_shift(true, 3, 1, false, 11, 4, 12, 13),       // ands x13, x12, x11, lsr #4 (flags + direct dst!)
        csel(true, false, 12, 0, 0, 11, 0),                  // csel x0, x11, x12, eq
        tbz(true, 0, 2, 16),                                 // tbnz w16, #0, +2 (gpr_read_soon on x16!)
        ldst_uimm(2, 1, 0, 16, 1),                           // ldr w1, [x16]
        cbz(true, false, 2, 17),                             // cbz x17, +2 (gpr_read_soon on x17!)
        ldst_uimm(2, 1, 0, 17, 2),                           // ldr w2, [x17]
        movw(false, 2, 0, 6, 14),                            // mov w14, #6
        add_imm(true, false, false, 3, 3, 7),                // loop: add x3, x3, #7
        add_imm(true, true, true, 14, 14, 1),                // subs x14, x14, #1
        cbz(true, true, -2, 14),                             // cbnz x14, loop (reuses ZF, keeps host_sub live!)
        csel(true, false, 3, 0, 0, 1, 4),                    // csel x4, x1, x3, eq (reads NZCV from final SUBS!)
        nop(),
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x10300 + k);
        if (k == 0) ctx.x[11] = 0;
        r.run(logic_br_loop, ctx, "wave h logic/br/loop " + std::to_string(k));
    }

    // 4. Tier-1 lazy loop-free region (dead-store elimination + GPR copy aliases).
    const std::vector<std::uint32_t> lazy_loadic = {
        logic_shift(true, 1, 0, false, 2, 0, 31, 9),         // mov x9, x2 (galias)
        add_imm(true, false, false, 10, 9, 13),              // add x10, x9, #13
        logic_shift(true, 2, 1, false, 10, 5, 10, 11),       // eor x11, x10, x10, lsr #5
        add_imm(true, false, false, 12, 11, 7),              // add x12, x11, #7
        add_imm(true, false, false, 13, 12, 3),              // add x13, x12, #3
        add_imm(true, false, false, 14, 13, 1),              // add x14, x13, #1
        movw(true, 2, 0, 1, 9),                              // overwrites x9 (dead before!)
        movw(true, 2, 0, 2, 10),                             // overwrites x10 (dead before!)
        movw(true, 2, 0, 3, 11),                             // overwrites x11 (dead before!)
        movw(true, 2, 0, 4, 12),                             // overwrites x12 (dead before!)
        add_shift(true, false, false, 0, 14, 0, 13, 0),      // add x0, x13, x14
        nop(),
    };
    const bool old_lazy = r.machine.options.lazy;
    r.machine.options.lazy = true;
    for (unsigned k = 0; k < 6; ++k) r.run(lazy_loadic, r.context(0x10400 + k), "wave h lazy t1 " + std::to_string(k));
    r.machine.options.lazy = old_lazy;
}

// Wave I: upgraded target_flags_dead (32-insn budget + unconditional B veneers),
// UBFX lsb==0, known_constant ALU/CMP/LEA folding, dead-temp MOVZ/MOVN[+MOVK]
// fusion with CMP/ADD/SUB/STR, and adjacent non-flag ADD/SUB #imm fusion.
FX_TEST(core_wave_i_target_flags_dead) {
    using namespace a64;
    const auto cmp12 = add_shift(true, true, true, 0, 2, 0, 1, 31);   // cmp x1, x2
    const auto cmp34 = add_shift(true, true, true, 0, 4, 0, 3, 31);   // cmp x3, x4
    const auto csel = a64::csel(true, false, 6, 0, 0, 5, 7);          // csel x7, x5, x6, eq
    auto& r = runner();
    const auto translate = [&](const std::vector<std::uint32_t>& words, bool image) {
        auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
        std::memcpy(program, words.data(), words.size() * 4);
        BufferCode code(r.code_base(), r.program_base() + words.size() * 4);
        code.image = image;
        TranslateOptions options;
        options.max_instructions = 2;
        return translate_region(r.program_base(), code, options);
    };
    const auto lists = [&](const TranslatedRegion& region, std::uint64_t begin, std::uint64_t end) {
        for (const auto& range : region.guest_ranges)
            if (range.first == begin && range.second == end) return true;
        return false;
    };
    const bool on = core::codegen_on(core::knob_no_dead_targets);

    // 1. Long prologue (> 16 insns, <= 32 insns) before first CMP: flags dead.
    //    (End with csel rather than ret so call inlining does not inline the target.)
    std::vector<std::uint32_t> long_prologue = {cmp12, bl(2), nop()};
    for (unsigned k = 0; k < 22; ++k) long_prologue.push_back(add_imm(true, false, false, 9, 9, 1));
    long_prologue.push_back(cmp34);
    long_prologue.push_back(csel);
    const auto reg_long = translate(long_prologue, true);
    FX_CHECK_EQ(contains(reg_long, kRawStore), !on);
    const auto t_long = r.program_base() + 12;
    FX_CHECK_EQ(lists(reg_long, t_long, t_long + 23 * 4), on);

    // 2. Unconditional B veneer -> B veneer -> CMP: follows up to 2 hops and records all slices.
    // word 0: cmp12; word 1: bl +2 (word 3); word 2: nop;
    // word 3: b +2 (word 5); word 4: nop;
    // word 5: b +2 (word 7); word 6: nop;
    // word 7: nop; word 8: cmp34; word 9: csel.
    const std::vector<std::uint32_t> two_hop = {cmp12, bl(2), nop(), b(2), nop(), b(2), nop(), nop(), cmp34, csel};
    const auto reg_hop = translate(two_hop, true);
    FX_CHECK_EQ(contains(reg_hop, kRawStore), !on);
    FX_CHECK_EQ(lists(reg_hop, r.program_base() + 3 * 4, r.program_base() + 4 * 4), on);
    FX_CHECK_EQ(lists(reg_hop, r.program_base() + 5 * 4, r.program_base() + 6 * 4), on);
    FX_CHECK_EQ(lists(reg_hop, r.program_base() + 7 * 4, r.program_base() + 9 * 4), on);

    // 3. Veneer into a target that reads flags first, a B cycle, or 3 hops: stays live (kRawStore present).
    FX_CHECK(contains(translate({cmp12, bl(2), nop(), b(2), nop(), csel, cmp34}, true), kRawStore));
    FX_CHECK(contains(translate({cmp12, bl(2), nop(), b(0)}, true), kRawStore));
    FX_CHECK(contains(translate({cmp12, bl(2), nop(), b(2), nop(), b(2), nop(), b(2), nop(), cmp34}, true), kRawStore));
    FX_CHECK(contains(translate(two_hop, false), kRawStore));   // non-image code never scanned
}

FX_TEST(core_wave_i_const_and_add_fusions) {
    using namespace a64;
    auto& r = runner();

    // 1. UBFX lsb==0, dead-temp MOVZ/MOVN[+MOVK] + CMP/ADD/SUB/STR,
    //    known_constant ALU/CMP/LEA reuse, and adjacent non-flag ADD/SUB #imm.
    const std::vector<std::uint32_t> prog = {
        // UBFX W8, W9, #0, #5 (lsb == 0: must not emit rorx 0)
        bitfield(false, 2, 0, 4, 9, 8),
        // UBFX X10, X11, #0, #13
        bitfield(true, 2, 0, 12, 11, 10),
        // MOVZ + MOVK + CMP (dead temp w12)
        movw(false, 2, 0, 0xfffd, 12),
        movw(false, 3, 1, 0x0002, 12),
        add_shift(false, true, true, 0, 12, 0, 8, 31),       // cmp w8, w12 (0x2fffd)
        movw(false, 2, 0, 1, 12),                            // kills w12
        csel(false, false, 10, 0, 0, 9, 0),                  // csel w0, w9, w10, eq
        // MOVN + CMP (64-bit negative imm32, dead temp x12)
        movw(true, 0, 0, 0x007c, 12),                        // movn x12, #0x7c (~0x7c = -125)
        add_shift(true, true, true, 0, 12, 0, 11, 31),       // cmp x11, x12
        movw(true, 2, 0, 2, 12),                             // kills x12
        csel(true, false, 10, 11, 0, 9, 1),                  // csel x1, x9, x10, lt
        // MOVZ + ADD (self-overwrite, Cycles pattern) and MOVZ + SUB (dead temp)
        movw(true, 2, 0, 0xc758, 12),                        // movz x12, #0xc758
        add_shift(true, false, false, 0, 12, 0, 10, 12),     // add x12, x10, x12
        movw(true, 2, 0, 0x1234, 13),                        // movz x13, #0x1234
        add_shift(true, true, false, 0, 13, 0, 12, 2),       // sub x2, x12, x13
        movw(true, 2, 0, 3, 13),                             // kills x13
        // MOVZ + STR (dead temp, disp8; both non-zero imm and 0, plus imm==1 safe fallback)
        movw(false, 2, 0, 0x4242, 13),
        ldst_uimm(2, 0, 2, 17, 13),                          // str w13, [x17, #8]
        movw(false, 2, 0, 0, 13),
        ldst_uimm(2, 0, 3, 17, 13),                          // str w13, [x17, #12]
        movw(false, 2, 0, 1, 13),                            // imm == 1: keeps relocation hygiene
        ldst_uimm(2, 0, 4, 17, 13),                          // str w13, [x17, #16]
        movw(true, 0, 0, 5, 13),                             // movn x13, #5 (-6)
        ldst_uimm(3, 0, 3, 17, 13),                          // str x13, [x17, #24]
        movw(true, 2, 0, 4, 13),                             // kills x13
        // known_constant reuse across ADD, SUBS, CMP, AND, ORR, EOR, TST (x14 kept live!)
        movw(true, 2, 0, 0x00ff, 14),                        // x14 = 0xff (reused, not dead)
        add_shift(true, false, false, 0, 14, 0, 2, 3),       // add x3, x2, x14
        add_shift(true, false, false, 0, 2, 0, 14, 4),       // add x4, x14, x2 (commutative)
        logic_shift(true, 0, 0, false, 14, 0, 11, 5),        // and x5, x11, x14 (movzx!)
        logic_shift(true, 1, 0, false, 14, 0, 5, 6),         // orr x6, x5, x14
        logic_shift(true, 2, 0, false, 14, 0, 6, 7),         // eor x7, x6, x14
        logic_shift(true, 3, 0, false, 14, 0, 11, 31),       // tst x11, x14
        csel(true, false, 6, 0, 0, 7, 15),                   // csel x15, x7, x6, eq
        add_shift(true, true, true, 0, 14, 0, 3, 3),         // subs x3, x3, x14
        csel(true, false, 4, 2, 0, 5, 6),                    // csel x6, x5, x4, cs
        // Adjacent non-flag ADD/SUB #imm chains (Cycles prologue/frame address patterns):
        add_imm(true, true, false, 31, 31, 0x200),           // sub sp, sp, #0x200
        add_imm(true, true, false, 31, 31, 0x30),            // sub sp, sp, #0x30 -> one lea!
        add_imm(true, false, false, 12, 31, 0x100),          // add x12, sp, #0x100
        add_imm(true, false, false, 12, 12, 0x34),           // add x12, x12, #0x34 -> one lea!
        add_imm(true, false, false, 31, 31, 0x200),          // add sp, sp, #0x200
        add_imm(true, false, false, 31, 31, 0x30),           // add sp, sp, #0x30 -> restores sp!
        // Cancelling pair (disp == 0) + SP-must-not-fuse check:
        add_imm(false, false, false, 5, 5, 0x80),            // add w5, w5, #0x80
        add_imm(false, true, false, 5, 5, 0x80),             // sub w5, w5, #0x80 -> zero-ext copy
        add_imm(true, true, false, 31, 31, 0x40),            // sub sp, sp, #0x40 (must update sp!)
        add_imm(true, false, false, 7, 31, 0x10),            // add x7, sp, #0x10 (must NOT drop sp sub!)
        add_imm(true, false, false, 31, 31, 0x40),           // add sp, sp, #0x40
        nop(),
    };
    for (unsigned k = 0; k < 10; ++k) {
        auto ctx = r.context(0x11100 + k);
        if (k == 0) { ctx.x[9] = 0x1f; ctx.x[11] = static_cast<std::uint64_t>(-125); }
        else if (k == 1) { ctx.x[8] = 0x2fffd; ctx.x[11] = 0; }
        r.run(prog, ctx, "wave i const/add " + std::to_string(k));
    }

    // 2. Deterministic codegen check: UBFX lsb==0 emits no RORX (VEX map 3, opc 0xf0),
    //    and adjacent SUB SP + SUB SP shrinks compared to a barrier in between.
    const auto ubfx_reg = translate_words({bitfield(false, 2, 0, 4, 9, 8), ret()}, false);
    // RORX r32, r32, 0 uses 3-byte VEX C4 .. 7B F0 .. 00; check 0x7b 0xf0 does not appear.
    FX_CHECK(!contains(ubfx_reg, {0x7b, 0xf0}));
    const auto sp_fused = translate_words({
        add_imm(true, true, false, 31, 31, 0x200),
        add_imm(true, true, false, 31, 31, 0x30),
        ret(),
    }, false);
    const auto sp_split = translate_words({
        add_imm(true, true, false, 31, 31, 0x200),
        add_imm(true, false, false, 0, 1, 7),
        add_imm(true, true, false, 31, 31, 0x30),
        ret(),
    }, false);
    if (core::isel_on(core::isel_no_fold)) FX_CHECK(sp_fused.stats.hot_bytes < sp_split.stats.hot_bytes);
}

// Waves M–P:
// 1. M4: CSET -> TBNZ/CBZ flag forwarding across zero-byte inline_ret.
// 2. O3/P1: Load-op fusion (`LDR + EOR/ADD/SUB/AND/ORR/CMP/TST` & `ADD + LDR + EOR`
//    Sobol pattern, both straight-line dead_after and full-CFG s_.olive_out).
// 3. O4: Cold CCMP deferral when flags_live_out == true (B.cond -> exit).
// 4. O5b: Tier-2 bounded shift-until-zero Sobol loop (`CLZ; ADD; LDR; EOR; LSLV;
//    ADDS r, r, r; B.NE` + `LSR #1; CBNZ`) interrupt-check elision.
// 5. P2: Dead-source host handoff (`LDR w7, [x16]; ORR x6, x28, x7`, `AND`/`EOR`/
//    `SUB`/`ADDS`/`SUBS`, `d.rn == d.rm` aliasing, and live-flags edge cases).
// 6. P3: `rax` retention at `!flags_live_in` merge + Tier-2 `dirty_into_merge`.
FX_TEST(core_waves_m_to_p_fusions_handoff_and_sobol) {
    using namespace a64;
    auto& r = runner();
    constexpr auto clz32 = [](unsigned rd, unsigned rn) { return 0x5ac01000u | (rn << 5) | rd; };
    constexpr auto lslv32 = [](unsigned rd, unsigned rn, unsigned rm) {
        return 0x1ac02000u | (rm << 16) | (rn << 5) | rd;
    };

    // 1. O3/P1 Load-op fusion + P2 dead-source host handoff (32-bit & 64-bit, RMW & non-RMW).
    const std::vector<std::uint32_t> load_op_and_handoff = {
        // Standalone LDR + EOR / ADD / SUB / AND / ORR (dead load reg w8/x8, both RMW and rd==d.rd)
        ldst_uimm(2, 1, 0, 16, 8),                           // ldr w8, [x16]
        logic_shift(false, 2, 0, false, 8, 0, 19, 19),       // eor w19, w19, w8 (pinned RMW!)
        ldst_uimm(2, 1, 1, 16, 8),                           // ldr w8, [x16, #4]
        add_shift(false, false, false, 0, 8, 0, 2, 2),       // add w2, w2, w8 (cached RMW!)
        ldst_uimm(3, 1, 1, 16, 8),                           // ldr x8, [x16, #8]
        add_shift(true, true, false, 0, 8, 0, 3, 4),         // sub x4, x3, x8 (unpinned rd != other!)
        ldst_uimm(2, 1, 4, 16, 8),                           // ldr w8, [x16, #16]
        logic_shift(false, 0, 0, false, 8, 0, 5, 8),         // and w8, w5, w8 (rd == d.rd!)
        ldst_uimm(2, 1, 5, 16, 9),                           // ldr w9, [x16, #20]
        add_imm(false, true, true, 31, 9, 42),               // cmp w9, #42 (fused CMP [mem], imm!)
        movw(false, 2, 0, 0, 9),                             // kills w9
        csel(false, false, 4, 0, 0, 5, 6),                   // csel w6, w5, w4, eq
        ldst_uimm(2, 1, 6, 16, 9),                           // ldr w9, [x16, #24]
        logic_imm(false, 3, 0, 0, 3, 9, 31),                 // tst w9, #0xf (fused TST [mem], imm!)
        movw(false, 2, 0, 0, 9),                             // kills w9
        csel(false, false, 6, 1, 0, 2, 7),                   // csel w7, w2, w6, ne
        ldst_uimm(3, 1, 4, 16, 9),                           // ldr x9, [x16, #32]
        add_shift(true, true, true, 0, 9, 0, 3, 31),         // cmp x3, x9 (fused CMP reg, [mem]!)
        movw(true, 2, 0, 0, 9),                              // kills x9
        csel(true, false, 7, 11, 0, 4, 10),                  // csel x10, x4, x7, lt
        // V8 compressed-pointer idiom: LDR w7, [x16]; ORR x6, x28, x7 (dead x7 -> handoff!)
        ldst_uimm(2, 1, 2, 16, 7),                           // ldr w7, [x16, #8]
        logic_shift(true, 1, 0, false, 7, 0, 28, 6),         // orr x6, x28, x7 (x7 dead!)
        movw(true, 2, 0, 3, 7),                              // kills x7
        // P2 handoff edge cases: d.rn == d.rm (must NOT lose source), logic_imm, add_sub_imm, sub
        logic_shift(true, 2, 0, false, 6, 0, 6, 11),         // eor x11, x6, x6 (rn == rm -> 0)
        logic_imm(false, 0, 0, 0, 4, 6, 12),                 // and w12, w6, #0x1f (x6 dead after!)
        movw(true, 2, 0, 5, 6),                              // kills x6
        add_imm(false, true, true, 13, 12, 1),               // subs w13, w12, #1 (w12 dead!)
        movw(false, 2, 0, 9, 12),                            // kills w12
        add_shift(true, true, false, 0, 10, 0, 13, 14),      // sub x14, x13, x10 (x13 dead!)
        movw(true, 2, 0, 1, 13),                             // kills x13
        nop(),
    };
    for (unsigned k = 0; k < 10; ++k) {
        auto ctx = r.context(0x12000 + k);
        ctx.x[28] = 0x000002f000000000ULL;
        if (k == 0) *reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(ctx.x[16] + 20)) = 42;
        FX_CHECK(r.run(load_op_and_handoff, ctx, "wave op load-op & handoff " + std::to_string(k)));
    }

    // 2. O3 + O5b: Cycles Sobol RNG inner loop (ADD + LDR + EOR + bounded shift-until-zero
    //    `LSLV + ADDS w11, w11, w11 + B.NE` + right-shift `LSR #1 + CBNZ`) in Tier-2.
    const std::vector<std::uint32_t> sobol_loop = {
        movw(false, 2, 0, 0, 10),                            // 0  mov w10, #0 (result)
        movw(false, 2, 0, 0, 12),                            // 1  mov w12, #0 (dim idx)
        // loop1 (offset 2):
        clz32(13, 11),                                       // 2  clz w13, w11
        add_shift(false, false, false, 0, 13, 0, 12, 12),    // 3  add w12, w12, w13
        add_shift(true, false, false, 0, 12, 2, 16, 8),      // 4  add x8, x16, x12, lsl #2
        ldst_uimm(2, 1, 0x20, 8, 8),                         // 5  ldr w8, [x8, #0x80]
        logic_shift(false, 2, 0, false, 8, 0, 10, 10),       // 6  eor w10, w10, w8
        add_imm(false, false, false, 12, 12, 1),             // 7  add w12, w12, #1
        lslv32(11, 11, 13),                                  // 8  lslv w11, w11, w13
        add_shift(false, false, true, 0, 11, 0, 11, 11),     // 9  adds w11, w11, w11 (w11 <<= 1, sets ZF!)
        bcond(1, -8),                                        // 10 b.ne loop1
        // loop2 (offset 11): LSR #1 + CBNZ
        add_shift(false, false, false, 0, 14, 0, 10, 10),    // 11 add w10, w10, w14
        bitfield(false, 2, 1, 31, 14, 14),                   // 12 lsr w14, w14, #1
        cbz(false, true, -2, 14),                            // 13 cbnz w14, loop2
        nop(),
    };
    const auto saved_opt = r.machine.options.optimize;
    r.machine.options.optimize = 1;
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x12100 + k);
        ctx.x[11] = (k == 0) ? 0x80000001u : (k == 1) ? 0xffffffffu : (0x00010101u * (k + 1));
        ctx.x[14] = (k == 0) ? 1u : (0x12345678u >> k);
        FX_CHECK(r.run(sobol_loop, ctx, "wave o5b sobol bounded shift loop " + std::to_string(k)));
    }

    // 3. P3: Multi-predecessor rejoin merge into `!flags_live_in` with 6+ live unpinned regs
    //    (stresses `rax` retention in merge_entry/build_presets & Tier-2 `dirty_into_merge`).
    const std::vector<std::uint32_t> rax_merge = {
        add_imm(true, false, false, 1, 1, 3),                // 0
        add_imm(true, false, false, 2, 2, 5),                // 1
        add_imm(true, false, false, 3, 3, 7),                // 2
        add_imm(true, false, false, 4, 4, 11),               // 3
        add_imm(true, false, false, 5, 5, 13),               // 4
        add_imm(true, false, false, 6, 6, 17),               // 5 (fills all scratches incl. rax!)
        tbz(true, 0, 5, 0),                                  // 6 tbnz w0, #0, slow (11)
        // merge (offset 7, !flags_live_in): reads x1..x6 directly!
        add_shift(true, false, false, 0, 2, 0, 1, 1),        // 7
        add_shift(true, false, false, 0, 4, 0, 3, 3),        // 8
        add_shift(true, false, false, 0, 6, 0, 5, 5),        // 9
        b(3),                                                // 10 -> done (13)
        // slow (offset 11): rejoins merge (7) via backward jump!
        add_imm(true, false, false, 6, 6, 1),                // 11
        b(-5),                                               // 12 -> merge (7)
        // done (offset 13):
        add_shift(true, false, false, 0, 3, 0, 1, 0),        // 13
        add_shift(true, false, false, 0, 5, 0, 0, 0),        // 14
    };
    for (unsigned k = 0; k < 6; ++k) {
        auto ctx = r.context(0x12200 + k);
        ctx.x[0] = k;
        FX_CHECK(r.run(rax_merge, ctx, "wave p3 rax merge " + std::to_string(k)));
    }
    r.machine.options.optimize = saved_opt;

    // 4. M4: CSET -> TBNZ/CBZ across zero-byte inline_ret, plus O4 CCMP+B.cond
    //    both in-region (feeding CSEL) and exiting the region (defer_cold NZCV).
    const std::vector<std::uint32_t> prog4 = {
        bl(7),                                               // 0  bl helper (7)
        tbz(true, 0, 2, 0),                                  // 1  tbnz w0, #0, skip (3)
        add_imm(true, false, false, 3, 3, 19),               // 2
        add_shift(false, true, true, 0, 2, 0, 1, 31),        // 3  cmp w1, w2
        ccmp(false, true, true, 5, 1, 1, 4),                 // 4  ccmp w1, #5, #4, ne (nzcv=4 -> EQ true!)
        bcond(0, 5),                                         // 5  b.eq done (10)
        b(4),                                                // 6  b done (10)
        // helper (offset 7): CMP + CSET + RET (inlined!)
        add_shift(false, true, true, 0, 5, 0, 4, 31),        // 7  cmp w4, w5
        csel(false, false, 31, 1, 1, 31, 0),                 // 8  cset w0, eq (csinc w0, wzr, wzr, ne)
        ret(),                                               // 9  ret
        // done (offset 10):
        csel(true, false, 2, 0, 0, 3, 6),                    // 10 csel x6, x3, x2, eq (reads NZCV from CCMP!)
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x12300 + k);
        ctx.x[4] = k & 1;
        ctx.x[5] = (k >> 1) & 1;
        ctx.x[1] = (k == 2) ? 5 : (k & 3);
        ctx.x[2] = (k == 3) ? ctx.x[1] : 99;
        FX_CHECK(r.run(prog4, ctx, "wave m4/o4 inline cset & ccmp " + std::to_string(k)));
    }

    // 5. O4: CCMP + B.EQ exiting directly out of the region (triggers defer_cold immediate-NZCV path).
    const std::vector<std::uint32_t> prog5 = {
        add_shift(false, true, true, 0, 2, 0, 1, 31),        // 0  cmp w1, w2
        ccmp(false, true, true, 5, 1, 1, 4),                 // 1  ccmp w1, #5, #4, ne
        bcond(0, 2),                                         // 2  b.eq exit (4 = stop)
        add_imm(true, false, false, 3, 3, 7),                // 3  fallthrough
    };
    for (unsigned k = 0; k < 8; ++k) {
        auto ctx = r.context(0x12400 + k);
        ctx.x[1] = (k == 0 || k == 1) ? 5 : k;
        ctx.x[2] = (k == 1 || k == 2) ? ctx.x[1] : 99;
        FX_CHECK(r.run(prog5, ctx, "wave o4 ccmp exit defer_cold " + std::to_string(k)));
    }
}

// Wave Q2: universal CCMP+B.cond taken-target cold deferral (both flags-live
// and flags-dead in-region targets) and branchless dead-CSET byte-OR/AND fusion
// (including CMP SP, #imm and live-CSET non-fusion controls).
FX_TEST(core_wave_q2_ccmp_defer_and_cset_bool_fusion) {
    auto& r = runner();
    using namespace a64;
    const auto saved_opt = r.machine.options.optimize;
    r.machine.options.optimize = 1;

    // 1. CCMP+B.EQ into in-region targets: one reads NZCV (CSEL), one overwrites NZCV.
    const std::vector<std::uint32_t> ccmp_in_region = {
        add_imm(false, true, true, 1, 31, 0x2d),            // 0  cmp w1, #0x2d
        ccmp(false, true, false, 2, 1, 1, 4),               // 1  ccmp w1, w2, #4, ne (nzcv=Z -> EQ taken!)
        bcond(0, 5),                                        // 2  b.eq live_flags_tgt (7)
        add_imm(false, true, true, 3, 31, 0x11),            // 3  cmp w3, #0x11
        ccmp(false, true, false, 4, 1, 3, 4),               // 4  ccmp w3, w4, #4, ne
        bcond(0, 4),                                        // 5  b.eq dead_flags_tgt (9)
        b(5),                                               // 6  b done (11)
        // live_flags_tgt (7): reads NZCV from CCMP!
        csel(true, false, 5, 0, 0, 6, 0),                   // 7  csel x0, x6, x5, eq
        b(3),                                               // 8  b done (11)
        // dead_flags_tgt (9): overwrites NZCV immediately
        add_imm(false, true, true, 0, 31, 0),               // 9  cmp w0, #0
        add_imm(true, false, false, 0, 0, 77),              // 10 add x0, x0, #77
        // done (11):
        nop(),                                              // 11
    };
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x13000 + k);
        ctx.x[1] = (k % 3 == 0) ? 0x2du : (k % 3 == 1) ? 0x55u : 0x77u;
        ctx.x[2] = 0x55u;
        ctx.x[3] = ((k / 3) % 3 == 0) ? 0x11u : ((k / 3) % 3 == 1) ? 0x66u : 0x88u;
        ctx.x[4] = 0x66u;
        FX_CHECK(r.run(ccmp_in_region, ctx, "wave q2 ccmp defer in-region " + std::to_string(k)));
    }

    // 2. Branchless dead-CSET byte-OR / byte-AND fusion (V8 2-map check idiom),
    //    plus CMP SP, #imm, plus live-CSET control that must keep full zero-ext.
    const std::vector<std::uint32_t> cset_bool = {
        // (a) ORR + CBZ (w8, w9 dead after CBZ)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 0  cmp w1, w2
        csel(false, false, 31, 1, 1, 31, 8),                // 1  cset w8, eq
        add_shift(false, true, true, 0, 3, 0, 1, 31),       // 2  cmp w1, w3
        csel(false, false, 31, 1, 1, 31, 9),                // 3  cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 4  orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 5  cbz w9, +2 (7)
        add_imm(true, false, false, 0, 0, 11),              // 6  add x0, x0, #11
        // (b) AND + TBNZ #0 with CMP SP, #imm (w8, w9, w10 dead)
        add_imm(true, true, true, 4, 31, 7),                // 7  cmp x4, #7
        csel(false, false, 31, 10, 1, 31, 8),               // 8  cset w8, lt (inv=GE=10)
        add_imm(true, true, true, 31, 31, 0),               // 9  cmp sp, #0
        csel(false, false, 31, 0, 1, 31, 9),                // 10 cset w9, ne (inv=EQ=0)
        logic_shift(false, 0, 0, false, 8, 0, 9, 10),       // 11 and w10, w9, w8
        tbz(true, 0, 2, 10),                                // 12 tbnz w10, #0, +2 (14)
        add_imm(true, false, false, 0, 0, 13),              // 13 add x0, x0, #13
        // Overwrite w8, w9, w10 on both paths so olive_out sees them dead:
        movw(false, 2, 0, 0, 8),                            // 14 mov w8, #0
        movw(false, 2, 0, 0, 9),                            // 15 mov w9, #0
        movw(false, 2, 0, 0, 10),                           // 16 mov w10, #0
        // (c) Control: w8 IS live after CBZ (must preserve upper zero bits of w8!)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 17 cmp w1, w2
        csel(false, false, 31, 1, 1, 31, 8),                // 18 cset w8, eq
        add_shift(false, true, true, 0, 3, 0, 1, 31),       // 19 cmp w1, w3
        csel(false, false, 31, 1, 1, 31, 9),                // 20 cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 21 orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 22 cbz w9, +2 (24)
        add_shift(true, false, false, 0, 8, 0, 0, 0),       // 23 add x0, x0, x8 (reads full 64-bit x8!)
        add_shift(true, false, false, 0, 8, 0, 0, 0),       // 24 add x0, x0, x8
    };
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = r.context(0x13100 + k);
        ctx.x[1] = (k & 3);
        ctx.x[2] = 1;
        ctx.x[3] = 2;
        ctx.x[4] = (k & 4) ? 3u : 10u;
        ctx.x[8] = 0xdeadbeefcafebabeULL;
        ctx.x[9] = 0x123456789abcdef0ULL;
        ctx.x[10] = 0xfeedface11223344ULL;
        FX_CHECK(r.run(cset_bool, ctx, "wave q2 cset bool fusion " + std::to_string(k)));
    }

    // 3. Regression: CCMP (k == true) + B.cond back edge with dirty unpinned
    //    cached registers and a tier-2 loop-header preset (reproduces Blender
    //    crash when CCMP's defer_taken bypassed B.cond's pre-branch flush /
    //    inline edge_cache reconciliation on the CCMP-false path).
    const std::vector<std::uint32_t> ccmp_loop_dirty = {
        // Loop header (0): uses 6+ unpinned regs so x10..x14 live in the write-back cache.
        add_imm(true, false, false, 10, 10, 1),             // 0  add x10, x10, #1
        add_imm(true, false, false, 11, 11, 2),             // 1  add x11, x11, #2
        add_imm(true, false, false, 12, 12, 3),             // 2  add x12, x12, #3
        add_imm(true, false, false, 13, 13, 4),             // 3  add x13, x13, #4
        add_imm(true, false, false, 14, 14, 5),             // 4  add x14, x14, #5
        add_imm(true, false, false, 15, 15, 6),             // 5  add x15, x15, #6
        add_imm(true, true, true, 1, 1, 1),                 // 6  subs x1, x1, #1 (countdown)
        bcond(0, 7),                                        // 7  b.eq exit (14)
        // Modify x10..x15 right before CCMP+B.EQ back-edge so dirty flushes /
        // edge_cache reconciliation are required before jumping back to header (0):
        add_imm(true, false, false, 10, 10, 10),            // 8  add x10, x10, #10
        add_imm(true, false, false, 11, 11, 20),            // 9  add x11, x11, #20
        add_imm(true, false, false, 12, 12, 30),            // 10 add x12, x12, #30
        add_imm(false, true, true, 2, 31, 0),               // 11 cmp w2, #0
        ccmp(false, true, false, 3, 1, 2, 4),               // 12 ccmp w2, w3, #4, ne (k=true for b.eq!)
        bcond(0, -13),                                      // 13 b.eq loop_header (0)
        // exit (14): fold x10..x15 into x0
        add_shift(true, false, false, 0, 11, 0, 10, 0),     // 14 add x0, x10, x11
        add_shift(true, false, false, 0, 12, 0, 0, 0),      // 15 add x0, x0, x12
        add_shift(true, false, false, 0, 13, 0, 0, 0),      // 16 add x0, x0, x13
        add_shift(true, false, false, 0, 14, 0, 0, 0),      // 17 add x0, x0, x14
        add_shift(true, false, false, 0, 15, 0, 0, 0),      // 18 add x0, x0, x15
    };
    for (unsigned k = 0; k < 6; ++k) {
        auto ctx = r.context(0x13200 + k);
        ctx.x[1] = 4;
        ctx.x[2] = (k % 3 == 0) ? 0u : (k % 3 == 1) ? 7u : 9u;   // k%3==0 hits CCMP-false back-edge!
        ctx.x[3] = 7u;
        ctx.x[10] = 100 + k;
        ctx.x[11] = 200 + k;
        ctx.x[12] = 300 + k;
        ctx.x[13] = 400 + k;
        ctx.x[14] = 500 + k;
        ctx.x[15] = 600 + k;
        FX_CHECK(r.run(ccmp_loop_dirty, ctx, "wave q2 ccmp loop dirty back-edge " + std::to_string(k)));
    }
    r.machine.options.optimize = saved_opt;
}

FX_TEST(core_shifted_self_arithmetic) {
    using namespace a64;
    auto& r = runner();
    for (bool wide : {false, true}) {
        for (bool sub : {false, true}) {
            for (unsigned shift : {3u, 4u, 5u, 7u, 30u, 31u, 32u, 63u}) {
                if (!wide && shift >= 32) continue;
                for (unsigned rd : {9u, 10u}) {
                    const auto word = add_shift(wide, sub, false, 0, 9, shift, 9, rd);
                    auto ctx = r.context(9510 + shift);
                    ctx.x[9] |= 1;
                    FX_REQUIRE(r.run({word}, ctx, "shifted self add/sub"));
                    FX_REQUIRE(r.run({add_imm(true, true, true, 31, 0, 1), word,
                                      adc(true, false, false, 7, 8, 11)}, ctx, "shifted arithmetic keeps flags"));
                }
            }
        }
    }
    if (core::isel_on(core::isel_no_fold) && !core::codegen_knob_bits()) {
        const auto size = [](unsigned rm) {
            return translate_words({add_shift(false, false, false, 0, rm, 5, 9, 10)}, false).stats.hot_bytes;
        };
        FX_CHECK(size(9) < size(8));
    }
}

// ADRP Xt; ADD Xd, Xt, #lo: one relocatable constant in Xd when Xt is dead
// after the ADD. Otherwise the page stays in Xt.
FX_TEST(core_adrp_add_other_destination) {
    using namespace a64;
    auto& r = runner();
    const auto add = [](unsigned rd, unsigned rn, unsigned imm, bool sh = false) {
        return add_imm(true, false, false, rd, rn, imm, sh);
    };
    const auto page = (r.program_base() & ~0xfffULL) + 3 * 4096;
    const auto adrp = adr(true, 3, 8);
    const auto kill = movw(true, 2, 0, 7, 8);   // mov x8, #7
    struct Case {
        const char* label;
        std::vector<std::uint32_t> words;
        std::uint64_t folded;   // the constant of the folded pair, 0: it must not fold
    };
    std::vector<Case> cases = {
        {"next page (blender.exe)", {adrp, add(10, 8, 0x164), adr(true, 5, 8), add(8, 8, 0x1d8)}, page + 0x164},
        {"mov kills", {adrp, add(10, 8, 0x164), kill}, page + 0x164},
        {"lsl #12", {adrp, add(10, 8, 5, true), kill}, page + 0x5000},
        {"adr", {adr(false, 64, 8), add(10, 8, 1), kill}, r.program_base() + 65},
        {"dirty destination", {add(10, 10, 1), adrp, add(10, 8, 0x164), add(1, 10, 1), kill}, page + 0x164},
        {"dirty page register", {add(8, 8, 1), adrp, add(10, 8, 0x164), kill, add(1, 8, 1)}, page + 0x164},
        {"page read later", {adrp, add(10, 8, 0x164), add(1, 8, 1), kill}, 0},
        {"page live out", {adrp, add(10, 8, 0x164)}, 0},
        {"load before the kill", {adrp, add(10, 8, 0x164), ldst_uimm(3, 1, 1, 16, 5), kill}, 0},
        {"branch before the kill", {adrp, add(10, 8, 0x164), cbz(true, false, 2, 1), kill, add(2, 8, 1)}, 0},
        {"add is a branch target", {add(8, 16, 0), cbz(true, false, 2, 1), adrp, add(10, 8, 0x164), kill}, 0},
        {"sub", {adrp, add_imm(true, true, false, 10, 8, 4), kill}, 0},
        {"adds", {adrp, add_imm(true, false, true, 10, 8, 4), kill}, 0},
        {"w add", {adrp, add_imm(false, false, false, 10, 8, 4), kill}, 0},
        {"add to sp", {adrp, add(31, 8, 0x160), kill}, 0},
        {"xzr is not sp", {adr(true, 3, 31), add(10, 31, 0x160), kill}, 0},
    };
    // x8 and x10 hot enough to be pinned.
    std::vector<std::uint32_t> hot;
    for (unsigned k = 0; k < 6; ++k) hot.insert(hot.end(), {add(8, 8, 1), add(10, 10, 1)});
    hot.insert(hot.end(), {adrp, add(10, 8, 0x164), kill, add(8, 8, 1), add(10, 10, 1)});
    cases.push_back({"pinned", hot, page + 0x164});

    const auto saved_opt = r.machine.options.optimize;
    for (const auto& c : cases) {
        for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
            r.machine.options.optimize = opt;
            for (unsigned k = 0; k < 2; ++k) {   // both ways of the branches
                auto ctx = r.context(0x16200 + k);
                ctx.x[1] = k;
                FX_CHECK(r.run(c.words, ctx, std::string("adrp + add, ") + c.label));
            }
        }
        const auto region = translate_words(c.words, false);
        const auto has = [&](std::uint64_t value) {
            return std::any_of(region.fixups.begin(), region.fixups.end(), [&](const auto& f) {
                return f.kind == FixupKind::guest_address_imm64 && f.value == value;
            });
        };
        const bool fold = c.folded != 0 && core::isel_on(core::isel_no_fold);
        const auto unfolded = std::strcmp(c.label, "adr") == 0 ? r.program_base() + 64 : page;
        if (has(unfolded) == fold || (c.folded != 0 && has(c.folded) != fold))
            testing::report_failure(__FILE__, __LINE__, std::string("adrp + add, wrong constants: ") + c.label);
    }
    r.machine.options.optimize = saved_opt;

    // Exact state where a later load faults: Xt already overwritten (folded),
    // and Xt still holding the page (kept).
    check_fold_fault({adrp, add(12, 8, 0x164), kill, ldst_uimm(3, 1, 0, 9, 0)}, 2, "fault after a folded adrp + add", false);
    check_fold_fault({adrp, add(12, 8, 0x164), ldst_uimm(3, 1, 0, 9, 0), kill}, 1, "fault with the page register live", false);
}

FX_TEST(core_bitfield_insert_masked_destination) {
    using namespace a64;
    auto& r = runner();
    auto dirty = r.context(0x4821);
    dirty.x[17] = ~0ull;
    FX_REQUIRE(r.run({logic_imm(true, 0, true, 58, 46, 17, 2),
                      bitfield(false, 1, 16, 21, 31, 2)}, dirty, "W BFXIL zero must clear high half"));
    for (bool wide : {false, true}) {
        for (bool copy : {false, true}) {
            const auto code = [&](bool clear) {
                const unsigned width = wide ? 64 : 32;
                std::vector<std::uint32_t> words{
                    // The second mask overlaps the field by one bit.
                    logic_imm(wide, 0, wide, width - (clear ? 6 : 5), 5, 17, 2)};
                if (copy) {
                    words.push_back(logic_shift(wide, 1, 0, false, 2, 0, 31, 3));
                    words.push_back(add_imm(wide, false, false, 2, 2, 1));
                }
                words.push_back(bitfield(wide, 1, 16, 21, 10, copy ? 3 : 2));
                return words;
            };
            for (unsigned i = 0; i < 12; ++i) {
                auto ctx = r.context(0x4820 + i);
                if (!i) { ctx.x[17] = ~0ull; ctx.x[10] = 0; }
                for (bool clear : {false, true})
                    FX_REQUIRE(r.run(code(clear), ctx, "BFXIL after masked address"));
            }
            if (!core::codegen_knob_bits())
                FX_CHECK(translate_words(code(true), false).stats.hot_bytes <
                         translate_words(code(false), false).stats.hot_bytes);
        }
    }
}

FX_TEST(isel_scaled_displacement_and_writeback) {
    using namespace a64;
    auto& r = runner();
    const auto kill = movw(true, 2, 0, 0x910, 8);
    for (unsigned size = 0; size <= 3; ++size) {
        for (auto option : {2u, 3u, 6u, 7u}) {
            for (bool sub : {false, true}) {
                for (bool index : {false, true}) {
                    for (auto opc : {0u, 1u}) {
                        const std::vector<std::uint32_t> prog = {
                            add_imm(true, sub, false, 8, index ? 14 : 16, 17),
                            ldst_reg(size, opc, index ? 8 : 14, option, true, index ? 16 : 8, 3), kill};
                        auto ctx = r.context(0x9210 + size);
                        ctx.x[14] = 32;
                        if (option == 2 || option == 6) ctx.x[14] |= 0xfeed00000000ULL;
                        FX_REQUIRE(r.run(prog, ctx, "scaled displacement" + hex_words(prog)));
                        if (core::isel_on(core::isel_no_fold)) {
                            const auto& faults = r.machine.regions.front().faults;
                            FX_REQUIRE(!faults.empty());
                            const bool fold = !index || option == 3 || option == 7;
                            FX_CHECK_EQ(faults.front().guest_pc, r.program_base() + (fold ? 0u : 4u));
                        }
                    }
                }
            }
        }
    }
    // Both sides use X8, so a single adjustment of the displacement is wrong.
    const auto both = translate_words({add_imm(true, false, false, 8, 16, 4), ldst_reg(2, 1, 8, 2, false, 8, 8)}, false);
    FX_REQUIRE(!both.faults.empty());
    FX_CHECK_EQ(both.faults.front().guest_pc, r.program_base() + 4);
    check_fold_fault({add_imm(true, true, false, 8, 10, 2), ldst_reg(3, 1, 8, 3, true, 9, 8)},
                     0, "scaled index fault", true, 4088, 4096, 0, 4096);
    check_fold_fault({add_imm(true, false, false, 8, 9, 8), ldst_reg(2, 1, 11, 6, true, 8, 8)},
                     0, "extended index fault", true, 4096, 4096, 0, 4096);
    for (bool cache : {false, true}) {
        auto o = core::default_plan_overrides();
        o.no_pins = cache;
        core::set_overrides_for_testing(&o);
        for (auto type : {1u, 3u}) {
            for (auto opc : {0u, 1u}) {
                const std::vector<std::uint32_t> prog = {
                    add_imm(true, false, false, 6, 16, 32), add_imm(true, false, false, 7, 6, 0),
                    ldst_imm9(3, opc, -8, type, 6, 3), ldst_imm9(2, opc, 12, type, 6, 4),
                    ldst_imm9(3, opc, 8, type, 6, 6), add_shift(true, false, false, 0, 6, 0, 7, 1)};
                FX_CHECK(r.run(prog, r.context(138 + opc), "writeback" + hex_words(prog)));
            }
        }
        check_fold_fault({add_imm(true, false, false, 6, 9, 0), ldst_imm9(3, 1, 8, 1, 6, 3)},
                         0, "cached post-index base", false, 4096, 4096, 0, 4096);
        check_fold_fault({add_imm(true, false, false, 6, 9, 0), add_imm(true, false, false, 3, 3, 1),
                          ldst_uimm(3, 1, 0, 6, 6)},
                         1, "cached destination is base", false, 4096, 4096, 0, 4096);
        core::set_overrides_for_testing(nullptr);
    }
    check_fold_fault({add_imm(true, false, false, 8, 8, 7), ldst_pair(2, 2, false, 0, 31, 9, 31)},
                     0, "STP zero second fault", false, 4088, 4096, 0, 4096);
    for (auto type : {1u, 2u, 3u}) {
        check_fold_fault({add_imm(true, false, false, 31, 9, 0), ldst_pair(0, type, true, 1, 20, 31, 19)},
                         0, "W pair on stack", false, 4096, 4096, 0, type == 1 ? 4096 : 4100);
    }
    check_fold_fault({add_imm(true, false, false, 31, 9, 0), ldst_pair(0, 2, true, 3, 20, 31, 19)},
                     0, "W pair straddling a stack page", false, 4080, 4096, 0, 4096);
}

FX_TEST(isel_load_bit_guards_and_flags) {
    using namespace a64;
    auto& r = runner();
    const auto kill = movw(false, 2, 0, 0, 8);
    const auto inc = add_imm(true, false, false, 3, 3, 1);
    const auto cmp = add_imm(true, true, true, 31, 1, 7);
    const auto use_flags = csel(true, false, 2, 11, 0, 3, 0);
    for (unsigned size = 0; size <= 3; ++size) {
        const auto bits = 8u << size;
        for (unsigned bitno = 0; bitno < 64; ++bitno) {
            for (bool nz : {false, true}) {
                const auto load = ldst_uimm(size, 1, bitno % 9, 16, 8);
                const std::vector<std::uint32_t> prog = {cmp, load, tbz(nz, bitno, 2, 8), inc, kill, use_flags};
                FX_REQUIRE(r.run(prog, r.context(0x9100 + bitno), "load bit guard" + hex_words(prog)));
            }
        }
        const auto ldr = ldst_uimm(size, 1, 0, 16, 8);
        // Taking the branch leaves X8 live. It must not be discarded.
        for (bool nz : {false, true})
            FX_CHECK(r.run({ldr, tbz(nz, 1, 2, 8), kill, inc}, r.context(37), "live on taken edge"));
        if (core::isel_on(core::isel_no_fold)) {
            const auto code = translate_words({ldr, tbz(true, 3, 2, 8), inc, kill, nop()}, false);
            FX_REQUIRE(!code.faults.empty());
            const auto& f = code.faults.front();
            auto at = f.host_begin;
            if (code.code[at] == 0x66) ++at;
            if ((code.code[at] & 0xf0) == 0x40) ++at;
            FX_CHECK_EQ(code.code[at], size == 0 ? 0xf6 : 0xf7);   // TEST r/m, imm
        }
        const auto fault = ldst_uimm(size, 1, 0, 9, 8);
        // Even a test of bit zero must fault when only the last byte is protected.
        check_fold_fault({inc, fault, tbz(false, 0, 2, 8), inc, kill, nop()}, 0, "TBZ split read",
                         false, 4097 - (1u << size), 4096, 0, 4096);
        for (auto producer : {cmp, add_imm(true, false, true, 31, 11, 5), logic_imm(false, 3, 0, 0, 7, 10, 31)}) {
            check_fold_fault({producer, fault, tbz(true, 3, 2, 8), inc, kill, use_flags}, 0, "TBZ preserves NZCV",
                             false, 4096, 4096, 0, 4096);
            check_fold_fault({producer, fault, logic_shift(size == 3, 3, 0, false, 8, 0, 10, 31),
                              kill, csel(false, false, 1, 0, 0, 2, 3), cmp}, 0, "TST fault keeps incoming NZCV",
                             false, 4096, 4096, 0, 4096);
        }
        for (bool sf : {false, true}) {
            if (!sf && bits > 32) continue;
            for (auto mask : {0ull, 0x80808080ull, ~0ull}) {
                auto ctx = r.context(mask + bits);
                ctx.x[1] = mask;
                for (auto test : {logic_shift(sf, 3, 0, false, 8, 0, 1, 31),
                                  logic_shift(sf, 3, 0, false, 1, 0, 8, 31),
                                  add_shift(sf, false, true, 0, 8, 0, 1, 31),
                                  add_imm(sf, false, true, 31, 8, 0), add_imm(sf, false, true, 31, 8, 4095, true)}) {
                    FX_CHECK(r.run({ldr, test, kill, use_flags}, ctx, "load/flags full NZCV"));
                    FX_CHECK(r.run({ldr, test, kill, csel(sf, false, 2, 0, 0, 3, 0), cmp}, ctx, "load/flags EQ"));
                }
            }
        }
    }
}

FX_TEST(isel_extension_reverse_and_literal_consumers) {
    using namespace a64;
    auto& r = runner();
    const auto kill = movw(true, 2, 0, 0, 8);
    const auto dirty = add_imm(true, false, false, 8, 8, 3);
    for (unsigned size = 0; size < 4; ++size) {
        const auto bits = 8u << size;
        const unsigned max_opc = size == 3 ? 1 : size == 2 ? 2 : 3;
        for (unsigned opc = 1; opc <= max_opc; ++opc) {
            for (auto dest : {8u, 19u}) {
                for (bool sf : {false, true}) {
                    if (!sf && bits > 32) continue;
                    const auto load = ldst_uimm(size, opc, 1, 16, 8);
                    for (auto op : {0u, 2u}) {
                        const auto ext = bitfield(sf, op, 0, bits - 1, 8, dest);
                        FX_CHECK(r.run({load, ext, dest == 8 ? nop() : kill}, r.context(217 + size), "load and extend"));
                        FX_CHECK(r.run({load, ext, add_imm(true, false, false, 1, 8, 1)}, r.context(311), "live source"));
                    }
                }
                if (size >= 2) {
                    const auto rev = dp1(size == 3, size, 8, dest);
                    FX_CHECK(r.run({ldst_uimm(size, opc, 0, 16, 8), rev, dest == 8 ? nop() : kill},
                                   r.context(18), "load and reverse"));
                    check_fold_fault({dirty, ldst_uimm(size, opc, 0, 9, 8), rev, dest == 8 ? nop() : kill},
                                     0, "reverse fault", false, 4095, 4096, 0, 4096);
                }
            }
            check_fold_fault({dirty, ldst_uimm(size, opc, 0, 9, 8), bitfield(true, 0, 0, bits - 1, 8, 8)},
                             0, "extend fault", false, 4095 + (size == 0), 4096, 0, 4096);
        }
    }
    auto* pool = reinterpret_cast<std::uint64_t*>(r.program_base() - 64);
    for (auto literal : {0ull, 0x80000001ull, ~0ull}) {
        *pool = literal;
        for (unsigned opc = 0; opc <= 2; ++opc) {
            const auto sf = opc == 1;
            const auto ldr = ldr_literal(opc, -16, 8);
            for (unsigned op = 0; op < 4; ++op)
                FX_CHECK(r.run({ldr, logic_shift(sf, op, 0, false, 8, 0, 4, 8)}, r.context(op), "literal logic"));
            for (bool sub : {false, true})
                FX_CHECK(r.run({ldr, add_shift(sf, sub, true, 0, 8, 0, 4, 8)}, r.context(opc), "literal arithmetic"));
        }
    }
}

FX_TEST(isel_integer_fields_reverse_and_carry) {
    using namespace a64;
    auto& r = runner();
    for (bool no_pins : {false, true}) {
        auto o = core::default_plan_overrides();
        o.no_pins = no_pins;
        core::set_overrides_for_testing(&o);
        for (bool sf : {false, true}) {
            const unsigned width = sf ? 64 : 32;
            for (unsigned start = 0; start < width; ++start) {
                const auto ctx = r.context(9313 + start);
                for (auto len : {1u, 8u, 13u, 16u, 32u, width - start}) {
                    if (start + len > width) continue;
                    FX_CHECK(r.run({bitfield(sf, 0, start, start + len - 1, 2, 19),
                                    bitfield(sf, 2, start, start + len - 1, 3, 20)}, ctx, "signed/unsigned field"));
                    if ((start & 7) == 0) {
                        FX_CHECK(r.run({bitfield(sf, 1, start, start + len - 1, 2, 19),
                                        movw(false, 2, 0, 0x321, 8),
                                        bitfield(sf, 1, start, start + len - 1, 3, 8),
                                        bitfield(sf, 1, start, start + len - 1, 4, 4)}, ctx, "partial field insert"));
                    }
                }
                if (start && start + 8 < width)
                    FX_CHECK(r.run({ldst_uimm(0, 1, 3, 16, 8), bitfield(sf, 2, width - start, 7, 8, 8),
                                    cbz(sf, false, 2, 8), movw(sf, 2, 0, 1, 3)}, ctx, "narrow UBFIZ"));
                FX_CHECK(r.run({extr(sf, 3, start, 19, 19), extr(sf, 2, start, 5, 2)}, ctx, "EXTR overlap"));
            }
            for (auto dest : {2u, 19u}) {
                for (unsigned op = 0; op <= (sf ? 3u : 2u); ++op)
                    FX_CHECK(r.run({dp1(sf, op, 19, dest)}, r.context(137 + op), "bit/byte reverse"));
                for (bool sub : {false, true}) {
                    const auto flags = add_imm(sf, sub, true, 31, 1, 1);
                    const auto cond = sub ? 2u : 3u;
                    for (auto x : {0ull, 1ull, 0xffffffffull, ~0ull}) {
                        auto ctx = r.context(320);
                        ctx.x[1] = x;
                        ctx.x[19] = ~0ull;
                        for (auto select : {csel(sf, true, 31, cond, 0, 31, dest), csel(sf, false, 19, cond, 1, 19, dest)}) {
                            FX_CHECK(r.run({flags, select, add_imm(sf, true, true, 31, 3, 5)}, ctx, "dead carry"));
                            FX_CHECK(r.run({flags, select}, ctx, "live carry"));
                        }
                    }
                }
            }
            for (auto option : {0u, 1u, 4u, 5u}) {
                FX_CHECK(r.run({ldst_uimm(0, 1, 0, 16, 8), add_ext(sf, false, false, 8, option, 2, 3, 2),
                                bitfield(sf, 2, 0, 7, 8, 8),
                                add_ext(sf, false, false, 8, option, 2, 3, 1)}, r.context(198), "narrow add"));
            }
        }
        core::set_overrides_for_testing(nullptr);
    }
}

FX_TEST(isel_multiply_constants_and_signed_divide) {
    using namespace a64;
    auto& r = runner();
    Rng rng(511);
    for (bool sf : {false, true}) {
        for (auto x : {0ull, 1ull, ~0ull, 1ull << 31, 1ull << 63, 0x7fffffffull, 0xfeedfaceffffffffull}) {
            for (auto y : {0ull, 1ull, 2ull, ~0ull, 0xffffffffull, 1ull << 31, 1ull << 63}) {
                auto ctx = r.context(338);
                ctx.x[1] = x;
                ctx.x[2] = y;
                FX_CHECK(r.run({add_imm(sf, true, true, 31, 3, 7), dp2(sf, 3, 2, 1, 4),
                                dp2(sf, 3, 2, 1, 2), csel(sf, false, 2, 0, 0, 1, 3)}, ctx, "SDIV edge"));
            }
        }
        for (unsigned op : {0u, 1u, 5u}) {
            if (!sf && op != 0) continue;
            for (bool sub : {false, true}) {
                for (auto k : {0u, 1u, 2u, 3u, 4u, 5u, 8u, 9u, 88u, 0xffffu}) {
                    for (unsigned shape = 0; shape < 24; ++shape) {
                        const unsigned dest = shape % 4;
                        const bool both = shape >= 16;
                        const bool swap = (shape & 4) != 0;
                        const bool live = (shape & 8) != 0;
                        const unsigned a = rng.chance(30) ? 31 : 3;
                        std::vector<std::uint32_t> prog;
                        if (both) prog.push_back(movw(sf, 2, 0, 7, 1));
                        prog.push_back(movw(sf, shape >= 20 ? 0 : 2, 0, k, 2));
                        if (sf && shape % 3 == 2) prog.push_back(movw(true, 3, 2, 0xbeef, 2));
                        if (live) prog.push_back(add_imm(sf, true, true, 31, 1, 3));
                        prog.push_back(dp3(sf, op, sub, swap ? 1 : 2, a, swap ? 2 : 1, dest));
                        prog.push_back(csel(sf, false, 4, 11, 0, 5, 6));
                        FX_REQUIRE(r.run(prog, r.context(0x7000 + k + shape), "constant product" + hex_words(prog)));
                    }
                }
            }
        }
    }
}

FX_TEST(core_low_bit_tests_preserve_flags) {
    using namespace a64;
    auto& r = runner();
    const auto branch = [](unsigned bit) {
        return std::vector<std::uint32_t>{
            add_imm(true, true, true, 31, 19, 0),  // CMP x19, #0
            tbz(true, bit, 2, 19),
            add_imm(true, false, false, 0, 0, 1),
            csel(true, false, 1, 4, 0, 2, 3),      // MI observes CMP, not TBNZ
        };
    };
    for (unsigned bit : {0u, 6u, 7u, 8u, 31u, 63u}) {
        for (auto value : {0ull, 1ull << bit, ~(1ull << bit), ~0ull}) {
            auto ctx = r.context(0x16100 + bit);
            ctx.x[19] = value;
            FX_CHECK(r.run(branch(bit), ctx, "TBNZ with live flags"));
            if (bit < 31) {
                for (bool wide : {false, true}) {
                    // A mask including bit 7 must not get a byte TEST's sign flag.
                    FX_CHECK(r.run({logic_imm(wide, 3, wide, 0, bit, 19, 31),
                                    csel(true, false, 1, 4, 0, 2, 3)}, ctx, "TST mask sign"));
                }
            }
        }
    }
    if (translator_register_convention().guest_mask & (1u << 19))
        FX_CHECK(translate_words(branch(7), false).stats.hot_bytes < translate_words(branch(8), false).stats.hot_bytes);
}

// Wave U1:
// 1. U1a: Dead CSET/CSETM elision before adjacent CBZ/CBNZ/TBZ#0/TBNZ#0
//    (both unpinned and pinned destinations, plus live-destination control).
// 2. U1b: Branchless dead-CSET byte-OR/AND fusion across 1 same-page LDR_lit
//    (`CSET; LDR wT/xT, =lit; CMP wX/xX, wT/xT; CSET; ORR/AND; CBZ/CBNZ/TBNZ#0`),
//    including lit_base_reg_ reuse, w2==wT register reuse, and live-wT control.
FX_TEST(core_wave_u1_dead_cset_and_lit_cset_bool) {
    auto& r = runner();
    using namespace a64;
    const auto ldr_lit = [](bool x64_sz, std::int32_t word_off, unsigned rt) {
        return (x64_sz ? 0x58000000u : 0x18000000u) | ((static_cast<std::uint32_t>(word_off) & 0x7ffffu) << 5) | rt;
    };
    const auto saved_opt = r.machine.options.optimize;
    r.machine.options.optimize = 1;

    // 1. U1a: Dead CSET/CSETM + CBZ/CBNZ/TBZ#0/TBNZ#0 vs live control.
    const std::vector<std::uint32_t> dead_cset = {
        // (a) Dead CSET -> CBZ (w8 overwritten on both paths)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 0  cmp w1, w2
        csel(false, false, 31, 1, 1, 31, 8),                // 1  cset w8, eq
        cbz(false, false, 2, 8),                            // 2  cbz w8, +2 (4)
        add_imm(true, false, false, 0, 0, 11),              // 3  add x0, x0, #11
        movw(false, 2, 0, 0, 8),                            // 4  mov w8, #0 (kills w8 on both paths)
        // (b) Dead CSETM -> TBNZ #0 (x9 overwritten on both paths)
        add_shift(true, true, true, 0, 3, 0, 1, 31),        // 5  cmp x1, x3
        csel(true, true, 31, 10, 0, 31, 9),                 // 6  csetm x9, lt (CSINV x9, xzr, xzr, ge)
        tbz(true, 0, 2, 9),                                 // 7  tbnz w9, #0, +2 (9)
        add_imm(true, false, false, 0, 0, 17),              // 8  add x0, x0, #17
        movw(true, 2, 0, 0, 9),                             // 9  mov x9, #0 (kills x9)
        // (c) Dead CSET -> CBNZ with pinned-candidate x19 (used heavily, then killed)
        add_imm(true, false, false, 19, 19, 1),             // 10
        add_imm(true, false, false, 19, 19, 2),             // 11
        add_imm(true, false, false, 19, 19, 3),             // 12
        add_shift(false, true, true, 0, 4, 0, 1, 31),       // 13 cmp w1, w4
        csel(false, false, 31, 0, 1, 31, 19),               // 14 cset w19, ne
        cbz(false, true, 2, 19),                            // 15 cbnz w19, +2 (17)
        add_imm(true, false, false, 0, 0, 23),              // 16 add x0, x0, #23
        movw(true, 2, 0, 5, 19),                            // 17 mov x19, #5 (kills x19)
        // (d) Control: LIVE CSETM -> TBZ #0 (must materialize -1 / 0 in x10!)
        add_shift(false, true, true, 0, 2, 0, 1, 31),       // 18 cmp w1, w2
        csel(true, true, 31, 1, 0, 31, 10),                 // 19 csetm x10, eq
        tbz(false, 0, 2, 10),                               // 20 tbz w10, #0, +2 (22)
        add_imm(true, false, false, 0, 0, 31),              // 21 add x0, x0, #31
        add_shift(true, false, false, 0, 10, 0, 0, 0),      // 22 add x0, x0, x10 (observes full 64-bit x10!)
    };
    for (unsigned k = 0; k < 16; ++k) {
        auto ctx = r.context(0x14000 + k);
        ctx.x[1] = (k & 3);
        ctx.x[2] = 1;
        ctx.x[3] = 2;
        ctx.x[4] = 3;
        ctx.x[8] = 0xdeadbeefcafebabeULL;
        ctx.x[9] = 0xfeedface12345678ULL;
        ctx.x[10] = 0xabcdef0123456789ULL;
        FX_CHECK(r.run(dead_cset, ctx, "wave u1a dead cset/csetm " + std::to_string(k)));
    }
    // Codegen size check: dead CSET+CBZ must emit fewer hot bytes than live CSET+CBZ.
    const auto cset_dead_reg = translate_words({
        add_shift(false, true, true, 0, 2, 0, 1, 31),
        csel(false, false, 31, 1, 1, 31, 8),
        cbz(false, false, 2, 8),
        add_imm(true, false, false, 0, 0, 1),
        movw(false, 2, 0, 0, 8),
        ret(),
    }, false);
    const auto cset_live_reg = translate_words({
        add_shift(false, true, true, 0, 2, 0, 1, 31),
        csel(false, false, 31, 1, 1, 31, 8),
        cbz(false, false, 2, 8),
        add_imm(true, false, false, 0, 0, 1),
        add_shift(true, false, false, 0, 8, 0, 0, 0),
        ret(),
    }, false);
    FX_CHECK(cset_dead_reg.stats.hot_bytes < cset_live_reg.stats.hot_bytes);

    // 2. U1b: Branchless CSET; LDR_lit; CMP; CSET; ORR/AND; CBZ/TBNZ#0 (32-bit & 64-bit)
    //    plus consecutive lit_base_reg_ reuse, w2==wT reuse, and live-wT control.
    std::vector<std::uint32_t> lit_bool = {
        // (a) 32-bit V8 2-map check: LDR w16, =map1; CMP w1, w16; CSET w8, eq;
        //     LDR w16, =map2; CMP w1, w16; CSET w9, eq; ORR w9, w8, w9; CBZ w9
        ldr_lit(false, 0, 16),                              // 0  ldr w16, =lit32_a (patched below)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 1  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 8),                // 2  cset w8, eq
        ldr_lit(false, 0, 16),                              // 3  ldr w16, =lit32_b (reuses lit_base_reg_!)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 4  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 9),                // 5  cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 6  orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 7  cbz w9, +2 (9)
        add_imm(true, false, false, 0, 0, 19),              // 8  add x0, x0, #19
        // (b) 64-bit AND + TBNZ #0 with w2 == wT (w16 reused as c2.rd!)
        add_imm(true, true, true, 2, 31, 5),                // 9  cmp x2, #5
        csel(false, false, 31, 10, 1, 31, 8),               // 10 cset w8, lt
        ldr_lit(true, 0, 16),                               // 11 ldr x16, =lit64_a (patched below)
        add_shift(true, true, true, 0, 16, 0, 3, 31),       // 12 cmp x3, x16
        csel(false, false, 31, 1, 1, 31, 16),               // 13 cset w16, eq (w2 == wT!)
        logic_shift(false, 0, 0, false, 8, 0, 16, 9),       // 14 and w9, w16, w8
        tbz(true, 0, 2, 9),                                 // 15 tbnz w9, #0, +2 (17)
        add_imm(true, false, false, 0, 0, 29),              // 16 add x0, x0, #29
        // Kill w8, w9, w16 on both paths:
        movw(false, 2, 0, 0, 8),                            // 17 mov w8, #0
        movw(false, 2, 0, 0, 9),                            // 18 mov w9, #0
        movw(false, 2, 0, 0, 16),                           // 19 mov w16, #0
        // (c) Control: w16 IS live after CBZ (must NOT elide load into w16!)
        add_imm(false, true, true, 1, 31, 7),               // 20 cmp w1, #7
        csel(false, false, 31, 1, 1, 31, 8),                // 21 cset w8, eq
        ldr_lit(false, 0, 16),                              // 22 ldr w16, =lit32_b (patched below)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 23 cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 9),                // 24 cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 9),        // 25 orr w9, w9, w8
        cbz(false, false, 2, 9),                            // 26 cbz w9, +2 (28)
        add_imm(true, false, false, 0, 0, 37),              // 27 add x0, x0, #37
        add_shift(true, false, false, 0, 16, 0, 0, 0),      // 28 add x0, x0, x16 (observes w16!)
        b(5),                                               // 29 b end (34)
        // Literal pool (same 4 KiB page):
        0x11223344u,                                        // 30 lit32_a
        0x55667788u,                                        // 31 lit32_b
        0x99aabbccu,                                        // 32 lit64_a lo
        0x00112233u,                                        // 33 lit64_a hi
        nop(),                                              // 34 end
    };
    lit_bool[0] = ldr_lit(false, 30 - 0, 16);
    lit_bool[3] = ldr_lit(false, 31 - 3, 16);
    lit_bool[11] = ldr_lit(true, 32 - 11, 16);
    lit_bool[22] = ldr_lit(false, 31 - 22, 16);
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x14100 + k);
        ctx.x[1] = (k % 3 == 0) ? 0x11223344u : (k % 3 == 1) ? 0x55667788u : 0x7u;
        ctx.x[2] = (k & 4) ? 2u : 9u;
        ctx.x[3] = (k & 2) ? 0x0011223399aabbccULL : 0x123456789abcdef0ULL;
        ctx.x[8] = 0xaaaaaaaa11111111ULL;
        ctx.x[9] = 0xbbbbbbbb22222222ULL;
        ctx.x[16] = 0xcccccccc33333333ULL;
        FX_CHECK(r.run(lit_bool, ctx, "wave u1b lit cset bool fusion " + std::to_string(k)));
    }

    // 3. U1a/U1b fallthrough-dead cold-taken materialization (V8 deopt exit idiom):
    //    both pinned and unpinned registers, ORR+CBZ -> exit (w1=0, w2=0, w3=0,
    //    wT=lit reload), AND+CBNZ -> exit (w1=1, w2=1, w3=1), and 32/64-bit CSETM
    //    -> CBNZ exit (0xffffffff / ~0ULL). Exercises BOTH fallthrough AND taken!
    std::vector<std::uint32_t> cold_deopt = {
        // Pin pressure on x19, x20:
        add_imm(true, false, false, 19, 19, 1),             // 0
        add_imm(true, false, false, 19, 19, 2),             // 1
        add_imm(true, false, false, 20, 20, 1),             // 2
        add_imm(true, false, false, 20, 20, 2),             // 3
        // (a) V8 2-map check with pinned w19, w20 + unpinned w16, exiting on CBZ!
        ldr_lit(false, 0, 16),                              // 4  ldr w16, =map1 (sets lit_base_reg_)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 5  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 19),               // 6  cset w19, eq (pinned!)
        ldr_lit(false, 0, 16),                              // 7  ldr w16, =map2 (same lit page!)
        add_shift(false, true, true, 0, 16, 0, 1, 31),      // 8  cmp w1, w16
        csel(false, false, 31, 1, 1, 31, 20),               // 9  cset w20, eq (pinned!)
        logic_shift(false, 1, 0, false, 19, 0, 20, 20),     // 10 orr w20, w20, w19
        cbz(false, false, 16, 20),                          // 11 cbz w20, deopt_exit (27 = out of region!)
        // Hot fallthrough kills w19, w20, w16:
        movw(false, 2, 0, 1, 19),                           // 12 mov w19, #1
        movw(false, 2, 0, 2, 20),                           // 13 mov w20, #2
        movw(false, 2, 0, 3, 16),                           // 14 mov w16, #3
        // (b) 32-bit CSETM w8 -> CBNZ exit (must materialize 0x00000000ffffffff on taken!)
        add_imm(false, true, true, 31, 2, 7),               // 15 cmp w2, #7
        csel(false, true, 31, 1, 0, 31, 8),                 // 16 csetm w8, eq
        cbz(false, true, 11, 8),                            // 17 cbnz w8, exit (28 = out of region!)
        movw(false, 2, 0, 4, 8),                            // 18 kills w8 on fallthrough
        // (c) 64-bit CSETM x9 -> CBNZ exit (must materialize 0xffffffffffffffff on taken!)
        add_imm(false, true, true, 31, 2, 8),               // 19 cmp w2, #8
        csel(true, true, 31, 1, 0, 31, 9),                  // 20 csetm x9, eq
        cbz(true, true, 8, 9),                              // 21 cbnz x9, exit (29 -> wait, target end!)
        movw(true, 2, 0, 5, 9),                             // 22 kills x9 on fallthrough
        b(4),                                               // 23 b end (27)
        // Literal pool (placed > 4 KiB away? Same block small test here; lit_base_pc_ also covers far):
        0x22334455u,                                        // 24 map1
        0x66778899u,                                        // 25 map2
        nop(),                                              // 26
        nop(),                                              // 27 end (stop target!)
    };
    cold_deopt[4] = ldr_lit(false, 24 - 4, 16);
    cold_deopt[7] = ldr_lit(false, 25 - 7, 16);
    cold_deopt[11] = cbz(false, false, 27 - 11, 20);
    cold_deopt[17] = cbz(false, true, 27 - 17, 8);
    cold_deopt[21] = cbz(true, true, 27 - 21, 9);
    for (unsigned k = 0; k < 12; ++k) {
        auto ctx = r.context(0x14200 + k);
        // k%3==2 triggers CBZ deopt exit -> oracle verifies exact w19=0, w20=0, w16=0x66778899!
        ctx.x[1] = (k % 3 == 0) ? 0x22334455u : (k % 3 == 1) ? 0x66778899u : 0x99999999u;
        // k/3 == 1 triggers 32-bit CSETM taken; k/3 == 2 triggers 64-bit CSETM taken!
        ctx.x[2] = (k / 3 == 1) ? 7u : (k / 3 == 2) ? 8u : 1u;
        ctx.x[8] = 0xdeadbeef11111111ULL;
        ctx.x[9] = 0xcafebabe22222222ULL;
        ctx.x[16] = 0x123456789abcdef0ULL;
        ctx.x[19] = 0x1111222233334444ULL;
        ctx.x[20] = 0x5555666677778888ULL;
        FX_CHECK(r.run(cold_deopt, ctx, "wave u1 cold-taken materialize " + std::to_string(k)));
    }
    r.machine.options.optimize = saved_opt;
}

// Regression: galias_resolve() allocating a spare host register must not leave
// lit_base_reg_ pointing at a clobbered register (e.g. rcx holding an earlier
// literal-pool address, reused by galias_resolve for `MOV x0, x3; ADD x3, ...`,
// then dropped from gc_ by `MOV w0, #2` before a subsequent `LDR w4, =lit`).
// Also tests 5-instruction `CSET; LDR_lit; CMP; CSET; ORR` resolving a galias
// whose destination is written at index + 4.
FX_TEST(core_galias_resolve_preserves_lit_base) {
    auto& r = runner();
    using namespace a64;
    const auto ldr_lit = [](bool x64_sz, std::int32_t word_off, unsigned rt) {
        return (x64_sz ? 0x58000000u : 0x18000000u) | ((static_cast<std::uint32_t>(word_off) & 0x7ffffu) << 5) | rt;
    };
    std::vector<std::uint32_t> prog = {
        // Fill the r8..r11 cache slots with live unpinned values so the literal
        // pool base lands in rcx (bit 1) — the first spare bit galias_resolve picks.
        add_imm(true, false, false, 3, 3, 5),               // 0  x3 += 5
        add_imm(true, false, false, 6, 6, 7),               // 1  x6 += 7
        add_imm(true, false, false, 7, 7, 9),               // 2  x7 += 9
        add_imm(true, false, false, 9, 9, 11),              // 3  x9 += 11
        ldr_lit(true, 0, 1),                                // 4  ldr x1, =lit1 (sets lit_base_reg_)
        ldr_lit(true, 0, 27),                               // 5  ldr x27, =lit2 (reuses lit_base_reg_)
        logic_shift(true, 1, 0, false, 3, 0, 31, 0),        // 6  mov x0, x3 (galias: x0 -> x3)
        add_imm(true, false, false, 3, 3, 17),              // 7  add x3, x3, #17 (triggers galias_resolve!)
        add_shift(true, false, false, 0, 0, 0, 1, 5),       // 8  add x5, x1, x0 (uses resolved x0)
        movw(false, 2, 0, 2, 0),                            // 9  mov w0, #2 (drops rcx from gc_!)
        ldr_lit(false, 0, 4),                               // 10 ldr w4, =lit3 (must NOT read stale rcx!)
        add_shift(true, false, false, 0, 4, 0, 5, 5),       // 11 add x5, x5, x4
        add_shift(true, false, false, 0, 6, 0, 7, 6),       // 12 keep x6, x7, x9, x27 live
        add_shift(true, false, false, 0, 9, 0, 27, 9),      // 13
        b(7),                                               // 14 jump past literal pool to nop (21)
        0u,                                                 // 15 padding for 8-byte alignment
        0x11223344u, 0x55667788u,                           // 16..17 lit1 (64-bit)
        0x99aabbccu, 0xddeeff00u,                           // 18..19 lit2 (64-bit)
        0x00123456u,                                        // 20 lit3 (32-bit)
        nop(),                                              // 21 end
    };
    prog[4] = ldr_lit(true, 16 - 4, 1);
    prog[5] = ldr_lit(true, 18 - 5, 27);
    prog[10] = ldr_lit(false, 20 - 10, 4);

    // 5-instruction try_fuse_cset_bool writing an aliased destination at index + 4.
    std::vector<std::uint32_t> galias_cset5 = {
        add_imm(true, false, false, 10, 10, 3),             // 0  x10 += 3 (cached in gc_)
        logic_shift(true, 1, 0, false, 10, 0, 31, 11),      // 1  mov x11, x10 (galias: x11 -> x10)
        add_imm(false, true, true, 31, 1, 5),               // 2  cmp w1, #5
        csel(false, false, 31, 1, 1, 31, 8),                // 3  cset w8, eq
        ldr_lit(false, 0, 16),                              // 4  ldr w16, =lit32
        add_shift(false, true, true, 0, 16, 0, 2, 31),      // 5  cmp w2, w16
        csel(false, false, 31, 1, 1, 31, 9),                // 6  cset w9, eq
        logic_shift(false, 1, 0, false, 8, 0, 9, 10),       // 7  orr w10, w9, w8 (writes x10 at index+4!)
        cbz(false, false, 2, 10),                           // 8  cbz w10, +2 (10)
        add_imm(true, false, false, 0, 0, 13),              // 9  x0 += 13
        movw(false, 2, 0, 0, 8),                            // 10 kill w8, w9, w10, w16
        movw(false, 2, 0, 0, 9),                            // 11
        movw(false, 2, 0, 0, 10),                           // 12
        movw(false, 2, 0, 0, 16),                           // 13
        add_shift(true, false, false, 0, 11, 0, 0, 0),      // 14 x0 += x11 (observes x11!)
        b(2),                                               // 15 jump past literal
        0x33445566u,                                        // 16 lit32
        nop(),                                              // 17 end
    };
    galias_cset5[4] = ldr_lit(false, 16 - 4, 16);

    const auto saved_opt = r.machine.options.optimize;
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (unsigned k = 0; k < 4; ++k) {
            auto ctx = r.context(0x15000 + static_cast<unsigned>(opt) * 16 + k);
            ctx.x[3] = 0x1000000000000000ULL + k * 0x100;   // unmapped pointer: stale deref would fault!
            ctx.x[6] = 100 + k;
            ctx.x[7] = 200 + k;
            ctx.x[9] = 300 + k;
            FX_CHECK(r.run(prog, ctx, "galias_resolve lit_base opt=" + std::to_string(opt) + " k=" + std::to_string(k)));
        }
        for (unsigned k = 0; k < 4; ++k) {
            auto ctx = r.context(0x15100 + static_cast<unsigned>(opt) * 16 + k);
            ctx.x[1] = (k & 1) ? 5u : 4u;
            ctx.x[2] = (k & 2) ? 0x33445566u : 0x11111111u;
            ctx.x[10] = 0x4242424200000000ULL + k;
            FX_CHECK(r.run(galias_cset5, ctx, "galias cset5 opt=" + std::to_string(opt) + " k=" + std::to_string(k)));
        }
    }
    r.machine.options.optimize = saved_opt;
}

// Narrow load (LDRB/LDRH) + CMP/TST/CBZ/CBNZ guard fusion: exact ZF/CF fusion,
// negative tests where N/V are observed or immediate exceeds narrow range,
// live-flags preservation across LDRB+CBZ, and precise fault PC.
FX_TEST(core_narrow_load_guard_fusion) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;
    const auto kill_w8 = movw(false, 2, 0, 0, 8);
    const auto kill_flags = add_imm(false, true, true, 31, 0, 0);   // cmp w0, #0 (makes prior NZCV dead)

    // 1. LDRB + CMP #imm (ZF/CF-only consumers: EQ, HS, HI) with dead w8.
    const std::vector<std::uint32_t> ldrb_cmp_eq_hs = {
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        add_imm(false, true, true, 31, 8, 0x80),            // cmp w8, #0x80
        bcond(2, 2),                                        // b.hs +2 (takes when byte >= 0x80)
        add_imm(true, false, false, 0, 0, 11),              // x0 += 11
        kill_w8,
        kill_flags,
        ldst_uimm(0, 1, 1, 1, 8),                           // ldrb w8, [x1, #1]
        add_imm(true, true, true, 31, 8, 0),                // cmp x8, #0
        bcond(0, 2),                                        // b.eq +2
        add_imm(true, false, false, 0, 0, 23),              // x0 += 23
        kill_w8,
        kill_flags,
        nop(),
    };

    // 2. LDRH + CMP #imm (HI/LS) and LDRB/LDRH + TST #imm (both sign-bit-clear and sign-bit-set).
    const std::vector<std::uint32_t> ldrh_cmp_and_tst = {
        ldst_uimm(1, 1, 1, 1, 8),                           // ldrh w8, [x1, #2]
        add_imm(false, true, true, 31, 8, 0x0500),          // cmp w8, #0x500
        bcond(8, 2),                                        // b.hi +2
        add_imm(true, false, false, 0, 0, 31),
        kill_w8,
        kill_flags,
        // LDRB + TST #0x0f (sign bit clear -> exact full NZCV even with live flags out!)
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        logic_imm(false, 3, false, 0, 3, 8, 31),            // tst w8, #0x0f
        bcond(1, 2),                                        // b.ne +2
        add_imm(true, false, false, 0, 0, 41),
        kill_w8,
        // LDRB + TST #0x80 (sign bit set -> fuses only for ZF/CF consumer EQ/NE)
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        logic_imm(false, 3, false, 25, 0, 8, 31),           // tst w8, #0x80 (ror 25 of 1 = 0x80)
        bcond(0, 2),                                        // b.eq +2
        add_imm(true, false, false, 0, 0, 53),
        kill_w8,
        kill_flags,
        // LDRH + TST #0x8000 (sign bit set, ZF/CF consumer NE)
        ldst_uimm(1, 1, 1, 1, 8),                           // ldrh w8, [x1, #2]
        logic_imm(false, 3, false, 17, 0, 8, 31),           // tst w8, #0x8000 (ror 17 of 1 = 0x8000)
        bcond(1, 2),                                        // b.ne +2
        add_imm(true, false, false, 0, 0, 67),
        kill_w8,
        kill_flags,
        nop(),
    };

    // 3. Negative cases: N/V consumers and out-of-range immediate MUST NOT mis-fuse!
    const std::vector<std::uint32_t> narrow_negative_nv = {
        // byte=0x00 vs 0x80: 32-bit CMP gives N=1,V=0; 8-bit cmp gives SF=1,OF=1!
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        add_imm(false, true, true, 31, 8, 0x80),            // cmp w8, #0x80
        bcond(11, 2),                                       // b.lt +2 (reads N^V!)
        add_imm(true, false, false, 0, 0, 101),
        // byte=0xff vs 1: 32-bit CMP gives N=0; 8-bit cmp gives SF=1!
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        add_imm(false, true, true, 31, 8, 1),               // cmp w8, #1
        bcond(4, 2),                                        // b.mi +2 (reads N!)
        add_imm(true, false, false, 0, 0, 103),
        // byte=0x80 TST #0x80: 32-bit TST gives N=0; 8-bit test gives SF=1!
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        logic_imm(false, 3, false, 25, 0, 8, 31),           // tst w8, #0x80
        bcond(4, 2),                                        // b.mi +2 (reads N!)
        add_imm(true, false, false, 0, 0, 107),
        // Out-of-range immediate for LDRB (#0x100): must never truncate to 0!
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        add_imm(false, true, true, 31, 8, 0x100),           // cmp w8, #0x100
        bcond(0, 2),                                        // b.eq +2 (always false!)
        add_imm(true, false, false, 0, 0, 109),
        kill_w8,
        kill_flags,
        nop(),
    };

    // 4. LDRB/LDRH + CBZ/CBNZ (including live flags preserved across LDRB + CBZ!).
    const std::vector<std::uint32_t> narrow_cbz = {
        add_imm(false, true, true, 31, 2, 5),               // cmp w2, #5 (flags live across LDRB+CBZ!)
        ldst_uimm(0, 1, 0, 1, 8),                           // ldrb w8, [x1]
        cbz(false, false, 2, 8),                            // cbz w8, +2
        add_imm(true, false, false, 0, 0, 7),
        kill_w8,
        csel(true, false, 3, 1, 0, 4, 5),                   // csel x5, x4, x3, eq (observes live cmp w2, #5!)
        ldst_uimm(1, 1, 1, 1, 8),                           // ldrh w8, [x1, #2]
        cbz(true, true, 2, 8),                              // cbnz x8, +2
        add_imm(true, false, false, 0, 0, 13),
        kill_w8,
        nop(),
    };

    const std::uint8_t byte_vals[] = {0x00, 0x01, 0x7f, 0x80, 0xff};
    const std::uint16_t half_vals[] = {0x0000, 0x0500, 0x0501, 0x7fff, 0x8000, 0xffff};
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (std::size_t i = 0; i < std::size(byte_vals); ++i) {
            auto* mem = reinterpret_cast<std::uint8_t*>(r.data_base());
            mem[0] = byte_vals[i];
            mem[1] = (i & 1) ? 0x00 : 0x42;
            const std::uint16_t h = half_vals[i % std::size(half_vals)];
            std::memcpy(mem + 2, &h, 2);
            auto ctx = r.context(0x17000 + static_cast<unsigned>(opt) * 32 + static_cast<unsigned>(i));
            ctx.x[1] = r.data_base();
            ctx.x[2] = (i & 1) ? 5u : 9u;
            ctx.x[8] = 0xfeedfacecafebeefULL;
            FX_CHECK(r.run(ldrb_cmp_eq_hs, ctx, "narrow ldrb cmp opt=" + std::to_string(opt)));
            FX_CHECK(r.run(ldrh_cmp_and_tst, ctx, "narrow ldrh cmp/tst opt=" + std::to_string(opt)));
            FX_CHECK(r.run(narrow_negative_nv, ctx, "narrow negative N/V opt=" + std::to_string(opt)));
            FX_CHECK(r.run(narrow_cbz, ctx, "narrow ldrb/ldrh cbz opt=" + std::to_string(opt)));
        }
    }
    r.machine.options.optimize = saved_opt;

    // Fault-PC exactness: faults on fused narrow CMP/TST/CBZ report the load PC with w8 unchanged.
    // Run under optimize = 1 so region-wide liveness enables LDRB+CBZ fusion and verifies that
    // live host flags from CMP are materialized to ctx->nzcv before the faulting compare.
    if (core::isel_on(core::isel_no_fold)) {
        r.machine.options.optimize = 1;
        check_fold_fault({ldst_uimm(0, 1, 0, 9, 8), add_imm(false, true, true, 31, 8, 0x41), bcond(0, 2),
                          add_imm(true, false, false, 0, 0, 1), kill_w8, kill_flags},
                         0, "fault on fused ldrb + cmp", true);
        check_fold_fault({ldst_uimm(0, 1, 0, 9, 8), logic_imm(false, 3, false, 0, 3, 8, 31), bcond(1, 2),
                          add_imm(true, false, false, 0, 0, 1), kill_w8, kill_flags},
                         0, "fault on fused ldrb + tst", true);
        check_fold_fault({add_imm(false, true, true, 31, 2, 5), ldst_uimm(0, 1, 0, 9, 8), cbz(false, false, 2, 8),
                          add_imm(true, false, false, 0, 0, 1), kill_w8},
                         1, "fault on fused ldrb + cbz with live flags", true);
        r.machine.options.optimize = saved_opt;
    }
}

// Single-predecessor and unanimous-merge constant & ADRP reuse (while clearing
// at non-unanimous merges and never caching mutable GOT loads).
FX_TEST(core_single_pred_constant_and_adrp_reuse) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;
    const auto add = [](unsigned rd, unsigned rn, unsigned imm) {
        return add_imm(true, false, false, rd, rn, imm);
    };

    // 1. Single-pred constant propagation + unanimous merge vs non-unanimous merge.
    const std::vector<std::uint32_t> const_single_pred = {
        movw(true, 2, 0, 0x55, 14),                         // 0: x14 = 0x55
        cbz(true, false, 3, 1),                             // 1: cbz x1, 4 (single-pred block!)
        add_shift(true, false, false, 0, 14, 0, 2, 2),      // 2: x2 += x14
        b(2),                                               // 3: b 5
        add_shift(true, false, false, 0, 14, 0, 3, 3),      // 4: (single pred=1) x3 += x14
        nop(),                                              // 5: merge
    };
    const std::vector<std::uint32_t> const_unanimous_merge = {
        movw(true, 2, 0, 0x77, 14),                         // 0: x14 = 0x77
        cbz(true, false, 2, 1),                             // 1: cbz x1, 3
        add(4, 4, 1),                                       // 2: doesn't touch x14
        add_shift(true, false, false, 0, 14, 0, 2, 2),      // 3: merge (both preds have x14=0x77)
        nop(),
    };
    const std::vector<std::uint32_t> const_divergent_merge = {
        movw(true, 2, 0, 0x55, 14),                         // 0: x14 = 0x55
        cbz(true, false, 2, 1),                             // 1: cbz x1, 3
        movw(true, 2, 0, 0xaa, 14),                         // 2: x14 = 0xaa (divergent!)
        add_shift(true, false, false, 0, 14, 0, 2, 2),      // 3: merge (must NOT assume 0x55 or 0xaa!)
        nop(),
    };

    // 2. Single-pred ADRP reuse & delta LEA (only 1 guest_address_imm64 fixup).
    const std::vector<std::uint32_t> adrp_single_pred = {
        adr(true, 3, 8),                                    // 0: adrp x8, page+3
        cbz(true, false, 3, 1),                             // 1: cbz x1, 4 (single-pred)
        add(2, 8, 0x10),                                    // 2: x2 = x8 + 0x10
        b(3),                                               // 3: b 6
        adr(true, 3, 8),                                    // 4: redundant adrp x8, page+3 (elided!)
        adr(true, 5, 9),                                    // 5: adrp x9, page+5 (lea from x8!)
        nop(),                                              // 6
    };

    // 3. Non-unanimous ADRP merge must NOT elide the merge's ADRP.
    const std::vector<std::uint32_t> adrp_divergent_merge = {
        adr(true, 3, 8),                                    // 0: adrp x8, page+3
        cbz(true, false, 2, 1),                             // 1: cbz x1, 3
        adr(true, 7, 8),                                    // 2: adrp x8, page+7
        adr(true, 3, 8),                                    // 3: merge -> MUST still set x8 = page+3!
        nop(),
    };

    // 4. GOT-like load overwrites ADRP register: must NEVER cache the load as an ADRP!
    const std::vector<std::uint32_t> adrp_got_load = {
        adr(true, 3, 8),                                    // 0: adrp x8, page+3
        ldst_uimm(3, 1, 0, 1, 8),                           // 1: ldr x8, [x1] (overwrites x8 with memory!)
        adr(true, 3, 9),                                    // 2: adrp x9, page+3 (must NOT reuse x8!)
        add_shift(true, false, false, 0, 9, 0, 8, 0),       // 3: x0 = x8 + x9
        nop(),
    };

    // 5. Folded ADRP+ADD into other reg must NOT let a later ADRP read the unwritten temp!
    const std::vector<std::uint32_t> adrp_folded_temp = {
        adr(true, 3, 8),                                    // 0: adrp x8, page+3 (folded into x10!)
        add(10, 8, 0x164),                                  // 1: add x10, x8, #0x164
        adr(true, 5, 8),                                    // 2: adrp x8, page+5 (kills x8; must NOT read stale x8!)
        add_shift(true, false, false, 0, 10, 0, 8, 0),      // 3: x0 = x8 + x10
        nop(),
    };

    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (std::uint64_t branch : {0ull, 1ull}) {
            auto ctx = r.context(0x17200 + static_cast<unsigned>(opt) * 8 + static_cast<unsigned>(branch));
            ctx.x[1] = branch;
            FX_CHECK(r.run(const_single_pred, ctx, "const single-pred"));
            FX_CHECK(r.run(const_unanimous_merge, ctx, "const unanimous merge"));
            FX_CHECK(r.run(const_divergent_merge, ctx, "const divergent merge"));
            FX_CHECK(r.run(adrp_single_pred, ctx, "adrp single-pred"));
            FX_CHECK(r.run(adrp_divergent_merge, ctx, "adrp divergent merge"));
            ctx.x[1] = r.data_base();
            *reinterpret_cast<std::uint64_t*>(r.data_base()) = 0x123456789abcdef0ULL ^ branch;
            FX_CHECK(r.run(adrp_got_load, ctx, "adrp got load non-cached"));
            FX_CHECK(r.run(adrp_folded_temp, ctx, "adrp folded temp non-reuse"));
        }
    }
    r.machine.options.optimize = saved_opt;

    // Verify fixup reduction on adrp_single_pred when folding is enabled.
    if (core::isel_on(core::isel_no_fold)) {
        const auto reg = translate_words(adrp_single_pred, false);
        std::size_t adr_fixups = 0;
        for (const auto& f : reg.fixups)
            if (f.kind == FixupKind::guest_address_imm64 && f.value >= (r.program_base() & ~0xfffULL) + 3 * 4096)
                ++adr_fixups;
        FX_CHECK_EQ(adr_fixups, 1u);
    }
}

// CSEL/CSINC/CSINV/CSNEG destructive destination (Rd == Rm, Rd == Rn, Rd == Rn == Rm,
// Rn == XZR, dead-source handoff) for both 32-bit (upper-half zeroing) and 64-bit,
// pinned and unpinned registers, host and context flags.
FX_TEST(core_csel_csinc_destructive_dest) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;

    for (const bool wide : {false, true}) {
        const std::vector<std::uint32_t> prog = {
            // Heat x4, x5, x6 so some are pinned while x10, x11, x12 stay unpinned cached.
            add_imm(wide, false, false, 4, 4, 1),
            add_imm(wide, false, false, 5, 5, 2),
            add_imm(wide, false, false, 6, 6, 3),
            add_imm(wide, false, false, 10, 10, 5),
            add_imm(wide, false, false, 11, 11, 7),
            // Host flags: Rd == Rm, Rd == Rn, Rd == Rn == Rm, Rn == XZR (pinned + unpinned)
            add_shift(true, true, true, 0, 2, 0, 1, 31),       // cmp x1, x2
            csel(wide, false, 5, 0, 0, 4, 5),                  // csel x5, x4, x5, eq   (Rd == Rm)
            csel(wide, false, 6, 1, 0, 4, 4),                  // csel x4, x4, x6, ne   (Rd == Rn)
            csel(wide, false, 5, 12, 0, 31, 6),                // csel x6, xzr, x5, gt  (Rn == XZR, cond >= 8)
            csel(wide, false, 10, 2, 0, 10, 10),               // csel x10, x10, x10, hs (Rd == Rn == Rm)
            csel(wide, false, 11, 13, 0, 10, 11),              // csel x11, x10, x11, le (unpinned Rd == Rm)
            csel(wide, false, 11, 8, 1, 10, 11),               // csinc x11, x10, x11, hi (unpinned Rd == Rm)
            csel(wide, false, 10, 9, 1, 10, 10),               // csinc x10, x10, x10, ls (unpinned CINC Rd == Rn == Rm)
            csel(wide, true, 11, 0, 0, 10, 11),                // csinv x11, x10, x11, eq (unpinned Rd == Rm)
            csel(wide, true, 11, 1, 1, 10, 11),                // csneg x11, x10, x11, ne (unpinned Rd == Rm)
            // Dead-source handoff: x10, x11 overwritten next -> handoff to x12, x13
            csel(wide, false, 11, 12, 0, 10, 12),              // csel x12, x10, x11, gt
            csel(wide, false, 10, 11, 1, 4, 13),               // csinc x13, x4, x10, lt
            movw(true, 2, 0, 0, 10),
            movw(true, 2, 0, 0, 11),
            // Force context flags via a shift before CSEL with cond >= 8.
            add_shift(true, true, true, 0, 2, 0, 1, 31),       // cmp x1, x2
            logic_shift(true, 2, 0, false, 6, 0, 5, 7),        // eor x7, x5, x6
            csel(wide, false, 12, 12, 0, 13, 12),              // csel x12, x13, x12, gt (ctx flags, Rd == Rm)
            csel(wide, false, 13, 13, 0, 12, 12),              // csel x12, x12, x13, le (ctx flags, Rd == Rn)
            csel(wide, false, 13, 11, 1, 31, 14),              // csinc x14, xzr, x13, lt (ctx flags, Rn == XZR)
            nop(),
        };
        for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
            r.machine.options.optimize = opt;
            const std::uint64_t pairs[][2] = {{10, 10}, {10, 20}, {20, 10}, {~0ull, 1}};
            for (std::size_t k = 0; k < std::size(pairs); ++k) {
                auto ctx = r.context(0x17400 + (wide ? 64u : 0u) + static_cast<unsigned>(opt) * 16 + static_cast<unsigned>(k));
                ctx.x[1] = pairs[k][0];
                ctx.x[2] = pairs[k][1];
                // Dirty high 32 bits to verify 32-bit CSEL/CSINC unconditionally zeroes upper half!
                for (unsigned reg : {4u, 5u, 6u, 10u, 11u, 12u, 13u, 14u})
                    ctx.x[reg] = 0xdeadbeef00000000ULL | (reg * 0x1111u + k);
                FX_CHECK(r.run(prog, ctx, std::string("csel/csinc destructive ") + (wide ? "64" : "32")));
            }
        }
    }
    r.machine.options.optimize = saved_opt;
}

// UXTW of a register that every path to it wrote as a W (or narrower) value
// needs no extension; one path with unknown upper bits brings it back.
FX_TEST(isel_zero_extension_across_blocks) {
    using namespace a64;
    auto& r = runner();
    const auto program = [](bool wide_arm) {
        return std::vector<std::uint32_t>{
            cbz(true, false, 3, 1),                                          // cbz x1, B
            logic_shift(wide_arm, 1, 0, false, 7, 0, 31, 5),                 // A: mov w5/x5, w7/x7
            b(2),                                                            // b J
            ldst_uimm(0, 1, 3, 16, 5),                                       // B: ldrb w5, [x16, #3]
            ldst_reg(0, 1, 5, 2, false, 16, 6),                              // J: ldrb w6, [x16, w5, uxtw]
            add_ext(true, false, false, 5, 2, 0, 2, 8),                      // add x8, x2, w5, uxtw
        };
    };
    const std::vector<std::uint32_t> loop = {
        movw(false, 2, 0, 4, 12),                                            // mov w12, #4
        ldst_reg(0, 1, 5, 2, false, 16, 6),                                  // L: ldrb w6, [x16, w5, uxtw] (x5 unknown at first)
        ldst_uimm(0, 1, 5, 16, 5),                                           // ldrb w5, [x16, #5]
        add_imm(true, true, true, 12, 12, 1),                                // subs x12, x12, #1
        bcond(1, -3),                                                        // b.ne L
    };
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (unsigned k = 0; k < 4; ++k) {
            auto ctx = r.context(0x17500 + k);
            ctx.x[1] = k & 1;
            ctx.x[5] = ctx.x[7] = 0xdeadbeef00000010ULL + k;
            FX_CHECK(r.run(program(false), ctx, "uxtw of W results"));
            FX_CHECK(r.run(program(true), ctx, "uxtw of an X value on one path"));
            FX_CHECK(r.run(loop, ctx, "uxtw in a loop"));
        }
    }
    r.machine.options.optimize = -1;
    if (core::isel_on(core::isel_no_zext))
        FX_CHECK(translate_words(program(false), true).code.size() < translate_words(program(true), true).code.size());
}

// LDP from the stack loads pinned registers directly: a 16-byte slot lies in
// one page, so either both words fault or neither, and no register changes.
FX_TEST(isel_stack_pair_faults_are_exact) {
    using namespace a64;
    const std::vector<std::uint32_t> offset = {
        add_imm(true, false, false, 19, 19, 5),                              // add x19, x19, #5
        add_imm(true, false, false, 20, 20, 3),                              // add x20, x20, #3
        add_imm(true, false, false, 31, 9, 0),                               // mov sp, x9
        ldst_pair(2, 2, true, 2, 20, 31, 19),                                // ldp x19, x20, [sp, #16]
        add_shift(true, false, false, 0, 20, 0, 19, 1),                      // add x1, x19, x20
    };
    check_fold_fault(offset, 2, "ldp from sp", false, 4096, 4096);
    check_fold_fault(offset, 2, "ldp from sp, next page", false, 4096 - 16, 4096);
    auto post = offset;
    post[3] = ldst_pair(2, 1, true, 4, 20, 31, 19);                          // ldp x19, x20, [sp], #32
    check_fold_fault(post, 2, "ldp from sp, post-index", false, 4096, 4096);
}

// Values computed in different orders on the two arms of a diamond: kept in
// registers at the join (merge_values), and with the register hints without
// a move (merge_host).
FX_TEST(core_merge_points_place_values) {
    using namespace a64;
    auto& r = runner();
    const std::vector<std::uint32_t> diamond = {
        cbz(true, false, 4, 1),                                              // cbz x1, B
        add_imm(true, false, false, 5, 2, 1),                                // A: add x5, x2, #1
        add_imm(true, false, false, 6, 3, 2),                                // add x6, x3, #2
        b(3),                                                                // b J
        add_imm(true, false, false, 6, 3, 7),                                // B: add x6, x3, #7
        add_imm(true, false, false, 5, 2, 9),                                // add x5, x2, #9
        add_shift(true, false, false, 0, 6, 0, 5, 7),                        // J: add x7, x5, x6
        logic_shift(true, 2, 0, false, 6, 0, 5, 8),                          // eor x8, x5, x6
        add_shift(true, false, false, 0, 7, 0, 5, 5),                        // add x5, x5, x7
        add_shift(true, false, false, 0, 8, 0, 6, 6),                        // add x6, x6, x8
    };
    std::size_t sizes[3]{};
    for (unsigned k = 0; k < 3; ++k) {   // both, no hints, neither
        auto o = core::default_plan_overrides();
        o.no_pins = true;   // x5 and x6 in the register cache
        o.no_merge_hosts = k != 0;
        o.no_merge_moves = k == 2;
        core::set_overrides_for_testing(&o);
        sizes[k] = translate_words(diamond, true).code.size();
        for (unsigned arm = 0; arm < 2; ++arm) {
            auto ctx = r.context(0x17600 + arm);
            ctx.x[1] = arm;
            FX_CHECK(r.run(diamond, ctx, "merge values " + std::to_string(k)));
        }
        core::set_overrides_for_testing(nullptr);
    }
    if (std::getenv("TRANSMUTE_FX_CORE")) return;
    FX_CHECK(sizes[0] < sizes[1]);
    FX_CHECK(sizes[1] < sizes[2]);
}

// Wave 11: SDIV/UDIV + MSUB fusion (adjacent and interleaved 3/4-insn Cycles
// schedules), constant-divisor fast paths, and direct rax/rdx binding.
FX_TEST(core_wave11_sdiv_udiv_msub_fusion) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;
    const auto sdiv = [](bool sf, unsigned rd, unsigned rn, unsigned rm) { return dp2(sf, 3, rm, rn, rd); };
    const auto udiv = [](bool sf, unsigned rd, unsigned rn, unsigned rm) { return dp2(sf, 2, rm, rn, rd); };
    const auto msub = [](bool sf, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
        return dp3(sf, 0, true, rm, ra, rn, rd);
    };

    for (const bool wide : {false, true}) {
        // 1. Adjacent SDIV/UDIV + MSUB: dead q (b.rd == d.rd and b.rd != d.rd), live q (divmod),
        //    pinned and unpinned, plus live flags preserved across the fused pair.
        const std::vector<std::uint32_t> adj_prog = {
            add_imm(true, false, false, 19, 19, 0),            // keep x19/x20/x21 hot (pinned)
            add_imm(true, false, false, 20, 20, 0),
            add_imm(true, false, false, 21, 21, 0),
            // Live flags across SDIV+MSUB (b.rd == d.rd, dead quotient)
            add_shift(true, true, true, 0, 2, 0, 1, 31),       // cmp x1, x2
            sdiv(wide, 8, 19, 20),                             // sdiv q8 = x19 / x20
            msub(wide, 8, 8, 20, 19),                          // msub r8 = x19 - q8 * x20
            csel(true, false, 2, 12, 0, 1, 22),                // csel x22, x1, x2, gt (observes cmp!)
            // Adjacent SDIV+MSUB with distinct dead quotient (x9 overwritten) & swapped MSUB operands (rm, rn)
            sdiv(wide, 9, 19, 20),
            msub(wide, 10, 20, 9, 19),
            movw(true, 2, 0, 7, 9),
            // Adjacent SDIV+MSUB with BOTH quotient and remainder live (divmod, unpinned + pinned)
            sdiv(wide, 21, 19, 20),
            msub(wide, 11, 21, 20, 19),
            // Adjacent UDIV+MSUB (dead q and live q)
            udiv(wide, 12, 19, 20),
            msub(wide, 12, 12, 20, 19),
            udiv(wide, 13, 19, 20),
            msub(wide, 14, 13, 20, 19),
            // Negative aliasing safety: d.rd == d.rn and d.rd == d.rm MUST NOT fuse!
            add_imm(wide, false, false, 4, 19, 0),
            sdiv(wide, 4, 4, 20),
            msub(wide, 5, 4, 20, 4),                           // ra reads q, NOT original dividend!
            add_imm(wide, false, false, 6, 20, 0),
            sdiv(wide, 6, 19, 6),
            msub(wide, 7, 6, 6, 19),                           // rm reads q, NOT original divisor!
            nop(),
        };

        // 2. Interleaved 4-insn (sdiv1; sdiv2; msub1; msub2) and 3-insn (sdiv1; sdiv2; msub1)
        //    Blender Cycles schedules (both shared divisor and distinct divisors, dead & live q),
        //    plus negative interfering schedule that must NOT reorder.
        const std::vector<std::uint32_t> interleaved_prog = {
            // 4-insn disjoint SDIV pair (dead q1, live q2, r1 overwrites divisor d1)
            add_imm(wide, false, false, 9, 20, 0),
            add_imm(wide, false, false, 10, 19, 0),
            add_imm(wide, false, false, 12, 21, 0),
            add_imm(wide, false, false, 13, 22, 0),
            sdiv(wide, 11, 10, 9),                             // q1 = x10 / x9
            sdiv(wide, 14, 12, 13),                            // q2 = x12 / x13
            msub(wide, 9, 11, 9, 10),                          // r1 = x10 % x9
            msub(wide, 12, 14, 13, 12),                        // r2 = x12 % x13
            movw(true, 2, 0, 3, 11),                           // kill q1 (q2 stays live!)
            // 4-insn UDIV pair sharing divisor x20
            udiv(wide, 4, 19, 20),
            udiv(wide, 5, 21, 20),
            msub(wide, 6, 4, 20, 19),
            msub(wide, 7, 5, 20, 21),
            // 3-insn interleaved (sdiv1; sdiv2; msub1) with no msub2
            sdiv(wide, 23, 19, 20),
            udiv(wide, 24, 21, 22),
            msub(wide, 25, 23, 20, 19),
            // Negative interfering 3-insn: d2 reads b1.rd (must NOT reorder msub1 above sdiv2!)
            add_imm(wide, false, false, 15, 20, 0),
            sdiv(wide, 16, 19, 15),
            sdiv(wide, 17, 21, 15),
            msub(wide, 15, 16, 15, 19),                        // writes x15, which d2 reads!
            nop(),
        };

        // 3. Constant-divisor fast paths for both plain SDIV/UDIV and fused SDIV/UDIV+MSUB:
        //    divisors 0, 1, -1, 2, 16, 256, 65536 (powers of 2), 7, -3.
        const std::vector<std::uint32_t> const_div_prog = {
            // d = 0
            movw(wide, 2, 0, 0, 8),
            sdiv(wide, 9, 19, 8),
            msub(wide, 10, 9, 8, 19),
            udiv(wide, 11, 19, 8),
            // d = 1
            movw(wide, 2, 0, 1, 8),
            sdiv(wide, 12, 19, 8),
            msub(wide, 13, 12, 8, 19),
            udiv(wide, 14, 19, 8),
            // d = -1 (tests INT_MIN / -1 wrapping!)
            movw(wide, 0, 0, 0, 8),                            // movn #0 == -1
            sdiv(wide, 15, 19, 8),
            msub(wide, 16, 15, 8, 19),
            sdiv(wide, 17, 19, 8),
            // d = 256 (UDIV power of 2 -> shr + movzx)
            movw(wide, 2, 0, 256, 8),
            udiv(wide, 4, 19, 8),
            msub(wide, 5, 4, 8, 19),
            // d = 16 (UDIV power of 2 -> shr + and)
            movw(wide, 2, 0, 16, 8),
            udiv(wide, 6, 19, 8),
            msub(wide, 7, 6, 8, 19),
            // d = 7 (safe non-trapping constant)
            movw(wide, 2, 0, 7, 8),
            sdiv(wide, 23, 19, 8),
            msub(wide, 24, 23, 8, 19),
            udiv(wide, 25, 19, 8),
            nop(),
        };

        const std::uint64_t nums[] = {
            0ull, 1ull, ~0ull, 7ull, 0x80000000ull, 0x7fffffffull, 0x8000000000000000ull,
            0x7fffffffffffffffull, 0xdeadbeef12345678ull, static_cast<std::uint64_t>(-1234567LL),
        };
        const std::uint64_t divs[] = {0ull, 1ull, ~0ull, 2ull, 3ull, static_cast<std::uint64_t>(-3LL), 0x80000000ull};
        for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
            r.machine.options.optimize = opt;
            for (std::size_t ni = 0; ni < std::size(nums); ++ni) {
                for (std::size_t di = 0; di < std::size(divs); ++di) {
                    auto ctx = r.context(0x18000 + (wide ? 256u : 0u) + static_cast<unsigned>(opt) * 128u +
                                         static_cast<unsigned>(ni * 8 + di));
                    ctx.x[19] = nums[ni];
                    ctx.x[20] = divs[di];
                    ctx.x[21] = nums[(ni + 3) % std::size(nums)];
                    ctx.x[22] = divs[(di + 2) % std::size(divs)];
                    ctx.x[1] = ni;
                    ctx.x[2] = di;
                    FX_CHECK(r.run(adj_prog, ctx, "wave11 adj div+msub"));
                    FX_CHECK(r.run(interleaved_prog, ctx, "wave11 interleaved div+msub"));
                }
                auto ctx = r.context(0x18400 + (wide ? 64u : 0u) + static_cast<unsigned>(opt) * 16u + static_cast<unsigned>(ni));
                ctx.x[19] = nums[ni];
                FX_CHECK(r.run(const_div_prog, ctx, "wave11 const div+msub"));
            }
        }
    }
    r.machine.options.optimize = saved_opt;

    // Verify fused SDIV+MSUB eliminates imul (0x0f 0xaf) when folding is enabled.
    if (core::isel_on(core::isel_no_fold)) {
        const auto reg = translate_words(
            {sdiv(false, 8, 19, 20), msub(false, 8, 8, 20, 19), nop()}, true);
        FX_CHECK(!contains(reg, {0x0f, 0xaf}));
    }
}

// Wave 11: NEG/NEGS via x86 NEG, flag-free sub_value, SUB Rd, Rn, Rd (neg+add),
// shifted ADD/SUB direct-into-dest, and extended ADD/SUB direct widening.
FX_TEST(core_wave11_neg_sub_and_ext_alu) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;

    for (const bool wide : {false, true}) {
        const std::vector<std::uint32_t> prog = {
            // In-place NEG (dead flags), distinct NEG, dead-source handoff NEG, shifted NEG
            add_shift(wide, true, false, 0, 8, 0, 31, 8),      // neg r8, r8
            add_shift(wide, true, false, 0, 8, 0, 31, 9),      // neg r9, r8
            add_shift(wide, true, false, 0, 9, 0, 31, 10),     // neg r10, r9 (r9 dead next!)
            movw(true, 2, 0, 0, 9),
            add_shift(wide, true, false, 0, 10, 3, 31, 11),    // neg r11, r10, lsl #3
            add_shift(wide, true, false, 2, 11, 2, 31, 12),    // neg r12, r11, asr #2
            add_shift(wide, true, false, 0, 31, 0, 31, 13),    // neg r13, xzr
            // Flag-preserving NEG (live flags from CMP observed by CSEL)
            add_shift(wide, true, true, 0, 2, 0, 1, 31),       // cmp r1, r2
            add_shift(wide, true, false, 0, 8, 0, 31, 8),      // neg r8, r8 (live flags!)
            add_shift(wide, true, false, 0, 8, 4, 31, 14),     // neg r14, r8, lsl #4 (live flags!)
            csel(true, false, 2, 11, 0, 1, 15),                // csel x15, x1, x2, lt
            // NEGS: check all 4 flags (N, Z, C, V) via CSEL/ADC + shifted NEGS + NEGS XZR
            add_shift(wide, true, true, 0, 19, 0, 31, 19),     // negs r19, r19
            csel(true, false, 2, 4, 0, 1, 4),                  // mi (N)
            csel(true, false, 2, 0, 0, 1, 5),                  // eq (Z)
            csel(true, false, 2, 2, 0, 1, 6),                  // cs (C: 1 iff src==0)
            csel(true, false, 2, 6, 0, 1, 7),                  // vs (V: 1 iff src==INT_MIN)
            add_shift(wide, true, true, 0, 20, 2, 31, 21),     // negs r21, r20, lsl #2
            csel(true, false, 2, 12, 0, 1, 22),                // gt
            add_shift(wide, true, true, 0, 31, 0, 31, 23),     // negs r23, xzr (Z=1, C=1)
            adc(wide, false, false, 23, 22, 23),               // adc observes C=1
            // SUB Rd, Rn, Rd (neg+add in-place) + shifted ADD/SUB (dead & live flags)
            add_shift(wide, true, false, 0, 8, 0, 1, 8),       // sub r8, r1, r8
            add_shift(wide, false, false, 0, 10, 4, 8, 10),    // add r10, r8, r10, lsl #4
            add_shift(wide, true, false, 0, 10, 3, 8, 11),     // sub r11, r8, r10, lsl #3
            add_shift(wide, true, true, 0, 2, 0, 1, 31),       // cmp r1, r2 (live flags!)
            add_shift(wide, true, false, 0, 10, 3, 8, 12),     // sub r12, r8, r10, lsl #3 (live flags!)
            add_shift(wide, false, false, 0, 10, 5, 8, 13),    // add r13, r8, r10, lsl #5 (live flags!)
            add_shift(wide, true, false, 0, 10, 0, 8, 10),     // sub r10, r8, r10 (live flags, rd==rm!)
            csel(true, false, 2, 10, 0, 1, 24),                // ge
            // Extended ADD/SUB (uxtw/sxtw/uxtb/sxtb/uxth/sxth, shifts 0..4, dead & live flags)
            add_ext(wide, false, false, 19, 6, 3, 1, 25),      // add r25, r1, w19, sxtw #3
            add_ext(wide, false, false, 19, 6, 4, 1, 26),      // add r26, r1, w19, sxtw #4
            add_ext(wide, true, false, 19, 6, 3, 1, 27),       // sub r27, r1, w19, sxtw #3
            add_ext(wide, true, false, 20, 0, 2, 1, 28),       // sub r28, r1, w20, uxtb #2
            add_shift(wide, true, true, 0, 2, 0, 1, 31),       // cmp r1, r2 (live flags!)
            add_ext(wide, true, false, 19, 6, 3, 1, 27),       // sub r27, r1, w19, sxtw #3 (live flags!)
            add_ext(wide, false, false, 20, 5, 1, 1, 20),      // add r20, r1, w20, sxth #1 (rd==rm!)
            csel(true, false, 2, 13, 0, 1, 29),                // le
            nop(),
        };
        const std::uint64_t vals[] = {
            0ull, 1ull, ~0ull, 0x80000000ull, 0x7fffffffull, 0x8000000000000000ull,
            0xdeadbeef80000000ull, 0x123456789abcdef0ull,
        };
        for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
            r.machine.options.optimize = opt;
            for (std::size_t i = 0; i < std::size(vals); ++i) {
                auto ctx = r.context(0x18600 + (wide ? 64u : 0u) + static_cast<unsigned>(opt) * 16u + static_cast<unsigned>(i));
                ctx.x[1] = vals[(i + 2) % std::size(vals)];
                ctx.x[2] = vals[(i + 5) % std::size(vals)];
                ctx.x[8] = vals[i];
                ctx.x[19] = vals[i];
                ctx.x[20] = vals[(i + 1) % std::size(vals)];
                FX_CHECK(r.run(prog, ctx, "wave11 neg/sub/ext"));
            }
        }
    }
    r.machine.options.optimize = saved_opt;
}

// Wave 11: BMI2 BFI/BFXIL/BFC/SBFX, 32-bit zero-extend elision (positive and
// dirty-upper negative), MADD/MSUB/MNEG/SMADDL/UMADDL, CCMN #imm, CSET/CINC.
FX_TEST(core_wave11_bitfield_zext_dp3_ccmp) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;

    for (const bool wide : {false, true}) {
        const unsigned bits = wide ? 64u : 32u;
        const auto bfi = [&](unsigned rd, unsigned rn, unsigned pos, unsigned len) {
            return bitfield(wide, 1, (bits - pos) & (bits - 1), len - 1, rn, rd);
        };
        const auto bfxil = [&](unsigned rd, unsigned rn, unsigned lsb, unsigned len) {
            return bitfield(wide, 1, lsb, lsb + len - 1, rn, rd);
        };
        const std::vector<std::uint32_t> bf_prog = {
            // Live flags across BMI2 BFI/BFXIL/BFC!
            add_shift(true, true, true, 0, 2, 0, 1, 31),       // cmp x1, x2
            bfi(8, 9, 16, 16),                                 // bfi r8, r9, #16, #16 (rn != rd)
            bfi(10, 10, 8, 8),                                 // bfi r10, r10, #8, #8 (rn == rd!)
            bfi(11, 31, 8, 16),                                // bfc r11, #8, #16 (rn == xzr)
            bfi(12, 31, 0, 8),                                 // bfc r12, #0, #8
            bfi(13, 31, 0, 16),                                // bfc r13, #0, #16
            bfi(14, 15, 24, 8),                                // bfi r14, r15, #24, #8 (unpinned mem src)
            bfxil(19, 20, 5, 8),                               // bfxil r19, r20, #5, #8 (non-byte lsb)
            bfxil(20, 20, 3, 16),                              // bfxil r20, r20, #3, #16 (rn == rd)
            bfi(21, 9, 12, 20),                                // fallback mask inv==0xfff / 64-bit
            csel(true, false, 2, 12, 0, 1, 22),                // csel x22, x1, x2, gt (checks live flags!)
            // 64-bit SBFX lsb + len == 32 with both live and dead flags
            add_shift(true, true, true, 0, 2, 0, 1, 31),
            bitfield(true, 0, 3, 31, 9, 23),                   // sbfx x23, x9, #3, #29 (live flags)
            csel(true, false, 2, 1, 0, 1, 24),                 // ne
            bitfield(true, 0, 1, 31, 9, 25),                   // sbfx x25, x9, #1, #31 (dead flags)
            // 64-bit BFI at pos >= 32 after 32-bit zero-extending producer (skip_mask)
            add_imm(false, false, false, 26, 8, 1),            // w26 zero-extended
            bitfield(true, 1, 32, 15, 9, 26),                  // bfi x26, x9, #32, #16
            // 64-bit BFI at pos == 32, len == 32 -> inv == 0xffffffff (mov 32, dd, dd)
            bitfield(true, 1, 32, 31, 9, 27),                  // bfi x27, x9, #32, #32
            nop(),
        };
        // 32-bit zero-extend elision: both proven-zero32 (must elide cleanly) and dirty-upper (must still zero!)
        const std::vector<std::uint32_t> zext_prog = {
            // Dirty upper 32 bits in x8..x14 on entry -> MUST zero upper 32 bits!
            logic_shift(false, 1, 0, false, 8, 0, 31, 8),      // mov w8, w8 (dirty!)
            logic_imm(true, 0, 1, 0, 31, 9, 9),                // and x9, x9, #0xffffffff (dirty!)
            add_imm(false, false, false, 10, 10, 0),           // add w10, w10, #0 (dirty!)
            logic_shift(false, 1, 0, false, 31, 0, 11, 11),    // orr w11, w11, wzr (dirty!)
            logic_shift(false, 1, 0, true, 12, 0, 31, 12),     // mvn w12, w12 (dirty!)
            logic_shift(false, 2, 0, true, 31, 0, 13, 13),     // eon w13, w13, wzr (dirty!)
            // Now x8..x13 ARE zero32 -> subsequent 32-bit self-ops can elide upper-half zeroing!
            logic_shift(false, 1, 0, false, 8, 0, 31, 8),      // mov w8, w8 (known z32!)
            logic_imm(true, 0, 1, 0, 31, 9, 9),                // and x9, x9, #0xffffffff (known z32!)
            add_imm(false, false, false, 10, 10, 0),           // add w10, w10, #0 (known z32!)
            logic_shift(false, 0, 0, true, 31, 0, 11, 11),     // bic w11, w11, wzr (known z32!)
            logic_shift(false, 1, 0, true, 12, 0, 31, 12),     // mvn w12, w12 (known z32!)
            nop(),
        };
        // MADD/MSUB/MNEG/SMADDL/UMADDL + CCMN #imm + CSET/CINC
        const std::vector<std::uint32_t> dp3_ccmp_prog = {
            // MADD/MSUB/MNEG: rd==rn, rd==rm, rd==rn==rm, rd==ra, distinct, dead-source handoff (incl. squaring & ra==rn)
            dp3(wide, 0, false, 9, 10, 8, 8),                  // madd r8, r8, r9, r10 (rd==rn)
            dp3(wide, 0, true, 9, 10, 8, 8),                   // msub r8, r8, r9, r10 (rd==rn)
            dp3(wide, 0, true, 11, 10, 9, 11),                 // msub r11, r9, r11, r10 (rd==rm)
            dp3(wide, 0, true, 11, 31, 9, 11),                 // mneg r11, r9, r11 (av==xzr)
            dp3(wide, 0, false, 12, 13, 12, 14),               // madd r14, r12, r12, r13 (dead square handoff!)
            movw(true, 2, 0, 0, 12),
            dp3(wide, 0, false, 14, 15, 15, 19),               // madd r19, r15, r14, r15 (rn==ra, dead r15!)
            movw(true, 2, 0, 0, 15),
            dp3(wide, 0, true, 19, 19, 14, 19),                // msub r19, r14, r19, r19 (rd==ra)
            // SMADDL/UMADDL with constant factor (reusing widening temp) + zero_extended UMADDL
            movw(false, 2, 0, 0x88, 20),
            dp3(true, 1, false, 20, 21, 8, 21),                // smaddl x21, w8, w20, x21
            add_imm(false, false, false, 22, 9, 3),            // w22 zero32
            dp3(true, 5, false, 20, 21, 22, 23),               // umaddl x23, w22, w20, x21
            // CCMN #imm (imm=0 vs imm=5, with bool_reader B.cond and CSEL)
            add_shift(wide, true, true, 0, 2, 0, 1, 31),       // cmp r1, r2
            ccmp(wide, false, true, 5, 1, 8, 0),               // ccmn r8, #5, #0, ne (bool_reader!)
            csel(wide, false, 31, 0, 1, 31, 24),               // cset r24, ne
            add_shift(wide, true, true, 0, 2, 0, 1, 31),       // cmp r1, r2
            ccmp(wide, false, true, 0, 0, 8, 4),               // ccmn r8, #0, #4, eq (imm == 0!)
            csel(wide, false, 31, 2, 1, 31, 25),               // cset r25, cc (tests C!)
            // CINC (ADC fast path on unpinned cached reg)
            add_imm(wide, false, false, 26, 8, 1),             // cache unpinned r26
            add_shift(wide, true, true, 0, 2, 0, 1, 31),       // cmp r1, r2
            csel(wide, false, 26, 2, 1, 26, 26),               // cinc r26, r26, cc (flags dead after!)
            nop(),
        };

        for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
            r.machine.options.optimize = opt;
            for (unsigned k = 0; k < 6; ++k) {
                auto ctx = r.context(0x18800 + (wide ? 64u : 0u) + static_cast<unsigned>(opt) * 16u + k);
                ctx.x[1] = k == 0 ? 5 : (k == 1 ? ~0ull : k * 13);
                ctx.x[2] = k == 0 ? 5 : (k == 2 ? ~0ull : 10);
                for (unsigned g = 8; g <= 27; ++g)
                    ctx.x[g] = (0xdeadbeef00000000ULL ^ (static_cast<std::uint64_t>(k) << 40)) |
                               (g * 0x1020304u + k * 7u);
                if (k == 3) ctx.x[8] = static_cast<std::uint64_t>(-5LL);   // ccmn #5 -> Z=1, C=1!
                if (k == 4) ctx.x[8] = 0;                                  // ccmn #0 -> Z=1, C=0!
                FX_CHECK(r.run(bf_prog, ctx, "wave11 bitfield"));
                FX_CHECK(r.run(zext_prog, ctx, "wave11 zext"));
                FX_CHECK(r.run(dp3_ccmp_prog, ctx, "wave11 dp3/ccmp/cset"));
            }
        }
    }
    r.machine.options.optimize = saved_opt;
}

// Wave 11: Memory-source fusions (LDRB/H+CMP reg, LDR+CMP ext/SP, LDR+ROR,
// LDR+CLZ, LDR+BIC/BICS, LDR+MUL const/reg), ADRP+LDR self-fold, LDP/STP
// unpinned writeback & mixed zero stores, Tier-1 branch deadness, and exact
// VEH fault reconstruction on every faulting pattern.
FX_TEST(core_wave11_load_alu_adrp_and_pair_faults) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;
    const auto kill_reg = [](unsigned g) { return movw(true, 2, 0, 0, g); };
    const auto kill_flags = add_imm(false, true, true, 31, 0, 0);

    // 1. Differential: LDRB/LDRH + CMP reg (both narrow valid and wide/NV negative),
    //    LDR + CMP (add_sub_ext, including SP), LDR + ROR, LDR + CLZ, LDR + BIC/BICS, LDR + MUL.
    const std::vector<std::uint32_t> load_alu_prog = {
        // Narrow LDRB/LDRH + CMP reg (other is already_narrow from movz/ldrb)
        movw(false, 2, 0, 0x80, 10),
        ldst_uimm(0, 1, 0, 16, 8),                         // ldrb w8, [x16]
        add_shift(false, true, true, 0, 8, 0, 10, 31),     // cmp w10, w8
        bcond(2, 2),                                       // b.hs +2 (ZF/CF only)
        add_imm(true, false, false, 0, 0, 11),
        kill_reg(8),
        kill_flags,
        // Narrow negative: wide register w11 (0x180) MUST NOT fuse to 8-bit cmp!
        movw(false, 2, 0, 0x180, 11),
        ldst_uimm(0, 1, 0, 16, 8),
        add_shift(false, true, true, 0, 11, 0, 8, 31),     // cmp w8, w11 (always <)
        bcond(0, 2),                                       // b.eq +2 (must NOT be taken when byte==0x80!)
        add_imm(true, false, false, 0, 0, 13),
        kill_reg(8),
        kill_flags,
        // Narrow negative: N/V consumer b.lt MUST NOT fuse!
        ldst_uimm(0, 1, 0, 16, 8),
        add_shift(false, true, true, 0, 10, 0, 8, 31),     // cmp w8, w10 (w10 = 0x80)
        bcond(11, 2),                                      // b.lt +2 (reads N^V)
        add_imm(true, false, false, 0, 0, 17),
        kill_reg(8),
        kill_flags,
        // LDR + CMP (add_sub_ext): Go prologue `CMP SP, Xt` + `CMP Xt, Wm, sxtw`
        ldst_uimm(3, 1, 1, 16, 8),                         // ldr x8, [x16, #8]
        add_ext(true, true, true, 8, 3, 0, 31, 31),        // cmp sp, x8, uxtx
        csel(true, false, 2, 9, 0, 1, 4),                  // ls
        kill_reg(8),
        ldst_uimm(3, 1, 1, 16, 8),                         // ldr x8, [x16, #8]
        add_ext(true, true, true, 19, 6, 0, 8, 31),        // cmp x8, w19, sxtw
        csel(true, false, 2, 12, 0, 1, 5),                 // gt
        kill_reg(8),
        // LDR + ROR #lsb (32 & 64, live flags preserved!)
        add_shift(true, true, true, 0, 2, 0, 1, 31),       // cmp x1, x2 (live flags!)
        ldst_uimm(2, 1, 4, 16, 8),                         // ldr w8, [x16, #16]
        extr(false, 8, 7, 8, 8),                           // ror w8, w8, #7
        ldst_uimm(3, 1, 3, 16, 9),                         // ldr x9, [x16, #24]
        extr(true, 9, 13, 9, 20),                          // ror x20, x9, #13 (dead x9 -> pinned x20!)
        kill_reg(9),
        csel(true, false, 2, 11, 0, 1, 6),                 // lt (observes live flags!)
        // LDR + CLZ (32 & 64, with live flags materialized)
        add_shift(true, true, true, 0, 2, 0, 1, 31),
        ldst_uimm(2, 1, 4, 16, 9),
        dp1(false, 4, 9, 21),                              // clz w21, w9
        kill_reg(9),
        ldst_uimm(3, 1, 3, 16, 9),
        dp1(true, 4, 9, 9),                                // clz x9, x9
        csel(true, false, 2, 0, 0, 1, 7),                  // eq (observes live cmp!)
        // LDR + BIC / BICS (32 & 64, pinned & unpinned, live flags before BIC)
        add_shift(true, true, true, 0, 2, 0, 1, 31),
        ldst_uimm(3, 1, 3, 16, 12),
        logic_shift(true, 0, 0, true, 19, 0, 12, 22),      // bic x22, x12, x19
        kill_reg(12),
        csel(true, false, 2, 1, 0, 1, 23),                 // ne (live cmp!)
        ldst_uimm(2, 1, 4, 16, 12),
        logic_shift(false, 3, 0, true, 19, 0, 12, 12),     // bics w12, w12, w19
        cbz(false, false, 2, 12),                          // tests zf_inst_ forwarding from BICS!
        add_imm(true, false, false, 0, 0, 29),
        // LDR + MUL (3-op known constant & 2-op reg in-place & distinct)
        movw(true, 2, 0, 17, 13),
        ldst_uimm(3, 1, 3, 16, 14),
        dp3(true, 0, false, 13, 31, 14, 24),               // mul x24, x14, #17
        kill_reg(14),
        ldst_uimm(2, 1, 4, 16, 14),
        dp3(false, 0, false, 14, 31, 19, 19),              // mul w19, w19, w14 (in-place!)
        kill_reg(14),
        // STP mixed XZR disp8/disp32 + LDP/STP unpinned writeback reuse
        add_imm(true, false, false, 25, 16, 0x40),         // unpinned cached x25
        ldst_pair(2, 2, false, 15, 19, 25, 31),            // stp xzr, x19, [x25, #0x78] (m1 disp8, m2 disp32!)
        ldst_pair(2, 1, true, 2, 27, 25, 26),              // ldp x26, x27, [x25], #16 (unpinned writeback!)
        ldst_pair(2, 3, false, -2, 27, 25, 26),            // stp x26, x27, [x25, #-16]!
        // Tier-1 branch deadness: MOVZ + TST + B.cond with dead temp on both arms
        movw(false, 2, 0, 0x160, 28),
        logic_shift(false, 3, 0, false, 28, 0, 19, 31),    // tst w19, w28
        bcond(0, 2),                                       // b.eq +2
        add_imm(true, false, false, 0, 0, 37),
        kill_reg(28),
        nop(),
    };

    // 2. ADR + LDR self-fold reusing nearby ADR base (with valid readable target in code buffer)
    const std::vector<std::uint32_t> adr_ldr_prog = {
        adr(false, 8 * 4, 19),                             // 0: x19 = base + 32 (known_adr_at!)
        adr(false, 8 * 4, 8),                              // 1: x8 = base + 32
        ldst_uimm(3, 1, 0, 8, 8),                          // 2: ldr x8, [x8] (self-fold -> [x19 + 0]!)
        adr(false, 8 * 4, 9),                              // 3: x9 = base + 32
        add_imm(true, false, false, 9, 9, 8),              // 4: add x9, x9, #8
        ldst_uimm(3, 1, 0, 9, 9),                          // 5: ldr x9, [x9] (3-insn self-fold -> [x19 + 8]!)
        add_shift(true, false, false, 0, 9, 0, 8, 0),      // 6: x0 = x8 + x9
        b(5),                                              // 7: skip inline data to stop
        0x11223344u, 0x55667788u,                          // 8..9: data[0]
        0x99aabbcdu, 0xef012345u,                          // 10..11: data[1]
    };

    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        auto* mem = reinterpret_cast<std::uint8_t*>(r.data_base());
        const std::uint8_t bvals[] = {0x00, 0x7f, 0x80, 0xff};
        for (std::size_t i = 0; i < std::size(bvals); ++i) {
            mem[0] = bvals[i];
            const std::uint64_t q1 = i == 0 ? 0ull : (i == 1 ? r.data_base() + 512 : 0x8000000000000001ULL);
            const std::uint32_t w1 = i == 0 ? 0u : (i == 1 ? 0x80000000u : 0x12345678u);
            const std::uint64_t q2 = i == 0 ? 0ull : (0xfedcba9876543210ULL ^ (i * 0x11111111ULL));
            std::memcpy(mem + 8, &q1, 8);
            std::memcpy(mem + 16, &w1, 4);
            std::memcpy(mem + 24, &q2, 8);
            auto ctx = r.context(0x18c00 + static_cast<unsigned>(opt) * 16 + static_cast<unsigned>(i));
            ctx.x[16] = r.data_base();
            ctx.x[19] = i == 0 ? 0x80000000ull : (0x01010101u * static_cast<unsigned>(i + 1));
            ctx.x[1] = i;
            ctx.x[2] = 2;
            FX_CHECK(r.run(load_alu_prog, ctx, "wave11 load+alu opt=" + std::to_string(opt)));
        }
        FX_CHECK(r.run(adr_ldr_prog, r.context(0x18d00 + static_cast<unsigned>(opt)), "wave11 adr+ldr self-fold"));
    }
    r.machine.options.optimize = saved_opt;

    // 3. Exact VEH fault reconstruction for EVERY new faulting fusion + negative chained-fold test!
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        // LDR + ROR into distinct pinned dest (x20 hot)
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             add_imm(true, false, false, 20, 20, 1), add_shift(true, true, true, 0, 2, 0, 1, 31),
             ldst_uimm(3, 1, 0, 9, 8), extr(true, 8, 13, 8, 20), kill_reg(8),
             csel(true, false, 2, 11, 0, 1, 20)},
            3, "wave11 ldr+ror pinned dest fault", false, 0, 0, 0, 0);
        // LDR + CLZ with live flags + distinct pinned dest
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             add_imm(true, false, false, 20, 20, 1), add_shift(true, true, true, 0, 2, 0, 1, 31),
             ldst_uimm(3, 1, 0, 9, 8), dp1(true, 4, 8, 20), kill_reg(8),
             csel(true, false, 2, 0, 0, 1, 20)},
            3, "wave11 ldr+clz live flags fault", false, 0, 0, 0, 0);
        // LDR + BIC with live flags + distinct pinned dest
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             add_imm(true, false, false, 20, 20, 1), add_shift(true, true, true, 0, 2, 0, 1, 31),
             ldst_uimm(3, 1, 0, 9, 8), logic_shift(true, 0, 0, true, 10, 0, 8, 20), kill_reg(8),
             csel(true, false, 2, 1, 0, 1, 20)},
            3, "wave11 ldr+bic live flags fault", false, 0, 0, 0, 0);
        // LDR + MUL (3-op constant and 2-op in-place pinned) with live flags
        check_fold_fault(
            {movw(true, 2, 0, 19, 12), add_imm(true, false, false, 20, 20, 1),
             add_imm(true, false, false, 20, 20, 1), add_shift(true, true, true, 0, 2, 0, 1, 31),
             ldst_uimm(3, 1, 0, 9, 8), dp3(true, 0, false, 12, 31, 8, 20), kill_reg(8),
             csel(true, false, 2, 12, 0, 1, 20)},
            3, "wave11 ldr+mul const fault", false, 0, 0, 0, 0);
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             add_imm(true, false, false, 20, 20, 1), add_shift(true, true, true, 0, 2, 0, 1, 31),
             ldst_uimm(3, 1, 0, 9, 8), dp3(true, 0, false, 8, 31, 20, 20), kill_reg(8),
             csel(true, false, 2, 12, 0, 1, 20)},
            3, "wave11 ldr+mul in-place fault", false, 0, 0, 0, 0);
        // LDR + CMP (add_sub_ext SP) fault
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), ldst_uimm(3, 1, 0, 9, 8),
             add_ext(true, true, true, 8, 3, 0, 31, 31), bcond(9, 2),
             add_imm(true, false, false, 0, 0, 1), kill_reg(8), kill_flags},
            0, "wave11 ldr+cmp sp fault", false, 0, 0, 0, 0);
        // LDRB + CMP reg (narrow) fault
        check_fold_fault(
            {movw(false, 2, 0, 0x41, 10), ldst_uimm(0, 1, 0, 9, 8),
             add_shift(false, true, true, 0, 8, 0, 10, 31), bcond(0, 2),
             add_imm(true, false, false, 0, 0, 1), kill_reg(8), kill_flags},
            0, "wave11 ldrb+cmp reg fault", false, 0, 0, 0, 0);
        // LDP unpinned writeback fault on second word crossing page boundary: neither dest nor base may change!
        check_fold_fault(
            {add_imm(true, false, false, 14, 9, 0), ldst_pair(2, 1, true, 2, 13, 14, 12),
             add_shift(true, false, false, 0, 13, 0, 12, 0)},
            0, "wave11 ldp unpinned writeback second-word fault", false, 4096 - 8, 4096, 0, 4096);
        // Chained fold negative test: two back-to-back ADD x8 + LDR [x8] where the 2nd faults at page 4096.
        // The 1st ADD MUST write x8 = x9 + 0 so that at the 2nd fault (PC of 2nd ADD), x8 is exact!
        check_fold_fault(
            {add_imm(true, false, false, 8, 9, 0), ldst_uimm(3, 1, 0, 8, 0),
             add_imm(true, false, false, 8, 9, 16), ldst_uimm(3, 1, 0, 8, 1),
             kill_reg(8)},
            2, "wave11 chained fold first add must commit", true, 4096 - 16, 4096, 0, 4096);
    }
    r.machine.options.optimize = saved_opt;
}

namespace {

// Minimal scoped family emitter for ARM64 128-bit STR/LDR Qt, [Xn, #uimm]
// with address_base hook so core_isel_tests exercises fold_family_access
// directly without requiring fx_emit_neon.
bool g_qmem_enabled = false;

bool is_str_q(std::uint32_t w) { return (w & 0xffc00000u) == 0x3d800000u; }
bool is_ldr_q(std::uint32_t w) { return (w & 0xffc00000u) == 0x3dc00000u; }
std::uint32_t str_q_uimm(unsigned rt, unsigned rn, unsigned off) {
    return 0x3d800000u | (((off / 16u) & 0xfffu) << 10) | (rn << 5) | rt;
}
std::uint32_t ldr_q_uimm(unsigned rt, unsigned rn, unsigned off) {
    return 0x3dc00000u | (((off / 16u) & 0xfffu) << 10) | (rn << 5) | rt;
}

bool qmem_addr_base(std::uint32_t w, unsigned& base, bool& indexed) {
    if (!g_qmem_enabled || (!is_str_q(w) && !is_ldr_q(w))) return false;
    base = (w >> 5) & 31u;
    indexed = false;
    return true;
}

bool qmem_describe(std::uint32_t w, InstructionUse& use) {
    if (!g_qmem_enabled || (!is_str_q(w) && !is_ldr_q(w))) return false;
    const unsigned rn = (w >> 5) & 31u;
    const unsigned rt = w & 31u;
    use.gpr_read = 1u << rn;
    if (is_str_q(w)) use.vec_read = 1u << rt;
    else use.vec_write = 1u << rt;
    use.may_fault = true;
    return true;
}

unsigned qmem_emit(EmitContext& ctx, std::span<const std::uint32_t> words) {
    if (!g_qmem_enabled || words.empty()) return 0;
    const auto w = words[0];
    if (!is_str_q(w) && !is_ldr_q(w)) return 0;
    const unsigned rn = (w >> 5) & 31u;
    const unsigned rt = w & 31u;
    const auto disp = static_cast<std::int32_t>(((w >> 10) & 0xfffu) * 16u);
    EmitContext::GuestAddress ga;
    ga.base = rn;
    ga.disp = disp;
    const auto m = ctx.address(ga);
    if (is_str_q(w)) {
        const auto v = ctx.read_vec(rt);
        ctx.mark_may_fault();
        ctx.as().movups(m, v);
    } else {
        const auto v = ctx.write_vec(rt);
        ctx.mark_may_fault();
        ctx.as().movups(v, m);
    }
    return 1;
}

struct ScopedQmemFamily {
    ScopedQmemFamily() {
        static bool registered = false;
        if (!registered) {
            registered = true;
            register_family_emitter({"core-isel-qmem", &qmem_emit, &qmem_describe, &qmem_addr_base, nullptr});
        }
        g_qmem_enabled = true;
    }
    ~ScopedQmemFamily() { g_qmem_enabled = false; }
};

} // namespace

// Regression for Clang libLLVM-20.dll+0x183c7d0:
// Folded ADD X8, X26, #imm + STR Q30/Q13, [X8] (fold_family_access) and core
// ADD + STR / ADD + ADD chains do NOT materialize X8 into its host register.
// known_adr_from_writer / e_adr must never compute deltas from stale X8!
// Also exercises Wave 12 fold_family_access with SMADDL (k=12) and ADD LSL #4.
FX_TEST(core_wave12_known_adr_folded_add_regression) {
    ScopedQmemFamily qmem;
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;
    const auto page_base = r.program_base() & ~0xfffULL;
    auto* const dst_page = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(page_base + 0x2000));
    auto* const src_page = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(page_base + 0x8000));
    std::memset(dst_page, 0xaa, 0x400);
    std::uint8_t sentinel[16]{};
    for (unsigned i = 0; i < 16; ++i) sentinel[i] = static_cast<std::uint8_t>(0x30 + i * 7);
    std::memcpy(src_page + 0x10 + 0x580, sentinel, 16);

    // 1. Exact libLLVM-20.dll+0x183c7d0 shape with X8 hot (pinned candidate):
    //    ADRP+ADD x8 (populates X8's host reg); ADRP+ADD x26 (relocatable base);
    //    ADD x8, x26, #0x118; STR Q30, [x8] (folded -> X8 NOT written!);
    //    ADD x8, x26, #0x198; STR Q13, [x8] (folded -> X8 NOT written!);
    //    ADRP+ADD x8 (must NOT delta from stale X8 thinking it holds x26+0x198!);
    //    LDR Q18, [x8, #0x580].
    const std::vector<std::uint32_t> llvm_repro = {
        adr(true, 4, 8),                                   // adrp x8, page+4
        add_imm(true, false, false, 8, 8, 0x40),           // add x8, x8, #0x40 (writes X8!)
        add_imm(true, false, false, 0, 8, 1),              // observe X8 to encourage pinning
        add_imm(true, false, false, 1, 8, 2),
        adr(true, 2, 26),                                  // adrp x26, page+2 (writable scratch page)
        add_imm(true, false, false, 26, 26, 0x00),         // x26 = page_base + 0x2000
        add_imm(true, false, false, 8, 26, 0x118),         // folded into STR Q30, [x8]!
        str_q_uimm(30, 8, 0),
        add_imm(true, false, false, 8, 26, 0x198),         // folded into STR Q13, [x8]!
        str_q_uimm(13, 8, 0),
        adr(true, 8, 8),                                   // adrp x8, page+8
        add_imm(true, false, false, 8, 8, 0x10),           // add x8, x8, #0x10
        ldr_q_uimm(18, 8, 0x580),                          // ldr q18, [x8, #0x580] -> sentinel!
        // Also test core ADD+STR folding followed by ADRP+ADD into same X8:
        add_imm(true, false, false, 8, 26, 0x220),
        ldst_uimm(3, 0, 0, 8, 1),                          // str x1, [x8] (folded core store!)
        adr(true, 8, 8),
        add_imm(true, false, false, 8, 8, 0x590),          // x8 = page_base + 0x8590
        ldst_uimm(3, 1, 0, 8, 2),                          // ldr x2, [x8] -> first 8 bytes of sentinel
        // Also test chained ADD+ADD followed by ADRP+ADD into same X8:
        add_imm(true, false, false, 8, 26, 0x240),
        add_imm(true, false, false, 9, 8, 0x10),           // consumes x8 into x9
        adr(true, 8, 8),
        add_imm(true, false, false, 8, 8, 0x598),          // x8 = page_base + 0x8598
        ldst_uimm(3, 1, 0, 8, 3),                          // ldr x3, [x8] -> second 8 bytes of sentinel
        nop(),
    };

    // 2. Wave 12 fold_family_access with SMADDL (k=12) and ADD LSL #4 into LDR/STR Q:
    const std::vector<std::uint32_t> qmem_fold_prog = {
        movw(false, 2, 0, 12, 10),                         // w10 = 12 (0xc)
        dp3(true, 1, false, 10, 16, 4, 8),                 // smaddl x8, w4, w10, x16 (x8 dead after!)
        ldr_q_uimm(18, 8, 0),                              // ldr q18, [x8]
        add_shift(true, false, false, 0, 5, 4, 16, 8),     // add x8, x16, x5, lsl #4 (x8 dead after!)
        str_q_uimm(18, 8, 16),                             // str q18, [x8, #16]
        movw(true, 2, 0, 0, 8),                            // kill x8
        nop(),
    };

    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        auto ctx = r.context(0x19000 + static_cast<unsigned>(opt));
        ctx.x[4] = 3;   // 3 * 12 = 36 bytes into data_base
        ctx.x[5] = 4;   // 4 << 4 = 64 bytes into data_base
        ctx.v[30][0] = 0x1122334455667788ULL;
        ctx.v[30][1] = 0x99aabbccddeeff00ULL;
        ctx.v[13][0] = 0xfedcba9876543210ULL;
        ctx.v[13][1] = 0x0123456789abcdefULL;
        FX_CHECK(r.run(llvm_repro, ctx, "wave12 libLLVM-20 folded ADD known_adr opt=" + std::to_string(opt)));
        FX_CHECK_EQ(std::memcmp(r.actual.v[18], sentinel, 16), 0);
        FX_CHECK_EQ(std::memcmp(dst_page + 0x118, ctx.v[30], 16), 0);
        FX_CHECK_EQ(std::memcmp(dst_page + 0x198, ctx.v[13], 16), 0);
        FX_CHECK(r.run(qmem_fold_prog, ctx, "wave12 fold_family_access smaddl+lsl4 opt=" + std::to_string(opt)));
    }
    r.machine.options.optimize = saved_opt;
}

// Wave 12: SUB/ADD #imm -> [STR/STP] -> CBZ/CBNZ ZF forwarding (CPython Py_DECREF),
// plus CFG-wide sign_extended32 (movsxd elimination) with positive & negative tests.
FX_TEST(core_wave12_sub_str_cbnz_and_sign32_cfg) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;

    // 1. SUB/ADD #imm; [STR/STP]; CBZ/CBNZ (32-bit & 64-bit, zero & nonzero, live flags, writeback negative).
    for (const bool wide : {false, true}) {
        const std::vector<std::uint32_t> decref_prog = {
            // (a) Classic CPython Py_DECREF: SUB x8, x8, #1; STR x8, [x16]; CBNZ x8, skip
            add_imm(wide, true, false, 8, 8, 1),
            ldst_uimm(wide ? 3u : 2u, 0, 0, 16, 8),
            cbz(wide, true, 2, 8),
            add_imm(true, false, false, 0, 0, 11),
            // (b) ADD #imm; STP; CBZ (both operands stored non-writeback)
            add_imm(wide, false, false, 9, 9, 1),
            ldst_pair(wide ? 2u : 0u, 2, false, 2, 8, 16, 9),
            cbz(wide, false, 2, 9),
            add_imm(true, false, false, 0, 0, 17),
            // (c) Direct SUB #imm; CBZ (no intervening store)
            add_imm(wide, true, false, 10, 10, 4),
            cbz(wide, false, 2, 10),
            add_imm(true, false, false, 0, 0, 23),
            // (d) Live flags preserved across SUB #imm; STR; CBNZ!
            add_shift(true, true, true, 0, 2, 0, 1, 31),       // cmp x1, x2
            add_imm(wide, true, false, 11, 11, 1),
            ldst_uimm(wide ? 3u : 2u, 0, 1, 16, 11),
            cbz(wide, true, 2, 11),
            add_imm(true, false, false, 0, 0, 29),
            csel(true, false, 2, 11, 0, 1, 4),                 // csel x4, x1, x2, lt (observes cmp!)
            // (e) Writeback STR between SUB and CBNZ (must NOT drop writeback!)
            add_imm(true, false, false, 12, 16, 32),
            add_imm(wide, true, false, 13, 13, 1),
            ldst_imm9(wide ? 3u : 2u, 0, 8, 1, 12, 13),        // str r13, [x12], #8
            cbz(wide, true, 2, 13),
            add_imm(true, false, false, 0, 0, 37),
            nop(),
        };
        for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
            r.machine.options.optimize = opt;
            const std::uint64_t vals[] = {0ull, 1ull, 2ull, 4ull, ~0ull, 0xffffffffull, 0x100000001ULL};
            for (std::size_t i = 0; i < std::size(vals); ++i) {
                auto ctx = r.context(0x19100 + (wide ? 64u : 0u) + static_cast<unsigned>(opt) * 16u + static_cast<unsigned>(i));
                ctx.x[1] = i;
                ctx.x[2] = 3;
                ctx.x[8] = vals[i];
                ctx.x[9] = vals[(i + 4) % std::size(vals)];
                ctx.x[10] = vals[(i + 3) % std::size(vals)];
                ctx.x[11] = vals[i];
                ctx.x[13] = vals[i];
                FX_CHECK(r.run(decref_prog, ctx, "wave12 sub+str+cbnz"));
            }
        }
        // VEH fault exactness: faulting STR after SUB #imm must observe post-SUB x8 and untouched flags!
        r.machine.options.optimize = 1;
        check_fold_fault(
            {add_shift(true, true, true, 0, 2, 0, 1, 31),
             add_imm(wide, true, false, 8, 8, 1),
             ldst_uimm(wide ? 3u : 2u, 0, 0, 9, 8),
             cbz(wide, true, 2, 8),
             add_imm(true, false, false, 0, 0, 1),
             csel(true, false, 2, 11, 0, 1, 4)},
            1, "wave12 sub+str+cbnz fault", false, 0, 0, 0, 0);
    }

    // 2. CFG-wide sign_extended32 (movsxd elimination) across diamond merge vs
    //    negative arms (ADD W wrapping to 0x80000000 or 64-bit MOV with dirty upper).
    const auto sign_merge = [](unsigned arm_mode) {
        // arm_mode: 0 = both arms sign_extended32 (LDRB + LDRSW),
        //           1 = arm A is ADD W (unsigned32, NOT sign_extended32 when bit31=1!),
        //           2 = arm A is 64-bit MOV X (dirty upper bits!).
        const std::uint32_t arm_a =
            arm_mode == 0 ? ldst_uimm(0, 1, 0, 16, 5)                   // ldrb w5, [x16] (0..255 -> sign32!)
            : arm_mode == 1 ? add_imm(false, false, false, 5, 7, 1)     // add w5, w7, #1 (0x80000000 -> NOT sign32!)
                            : logic_shift(true, 1, 0, false, 7, 0, 31, 5); // mov x5, x7 (dirty upper!)
        return std::vector<std::uint32_t>{
            movw(false, 2, 0, 4, 2),                                    // movz w2, #4
            movw(false, 0, 0, 1, 3),                                    // movn w3, #1 (-2)
            ldst_pair(0, 2, false, 0, 3, 16, 2),                        // stp w2, w3, [x16]
            cbz(true, false, 3, 1),                                     // cbz x1, B
            arm_a,                                                      // A
            b(2),                                                       // b J
            ldst_uimm(2, 2, 1, 16, 5),                                  // B: ldrsw x5, [x16, #4] (sign32!)
            add_ext(true, false, false, 5, 6, 2, 16, 8),                // J: add x8, x16, w5, sxtw #2
            ldst_reg(2, 1, 5, 6, true, 16, 6),                          // ldr w6, [x16, w5, sxtw #2]
            movw(false, 2, 0, 12, 10),
            dp3(true, 1, false, 10, 16, 5, 11),                         // smaddl x11, w5, #12, x16
            bitfield(true, 0, 0, 31, 5, 12),                            // sxtw x12, w5
            nop(),
        };
    };
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (unsigned mode = 0; mode < 3; ++mode) {
            for (unsigned arm = 0; arm < 2; ++arm) {
                auto ctx = r.context(0x19200 + mode * 16 + arm + static_cast<unsigned>(opt) * 64);
                ctx.x[1] = arm;
                // Keep [x16 + sxtw(w5)*4] inside data buffer by placing x16 near middle and using -1/-2/4!
                ctx.x[16] = r.data_base() + 128;
                ctx.x[7] = mode == 1 ? 0xfffffffeULL : 0xdeadbeef00000003ULL;   // mode 1: w7+1 = 0xffffffff (-1!)
                FX_CHECK(r.run(sign_merge(mode), ctx, "wave12 sign32 merge mode=" + std::to_string(mode)));
            }
        }
    }
    r.machine.options.optimize = saved_opt;
    if (core::isel_on(core::isel_no_zext)) {
        FX_CHECK(translate_words(sign_merge(0), true).stats.hot_bytes <
                 translate_words(sign_merge(2), true).stats.hot_bytes);
    }
}

// Wave 12: SMADDL/UMADDL 2-LEA + load/store/pair folding (LEA scale & general IMUL),
// ADD LSL/SXTW/UXTW #4, BFI/BFXIL constant folding, AVX RBIT, and core::decode checks.
FX_TEST(core_wave12_smaddl_lea_fold_bfi_rbit_and_decode) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;
    const auto kill = [](unsigned g) { return movw(true, 2, 0, 0, g); };

    // 1. SMADDL/UMADDL 2-LEA (k = 6, 10, 12, 16, 18, 20, 24, 32, 36, 40, 64, 72) with live flags,
    //    plus SMADDL+LDR/STR/LDP/STP folding for k=12, k=0xf0, and variable wN*wM.
    const std::vector<std::uint32_t> smaddl_prog = {
        add_shift(true, true, true, 0, 2, 0, 1, 31),       // cmp x1, x2 (live flags!)
        movw(false, 2, 0, 12, 10),
        dp3(true, 1, false, 10, 16, 4, 11),                // smaddl x11, w4, #12, x16 (2-LEA!)
        movw(false, 2, 0, 24, 10),
        dp3(true, 5, false, 10, 16, 4, 12),                // umaddl x12, w4, #24, x16 (2-LEA!)
        movw(false, 2, 0, 36, 10),
        dp3(true, 1, false, 10, 16, 4, 13),                // smaddl x13, w4, #36, x16 (2-LEA!)
        movw(false, 2, 0, 72, 10),
        dp3(true, 1, false, 10, 16, 4, 14),                // smaddl x14, w4, #72, x16 (2-LEA!)
        movw(false, 2, 0, 64, 10),
        dp3(true, 5, false, 10, 16, 4, 15),                // umaddl x15, w4, #64, x16 (2-LEA!)
        csel(true, false, 2, 12, 0, 1, 19),                // csel x19, x1, x2, gt (checks live flags!)
        // Folded SMADDL (k=12 -> LEA/SIB) + LDR & LDP & STR:
        movw(false, 2, 0, 12, 10),
        dp3(true, 1, false, 10, 16, 4, 8),
        ldst_uimm(2, 1, 1, 8, 20),                         // ldr w20, [x8, #4] (x8 dead!)
        dp3(true, 1, false, 10, 16, 4, 8),
        ldst_pair(2, 2, true, 0, 22, 8, 21),               // ldp x21, x22, [x8]
        dp3(true, 1, false, 10, 16, 4, 8),
        ldst_uimm(2, 0, 0, 8, 20),                         // str w20, [x8]
        // Folded SMADDL (k=0xf0 -> general IMUL) + LDR & LDP:
        movw(false, 2, 0, 0xf0, 10),
        dp3(true, 1, false, 10, 16, 5, 8),
        ldst_uimm(3, 1, 2, 8, 23),                         // ldr x23, [x8, #16]
        dp3(true, 1, false, 10, 16, 5, 8),
        ldst_pair(2, 2, true, 1, 25, 8, 24),               // ldp x24, x25, [x8, #8]
        // Folded SMADDL (variable w4*w6) + LDR:
        dp3(true, 1, false, 6, 16, 4, 8),
        ldst_uimm(3, 1, 0, 8, 26),                         // ldr x26, [x8]
        kill(8),
        // ADD LSL/SXTW/UXTW #4 (standalone 2-LEA with live flags + folded into LDR/STR):
        add_shift(true, true, true, 0, 2, 0, 1, 31),
        add_shift(true, false, false, 0, 5, 4, 16, 27),    // add x27, x16, x5, lsl #4
        add_ext(true, false, false, 4, 6, 4, 16, 28),      // add x28, x16, w4, sxtw #4
        csel(true, false, 2, 11, 0, 1, 29),                // checks live flags!
        add_shift(true, false, false, 0, 5, 4, 16, 8),
        ldst_uimm(3, 1, 1, 8, 8),                          // self-fold LDR x8, [x16 + x5*16 + 8]
        add_ext(true, false, false, 5, 2, 4, 16, 9),
        ldst_uimm(2, 1, 0, 9, 9),                          // self-fold LDR w9, [x16 + uxtw(w5)*16]
        nop(),
    };

    // 2. BFI/BFXIL constant folding (known_constant + fused MOVZ/MOVN+BFI) & AVX RBIT (32 & 64).
    const std::vector<std::uint32_t> bfi_rbit_prog = {
        // Live flags across BFI/BFXIL & RBIT!
        add_shift(true, true, true, 0, 2, 0, 1, 31),
        // Fused MOVZ+BFI (ins == 0, ins == fmask, mixed bits) in 32-bit and 64-bit:
        movw(false, 2, 0, 0, 8),
        bitfield(false, 1, 24, 7, 8, 19),                  // bfi w19, w8, #8, #8 (ins == 0 -> and!)
        movw(false, 2, 0, 0xff, 8),
        bitfield(false, 1, 16, 7, 8, 20),                  // bfi w20, w8, #16, #8 (ins == fmask -> or!)
        movw(false, 2, 0, 0x5a, 8),
        bitfield(false, 1, 20, 7, 8, 21),                  // bfi w21, w8, #12, #8 (mixed!)
        movw(true, 2, 0, 0x3c, 8),
        bitfield(true, 1, 56, 7, 8, 22),                   // bfi x22, x8, #8, #8 (64-bit mixed)
        // Non-adjacent known_constant BFXIL:
        movw(true, 2, 0, 0x1234, 9),
        add_imm(true, false, false, 0, 0, 1),
        bitfield(true, 1, 4, 11, 9, 23),                   // bfxil x23, x9, #4, #8 (ins = 0x23)
        kill(8),
        // RBIT 32-bit and 64-bit (in-place and distinct, verifying live flags preserved!):
        dp1(false, 0, 19, 19),                             // rbit w19, w19
        dp1(false, 0, 20, 24),                             // rbit w24, w20
        dp1(true, 0, 22, 22),                              // rbit x22, x22
        dp1(true, 0, 23, 25),                              // rbit x25, x23
        csel(true, false, 2, 12, 0, 1, 26),                // checks live cmp x1, x2!
        nop(),
    };

    const std::uint64_t rbit_cases[] = {
        0ull, 1ull, 0x80000000ull, 0x8000000000000000ull, ~0ull,
        0x12345678u, 0x0123456789abcdefULL, 0xa55af00f5aa50ff0ULL,
    };
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (std::size_t i = 0; i < std::size(rbit_cases); ++i) {
            auto ctx = r.context(0x19300 + static_cast<unsigned>(opt) * 32 + static_cast<unsigned>(i));
            ctx.x[1] = i;
            ctx.x[2] = 4;
            ctx.x[4] = (i & 1) ? 3u : 0xfffffffeULL;   // tests negative w4 in SMADDL too!
            ctx.x[5] = (i % 3);
            ctx.x[6] = 16;
            ctx.x[16] = r.data_base() + 512;
            ctx.x[19] = rbit_cases[i];
            ctx.x[20] = rbit_cases[(i + 1) % std::size(rbit_cases)];
            ctx.x[21] = rbit_cases[(i + 2) % std::size(rbit_cases)];
            ctx.x[22] = rbit_cases[(i + 3) % std::size(rbit_cases)];
            ctx.x[23] = rbit_cases[(i + 4) % std::size(rbit_cases)];
            FX_CHECK(r.run(smaddl_prog, ctx, "wave12 smaddl/add4"));
            FX_CHECK(r.run(bfi_rbit_prog, ctx, "wave12 bfi/rbit"));
        }
    }

    // VEH fault exactness on folded SMADDL (k=12 and k=0xf0) + LDR / LDP (with live and dead flags!):
    // check_fold_fault initializes runtime x10 = 3, so 3*12 = 36 and 3*0xf0 = 720 stay inside the 8 KiB guarded page.
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        check_fold_fault(
            {movw(false, 2, 0, 12, 12),
             add_shift(true, true, true, 0, 2, 0, 1, 31),
             dp3(true, 1, false, 12, 9, 10, 8), ldst_uimm(3, 1, 0, 8, 20),
             kill(8), csel(true, false, 2, 12, 0, 1, 21)},
            2, "wave12 smaddl k=12 + ldr fault", true, 0, 0, 0, 36);
        check_fold_fault(
            {movw(false, 2, 0, 0xf0, 12),
             dp3(true, 1, false, 12, 9, 10, 8), ldst_pair(2, 2, true, 0, 21, 8, 20),
             kill(8)},
            1, "wave12 smaddl k=0xf0 + ldp fault", true, 0, 0, 0, -1);
        check_fold_fault(
            {movw(false, 2, 0, 0xf0, 12),
             add_shift(true, true, true, 0, 2, 0, 1, 31),
             dp3(true, 1, false, 12, 9, 10, 8), ldst_uimm(3, 1, 0, 8, 20),
             kill(8), csel(true, false, 2, 12, 0, 1, 21)},
            2, "wave12 smaddl k=0xf0 + ldr live flags fault", false, 0, 0, 0, 720);
    }
    r.machine.options.optimize = saved_opt;

    // 3. Exhaustive condition_holds + targeted core::decode edge-case verification.
    for (unsigned nzcv = 0; nzcv < 16; ++nzcv) {
        const std::uint32_t pstate = nzcv << 28;
        const bool n = (nzcv >> 3) & 1u;
        const bool z = (nzcv >> 2) & 1u;
        const bool c = (nzcv >> 1) & 1u;
        const bool v = nzcv & 1u;
        for (unsigned cond = 0; cond < 16; ++cond) {
            bool base = false;
            switch (cond >> 1) {
            case 0: base = z; break;
            case 1: base = c; break;
            case 2: base = n; break;
            case 3: base = v; break;
            case 4: base = c && !z; break;
            case 5: base = n == v; break;
            case 6: base = (n == v) && !z; break;
            default: base = true; break;
            }
            const bool expected = (cond & 1u) && cond < 14 ? !base : base;
            FX_CHECK_EQ(core::condition_holds(cond, pstate), expected);
        }
    }
    // Targeted core::decode edge cases: invalid 32-bit shift (imm6 >= 32), UDF, LDAR, RETAA, PRFM.
    core::Inst di{};
    FX_CHECK(!core::decode(0x0b018000u, 0x1000, di) && di.kind == core::Kind::unknown);   // ADD W0, W0, W1, LSL #32
    FX_CHECK(core::decode(0x00000000u, 0x1000, di) && di.kind == core::Kind::udf);        // UDF #0
    FX_CHECK(!core::decode(0xc8dffc00u, 0x1000, di) && di.kind == core::Kind::unknown);   // LDAR X0, [X0]
    FX_CHECK(core::decode(0xd65f0bffu, 0x1000, di) && di.kind == core::Kind::ret && di.rn == 30);   // RETAA
    FX_CHECK(core::decode(0xf9800000u, 0x1000, di) && di.kind == core::Kind::nop &&
             di.mem == core::MemOp::prefetch);                                            // PRFM
}

FX_TEST(core_isel_wave13_round3) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opt = r.machine.options.optimize;
    const auto kill = [](unsigned reg) { return movw(true, 2, 0, 0, reg); };
    const auto kill_flags = add_shift(true, true, true, 0, 31, 0, 31, 31);   // cmp xzr, xzr

    // 1. Differential suite covering every Wave 13 Round 3 scalar & load/store ISel cut:
    //    - ADD/SUB #imm & reg feeding sign-bit TBZ/TBNZ (#31/#63), directly and across plain STR,
    //      with both dead flags and live exit-only flags (plus negative with live in-region reader)
    //    - ADDS/SUBS followed by TST (verifying logic_flags_inst_ is NOT set on non-TBZ consumers)
    //    - LDR + ADD/SUB_EXT (MSVC stack-cookie `LDR X17, [X17]; SUB X17, SP, X17`, 32/64 ADD/SUB)
    //    - LDR + CSEL (`cmovcc reg, [mem]`, 32/64, live host flags & ctx flags, other==XZR & in-place)
    //    - Consecutive disp32 STR/STP WZR/XZR coalescing (same base & different base, mixed widths)
    //    - MOVZ/MOVN + CSEL/CSINC/CSINV/CSNEG, CMN, and one_page SP-relative STP
    //    - BFI top-bits pos in 1..3 (and + lea), bitfield ZF/SF forwarding to CBZ/TBZ
    //    - SMADDL/SMSUBL with live host flags (BMI2 MULX preserving flags across negative 32-bit inputs)
    //    - CSETM inverted CF polarity (`cmc; sbb`)
    const std::vector<std::uint32_t> prog = {
        // 1a. SUB #imm + sign-bit TBNZ #31 / TBZ #63 (dead flags & across plain STR):
        add_imm(false, true, false, 19, 19, 1),              // sub w19, w19, #1
        tbz(true, 31, 2, 19),                                // tbnz w19, #31, +2
        add_imm(true, false, false, 0, 0, 3),
        add_imm(true, true, false, 20, 20, 1),               // sub x20, x20, #1
        ldst_uimm(3, 0, 0, 16, 20),                          // str x20, [x16]
        tbz(false, 63, 2, 20),                               // tbz x20, #63, +2
        add_imm(true, false, false, 0, 0, 5),
        // 1b. Live in-region flag reader MUST survive ADD/SUB + TBNZ (negative test for early materialize):
        add_shift(true, true, true, 0, 2, 0, 1, 31),         // cmp x1, x2 (live!)
        add_imm(false, true, false, 21, 21, 1),              // sub w21, w21, #1
        tbz(true, 31, 2, 21),                                // tbnz w21, #31, +2
        add_imm(true, false, false, 0, 0, 7),
        csel(true, false, 2, 11, 0, 1, 22),                  // lt (observes cmp x1, x2!)
        // 1c. ADDS followed by TST Xd, Xd (CF/OF from ADDS must NOT leak as logic_flags_inst_!):
        add_imm(false, false, true, 23, 23, 1),              // adds w23, w23, #1 (sets CF/OF on overflow!)
        logic_shift(false, 3, 0, false, 23, 0, 23, 31),      // tst w23, w23 (clears CF/OF!)
        csel(true, false, 2, 2, 0, 1, 24),                   // hs (C must be 0!)
        csel(true, false, 2, 6, 0, 1, 25),                   // vs (V must be 0!)
        // 1d. ADD reg + CBZ/TBNZ #31:
        add_shift(false, false, false, 0, 5, 0, 23, 23),     // add w23, w23, w5
        tbz(true, 31, 2, 23),                                // tbnz w23, #31, +2
        add_imm(true, false, false, 0, 0, 11),
        // 1e. LDR + ADD/SUB_EXT (MSVC stack cookie + SP add + 32-bit uxtw):
        ldst_uimm(3, 1, 1, 16, 17),                          // ldr x17, [x16, #8]
        add_ext(true, true, false, 17, 3, 0, 31, 17),        // sub x17, sp, x17
        ldst_uimm(3, 1, 1, 16, 8),                           // ldr x8, [x16, #8]
        add_ext(true, false, false, 8, 3, 0, 31, 9),         // add x9, sp, x8
        kill(8),
        ldst_uimm(2, 1, 4, 16, 8),                           // ldr w8, [x16, #16]
        add_ext(false, true, false, 8, 2, 0, 5, 5),          // sub w5, w5, w8, uxtw (in-place!)
        kill(8),
        // 1f. LDR + CSEL (live host flags & ctx flags, 32/64, in-place & distinct, other==XZR):
        add_shift(true, true, true, 0, 2, 0, 1, 31),         // cmp x1, x2
        ldst_uimm(3, 1, 3, 16, 8),                           // ldr x8, [x16, #24]
        csel(true, false, 8, 0, 0, 19, 19),                  // csel x19, x19, x8, eq (in-place pinned!)
        kill(8),
        ldst_uimm(2, 1, 4, 16, 8),                           // ldr w8, [x16, #16]
        csel(false, false, 31, 11, 0, 8, 10),                // csel w10, w8, wzr, lt (other == WZR!)
        kill(8),
        // 1g. Consecutive disp32 STR/STP WZR/XZR coalescing (mixed widths):
        ldst_uimm(3, 0, 0x20, 16, 31),                       // str xzr, [x16, #0x100]
        ldst_uimm(0, 0, 0x108, 16, 31),                      // strb wzr, [x16, #0x108]
        ldst_uimm(1, 0, 0x85, 16, 31),                       // strh wzr, [x16, #0x10a]
        ldst_uimm(2, 0, 0x43, 16, 31),                       // str wzr, [x16, #0x10c]
        ldst_pair(2, 2, false, 0x22, 31, 16, 31),            // stp xzr, xzr, [x16, #0x110]
        // 1h. MOVZ/MOVN + CSEL/CSINC/CSINV/CSNEG & CMN:
        add_shift(true, true, true, 0, 2, 0, 1, 31),         // cmp x1, x2
        movw(false, 2, 0, 42, 8),
        csel(false, false, 8, 1, 0, 10, 11),                 // csel w11, w10, #42, ne
        movw(false, 2, 0, 99, 8),
        csel(false, false, 8, 12, 1, 10, 12),                // csinc w12, w10, #99, gt (-> 100)
        movw(true, 2, 0, 7, 8),
        csel(true, true, 8, 10, 0, 19, 13),                  // csinv x13, x19, #7, ge (-> ~7)
        movw(true, 2, 0, 13, 8),
        csel(true, true, 8, 13, 1, 19, 14),                  // csneg x14, x19, #13, le (-> -13)
        movw(true, 2, 0, 55, 8),
        csel(true, false, 19, 0, 0, 8, 15),                  // csel x15, #55, x19, eq (rn == imm!)
        kill(8),
        movw(false, 2, 0, 5, 8),
        add_shift(false, false, true, 0, 8, 0, 5, 31),       // cmn w5, #5
        csel(false, false, 2, 0, 0, 1, 26),                  // eq
        kill(8),
        // 1i. MOVZ/MOVN + one_page SP-relative STP:
        add_imm(true, true, false, 31, 31, 32),              // sub sp, sp, #32
        movw(true, 2, 0, 0x1234, 8),
        ldst_pair(2, 2, false, 0, 8, 31, 19),                // stp x19, x8, [sp, #0]
        movw(true, 0, 0, 0, 8),                              // mov x8, #-1
        ldst_pair(2, 2, false, 2, 8, 31, 8),                 // stp x8, x8, [sp, #16]
        kill(8),
        ldst_pair(2, 2, true, 0, 28, 31, 27),                // ldp x27, x28, [sp, #0]
        ldst_pair(2, 2, true, 2, 3, 31, 2),                  // ldp x2, x3, [sp, #16]
        add_imm(true, false, false, 31, 31, 32),             // add sp, sp, #32
        // 1j. BFI top-bits pos in 1..3 (32 & 64, distinct & self):
        bitfield(false, 1, 30, 29, 5, 27),                   // bfi w27, w5, #2, #30 (pos=2, len=30)
        bitfield(true, 1, 61, 60, 19, 28),                   // bfi x28, x19, #3, #61 (pos=3, len=61)
        bitfield(false, 1, 31, 30, 27, 27),                  // bfi w27, w27, #1, #31 (rn==rd!)
        // 1k. Bitfield UBFX/SBFX/UBFIZ + CBZ/CBNZ/TBNZ #31:
        bitfield(false, 2, 4, 15, 27, 8),                    // ubfx w8, w27, #4, #12
        cbz(false, false, 2, 8),                             // cbz w8, +2
        add_imm(true, false, false, 0, 0, 13),
        bitfield(false, 0, 4, 15, 27, 8),                    // sbfx w8, w27, #4, #12
        tbz(true, 31, 2, 8),                                 // tbnz w8, #31, +2
        add_imm(true, false, false, 0, 0, 17),
        // 1l. SMADDL/SMSUBL with live host flags (BMI2 MULX preserving flags):
        add_shift(true, true, true, 0, 2, 0, 1, 31),         // cmp x1, x2 (live!)
        dp3(true, 1, false, 6, 19, 4, 29),                   // smaddl x29, w4, w6, x19
        dp3(true, 1, true, 6, 20, 4, 7),                     // smsubl x7, w4, w6, x20
        csel(true, false, 2, 11, 0, 1, 8),                   // lt (observes cmp x1, x2!)
        // 1m. CSETM inverted CF polarity (HS after SUBS, LO after ADDS):
        add_shift(true, true, true, 0, 2, 0, 1, 31),         // cmp x1, x2
        csel(true, true, 31, 3, 0, 31, 4),                   // csetm x4, hs (cond=LO -> inverted CF!)
        add_shift(false, false, true, 0, 5, 0, 23, 31),      // cmn w23, w5
        csel(false, true, 31, 2, 0, 31, 6),                  // csetm w6, lo (cond=HS -> inverted CF!)
        kill_flags,
        nop(),
    };

    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        auto* mem = reinterpret_cast<std::uint8_t*>(r.data_base());
        std::memset(mem + 0x100, 0xaa, 0x40);
        for (unsigned i = 0; i < 8; ++i) {
            const std::uint64_t q1 = 0x1122334455667788ULL ^ (std::uint64_t{i} * 0x0101010101010101ULL);
            const std::uint32_t w1 = 0x80000000u ^ (i * 0x1234567u);
            const std::uint64_t q2 = 0xfedcba9876543210ULL + i;
            std::memcpy(mem + 8, &q1, 8);
            std::memcpy(mem + 16, &w1, 4);
            std::memcpy(mem + 24, &q2, 8);
            auto ctx = r.context(0x1a000 + static_cast<unsigned>(opt) * 16 + i);
            ctx.x[1] = i < 4 ? i : 10u - i;
            ctx.x[2] = 3;
            ctx.x[4] = (i & 1) ? 0x80000000ULL : ((i & 2) ? 0xffffffffULL : 0x12345ULL);   // signed 32-bit edge values!
            ctx.x[5] = (i & 1) ? 0xfffffffbULL : i;                                         // tests cmn w5, #5 == 0 too!
            ctx.x[6] = (i & 2) ? 0xfffffff0ULL : 0xf0ULL;
            ctx.x[16] = r.data_base();
            ctx.x[19] = i == 0 ? 0ULL : (i == 1 ? 0x80000000ULL : 1ULL);
            ctx.x[20] = i == 0 ? 0ULL : (i == 1 ? 0x8000000000000000ULL : 1ULL);
            ctx.x[21] = i == 0 ? 0ULL : 2ULL;
            ctx.x[23] = (i & 1) ? 0x7fffffffULL : 0xffffffffULL;                           // triggers ADDS overflow/carry!
            FX_CHECK(r.run(prog, ctx, "wave13 round3 opt=" + std::to_string(opt) + " i=" + std::to_string(i)));
        }
    }
    r.machine.options.optimize = saved_opt;

    // 2. Exact VEH fault reconstruction for every new faulting Round 3 cut:
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        // 2a. LDR + SUB_EXT SP (MSVC stack cookie) fault (ldr at word 1, folded=false => fault_word=0):
        check_fold_fault(
            {add_shift(true, true, true, 0, 2, 0, 1, 31),
             ldst_uimm(3, 1, 0, 9, 17), add_ext(true, true, false, 17, 3, 0, 31, 17),
             csel(true, false, 2, 11, 0, 1, 20)},
            0, "wave13 ldr+sub_ext sp fault", false, 0, 0, 0, 0);
        // 2b. LDR + CSEL fault BOTH when cond is TRUE (x1==x1) and FALSE (x1!=x1) (ldr at word 3 => fault_word=2):
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             add_shift(true, true, true, 0, 1, 0, 1, 31),    // cmp x1, x1 (EQ = true)
             ldst_uimm(3, 1, 0, 9, 8), csel(true, false, 8, 0, 0, 20, 20), kill(8)},
            2, "wave13 ldr+csel cond-true fault", false, 0, 0, 0, 0);
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             add_shift(true, true, true, 0, 1, 0, 1, 31),    // cmp x1, x1 (NE = false -> selects load!)
             ldst_uimm(3, 1, 0, 9, 8), csel(true, false, 8, 1, 0, 20, 20), kill(8)},
            2, "wave13 ldr+csel cond-false fault", false, 0, 0, 0, 0);
        // 2c. Consecutive disp32 STR XZR coalescing: 1st store faults at page+0 (word 0),
        //     and when 1st store succeeds at page+4088 and 2nd faults at page+4096, 1st store
        //     committed zeros and guest_pc is exact word 1!
        check_fold_fault(
            {ldst_uimm(3, 0, 0x20, 9, 31), ldst_uimm(3, 0, 0x21, 9, 31), nop()},
            0, "wave13 consec str xzr 1st-store fault", true, 0, 0, 0, 0x100);
        {
            auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            FX_REQUIRE(page != nullptr);
            std::memset(page, 0x5a, 8192);
            DWORD old = 0;
            FX_REQUIRE(VirtualProtect(page + 4096, 4096, PAGE_NOACCESS, &old));
            const std::vector<std::uint32_t> zprog = {
                ldst_uimm(3, 0, 0x20, 9, 31),                // 0: str xzr, [x9, #0x100] -> page+4088 (succeeds)
                ldst_uimm(3, 0, 0x21, 9, 31),                // 1: str xzr, [x9, #0x108] -> page+4096 (faults!)
                nop(),
            };
            auto* program = reinterpret_cast<std::uint32_t*>(r.program_base());
            for (std::size_t i = 0; i < zprog.size(); ++i) program[i] = zprog[i];
            program[zprog.size()] = a64::brk(0xdead);
            const BufferCode code(r.code_base(), r.program_base() + (zprog.size() + 1) * 4);
            auto ctx = r.context(55900 + static_cast<unsigned>(opt));
            ctx.x[9] = reinterpret_cast<std::uint64_t>(page) + (4096 - 0x108);
            r.machine.reset();
            r.machine.prepare(ctx);
            const auto* host = r.machine.entry_for(r.program_base(), code);
            FX_REQUIRE(host != nullptr);
            g_ff = {};
            g_ff.region = &r.machine.regions.back();
            g_ff.host = reinterpret_cast<std::uintptr_t>(host) - r.machine.regions.back().entries[0].offset;
            g_ff.resume = ctx.stub_dispatch_exit;
            auto* handler = AddVectoredExceptionHandler(1, fold_fault_handler);
            ctx.pc = r.program_base();
            r.machine.enter(ctx, host);
            RemoveVectoredExceptionHandler(handler);
            FX_REQUIRE(g_ff.hit);
            FX_CHECK_EQ(g_ff.guest_pc, r.program_base() + 4);
            FX_CHECK_EQ(g_ff.address, reinterpret_cast<std::uintptr_t>(page + 4096));
            std::uint64_t written = 1;
            std::memcpy(&written, page + 4088, 8);
            FX_CHECK_EQ(written, 0ULL);                      // 1st store committed before 2nd faulted!
            FX_REQUIRE(VirtualProtect(page + 4096, 4096, PAGE_READWRITE, &old));
            ctx.pc = g_ff.guest_pc;
            r.machine.reset();
            const auto res = r.machine.run(ctx, code, kReturnToHostPc);
            FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
            std::uint64_t written2 = 1;
            std::memcpy(&written2, page + 4096, 8);
            FX_CHECK_EQ(written2, 0ULL);                     // 2nd store committed on resume!
            VirtualFree(page, 0, MEM_RELEASE);
        }
    }
    r.machine.options.optimize = saved_opt;

    // 2d. Regression checks verifying key Round 3 codegen cuts shrink hot bytes:
    if (core::isel_on(core::isel_no_fold)) {
        // Consecutive disp32 STR XZR shares one zero_reg (shorter than NOP-separated stores):
        const auto coalesced = translate_words(
            {ldst_uimm(3, 0, 0x20, 19, 31), ldst_uimm(3, 0, 0x21, 19, 31), ldst_uimm(3, 0, 0x22, 19, 31)}, true);
        const auto separated = translate_words(
            {ldst_uimm(3, 0, 0x20, 19, 31), nop(), ldst_uimm(3, 0, 0x21, 19, 31), nop(),
             ldst_uimm(3, 0, 0x22, 19, 31)},
            true);
        FX_CHECK(coalesced.stats.hot_bytes < separated.stats.hot_bytes);
    }

    // 3. Targeted core::decode verification for all fast-pathed SlowCls instructions.
    core::Inst di{};
    // ADR & ADRP (positive & negative offsets)
    FX_CHECK(core::decode(0x10000081u, 0x1000, di) && di.kind == core::Kind::adr && di.rd == 1 && di.imm == 0x1010);
    FX_CHECK(core::decode(0x90000022u, 0x1234, di) && di.kind == core::Kind::adr && di.rd == 2 && di.imm == 0x5000);
    // RET (x30 & custom reg), BR, BLR
    FX_CHECK(core::decode(0xd65f03c0u, 0x1000, di) && di.kind == core::Kind::ret && di.rn == 30);
    FX_CHECK(core::decode(0xd65f0120u, 0x1000, di) && di.kind == core::Kind::ret && di.rn == 9);
    FX_CHECK(core::decode(0xd61f0200u, 0x1000, di) && di.kind == core::Kind::branch_reg && di.rn == 16);
    FX_CHECK(core::decode(0xd63f0100u, 0x1000, di) && di.kind == core::Kind::branch_link_reg && di.rn == 8);
    // LDUR/STUR/pre/post & invalid PRFUM pre/post
    FX_CHECK(core::decode(0xf85f83e0u, 0x1000, di) && di.kind == core::Kind::load_store &&
             di.mode == core::AddrMode::offset && di.imm == -8 && di.rd == 0 && di.rn == 31);
    FX_CHECK(core::decode(0xf84087e1u, 0x1000, di) && di.kind == core::Kind::load_store &&
             di.mode == core::AddrMode::post && di.imm == 8 && di.rd == 1);
    FX_CHECK(core::decode(0xf81f0ffeu, 0x1000, di) && di.kind == core::Kind::load_store &&
             di.mode == core::AddrMode::pre && di.imm == -16 && di.mem == core::MemOp::store);
    FX_CHECK(!core::decode(0xf8800400u, 0x1000, di));   // invalid PRFUM post-index
    // TBZ/TBNZ (bit 0, bit 31, bit 32, bit 63)
    FX_CHECK(core::decode(tbz(false, 0, 4, 5), 0x1000, di) && di.kind == core::Kind::test_branch &&
             !di.sf && di.op == 0 && di.amount == 0 && di.rd == 5 && di.imm == 0x1010);
    FX_CHECK(core::decode(tbz(true, 31, -2, 7), 0x1000, di) && di.kind == core::Kind::test_branch &&
             !di.sf && di.op == 1 && di.amount == 31 && di.rd == 7 && di.imm == 0x0ff8);
    FX_CHECK(core::decode(tbz(true, 63, 3, 9), 0x1000, di) && di.kind == core::Kind::test_branch &&
             di.sf && di.op == 1 && di.amount == 63 && di.rd == 9 && di.imm == 0x100c);
    // Bitfield valid & invalid 32-bit immr/imms >= 32
    FX_CHECK(core::decode(bitfield(false, 1, 30, 29, 5, 6), 0x1000, di) && di.kind == core::Kind::bitfield &&
             !di.sf && di.op == 1 && di.amount == 30 && di.imms == 29 && di.rn == 5 && di.rd == 6);
    FX_CHECK(!core::decode(bitfield(false, 2, 32, 0, 5, 6), 0x1000, di));
    // CSEL/CSINC/CSINV/CSNEG valid & invalid bit 11
    FX_CHECK(core::decode(csel(true, true, 8, 12, 1, 9, 10), 0x1000, di) && di.kind == core::Kind::csel &&
             di.sf && di.op == 3 && di.cond == 12 && di.rm == 8 && di.rn == 9 && di.rd == 10);
    FX_CHECK(!core::decode(csel(true, false, 8, 0, 0, 9, 10) | 0x800u, 0x1000, di));
    // ADD/SUB ext valid & invalid imm3 > 4
    FX_CHECK(core::decode(add_ext(true, true, false, 17, 3, 0, 31, 17), 0x1000, di) &&
             di.kind == core::Kind::add_sub_ext && di.sf && di.op == 1 && !di.s && di.shift == 3 && di.amount == 0);
    FX_CHECK(!core::decode(add_ext(true, false, false, 8, 2, 5, 9, 10), 0x1000, di));
}

FX_TEST(core_fx14_4_direct_ctx_and_fusions) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opts = r.machine.options;
    const auto kill = [](unsigned reg) { return movw(true, 2, 0, 0, reg); };
    const auto kill_flags = add_shift(true, true, true, 0, 31, 0, 31, 31);

    // 1. Direct [r15+x_disp] context writes, in-place RMWs, and source operands
    //    (both before straight-line branch/exit flush boundaries and under full
    //    dirty-scratch-GPR pressure).
    const std::vector<std::uint32_t> direct_ctx_prog = {
        // 1a. Direct context writes straight-line into a conditional branch:
        movw(true, 2, 0, 0x1234, 21),                       // movz x21, #0x1234
        movw(false, 2, 0, 0, 22),                           // movz w22, #0
        movw(true, 0, 0, 0, 23),                            // movn x23, #0 (-1)
        movw(false, 2, 0, 0x5678, 24),                      // movz w24, #0x5678
        movw(false, 3, 1, 0x1234, 24),                      // movk w24, #0x1234, lsl #16
        movw(true, 2, 0, 0x0100, 25),                       // relocation-guarded 0x100
        movw(true, 2, 0, 1, 26),                            // relocation-guarded 1
        logic_imm(true, 1, 1, 0, 7, 31, 27),                // orr x27, xzr, #0xff
        logic_imm(false, 2, 0, 0, 15, 31, 28),              // eor w28, wzr, #0xffff
        add_imm(true, false, false, 14, 31, 0),             // mov x14, sp
        logic_shift(false, 1, 0, false, 19, 0, 31, 15),     // mov w15, w19 (must zero upper 32!)
        add_shift(true, true, true, 0, 2, 0, 1, 31),        // cmp x1, x2
        csel(false, false, 31, 1, 1, 31, 12),               // cset w12, eq
        csel(true, false, 31, 10, 1, 31, 13),               // cset x13, lt
        bcond(0, 2),                                        // b.eq +2 (flush boundary!)
        add_imm(true, false, false, 0, 0, 1),
        // 1b. In-place RMWs on unpinned registers before a branch (both 32 & 64-bit):
        add_imm(true, false, false, 21, 21, 0x40),          // add x21, x21, #0x40
        add_imm(false, true, true, 22, 22, 1),              // subs w22, w22, #1
        add_shift(true, false, false, 0, 1, 0, 23, 23),     // add x23, x23, x1
        add_shift(false, true, false, 0, 24, 0, 31, 24),    // neg w24, w24
        logic_imm(true, 0, 1, 0, 15, 25, 25),               // and x25, x25, #0xffff
        logic_imm(false, 1, 0, 0, 3, 26, 26),               // orr w26, w26, #0xf
        logic_imm(true, 2, 1, 0, 7, 27, 27),                // eor x27, x27, #0xff
        logic_shift(true, 1, 0, true, 28, 0, 31, 28),       // mvn x28, x28
        logic_shift(false, 0, 0, false, 1, 0, 12, 12),      // and w12, w12, w1
        bitfield(true, 2, 61, 60, 13, 13),                  // lsl x13, x13, #3
        bitfield(false, 2, 4, 31, 14, 14),                  // lsr w14, w14, #4 (zeroes upper 32!)
        bitfield(true, 0, 5, 63, 15, 15),                   // asr x15, x15, #5
        extr(false, 11, 7, 11, 11),                         // ror w11, w11, #7 (zeroes upper 32!)
        cbz(true, false, 2, 21),                            // cbz x21, +2
        add_imm(true, false, false, 0, 0, 3),
        // 1c. Direct [r15+x_disp] source operands under register pressure:
        logic_imm(true, 3, 1, 32, 31, 21, 31),              // tst x21, #0xffffffff00000000 (non-imm32)
        csel(true, false, 31, 1, 1, 31, 3),                 // cset x3, eq
        logic_imm(false, 3, 0, 0, 7, 22, 31),               // tst w22, #0xff (imm32)
        csel(true, false, 31, 0, 1, 31, 4),                 // cset x4, ne
        logic_shift(true, 3, 0, false, 23, 0, 1, 31),       // tst x1, x23
        logic_shift(true, 0, 0, true, 24, 0, 1, 5),         // bic x5, x1, x24 (BMI1 andn)
        dp1(true, 4, 25, 6),                                // clz x6, x25
        dp1(false, 0, 26, 7),                               // rbit w7, w26
        dp1(false, 4, 7, 7),                                // clz w7, w7 (rbit+clz -> tzcnt)
        dp1(true, 3, 27, 8),                                // rev x8, x27 (movbe)
        dp1(true, 2, 28, 9),                                // rev32 x9, x28
        dp1(false, 1, 22, 10),                              // rev16 w10, w22
        extr(true, 23, 13, 23, 11),                         // ror x11, x23, #13
        bitfield(true, 2, 5, 12, 24, 12),                   // ubfx x12, x24, #5, #8 (non-byte-aligned)
        bitfield(true, 0, 3, 18, 25, 13),                   // sbfx x13, x25, #3, #16 (non-byte-aligned)
        dp2(true, 8, 1, 26, 14),                            // lslv x14, x26, x1 (BMI2 shlx)
        dp2(false, 9, 1, 27, 15),                           // lsrv w15, w27, w1 (BMI2 shrx)
        dp2(true, 10, 1, 28, 19),                           // asrv x19, x28, x1 (BMI2 sarx)
        dp3(true, 6, false, 21, 31, 22, 20),                // umulh x20, x22, x21 (BMI2 mulx)
        add_shift(true, true, true, 0, 2, 0, 1, 31),        // cmp x1, x2 (live flags!)
        add_shift(true, false, false, 0, 23, 2, 23, 8),     // add x8, x23, x23, lsl #2 (self-add *5)
        dp3(true, 0, false, 24, 31, 25, 9),                 // mul x9, x25, x24 (live flags -> mulx!)
        csel(true, false, 2, 11, 0, 1, 10),                 // csel x10, x1, x2, lt (observes cmp!)
        // Known-const SDIV/UDIV reading cold uncached source directly:
        movw(false, 2, 0, 7, 11),                           // w11 = 7 (safe non-zero, non--1 divisor)
        dp2(false, 3, 11, 24, 12),                          // sdiv w12, w24, w11
        dp2(true, 2, 11, 25, 13),                           // udiv x13, x25, x11
        kill_flags,
        nop(),
    };

    // 2. Paired 128-bit STP/LDP (clean, dirty, XZR disp8/disp32, pre/post writeback, immediate read)
    //    + cold-section SDIV/UDIV & 2/3/4-insn SDIV/UDIV+MSUB edge cases.
    const std::vector<std::uint32_t> pair_and_div_prog = {
        // 2a. Paired 128-bit STP/LDP via vmove:
        ldst_pair(2, 2, false, 0, 22, 16, 21),              // stp x21, x22, [x16, #0]
        ldst_pair(2, 2, false, 2, 24, 16, 23),              // stp x23, x24, [x16, #16]
        ldst_pair(2, 2, false, 4, 31, 16, 31),              // stp xzr, xzr, [x16, #32] (disp8)
        ldst_pair(2, 2, false, 32, 31, 16, 31),             // stp xzr, xzr, [x16, #256] (disp32)
        add_imm(true, false, false, 25, 16, 64),            // x25 = x16 + 64
        ldst_pair(2, 3, false, 2, 22, 25, 21),              // stp x21, x22, [x25, #16]! (pre-index)
        ldst_pair(2, 2, true, 0, 24, 16, 23),               // ldp x23, x24, [x16, #0] (not read soon)
        ldst_pair(2, 1, true, -2, 22, 25, 21),              // ldp x21, x22, [x25], #-16 (post-index)
        add_imm(true, false, false, 21, 21, 1),             // dirty x21, clean x22!
        ldst_pair(2, 2, false, 6, 22, 16, 21),              // stp x21, x22, [x16, #48] (must use dirty x21!)
        ldst_pair(2, 2, true, 6, 27, 16, 26),               // ldp x26, x27, [x16, #48]
        add_shift(true, false, false, 0, 27, 0, 26, 0),     // immediate consumer of x26 & x27
        // 2b. Cold-section SDIV/UDIV standalone, 2-insn & 3-insn interleaved SDIV/UDIV+MSUB:
        dp2(false, 3, 5, 4, 8),                             // sdiv w8, w4, w5
        dp2(true, 2, 7, 6, 9),                              // udiv x9, x6, x7
        dp2(false, 3, 5, 4, 10),                            // sdiv w10, w4, w5
        dp3(false, 0, true, 5, 4, 10, 11),                  // msub w11, w10, w5, w4 (2-insn srem!)
        dp2(true, 2, 7, 6, 12),                             // udiv x12, x6, x7
        dp3(true, 0, true, 7, 6, 12, 13),                   // msub x13, x12, x7, x6 (2-insn urem!)
        dp2(false, 3, 5, 4, 14),                            // sdiv w14, w4, w5
        add_imm(false, false, false, 15, 1, 7),             // unrelated filler (3-insn interleaved!)
        dp3(false, 0, true, 5, 4, 14, 19),                  // msub w19, w14, w5, w4
        dp2(true, 3, 7, 6, 20),                             // sdiv x20, x6, x7 (64-bit signed!)
        dp3(true, 0, true, 7, 6, 20, 28),                   // msub x28, x20, x7, x6
        nop(),
    };

    // 3. New FX14-4 scalar & load-op fusions:
    //    - MOVZ/MOVN + MADD/MSUB/SMADDL/UMADDL/SMSUBL/UMSUBL (with live flags)
    //    - MOVZ/MOVN + STR/STRB/STRH disp32 (safe & relocation-guarded)
    //    - LDR* + TST known-const, LDRSB/LDRSH + CMP #imm (positive & negative MI/VS)
    //    - LDR + shifted CMP, LDR + LSLV/LSRV/ASRV, LDR + UBFX/SBFX
    //    - Dead-temp LDR* + LSL/LSR/ASR/AND/ORR/EOR/ANDS/ADD/SUB/ADDS/SUBS #imm into distinct c.rd
    const std::vector<std::uint32_t> fusions_prog = {
        // 3a. MOVZ/MOVN + MADD/MSUB/SMADDL/UMADDL/SMSUBL/UMSUBL with live flags preserved:
        add_shift(true, true, true, 0, 2, 0, 1, 31),        // cmp x1, x2 (live flags!)
        movw(true, 2, 0, 0, 8),
        dp3(true, 0, false, 8, 19, 4, 20),                  // madd x20, x4, #0, x19
        movw(true, 2, 0, 12, 8),
        dp3(true, 0, false, 8, 19, 4, 21),                  // madd x21, x4, #12, x19
        movw(true, 2, 0, 24, 8),
        dp3(true, 0, true, 8, 19, 4, 22),                   // msub x22, x4, #24, x19
        movw(false, 2, 0, 96, 8),
        dp3(true, 1, false, 8, 19, 4, 23),                  // smaddl x23, w4, #96, x19
        movw(false, 2, 0, 48, 8),
        dp3(true, 5, false, 8, 19, 4, 24),                  // umaddl x24, w4, #48, x19
        movw(false, 0, 0, 6, 8),                            // movn w8, #6 (-7)
        dp3(true, 1, true, 8, 19, 4, 25),                   // smsubl x25, w4, #-7, x19
        movw(false, 2, 0, 9, 8),
        dp3(true, 5, true, 8, 19, 4, 26),                   // umsubl x26, w4, #9, x19
        kill(8),
        csel(true, false, 2, 12, 0, 1, 27),                 // gt (observes live cmp x1, x2!)
        // 3b. MOVZ/MOVN + STR/STRB/STRH disp32 (both safe disp32=0x120 and guarded 0x100/0x140):
        movw(true, 2, 0, 0x1234, 8),
        ldst_uimm(3, 0, 0x24, 16, 8),                       // str x8, [x16, #0x120]
        movw(false, 2, 0, 0x5678, 8),
        ldst_uimm(2, 0, 0x40, 16, 8),                       // str w8, [x16, #0x100] (guarded disp)
        movw(false, 2, 0, 0x0100, 8),
        ldst_uimm(2, 0, 0x50, 16, 8),                       // str w8, [x16, #0x140] (guarded imm & disp)
        movw(false, 0, 0, 5, 8),                            // movn w8, #5 (-6)
        ldst_uimm(1, 0, 0x94, 16, 8),                       // strh w8, [x16, #0x128]
        movw(false, 2, 0, 0xab, 8),
        ldst_uimm(0, 0, 0x12a, 16, 8),                      // strb w8, [x16, #0x12a]
        kill(8),
        // 3c. LDR* + TST known-constant mask:
        movw(false, 2, 0, 0x55, 10),
        ldst_uimm(2, 1, 4, 16, 8),                          // ldr w8, [x16, #16]
        logic_shift(false, 3, 0, false, 10, 0, 8, 31),      // tst w8, w10
        bcond(0, 2),
        add_imm(true, false, false, 0, 0, 5),
        kill(8),
        // 3d. LDRSB/LDRSH + CMP #imm (positive signed/unsigned + negative MI/VS):
        ldst_uimm(0, 2, 0, 16, 8),                          // ldrsb x8, [x16]
        add_imm(true, true, true, 31, 8, 5),                // cmp x8, #5
        bcond(11, 2),                                       // b.lt +2 (signed consumer!)
        add_imm(true, false, false, 0, 0, 7),
        ldst_uimm(0, 3, 0, 16, 8),                          // ldrsb w8, [x16]
        add_imm(false, true, true, 31, 8, 127),             // cmp w8, #127
        bcond(2, 2),                                        // b.hs +2 (unsigned: -1 >= 127!)
        add_imm(true, false, false, 0, 0, 11),
        ldst_uimm(1, 2, 1, 16, 8),                          // ldrsh x8, [x16, #2]
        add_imm(true, true, true, 31, 8, 100),              // cmp x8, #100
        bcond(12, 2),                                       // b.gt +2
        add_imm(true, false, false, 0, 0, 13),
        // Negative: MI (4) reads N directly (differs for 8-bit vs 32/64-bit sub on e.g. 0 - 127!):
        ldst_uimm(0, 3, 0, 16, 8),                          // ldrsb w8, [x16]
        add_imm(false, true, true, 31, 8, 127),             // cmp w8, #127
        bcond(4, 2),                                        // b.mi +2 (MUST NOT narrow-cmp!)
        add_imm(true, false, false, 0, 0, 17),
        kill(8),
        // 3e. LDR + shifted CMP:
        ldst_uimm(3, 1, 1, 16, 8),                          // ldr x8, [x16, #8]
        add_shift(true, true, true, 0, 4, 2, 8, 31),        // cmp x8, x4, lsl #2
        csel(true, false, 31, 13, 1, 31, 11),               // cset x11, gt
        ldst_uimm(2, 1, 4, 16, 8),                          // ldr w8, [x16, #16]
        add_shift(false, true, true, 1, 5, 3, 8, 31),       // cmp w8, w5, lsr #3
        csel(true, false, 31, 2, 1, 31, 12),                // cset x12, lo
        kill(8),
        // 3f. LDR + BMI2 LSLV/LSRV/ASRV & LDR + UBFX/SBFX:
        ldst_uimm(3, 1, 1, 16, 8),                          // ldr x8, [x16, #8]
        dp2(true, 8, 1, 8, 13),                             // lslv x13, x8, x1
        ldst_uimm(2, 1, 4, 16, 8),                          // ldr w8, [x16, #16]
        dp2(false, 9, 1, 8, 14),                            // lsrv w14, w8, w1
        ldst_uimm(3, 1, 3, 16, 8),                          // ldr x8, [x16, #24]
        dp2(true, 10, 1, 8, 15),                            // asrv x15, x8, x1
        ldst_uimm(3, 1, 3, 16, 8),                          // ldr x8, [x16, #24]
        bitfield(true, 2, 5, 12, 8, 20),                    // ubfx x20, x8, #5, #8
        ldst_uimm(3, 1, 3, 16, 8),                          // ldr x8, [x16, #24]
        bitfield(true, 0, 3, 18, 8, 21),                    // sbfx x21, x8, #3, #16
        ldst_uimm(2, 1, 4, 16, 8),                          // ldr w8, [x16, #16]
        bitfield(false, 2, 5, 15, 8, 22),                   // ubfx w22, w8, #5, #11 (BEXTR!)
        kill(8),
        // 3g. Dead-temp LDR* + unary/imm-op into distinct c.rd != d.rd (with ZF forwarding & live flags!):
        add_shift(true, true, true, 0, 2, 0, 1, 31),        // cmp x1, x2 (live flags!)
        ldst_uimm(2, 1, 4, 16, 8),                          // ldr w8, [x16, #16]
        bitfield(false, 2, 29, 28, 8, 23),                  // lsl w23, w8, #3 (dead w8, live flags!)
        ldst_uimm(3, 1, 3, 16, 8),                          // ldr x8, [x16, #24]
        bitfield(true, 2, 4, 63, 8, 24),                    // lsr x24, x8, #4
        ldst_uimm(3, 1, 3, 16, 8),                          // ldr x8, [x16, #24]
        bitfield(true, 0, 6, 63, 8, 25),                    // asr x25, x8, #6
        ldst_uimm(3, 1, 1, 16, 8),                          // ldr x8, [x16, #8]
        add_imm(true, false, false, 26, 8, 0x30),           // add x26, x8, #0x30 (live flags!)
        csel(true, false, 2, 11, 0, 1, 28),                 // lt (observes live cmp x1, x2!)
        ldst_uimm(2, 1, 4, 16, 8),                          // ldr w8, [x16, #16]
        logic_imm(false, 0, 0, 0, 7, 8, 23),                // and w23, w8, #0xff
        ldst_uimm(3, 1, 3, 16, 8),                          // ldr x8, [x16, #24]
        logic_imm(true, 1, 1, 0, 3, 8, 24),                 // orr x24, x8, #0xf
        ldst_uimm(3, 1, 3, 16, 8),                          // ldr x8, [x16, #24]
        logic_imm(true, 2, 1, 0, 7, 8, 25),                 // eor x25, x8, #0xff
        ldst_uimm(3, 1, 1, 16, 8),                          // ldr x8, [x16, #8]
        add_imm(true, true, true, 26, 8, 1),                // subs x26, x8, #1 (ZF forwarding!)
        cbz(true, false, 2, 26),                            // cbz x26, +2
        add_imm(true, false, false, 0, 0, 29),
        ldst_uimm(0, 1, 0, 16, 8),                          // ldrb w8, [x16]
        logic_imm(false, 3, 0, 0, 3, 8, 27),                // ands w27, w8, #0xf
        cbz(false, true, 2, 27),                            // cbnz w27, +2
        add_imm(true, false, false, 0, 0, 31),
        kill(8),
        kill_flags,
        nop(),
    };

    // 4. ADRP/ADR + ADD + dead-addr LDR/STR reusing nearby ADR base:
    const auto page_base = r.program_base() & ~0xfffULL;
    auto* const rw_page = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(page_base + 0x2000));
    const std::uint64_t init_q0 = 0x1122334455667788ULL;
    const std::uint64_t init_q1 = 0x99aabbccddeeff00ULL;
    std::memcpy(rw_page + 0x40, &init_q0, 8);
    std::memcpy(rw_page + 0x48, &init_q1, 8);
    const std::vector<std::uint32_t> adr_dead_prog = {
        adr(true, 2, 19),                                   // x19 = page_base + 0x2000 (nearby base!)
        adr(true, 2, 8),                                    // x8 = page_base + 0x2000
        add_imm(true, false, false, 8, 8, 0x40),            // x8 += 0x40 (dead after LDR!)
        ldst_uimm(3, 1, 0, 8, 20),                          // ldr x20, [x8] (distinct dest!)
        adr(true, 2, 8),                                    // x8 = page_base + 0x2000
        add_imm(true, false, false, 8, 8, 0x50),            // x8 += 0x50 (dead after STR!)
        ldst_uimm(3, 0, 0, 8, 20),                          // str x20, [x8]
        adr(true, 2, 8),                                    // x8 = page_base + 0x2000
        ldst_uimm(3, 1, 10, 8, 21),                         // ldr x21, [x8, #0x50] (reads back stored val!)
        kill(8),
        nop(),
    };

    const struct { std::int8_t opt; bool fast0; } modes[] = {{0, false}, {1, false}, {0, true}};
    for (const auto mode : modes) {
        r.machine.options.optimize = mode.opt;
        r.machine.options.fast_tier0 = mode.fast0;
        auto* mem = reinterpret_cast<std::uint8_t*>(r.data_base());
        std::memset(mem + 0x100, 0x55, 0x80);
        const std::uint8_t sb_vals[] = {0x00, 0x05, 0x7f, 0x80, 0xff};
        const std::int16_t sh_vals[] = {0, 100, 101, -1, -32768};
        const std::uint64_t div_num[] = {0ull, 1ull, ~0ull, 42ull, static_cast<std::uint64_t>(-42LL),
                                         0x80000000ull, 0x8000000000000000ull, 0x7fffffffull};
        const std::uint64_t div_den[] = {0ull, 1ull, ~0ull, 7ull, static_cast<std::uint64_t>(-7LL),
                                         0xffffffffull, 0x80000000ull, 3ull};
        for (unsigned i = 0; i < 8; ++i) {
            mem[0] = sb_vals[i % std::size(sb_vals)];
            const std::int16_t sh = sh_vals[i % std::size(sh_vals)];
            std::memcpy(mem + 2, &sh, 2);
            const std::uint64_t q1 = i == 0 ? 1ull : (0x123456789abcdef0ULL ^ (std::uint64_t{i} * 0x101010101010101ULL));
            const std::uint32_t w1 = i == 0 ? 0u : (0x80000055u ^ (i * 0x11111111u));
            const std::uint64_t q2 = 0xfedcba9876543210ULL + i * 17;
            std::memcpy(mem + 8, &q1, 8);
            std::memcpy(mem + 16, &w1, 4);
            std::memcpy(mem + 24, &q2, 8);
            auto ctx = r.context(0x1b000 + static_cast<unsigned>(mode.opt) * 64 + (mode.fast0 ? 128u : 0u) + i);
            ctx.x[1] = i;
            ctx.x[2] = 3;
            ctx.x[4] = div_num[i];
            ctx.x[5] = div_den[i];
            ctx.x[6] = div_num[(i + 5) % std::size(div_num)];
            ctx.x[7] = div_den[(i + 2) % std::size(div_den)];
            ctx.x[11] = 0xdeadbeef12345678ULL ^ i;
            ctx.x[16] = r.data_base();
            ctx.x[19] = 0xabcdef0100000000ULL | (i * 0x12345u + 7u);
            for (unsigned g = 21; g <= 28; ++g)
                ctx.x[g] = (0x55aa000000000000ULL ^ (std::uint64_t{g} << 36)) | (i * 0x10101u + g);
            FX_CHECK(r.run(direct_ctx_prog, ctx, "fx14-4 direct_ctx"));
            FX_CHECK(r.run(pair_and_div_prog, ctx, "fx14-4 pair_and_div"));
            FX_CHECK(r.run(fusions_prog, ctx, "fx14-4 fusions"));
        }
        FX_CHECK(r.run(adr_dead_prog, r.context(0x1b200 + static_cast<unsigned>(mode.opt) + (mode.fast0 ? 8u : 0u)),
                       "fx14-4 adr dead-addr"));
    }

    // 5. VEH fault exactness for direct context writes under pressure, MOVZ+STR disp32,
    //    dead-temp LDR+OP, LDRSB+CMP, LDR+LSLV/UBFX, and paired 128-bit STP/LDP across page boundaries!
    for (const auto mode : modes) {
        r.machine.options.optimize = mode.opt;
        r.machine.options.fast_tier0 = mode.fast0;
        // 5a. Direct context writes under dirty-GPR pressure before a faulting LDR:
        check_fold_fault(
            {movw(true, 2, 0, 0x111, 21), movw(true, 2, 0, 0x222, 22), movw(true, 2, 0, 0x333, 23),
             movw(true, 2, 0, 0x444, 24), movw(true, 2, 0, 0x555, 25), movw(true, 2, 0, 0x666, 26),
             movw(true, 2, 0, 0x777, 27), movw(true, 2, 0, 0x888, 28),
             add_imm(true, false, false, 21, 21, 9), add_imm(false, true, false, 22, 22, 2),
             ldst_uimm(3, 1, 0, 9, 0)},
            9, "fx14-4 direct ctx pressure fault", false, 0, 0, 0, 0);
        // 5b. MOVZ + STR disp32 fault: safe disp32=0x220 folds (faults at MOVZ word 0),
        //     relocation-guarded disp32=0x120 does NOT fold (faults at STR word 1):
        check_fold_fault(
            {movw(true, 2, 0, 0x1234, 8), ldst_uimm(3, 0, 0x44, 9, 8), kill(8)},
            0, "fx14-4 movz+str disp32 safe fault", true, 0, 0, 0, 0x220);
        check_fold_fault(
            {movw(true, 2, 0, 0x1234, 8), ldst_uimm(3, 0, 0x24, 9, 8), kill(8)},
            0, "fx14-4 movz+str disp32 guarded nofold fault", false, 0, 0, 0, 0x120);
        // 5c. Dead-temp LDR + ADD/AND/LSL #imm into distinct pinned dest (faults before modifying dest!):
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             add_shift(true, true, true, 0, 2, 0, 1, 31),
             ldst_uimm(3, 1, 0, 9, 8), add_imm(true, false, false, 20, 8, 0x30),
             kill(8), csel(true, false, 2, 11, 0, 1, 21)},
            2, "fx14-4 dead-temp ldr+add imm fault", false, 0, 0, 0, 0);
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             ldst_uimm(2, 1, 0, 9, 8), bitfield(false, 2, 29, 28, 8, 20), kill(8)},
            1, "fx14-4 dead-temp ldr+lsl imm fault", false, 0, 0, 0, 0);
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), add_imm(true, false, false, 20, 20, 1),
             ldst_uimm(2, 1, 0, 9, 8), logic_imm(false, 0, 0, 0, 7, 8, 20), kill(8)},
            1, "fx14-4 dead-temp ldr+and imm fault", false, 0, 0, 0, 0);
        // 5d. LDRSB+CMP, LDR+LSLV, LDR+UBFX faults (use core add x0,x0,#0 spacer, not system nop):
        const auto core_nop = add_imm(true, false, false, 0, 0, 0);
        check_fold_fault(
            {core_nop, ldst_uimm(0, 2, 0, 9, 8), add_imm(true, true, true, 31, 8, 5), bcond(11, 2),
             add_imm(true, false, false, 0, 0, 1), kill(8), kill_flags},
            0, "fx14-4 ldrsb+cmp fault", false, 0, 0, 0, 0);
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), ldst_uimm(3, 1, 0, 9, 8),
             dp2(true, 8, 1, 8, 20), kill(8)},
            0, "fx14-4 ldr+lslv fault", false, 0, 0, 0, 0);
        check_fold_fault(
            {add_imm(true, false, false, 20, 20, 1), ldst_uimm(3, 1, 0, 9, 8),
             bitfield(true, 2, 5, 12, 8, 20), kill(8)},
            0, "fx14-4 ldr+ubfx fault", false, 0, 0, 0, 0);
        // 5e. Paired 128-bit LDP/STP straddling RW/NOACCESS boundary (page+4088):
        //     Neither dest nor writeback base may change on fault, and resume completes identically!
        check_fold_fault(
            {core_nop, ldst_pair(2, 2, true, 0, 22, 9, 21), core_nop},
            0, "fx14-4 128b ldp offset page-boundary fault", false, 4096 - 8, 4096, 0, 4096);
        check_fold_fault(
            {core_nop, ldst_pair(2, 1, true, 2, 22, 9, 21), core_nop},
            0, "fx14-4 128b ldp post-index page-boundary fault", false, 4096 - 8, 4096, 0, 4096);
        check_fold_fault(
            {core_nop, ldst_pair(2, 2, false, 0, 22, 9, 21), core_nop},
            0, "fx14-4 128b stp offset page-boundary fault", false, 4096 - 8, 4096, 0, 4096);
        check_fold_fault(
            {core_nop, ldst_pair(2, 3, false, 2, 22, 9, 21), core_nop},
            0, "fx14-4 128b stp pre-index page-boundary fault", false, 4096 - 24, 4096, 0, 4096);
        check_fold_fault(
            {core_nop, ldst_pair(2, 2, false, 0, 31, 9, 31), core_nop},
            0, "fx14-4 128b stp xzr page-boundary fault", false, 4096 - 8, 4096, 0, 4096);
    }

    // 5f. Explicit atomicity check for 128-bit STP x21, x22, [x9] straddling page+4088:
    //     on page-boundary fault at page+4096, first 8 bytes at page+4088 MUST remain untouched!
    {
        r.machine.options.optimize = 1;
        r.machine.options.fast_tier0 = false;
        auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        FX_REQUIRE(page != nullptr);
        std::memset(page, 0x5a, 8192);
        DWORD old = 0;
        FX_REQUIRE(VirtualProtect(page + 4096, 4096, PAGE_NOACCESS, &old));
        const std::vector<std::uint32_t> sprog = {
            add_imm(true, false, false, 0, 0, 0),
            ldst_pair(2, 2, false, 0, 22, 9, 21),           // 1: stp x21, x22, [x9] -> 128-bit vmove!
            add_imm(true, false, false, 0, 0, 0),
        };
        auto* program = reinterpret_cast<std::uint32_t*>(r.program_base());
        for (std::size_t i = 0; i < sprog.size(); ++i) program[i] = sprog[i];
        program[sprog.size()] = a64::brk(0xdead);
        const BufferCode code(r.code_base(), r.program_base() + (sprog.size() + 1) * 4);
        auto ctx = r.context(56100);
        ctx.x[9] = reinterpret_cast<std::uint64_t>(page) + (4096 - 8);
        ctx.x[21] = 0x1122334455667788ULL;
        ctx.x[22] = 0x99aabbccddeeff00ULL;
        r.machine.reset();
        r.machine.prepare(ctx);
        const auto* host = r.machine.entry_for(r.program_base(), code);
        FX_REQUIRE(host != nullptr);
        g_ff = {};
        g_ff.region = &r.machine.regions.back();
        g_ff.host = reinterpret_cast<std::uintptr_t>(host) - r.machine.regions.back().entries[0].offset;
        g_ff.resume = ctx.stub_dispatch_exit;
        auto* handler = AddVectoredExceptionHandler(1, fold_fault_handler);
        ctx.pc = r.program_base();
        r.machine.enter(ctx, host);
        RemoveVectoredExceptionHandler(handler);
        FX_REQUIRE(g_ff.hit);
        FX_CHECK_EQ(g_ff.guest_pc, r.program_base() + 4);
        FX_CHECK_EQ(g_ff.address, reinterpret_cast<std::uintptr_t>(page + 4096));
        std::uint64_t low8 = 0;
        std::memcpy(&low8, page + 4088, 8);
        FX_CHECK_EQ(low8, 0x5a5a5a5a5a5a5a5aULL);           // single 16B store is fault-atomic!
        FX_REQUIRE(VirtualProtect(page + 4096, 4096, PAGE_READWRITE, &old));
        ctx.pc = g_ff.guest_pc;
        r.machine.reset();
        const auto res = r.machine.run(ctx, code, kReturnToHostPc);
        FX_CHECK(res.ok && res.reason == ExitReason::brk && res.arg == 0xdead);
        std::uint64_t hi8 = 0;
        std::memcpy(&low8, page + 4088, 8);
        std::memcpy(&hi8, page + 4096, 8);
        FX_CHECK_EQ(low8, 0x1122334455667788ULL);
        FX_CHECK_EQ(hi8, 0x99aabbccddeeff00ULL);
        VirtualFree(page, 0, MEM_RELEASE);
    }
    r.machine.options = saved_opts;

    // 6. Hot-byte codegen regression checks (paired 128-bit STP/LDP & dead-temp LDR+OP):
    if (core::isel_on(core::isel_no_fold)) {
        // Adjacent unpinned STP x21, x22 uses 128-bit vmove (shorter than non-adjacent STP x21, x23):
        const auto adj_stp = translate_words({ldst_pair(2, 2, false, 0, 22, 31, 21), ret()}, true);
        const auto nonadj_stp = translate_words({ldst_pair(2, 2, false, 0, 23, 31, 21), ret()}, true);
        FX_CHECK(adj_stp.stats.hot_bytes < nonadj_stp.stats.hot_bytes);
        // Adjacent unpinned LDP x21, x22 before RET uses 128-bit vmove:
        const auto adj_ldp = translate_words({ldst_pair(2, 2, true, 0, 22, 31, 21), ret()}, true);
        const auto nonadj_ldp = translate_words({ldst_pair(2, 2, true, 0, 23, 31, 21), ret()}, true);
        FX_CHECK(adj_ldp.stats.hot_bytes < nonadj_ldp.stats.hot_bytes);
    }

    // 7. Targeted core::decode verification for fast-pathed SlowCls::logic_imm:
    core::Inst di{};
    FX_CHECK(core::decode(logic_imm(false, 0, 0, 0, 7, 5, 6), 0x1000, di) &&
             di.kind == core::Kind::logic_imm && !di.sf && di.op == 0 && !di.s && di.imm == 0xff && di.rn == 5 && di.rd == 6);
    FX_CHECK(core::decode(logic_imm(true, 1, 1, 0, 15, 31, 7), 0x1000, di) &&
             di.kind == core::Kind::logic_imm && di.sf && di.op == 1 && !di.s && di.imm == 0xffff && di.rn == 31 && di.rd == 7);
    FX_CHECK(core::decode(logic_imm(true, 3, 1, 32, 31, 8, 31), 0x1000, di) &&
             di.kind == core::Kind::logic_imm && di.sf && di.op == 3 && di.s &&
             di.imm == static_cast<std::int64_t>(0xffffffff00000000ULL));
    FX_CHECK(!core::decode(logic_imm(false, 0, 1, 0, 7, 5, 6), 0x1000, di));      // invalid: sf=0 with N=1
    FX_CHECK(!core::decode(logic_imm(true, 0, 1, 0, 63, 5, 6), 0x1000, di));      // invalid: all-ones mask
}

// The high bit of the bit number comes from sf, the other five from
// bits 23:19. The low immediate still has to sign-extend independently.
FX_TEST(isel_test_branch_shared_templates) {
    for (unsigned bit = 0; bit < 64; ++bit) {
        for (const bool nz : {false, true}) {
            for (const int offset : {-8192, -1, 0, 8191}) {
                core::Inst d;
                const auto w = a64::tbz(nz, bit, offset, 23);
                FX_REQUIRE(core::decode(w, 0x10000, d));
                FX_CHECK(d.kind == core::Kind::test_branch && d.rd == 23 && d.word == w);
                FX_CHECK(d.sf == (bit >= 32) && d.op == static_cast<unsigned>(nz) && d.amount == bit);
                FX_CHECK(d.imm == 0x10000 + 4 * offset);
            }
        }
    }
}

FX_TEST(isel_scalar_mask_flags_and_carry) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (unsigned i = 0; i < 32; ++i) {
            auto ctx = r.context(0x15a00 + i);
            ctx.x[16] = (i & 1) ? 0x80000080u : 0x7fffff7fu;
            ctx.x[17] = (i & 2) ? ~0ULL : 1;
            const auto kill_flags = add_imm(true, true, true, 31, 0, 1);
            // Defer a TST past a flag-free ADD to a sign-sensitive branch
            // whose *outgoing* flags are dead. SF of a byte TEST is wrong.
            FX_CHECK(r.run({logic_imm(false, 3, 0, 25, 0, 16, 31), add_imm(true, false, false, 1, 1, 1),
                            bcond(4, 2), add_imm(true, false, false, 2, 2, 1), kill_flags},
                           ctx, "deferred bit 7 TST before MI"));
            // A word ALU can compute the X value, but cannot forward SF from
            // bit 31 into TST Xd,Xd. Observe both NZCV and the condition.
            FX_CHECK(r.run({add_imm(false, false, false, 8, 16, 0),
                            logic_imm(true, 1 + (i & 1), 1, 0, 2, 8, 8),
                            logic_shift(true, 3, 0, false, 8, 0, 8, 31),
                            csel(true, true, 31, 4, 0, 31, 7)},
                           ctx, "zero-extended logic and full-width TST"));
            // Exercise every CCMP immediate NZCV with the condition true
            // and false. CSETM has to leave carry intact for the ADC/SBC.
            ctx.nzcv = (i & 16) ? 0x40000000u : 0u;
            FX_CHECK(r.run({ccmp(true, (i & 1) != 0, true, 2, 0, 17, i & 15),
                            csel(true, true, 31, 1, 0, 31, 15),
                            adc(true, (i & 2) != 0, true, 31, 23, 23),
                            adc(true, (i & 4) != 0, false, 16, 24, 24)},
                           ctx, "conditional flags and carry chain"));
            for (const unsigned cond : {2u, 3u}) {
                const auto carry = add_imm(true, (i & 1) != 0, true, 31, 17, 1);
                FX_CHECK(r.run({carry, csel(true, true, 31, cond, 0, 31, 8), kill_flags,
                                carry, csel(false, false, 16, cond, 1, 16, 16), kill_flags},
                               ctx, "CSETM and CINC with dead carry"));
            }
        }
    }
    r.machine.options = saved;
}

FX_TEST(isel_widening_multiply_aliases) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        for (const unsigned op : {0u, 1u, 5u}) {
            for (const bool sub : {false, true}) {
                for (const unsigned rd : {8u, 12u, 19u, 21u}) {
                    for (unsigned i = 0; i < 8; ++i) {
                        auto ctx = r.context(0x15b00 + i);
                        ctx.x[8] = 0xffffffff80000001ULL;
                        ctx.x[12] = 0x01234567ffffffffULL;
                        std::vector<std::uint32_t> w;
                        if (i & 1) w.push_back(bitfield(true, op == 1 ? 0 : 2, 0, 31, 8, 8));
                        if (i & 2) w.push_back(movw(true, 2, 0, 43, 12));
                        w.push_back(add_imm(true, true, true, 31, 19, 1));
                        w.push_back(dp3(true, op, sub, 12, 19, 8, rd));
                        if (i & 4) w.push_back(csel(true, false, 19, 2, 0, 21, 22));
                        else w.push_back(add_imm(true, true, true, 31, rd, 1));
                        FX_CHECK(r.run(w, ctx, "multiply destination alias" + hex_words(w)));
                    }
                }
            }
        }
    }
    r.machine.options = saved;
}

FX_TEST(isel_folded_adr_and_load_faults) {
    using namespace a64;
    auto& r = runner();
    const auto saved = r.machine.options;
    for (const std::int8_t opt : {std::int8_t{0}, std::int8_t{1}}) {
        r.machine.options.optimize = opt;
        const auto cmp = add_imm(true, true, true, 31, 2, 128);
        const auto kill = movw(true, 2, 0, 7, 8);
        // LDRSB/SH W writes a zero-extended 32-bit result to X. A negative
        // narrow source is positive when a following CMP reads X.
        for (const unsigned size : {0u, 1u}) {
            auto ctx = r.context(0x15d00 + size);
            ctx.x[16] = r.data_base();
            std::memset(reinterpret_cast<void*>(ctx.x[16]), 0xff, 2);
            FX_CHECK(r.run({ldst_uimm(size, 3, 0, 16, 8), add_imm(true, true, true, 31, 8, 1),
                            csel(true, false, 1, 11, 0, 0, 3), kill, cmp},
                           ctx, "signed W load before X compare"));
        }
        // Straddle the guard page. AND must not narrow the eight-byte read.
        check_fold_fault({cmp, ldst_uimm(3, 1, 0, 9, 8), logic_imm(true, 0, 1, 0, 7, 8, 19), kill,
                          csel(true, false, 1, 2, 0, 0, 3)},
                         0, "wide load and byte mask", false, 4092, 4096, 0, 4096);
        check_fold_fault({cmp, ldst_uimm(3, 1, 0, 9, 8), add_shift(true, true, false, 0, 1, 0, 8, 19), kill,
                          csel(true, false, 1, 2, 0, 0, 3)},
                         0, "load minus register with live NZCV", false, 0, 0, 0, 0);
        // The second store must report its own PC, after the first has retired.
        check_fold_fault({ldst_uimm(3, 0, 0, 9, 31), ldst_uimm(3, 0, 1, 9, 31)},
                         0, "second zero store", false, 4088, 4096, 0, 4096);
        // Place the faulting data at a fixed page delta from our ADRP.
        auto* page = reinterpret_cast<std::uint8_t*>((r.program_base() & ~0xfffULL) + 0x8000);
        check_fold_fault({adr(true, 8, 8), add_imm(true, false, false, 8, 8, 0x100), ldst_uimm(3, 1, 32, 8, 8)},
                         0, "ADRP ADD load into base", true, 0, 0, 0, 0x200, page);
        // NZCV is dead after the store, but it is still visible to a fault
        // handler. A scratch zero made with XOR would corrupt that snapshot.
        const auto overwrite_flags = add_imm(true, true, true, 31, 1, 128);
        check_fold_fault({cmp, ldst_uimm(3, 0, 0, 9, 31), ldst_uimm(3, 0, 1, 9, 31), overwrite_flags},
                         1, "zero run before flag overwrite", false, 4088, 4096, 0, 4096);
        check_fold_fault({cmp, adr(true, 8, 8), add_imm(true, false, false, 8, 8, 0x100),
                          ldst_uimm(3, 0, 32, 8, 31), kill, overwrite_flags},
                         1, "folded zero store with dead NZCV", true, 0, 0, 0, 0x200, page);
        check_fold_fault({cmp, adr(true, 8, 8), add_imm(true, false, false, 8, 8, 0x100),
                          ldst_uimm(3, 1, 32, 8, 8), add_shift(true, false, false, 0, 1, 0, 8, 19), kill},
                         1, "folded load and add with live NZCV", true, 0, 0, 0, 0x200, page);
        // After folding ADRP + ADD + STR, x8 need not contain the ADD result.
        // A later ADRP must use a real base. Observe the reloaded value and
        // the newly materialized address, with and without a live literal base.
        const std::vector<std::uint32_t> w = {
            adr(true, 2, 8), add_imm(true, false, false, 8, 8, 0x100), ldst_uimm(3, 0, 32, 8, 3),
            adr(true, 2, 8), add_imm(true, false, false, 8, 8, 0x80), ldst_uimm(3, 1, 48, 8, 8),
            adr(true, 3, 19), add_imm(true, false, false, 19, 19, 0x88), nop(),
        };
        auto ctx = r.context(0x15c00);
        ctx.x[8] = ~0ULL;
        FX_CHECK(r.run(w, ctx, "folded ADD must not become an address base"));
        FX_CHECK_EQ(r.actual.x[8], ctx.x[3]);
        FX_CHECK_EQ(r.actual.x[19], (r.program_base() & ~0xfffULL) + 0x3088);
    }
    r.machine.options = saved;
}

FX_TEST(core_n16_4_direct_ctx_across_fault) {
    using namespace a64;
    auto& r = runner();
    const auto saved_opts = r.machine.options;

    const auto mov_gmem_imm32_bytes = [](unsigned g, std::uint32_t imm) {
        const auto disp = static_cast<std::int8_t>(ctx_disp(offsetof(GuestContext, x) + g * 8));
        return std::vector<std::uint8_t>{
            0x49, 0xc7, 0x47, static_cast<std::uint8_t>(disp),
            static_cast<std::uint8_t>(imm & 0xffu),
            static_cast<std::uint8_t>((imm >> 8) & 0xffu),
            static_cast<std::uint8_t>((imm >> 16) & 0xffu),
            static_cast<std::uint8_t>((imm >> 24) & 0xffu),
        };
    };
    const auto has_gmem_reg_store = [](const TranslatedRegion& region, unsigned g) {
        const auto disp = static_cast<std::uint8_t>(static_cast<std::int8_t>(ctx_disp(offsetof(GuestContext, x) + g * 8)));
        const auto& code = region.code;
        for (std::size_t i = 0; i + 3 < code.size(); ++i) {
            if ((code[i] == 0x49 || code[i] == 0x4d) && code[i + 1] == 0x89 &&
                (code[i + 2] & 0xc7u) == 0x47u && code[i + 3] == disp)
                return true;
        }
        return false;
    };

    // 1. Differential correctness (positive + negative controls) across tiers.
    // 1a. Positive: direct-ctx writes (MOVZ/MOVN/#0, MOV Xd,SP, MOV Wd,Wm with
    //     already_z32, proven no-op SXTW/UXTW/UXTB/UXTH, CSET, in-place RMWs)
    //     across an intervening may_fault access before a branch/exit boundary.
    const std::vector<std::uint32_t> pos_prog = {
        ldst_uimm(1, 1, 0, 16, 9),                          // ldrh w9, [x16]
        bitfield(false, 2, 8, 31, 9, 21),                   // lsr w21, w9, #8 (proves ext_zero32 | ext_sign32)
        bitfield(true, 0, 0, 31, 21, 22),                   // sxtw x22, w21 (no-op -> direct [r15+x_disp(22)])
        ldst_uimm(0, 1, 0, 16, 10),                         // ldrb w10, [x16] (already_narrow 8)
        bitfield(false, 2, 0, 7, 10, 23),                   // uxtb w23, w10 (no-op -> direct [r15+x_disp(23)])
        bitfield(true, 2, 0, 15, 9, 24),                    // uxth x24, w9 (no-op -> direct [r15+x_disp(24)])
        bitfield(true, 0, 0, 31, 21, 31),                   // sxtw xzr, w21 (rd==31 must be ignored!)
        movw(true, 2, 0, 0, 0),                             // mov x0, #0 (direct across str -> b!)
        movw(true, 0, 0, 0, 25),                            // mov x25, #-1 (direct across str)
        add_imm(true, false, false, 26, 31, 0),             // mov x26, sp (direct across str)
        logic_shift(false, 1, 0, false, 21, 0, 31, 27),     // mov w27, w21 (already_z32 -> direct across str)
        add_shift(true, true, true, 0, 2, 0, 1, 31),        // cmp x1, x2
        csel(true, false, 31, 1, 1, 31, 28),                // cset x28, eq (direct across str)
        add_imm(true, false, false, 14, 14, 5),             // in-place add x14, x14, #5 (direct across str)
        ldst_uimm(3, 0, 1, 16, 9),                          // str x9, [x16, #8] (may_fault!)
        b(1),                                               // flush boundary
        nop(),
    };

    // 1b. Negative controls: cases where direct-ctx across may_fault MUST NOT
    //     corrupt values or defeat dead-store elimination.
    const std::vector<std::uint32_t> neg_prog = {
        // Unproven SXTW with bit 31 set (0x00000000_80000001 -> must sign-extend to 0xffffffff_80000001):
        bitfield(true, 0, 0, 31, 5, 22),                    // sxtw x22, w5 (x5 unproven!)
        // Unproven MOV Wd, Wm with dirty upper 32 bits (must zero upper 32):
        logic_shift(false, 1, 0, false, 6, 0, 31, 23),      // mov w23, w6 (x6 has dirty high half!)
        // 32-bit MOVN w24, #0 (0x00000000_ffffffff, must NOT sign-extend via mov qword [mem], -1):
        movw(false, 0, 0, 0, 24),                           // mov w24, #-1
        // Relocation-guarded immediates (1 and 0x100) before may_fault:
        movw(true, 2, 0, 1, 25),
        movw(true, 2, 0, 0x100, 26),
        // Dirty cached slot + in-place RMW before may_fault (must NOT RMW stale memory):
        add_imm(true, false, false, 27, 1, 5),              // dirties x27 in cache
        add_imm(true, false, false, 27, 27, 7),             // in-place RMW on dirty cached x27
        // Read after may_fault (must remain exact):
        movw(true, 2, 0, 0x1234, 28),
        ldst_uimm(3, 1, 0, 16, 8),                          // may_fault load
        add_shift(true, false, false, 0, 8, 0, 28, 0),      // reads x28 after fault!
        // Overwritten after may_fault:
        movw(true, 2, 0, 0x2222, 11),
        ldst_uimm(3, 1, 0, 16, 9),                          // may_fault load
        movw(true, 2, 0, 0x3333, 11),                       // overwrites x11
        // Dead-after-fault across jump:
        movw(true, 2, 0, 0x4444, 12),
        ldst_uimm(3, 1, 0, 16, 10),                         // may_fault load
        b(2),
        add_imm(true, false, false, 0, 0, 1),
        movw(true, 2, 0, 0x5555, 12),                       // kills x12 at jump target
        nop(),
    };

    struct Mode { std::int8_t opt; bool fast0; };
    static constexpr Mode modes[] = {{0, false}, {1, false}, {0, true}};
    for (const auto mode : modes) {
        r.machine.options.optimize = mode.opt;
        r.machine.options.fast_tier0 = mode.fast0;
        auto* mem = reinterpret_cast<std::uint8_t*>(r.data_base());
        const std::uint64_t vals[] = {0ull, 0x00ffull, 0x80ffull, 0xffffull, 0x123456789abcdef0ull};
        for (unsigned i = 0; i < std::size(vals); ++i) {
            std::memcpy(mem, &vals[i], 8);
            auto ctx = r.context(0x1c000 + static_cast<unsigned>(mode.opt) * 32 + (mode.fast0 ? 64u : 0u) + i);
            ctx.x[1] = i;
            ctx.x[2] = 2;
            ctx.x[5] = 0x0000000080000001ULL + i;           // bit 31 set, upper 32 clear!
            ctx.x[6] = 0xdeadbeef12345678ULL ^ i;           // dirty upper 32 bits!
            ctx.x[14] = 0x1000ULL + i;
            ctx.x[16] = r.data_base();
            for (unsigned g = 21; g <= 28; ++g) ctx.x[g] = 0xaaaaaaaaaaaaaaaaULL ^ g;
            FX_CHECK(r.run(pos_prog, ctx, "n16-4 direct_ctx across fault positive"));
            FX_CHECK(r.run(neg_prog, ctx, "n16-4 direct_ctx across fault negative"));
        }
    }

    // 2. Falsifiable codegen assertions (positive firing vs negative controls).
    if (core::isel_on(core::isel_no_srcreg) && core::isel_on(core::isel_no_zext)) {
        // 2a. Positive: `mov x21, #0; str x8, [x16, #0x38]; ret` (unpinned direct-ctx
        //     across a faulting store) must emit `mov qword ptr [r15 + x_disp(21)], 0`.
        const auto pos_imm_reg = translate_words({
            movw(true, 2, 0, 0, 21),
            ldst_uimm(3, 0, 7, 16, 8),
            ret(),
        }, false);
        FX_CHECK(contains(pos_imm_reg, mov_gmem_imm32_bytes(21, 0)));

        // 2b. Negative control (read after fault): `mov x21, #0x1234; ldr x8, [x16]; add x0, x21, x8; ret`
        //     MUST NOT emit direct `mov qword ptr [r15 + x_disp(21)], 0x1234`.
        const auto neg_read_reg = translate_words({
            movw(true, 2, 0, 0x1234, 21),
            ldst_uimm(3, 1, 0, 16, 8),
            add_shift(true, false, false, 0, 8, 0, 21, 0),
            ret(),
        }, false);
        FX_CHECK(!contains(neg_read_reg, mov_gmem_imm32_bytes(21, 0x1234)));

        // 2c. Negative control (overwritten after fault): `mov x21, #0x1234; ldr x8, [x16]; mov x21, #0x5678; ret`
        //     MUST NOT emit direct `mov qword ptr [r15 + x_disp(21)], 0x1234` (avoids dead store).
        const auto neg_ovw_reg = translate_words({
            movw(true, 2, 0, 0x1234, 21),
            ldst_uimm(3, 1, 0, 16, 8),
            movw(true, 2, 0, 0x5678, 21),
            ret(),
        }, false);
        FX_CHECK(!contains(neg_ovw_reg, mov_gmem_imm32_bytes(21, 0x1234)));
        FX_CHECK(contains(neg_ovw_reg, mov_gmem_imm32_bytes(21, 0x5678)));

        // 2d. Negative control (fault-only liveness across jump):
        //     `mov x21, #0x1234; ldr x8, [x16]; b +2; nop; mov x21, #0x5678; ret`
        //     In Tier-2 (dead_on && write_back), x21 is dead immediately after ldr, so
        //     direct_ctx_plan_ok MUST NOT emit a direct store for 0x1234.
        {
            const std::vector<std::uint32_t> dead_after_fault = {
                movw(true, 2, 0, 0x1234, 21),
                ldst_uimm(3, 1, 0, 16, 8),
                b(2),
                nop(),
                movw(true, 2, 0, 0x5678, 21),
                ret(),
            };
            auto* program = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(r.program_base()));
            std::memcpy(program, dead_after_fault.data(), dead_after_fault.size() * 4);
            const BufferCode code(r.code_base(), r.program_base() + dead_after_fault.size() * 4);
            TranslateOptions opts;
            opts.optimize = 1;
            const auto reg = translate_region(r.program_base(), code, opts);
            FX_CHECK(!contains(reg, mov_gmem_imm32_bytes(21, 0x1234)));
        }

        // 2e. Negative control (relocation-guarded imm 1 & 32-bit movn -1):
        const auto neg_guard_reg = translate_words({
            movw(true, 2, 0, 1, 21),
            movw(false, 0, 0, 0, 22),
            ldst_uimm(3, 1, 0, 16, 8),
            ret(),
        }, false);
        FX_CHECK(!contains(neg_guard_reg, mov_gmem_imm32_bytes(21, 1)));
        FX_CHECK(!contains(neg_guard_reg, mov_gmem_imm32_bytes(22, 0xffffffffu)));

        // 2f. Positive: proven no-op `sxtw x22, w21` across faulting `ldrsw` before `br`
        //     (CPython _PyEval_EvalFrameDefault +0x21ed08..+0x21ed48 shape) writes
        //     `[r15 + x_disp(22)]` directly and uses fewer hot_bytes than unproven sxtw.
        const auto sxtw_proven = translate_words({
            ldst_uimm(1, 1, 0, 20, 9),                      // ldrh w9, [x20]
            bitfield(false, 2, 8, 31, 9, 21),               // lsr w21, w9, #8 (proves ext_sign32)
            bitfield(true, 0, 0, 31, 21, 22),               // sxtw x22, w21 -> direct [r15+x_disp(22)]
            ldst_reg(2, 2, 9, 2, true, 16, 8),              // ldrsw x8, [x16, w9, uxtw #2] (may_fault!)
            br(8),
        }, false);
        const auto sxtw_unproven = translate_words({
            ldst_uimm(2, 1, 0, 20, 21),                     // ldr w21, [x20] (bit 31 unknown!)
            bitfield(true, 0, 0, 31, 21, 22),               // sxtw x22, w21 (must movsxd!)
            ldst_reg(2, 2, 21, 2, true, 16, 8),             // ldrsw x8, [x16, w21, uxtw #2]
            br(8),
        }, false);
        FX_CHECK(has_gmem_reg_store(sxtw_proven, 22));
        // Proven sxtw eliminates movsxd AND the intermediate copy+flush GPR:
        // check against reading x22 after ldrsw (which forbids direct_ctx).
        const auto sxtw_proven_read = translate_words({
            ldst_uimm(1, 1, 0, 20, 9),
            bitfield(false, 2, 8, 31, 9, 21),
            bitfield(true, 0, 0, 31, 21, 22),
            ldst_reg(2, 2, 9, 2, true, 16, 8),
            add_shift(true, false, false, 0, 22, 0, 8, 8),  // reads x22!
            br(8),
        }, false);
        FX_CHECK(sxtw_proven.stats.hot_bytes < sxtw_proven_read.stats.hot_bytes);
        (void)sxtw_unproven;
    }

    // 3. VEH fault exactness: direct-ctx writes before a faulting LDR must leave
    //    exact post-write GuestContext values at the fault PC (including when
    //    overwriting a previously dirty cached GPR!) and resume cleanly.
    for (const auto mode : modes) {
        r.machine.options.optimize = mode.opt;
        r.machine.options.fast_tier0 = mode.fast0;
        // 3a. Direct-ctx MOV #imm + proven SXTW + CSET + in-place RMW before faulting LDR:
        check_fold_fault({
            add_imm(true, false, false, 21, 1, 9),          // dirty x21 in cache first!
            movw(true, 2, 0, 0x1234, 21),                   // overwrite dirty x21 via direct-ctx!
            bitfield(false, 2, 8, 31, 1, 25),               // lsr w25, w1, #8 (proves ext_sign32)
            bitfield(true, 0, 0, 31, 25, 22),               // sxtw x22, w25 via direct-ctx!
            add_imm(true, false, false, 23, 23, 7),         // in-place RMW x23 via direct-ctx!
            add_shift(true, true, true, 0, 2, 0, 1, 31),    // cmp x1, x2
            csel(true, false, 31, 1, 1, 31, 24),            // cset x24, eq via direct-ctx!
            ldst_uimm(3, 1, 0, 9, 8),                       // 7: faulting LDR (fault_word + 1)!
        }, 6, "n16-4 direct ctx across fault + dirty overwrite", false, 0, 0, 0, 0);

        // 3b. Negative control VEH fault: fault-only live x21 MUST still equal 0x1234
        //     when the LDR faults even though x21 is killed on the non-faulting path!
        check_fold_fault({
            movw(true, 2, 0, 0x1234, 21),
            ldst_uimm(3, 1, 0, 9, 8),                       // 1: faulting LDR (fault_word + 1)!
            b(2),
            add_imm(true, false, false, 0, 0, 1),
            movw(true, 2, 0, 0x5678, 21),
        }, 0, "n16-4 fault-only live negative control", false, 0, 0, 0, 0);

        // 3c. Negative control VEH fault: dirty cached slot + in-place RMW before fault!
        check_fold_fault({
            add_imm(true, false, false, 21, 1, 5),          // dirty x21 in cache
            add_imm(true, false, false, 21, 21, 7),         // RMW must use dirty cache, not stale mem!
            ldst_uimm(3, 1, 0, 9, 8),                       // 2: faulting LDR (fault_word + 1)!
        }, 1, "n16-4 dirty cached rmw before fault", false, 0, 0, 0, 0);
    }

    r.machine.options = saved_opts;
}
