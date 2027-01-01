// Differential tests for lowerings from the SIMD&FP cost audit (owner: neon):
// 64-bit vector results that skip the upper-half zeroing when every source
// is known zero above bit 64, and USHL/SSHL by register (vpsignd negation on
// S lanes, the AVX2 vpsllvq/vpsrlvq sequence on D lanes), and 16-bit lanes of
// every register shift through the AVX2 dword variable shifts, PMULL .8B by PMULLW. Each runs with the
// new lowering and with TRANSMUTE_FX_NEON=nozero64,oldshl,oldvarshift,oldpmull8 (knob override), at
// every host feature level and in every harness configuration, including the
// known-zero-upper context (claims derived from the start state).
#include "fx/translator/emit_neon_internal.hpp"
#include "fx/translator/emit_neon_test_util.hpp"

#include <cstdio>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::neon_test;

namespace {

constexpr int kOld = neon::neon_no_zero64 | neon::neon_old_shl | neon::neon_old_var_shift | neon::neon_old_pmull8 |
                     neon::neon_old_mull_elem | neon::neon_old_widen_hi | neon::neon_old_rshl |
                     neon::neon_old_ushl8;

template <class F> void for_both_lowerings(F&& body) {
    for (const int bits : {0, kOld}) {
        neon::neon_set_knobs_for_testing(bits);
        body();
    }
    neon::neon_set_knobs_for_testing(-1);
}

// Boundary-biased lanes with the upper halves of most registers zero (as
// after LDR D / 64-bit vector results), so the known-zero claims apply.
GuestContext dform_context(std::uint64_t seed, unsigned size) {
    GuestContext ctx = special_context(seed, size);
    std::uint64_t state = seed ^ 0x5555;
    for (unsigned r = 0; r < 32; ++r)
        if (rnd(state) % 4 != 0) ctx.v[r][1] = 0;
    return ctx;
}

bool run_word(std::uint32_t word, const GuestContext& ctx, const char* label) {
    const auto outcome = check(emit_neon, ctx, word, label);
    if (outcome == Outcome::mismatch) return false;
    return true;
}

} // namespace

FX_TEST(neon_lowering_dform_known_zero_upper) {
    unsigned words = 0;
    for_both_lowerings([&] {
        std::uint64_t state = 77;
        // Three same (integer) with Q = 0: every opcode and size.
        for (unsigned opc = 0; opc < 0x18; ++opc)
            for (unsigned u = 0; u < 2; ++u)
                for (unsigned size = 0; size < 4; ++size)
                    for (unsigned s = 0; s < 3; ++s) {
                        const unsigned rd = rnd(state) % 8, rn = rnd(state) % 8, rm = rnd(state) % 8;
                        const std::uint32_t w = 0x0e200400u | (u << 29) | (size << 22) | (rm << 16) | (opc << 11) |
                                                (rn << 5) | rd;
                        if (!run_word(w, dform_context(rnd(state), size < 3 ? size : 2), "three_same 64-bit")) return;
                        ++words;
                    }
        // Shifts by immediate with Q = 0 (non-narrowing, non-widening).
        for (unsigned opc : {0x00u, 0x02u, 0x04u, 0x06u, 0x08u, 0x0au, 0x0cu, 0x0eu})
            for (unsigned u = 0; u < 2; ++u)
                for (unsigned immh = 1; immh < 8; ++immh)
                    for (unsigned s = 0; s < 3; ++s) {
                        const unsigned immb = rnd(state) % 8, rd = rnd(state) % 8, rn = rnd(state) % 8;
                        const std::uint32_t w = 0x0f000400u | (u << 29) | (immh << 19) | (immb << 16) | (opc << 11) |
                                                (rn << 5) | rd;
                        const unsigned size = immh >= 4 ? 2 : immh >= 2 ? 1 : 0;
                        if (!run_word(w, dform_context(rnd(state), size), "shift_imm 64-bit")) return;
                        ++words;
                    }
    });
    std::printf("    %u words\n", words);
    print_stats("after dform_known_zero_upper");
}

FX_TEST(neon_lowering_register_shift_all_counts) {
    unsigned words = 0;
    for_both_lowerings([&] {
        for (unsigned u = 0; u < 2; ++u) {
            // USHL/SSHL .2S/.4S/.2D and scalar D: every count byte (-128..127)
            // appears in some lane, on boundary-biased values.
            struct Form { std::uint32_t base; unsigned size, lanes; };
            const Form forms[] = {{0x0ea04400u, 2, 2}, {0x4ea04400u, 2, 4}, {0x4ee04400u, 3, 2}, {0x5ee04400u, 3, 1}};
            for (const auto& f : forms) {
                std::uint64_t state = f.base + u;
                for (unsigned c0 = 0; c0 < 256; c0 += f.lanes) {
                    for (const auto& [rd, rn, rm] : {std::tuple{0u, 1u, 2u}, std::tuple{1u, 1u, 2u}, std::tuple{2u, 1u, 2u}}) {
                        auto ctx = special_context(rnd(state), f.size);
                        auto* bytes = reinterpret_cast<std::uint8_t*>(ctx.v[rm]);
                        for (unsigned l = 0; l < 16u >> f.size; ++l)
                            bytes[l << f.size] = static_cast<std::uint8_t>(c0 + l % f.lanes);
                        if (rnd(state) % 2) ctx.v[rn][1] = 0;
                        const std::uint32_t w = f.base | (u << 29) | (rm << 16) | (rn << 5) | rd;
                        if (!run_word(w, ctx, "ushl/sshl counts")) return;
                        ++words;
                    }
                }
            }
        }
    });
    std::printf("    %u words\n", words);
    print_stats("after register_shift_all_counts");
}

FX_TEST(neon_lowering_register_shift_h_lanes) {
    unsigned words = 0;
    for_both_lowerings([&] {
        // SSHL/USHL, SQSHL/UQSHL, SRSHL/URSHL, SQRSHL/UQRSHL on .4H, .8H and
        // scalar H (saturating forms): every count byte (-128..127) in some
        // lane, garbage in the count's high bytes, boundary-biased values.
        for (unsigned opc = 0x08; opc <= 0x0b; ++opc)
            for (unsigned u = 0; u < 2; ++u)
                for (const std::uint32_t base : {0x0e600400u, 0x4e600400u, 0x5e600400u}) {
                    if (base == 0x5e600400u && (opc & 1) == 0) continue;   // scalar H: saturating forms only
                    const unsigned lanes = base == 0x0e600400u ? 4 : 8;
                    std::uint64_t state = base + opc * 2 + u;
                    for (unsigned c0 = 0; c0 < 256; c0 += lanes) {
                        for (const auto& [rd, rn, rm] : {std::tuple{0u, 1u, 2u}, std::tuple{1u, 1u, 2u}, std::tuple{2u, 1u, 2u},
                                                        std::tuple{3u, 2u, 2u}}) {
                            auto ctx = special_context(rnd(state), 1);
                            auto* bytes = reinterpret_cast<std::uint8_t*>(ctx.v[rm]);
                            for (unsigned l = 0; l < 8; ++l) bytes[2 * l] = static_cast<std::uint8_t>(c0 + l % lanes);
                            if (rnd(state) % 2) ctx.v[rn][1] = 0;
                            const std::uint32_t w = base | (u << 29) | (rm << 16) | (opc << 11) | (rn << 5) | rd;
                            if (!run_word(w, ctx, "h-lane register shift")) return;
                            ++words;
                        }
                    }
                }
    });
    std::printf("    %u words\n", words);
    print_stats("after register_shift_h_lanes");
}

FX_TEST(neon_lowering_register_shift_every_form_all_counts) {
    unsigned words = 0;
    for_both_lowerings([&] {
        // SSHL/USHL, SQSHL/UQSHL, SRSHL/URSHL, SQRSHL/UQRSHL on every arrangement
        // and the scalar forms: every count byte (-128..127) in some lane, garbage
        // in the count's other bytes, boundary-biased values.
        for (unsigned opc = 0x08; opc <= 0x0b; ++opc)
            for (unsigned u = 0; u < 2; ++u)
                for (unsigned size = 0; size < 4; ++size)
                    for (unsigned form = 0; form < 3; ++form) {   // Q = 0, Q = 1, scalar
                        if (size == 3 && form == 0) continue;     // .1D is reserved
                        if (form == 2 && size != 3 && (opc & 1) == 0) continue;   // scalar B/H/S: saturating forms only
                        const std::uint32_t base = form == 2 ? 0x5e200400u : form == 1 ? 0x4e200400u : 0x0e200400u;
                        const unsigned lanes = form == 2 ? 1 : (form == 1 ? 16u : 8u) >> size;
                        std::uint64_t state = base + (opc << 4) + (size << 1) + u;
                        for (unsigned c0 = 0; c0 < 256; c0 += lanes) {
                            static constexpr std::tuple<unsigned, unsigned, unsigned> kRegs[] = {{0, 1, 2}, {1, 1, 2}, {2, 1, 2}};
                            {   // one register assignment per count group, rotating (keeps the test short)
                                const auto [rd, rn, rm] = kRegs[(c0 / lanes) % 3];
                                auto ctx = special_context(rnd(state), size);
                                auto* bytes = reinterpret_cast<std::uint8_t*>(ctx.v[rm]);
                                for (unsigned l = 0; l < 16u >> size; ++l)
                                    bytes[l << size] = static_cast<std::uint8_t>(c0 + l % lanes);
                                if (rnd(state) % 2) ctx.v[rn][1] = 0;
                                const std::uint32_t w =
                                    base | (u << 29) | (size << 22) | (rm << 16) | (opc << 11) | (rn << 5) | rd;
                                if (!run_word(w, ctx, "register shift, every form")) return;
                                ++words;
                            }
                        }
                    }
    });
    std::printf("    %u words\n", words);
    print_stats("after register_shift_every_form_all_counts");
}

FX_TEST(neon_lowering_long_multiply_by_element_h) {
    unsigned words = 0;
    for_both_lowerings([&] {
        // [SU]MULL/[SU]MLAL/[SU]MLSL and SQDMULL/SQDMLAL/SQDMLSL by element from
        // .4H/.8H: every index, the element register aliasing the source and
        // the destination, boundary-biased values (0x8000 * 0x8000 included).
        std::uint64_t state = 0xe1e;
        for (const unsigned opc : {0x2u, 0x3u, 0x6u, 0x7u, 0xau, 0xbu})
            for (unsigned u = 0; u < 2; ++u) {
                if (u && (opc & 1)) continue;   // SQDMULL forms are signed only
                for (unsigned q = 0; q < 2; ++q)
                    for (unsigned index = 0; index < 8; ++index)
                        for (const auto& [rd, rn, rm] : {std::tuple{0u, 1u, 2u}, std::tuple{1u, 1u, 2u}, std::tuple{2u, 1u, 2u},
                                                        std::tuple{3u, 2u, 2u}}) {
                            const std::uint32_t w = 0x0f400000u | (q << 30) | (u << 29) | (((index >> 1) & 1u) << 21) |
                                                    ((index & 1u) << 20) | (rm << 16) | (opc << 12) | ((index >> 2) << 11) |
                                                    (rn << 5) | rd;
                            for (unsigned s = 0; s < 4; ++s) {
                                auto ctx = special_context(rnd(state), 1);
                                if (s == 0) {   // the PMADDWD edge: every word 0x8000
                                    ctx.v[rn][0] = ctx.v[rn][1] = ctx.v[rm][0] = ctx.v[rm][1] = 0x8000800080008000ull;
                                }
                                if (!run_word(w, ctx, "long multiply by element")) return;
                                ++words;
                            }
                        }
            }
    });
    std::printf("    %u words\n", words);
    print_stats("after long_multiply_by_element_h");
}

FX_TEST(neon_lowering_unsigned_widen_high) {
    unsigned words = 0;
    for_both_lowerings([&] {
        // The unsigned "2" forms widen the source's high half: UADDL2/UADDW2/
        // USUBL2/USUBW2/UABAL2/UABDL2/UMLAL2/UMLSL2/UMULL2 for every size, and
        // USHLL2 (UXTL2) with every shift; aliasing destination and sources.
        std::uint64_t state = 0x71d3;
        for (const unsigned opc : {0x0u, 0x1u, 0x2u, 0x3u, 0x5u, 0x7u, 0x8u, 0xau, 0xcu})
            for (unsigned size = 0; size < 3; ++size)
                for (const auto& [rd, rn, rm] : {std::tuple{0u, 1u, 2u}, std::tuple{1u, 1u, 2u}, std::tuple{2u, 1u, 2u},
                                                std::tuple{3u, 4u, 4u}})
                    for (unsigned s = 0; s < 6; ++s) {
                        const std::uint32_t w = 0x6e200000u | (size << 22) | (rm << 16) | (opc << 12) | (rn << 5) | rd;
                        if (!run_word(w, special_context(rnd(state), size), "unsigned widen high")) return;
                        ++words;
                    }
        for (unsigned size = 0; size < 3; ++size)
            for (unsigned shift = 0; shift < (8u << size); ++shift)
                for (const auto& [rd, rn] : {std::pair{0u, 1u}, std::pair{1u, 1u}}) {
                    const std::uint32_t immhb = (8u << size) | shift;
                    const std::uint32_t w = 0x6f00a400u | (immhb << 16) | (rn << 5) | rd;
                    if (!run_word(w, special_context(rnd(state), size), "ushll2")) return;
                    ++words;
                }
    });
    std::printf("    %u words\n", words);
    print_stats("after unsigned_widen_high");
}

FX_TEST(neon_lowering_pmull8) {
    unsigned words = 0;
    for_both_lowerings([&] {
        // PMULL and PMULL2 .8H from .8B/.16B: random and boundary bytes, aliasing.
        std::uint64_t state = 0x9e11;
        for (const std::uint32_t base : {0x0e20e000u, 0x4e20e000u})
            for (unsigned s = 0; s < 64; ++s)
                for (const auto& [rd, rn, rm] : {std::tuple{0u, 1u, 2u}, std::tuple{1u, 1u, 2u}, std::tuple{2u, 1u, 2u},
                                                std::tuple{3u, 4u, 4u}}) {
                    auto ctx = special_context(rnd(state), 0);
                    if (s < 16) {   // every byte value against every single bit and 0xff
                        auto* bn = reinterpret_cast<std::uint8_t*>(ctx.v[rn]);
                        auto* bm = reinterpret_cast<std::uint8_t*>(ctx.v[rm]);
                        for (unsigned l = 0; l < 16; ++l) {
                            bn[l] = static_cast<std::uint8_t>(s * 16 + l);
                            bm[l] = static_cast<std::uint8_t>(l < 8 ? 1u << l : 0xffu - (l & 3));
                        }
                    }
                    const std::uint32_t w = base | (rm << 16) | (rn << 5) | rd;
                    if (!run_word(w, ctx, "pmull .8b")) return;
                    ++words;
                }
    });
    std::printf("    %u words\n", words);
    print_stats("after pmull8");
}

// SRSHR/SRSRA .4H/.8H and SQRSHRN .8B: every 16-bit value and every shift,
// against floor((x + 2^(n-1)) / 2^n) in 32 bits.
FX_TEST(neon_lowering_srshr_h_all_values) {
    struct Restore {
        ~Restore() {
            neon::neon_set_knobs_for_testing(-1);
            neon_set_feature_level(-1);
        }
    } restore;
    neon::neon_set_knobs_for_testing(0);
    for (const int level : levels()) {
        neon_set_feature_level(level);
        for (unsigned n = 1; n <= 16; ++n) {
            // v0..v7 -> v8..v15 (SRSHR .8H), v16..v23 (SRSHR .4H), v24..v31
            // (SRSRA .8H onto zero for odd v, SQRSHRN .8B for even v if n <= 8).
            const std::uint32_t immhb = (32 - n) << 16, narrow_immhb = (16 - n) << 16;
            const auto narrowed = [&](unsigned r) { return n <= 8 && r % 2 == 0; };
            std::vector<std::uint32_t> words;
            for (unsigned r = 0; r < 8; ++r) {
                words.push_back(0x4f002400u | immhb | (r << 5) | (8 + r));
                words.push_back(0x0f002400u | immhb | (r << 5) | (16 + r));
                words.push_back(narrowed(r) ? 0x0f009c00u | narrow_immhb | (r << 5) | (24 + r)
                                            : 0x4f003400u | immhb | (r << 5) | (24 + r));
            }
            for (unsigned first = 0; first < 65536; first += 64) {
                GuestContext ctx = special_context(first, 1);
                std::uint64_t full[8][2]{}, low[8]{}, sat[8]{};
                for (unsigned r = 0; r < 8; ++r) ctx.v[r][0] = ctx.v[r][1] = ctx.v[24 + r][0] = ctx.v[24 + r][1] = 0;
                for (unsigned i = 0; i < 64; ++i) {
                    // An odd multiplier permutes the values: .4H, the low four lanes, sees all of the range.
                    const auto x = static_cast<std::int16_t>(static_cast<std::uint16_t>((first + i) * 0x6487u));
                    const std::int32_t y = (std::int32_t{x} + (1 << (n - 1))) >> n;
                    const unsigned r = i / 8, lane = i % 8, shift = 16 * (lane % 4);
                    ctx.v[r][lane / 4] |= std::uint64_t{static_cast<std::uint16_t>(x)} << shift;
                    full[r][lane / 4] |= std::uint64_t{static_cast<std::uint16_t>(y)} << shift;
                    if (lane < 4) low[r] = full[r][0];
                    const std::int32_t s = y < -128 ? -128 : y > 127 ? 127 : y;
                    sat[r] |= std::uint64_t{static_cast<std::uint8_t>(s)} << (8 * lane);
                }
                FX_REQUIRE(run(ctx, emit_neon, words));
                for (unsigned r = 0; r < 8; ++r) {
                    const bool ok = ctx.v[8 + r][0] == full[r][0] && ctx.v[8 + r][1] == full[r][1] &&
                                    ctx.v[16 + r][0] == low[r] && ctx.v[16 + r][1] == 0 &&
                                    ctx.v[24 + r][0] == (narrowed(r) ? sat[r] : full[r][0]) &&
                                    ctx.v[24 + r][1] == (narrowed(r) ? 0 : full[r][1]);
                    if (!ok) {
                        testing::report_failure(__FILE__, __LINE__, "srshr .h #" + std::to_string(n) + ": wrong lanes in v" +
                                                                        std::to_string(r));
                        return;
                    }
                }
            }
        }
    }
}

// The same instructions and SQRSHRUN against the oracle, both lowerings,
// with aliasing and -32768 / 32767 lanes.
FX_TEST(neon_lowering_srshr_h_matches_oracle) {
    unsigned words = 0;
    for_both_lowerings([&] {
        std::uint64_t state = 0x5f5;
        for (unsigned n = 1; n <= 16; ++n)
            for (const auto& [rd, rn] : {std::pair{0u, 1u}, std::pair{1u, 1u}})
                for (unsigned s = 0; s < 4; ++s) {
                    auto ctx = special_context(rnd(state), 1);
                    if (s == 0) {
                        ctx.v[rn][0] = 0x7fff80007fff8000ull;
                        ctx.v[rn][1] = 0x8001ffff00017ffeull;
                    }
                    const std::uint32_t regs = (rn << 5) | rd;
                    for (const std::uint32_t base : {0x0f002400u, 0x4f002400u, 0x0f003400u, 0x4f003400u}) {
                        if (!run_word(base | ((32 - n) << 16) | regs, ctx, "srshr/srsra .h")) return;
                        ++words;
                    }
                    if (n > 8) continue;
                    for (const std::uint32_t base : {0x0f009c00u, 0x4f009c00u, 0x2f008c00u, 0x6f008c00u}) {
                        if (!run_word(base | ((16 - n) << 16) | regs, ctx, "sqrshrn/sqrshrun .b")) return;
                        ++words;
                    }
                }
    });
    std::printf("    %u words\n", words);
    print_stats("after srshr_h");
}

namespace {

// Pinned-register EmitContext that keeps guest vectors V0..V11 resident in
// XMM0..XMM11 across a straight-line sequence (zero spills/loads between
// instructions, XMM12..XMM15 as scratch temps) so consecutive-instruction
// lowerings (TBL shared-idx / shared-c70) fire identically to RegionEmitter.
class PinnedSeqEmitContext final : public EmitContext {
public:
    PinnedSeqEmitContext(x64::Assembler& a, std::uint64_t pc) : as_(a), pc_(pc) {}
    x64::Assembler& as() override { return as_; }
    [[nodiscard]] std::uint64_t pc() const override { return pc_; }
    void set_pc(std::uint64_t pc) {
        pc_ = pc;
        next_temp_ = 0;
    }
    x64::Gp read_gpr(unsigned, bool) override { return x64::Gp::rax; }
    x64::Gp write_gpr(unsigned, bool) override { return x64::Gp::rax; }
    x64::Gp copy_gpr(unsigned, bool) override { return x64::Gp::rcx; }
    x64::Gp temp_gpr() override { return x64::Gp::rdx; }
    x64::Xmm read_vec(unsigned index) override { return x64::xmm(index % 12); }
    x64::Xmm write_vec(unsigned index) override { return x64::xmm(index % 12); }
    x64::Xmm temp_vec() override {
        ++total_temps_;
        return x64::xmm(12 + (next_temp_++ % 4));
    }
    void clobber_host_flags() override {}
    void set_flags(FlagsProducer) override {}
    void set_nzcv(x64::Gp) override {}
    x64::Gp get_nzcv() override { return x64::Gp::rax; }
    x64::Cond condition(unsigned) override { return x64::Cond::e; }
    void mark_may_fault() override {}
    x64::Gp call_helper(unsigned, std::initializer_list<HelperArg>, HelperEffects) override { return x64::Gp::rax; }
    [[nodiscard]] unsigned total_temps() const { return total_temps_; }

private:
    x64::Assembler& as_;
    std::uint64_t pc_;
    unsigned next_temp_{};
    unsigned total_temps_{};
};

constexpr std::uint32_t encode_tbl(bool q, unsigned len, bool tbx, unsigned rd, unsigned rn, unsigned rm) {
    return 0x0e000000u | (q ? (1u << 30) : 0u) | (rm << 16) | (len << 13) | (tbx ? (1u << 12) : 0u) | (rn << 5) | rd;
}

// Counts VEX-encoded VPADDUSB instructions (C5 xx DC ... or C4 x1 xx DC ...)
// in assembled straight-line x64 body bytes.
unsigned count_vpaddusb(const std::uint8_t* code, std::size_t size) {
    unsigned n = 0;
    for (std::size_t i = 0; i + 3 < size; ++i) {
        if (code[i] == 0xc5 && (code[i + 1] & 3u) == 1 && code[i + 2] == 0xdc) {
            ++n;
            i += (code[i + 3] & 0xc0u) == 0xc0u ? 3 : 7;
        } else if (i + 4 < size && code[i] == 0xc4 && (code[i + 1] & 0x1fu) == 1 && (code[i + 2] & 3u) == 1 &&
                   code[i + 3] == 0xdc) {
            ++n;
            i += (code[i + 4] & 0xc0u) == 0xc0u ? 4 : 8;
        }
    }
    return n;
}

// Counts RIP-relative VEX memory loads (ModRM == xx000101 / [rip + disp32])
// in the emitted body (both VPADDUSB [rip+disp] and VMOVDQA [rip+disp]).
unsigned count_vex_rip_loads(const std::uint8_t* code, std::size_t size) {
    unsigned n = 0;
    for (std::size_t i = 0; i + 7 < size; ++i) {
        if (code[i] == 0xc5 && (code[i + 2] == 0xdc || code[i + 2] == 0x6f || code[i + 2] == 0xf8) &&
            (code[i + 3] & 0xc7u) == 0x05u) {
            ++n;
            i += 7;
        }
    }
    return n;
}

bool run_pinned_tbl_sequence(const GuestContext& start, std::span<const std::uint32_t> words, int level,
                             const std::string& label, unsigned* vpaddusb_out = nullptr,
                             unsigned* rip_loads_out = nullptr, unsigned* temps_out = nullptr) {
    GuestContext expected = start;
    for (const auto w : words) {
        if (!testing::oracle_step(expected, w)) {
            testing::report_failure(__FILE__, __LINE__, label + ": oracle lacks word");
            return false;
        }
    }
    neon_set_feature_level(level);
    x64::Assembler a;
    constexpr std::int32_t kFrame = 40 + 160;
    a.sub(64, x64::Gp::rsp, kFrame);
    for (unsigned i = 0; i < 10; ++i)
        a.movdqu(x64::ptr(x64::Gp::rsp, static_cast<std::int32_t>(40 + 16 * i)), x64::xmm(6 + i));
    for (unsigned r = 0; r < 12; ++r) a.movdqu(x64::xmm(r), x64::ptr(x64::Gp::r15, v_disp(r)));
    neon_begin_region(a);
    const std::size_t body_begin = a.size();
    PinnedSeqEmitContext emit(a, start.pc);
    for (std::size_t i = 0; i < words.size(); ++i) {
        emit.set_pc(start.pc + i * 4);
        if (emit_neon(emit, words.subspan(i, 1)) != 1) {
            neon_end_region(a);
            testing::report_failure(__FILE__, __LINE__, label + ": emit_neon declined");
            return false;
        }
    }
    const std::size_t body_end = a.size();
    for (unsigned r = 0; r < 12; ++r) a.movdqu(x64::ptr(x64::Gp::r15, v_disp(r)), x64::xmm(r));
    for (unsigned i = 0; i < 10; ++i)
        a.movdqu(x64::xmm(6 + i), x64::ptr(x64::Gp::rsp, static_cast<std::int32_t>(40 + 16 * i)));
    a.add(64, x64::Gp::rsp, kFrame);
    a.ret();
    neon_end_region(a);
    a.finalize();
    if (vpaddusb_out) *vpaddusb_out = count_vpaddusb(a.data() + body_begin, body_end - body_begin);
    if (rip_loads_out) *rip_loads_out = count_vex_rip_loads(a.data() + body_begin, body_end - body_begin);
    if (temps_out) *temps_out = emit.total_temps();
    GuestContext actual = start;
    testing::Snippet snippet(a.bytes());
    snippet.run(actual);
    actual.pc += words.size() * 4;
    return testing::compare_contexts(expected, actual, label);
}

} // namespace

FX_TEST(neon_lowering_tbl_consecutive_shared_idx_and_c70) {
    struct Restore {
        ~Restore() {
            neon::neon_set_knobs_for_testing(-1);
            neon_set_feature_level(-1);
        }
    } restore;
    std::uint64_t state = 0x7b17b1ull;
    const auto make_tbl_ctx = [&](unsigned limit) {
        GuestContext ctx = special_context(rnd(state), 0);
        for (unsigned r = 0; r < 12; ++r) {
            auto* b = reinterpret_cast<std::uint8_t*>(ctx.v[r]);
            for (unsigned i = 0; i < 16; ++i) {
                switch (rnd(state) % 4) {
                case 0: b[i] = static_cast<std::uint8_t>(rnd(state)); break;
                case 1: b[i] = static_cast<std::uint8_t>(limit + rnd(state) % 8); break;
                default: b[i] = static_cast<std::uint8_t>(rnd(state) % limit); break;
                }
            }
        }
        return ctx;
    };

    // Sequences covering every consecutive-TBL redirect/reuse/aliasing edge case:
    //  1. 4-TBL chain sharing v0 with disjoint dests (redirect chain -> 1 vpaddusb).
    //  2. First TBL has d == table (surviving adj0 temp) followed by 2 TBLs sharing v0.
    //  3. Second TBL has d == table (redirect into temp) followed by a 3rd TBL sharing v0.
    //  4. Second TBL overwrites index v0 (d2 == idx) followed by a 3rd TBL using NEW v0!
    //  5. First TBL overwrites index v0 (d1 == idx) followed by a 2nd TBL using NEW v0!
    //  6. Second TBL uses first TBL's dest as its table (table2 == d1) while sharing v0.
    //  7. Second TBL writes first TBL's table (d2 == table1) -> must NOT corrupt table1.
    //  8. Mixed .8B and .16B consecutive TBLs sharing v0.
    //  9. Consecutive TBL with same dest (d2 == d1) sharing v0.
    // 10. count==3 TBL (hoists splat8(0x70)) followed by count==1 TBL with different idx.
    // 11. count==4 TBL (hoists splat8(0x70) and splat8(16)) + count==2 TBL with disjoint/aliased dest.
    const std::vector<std::uint32_t> seqs[] = {
        {encode_tbl(true, 0, false, 1, 8, 0), encode_tbl(true, 0, false, 2, 9, 0),
         encode_tbl(true, 0, false, 3, 10, 0), encode_tbl(true, 0, false, 4, 11, 0)},
        {encode_tbl(true, 0, false, 8, 8, 0), encode_tbl(true, 0, false, 9, 9, 0),
         encode_tbl(true, 0, false, 2, 10, 0)},
        {encode_tbl(true, 0, false, 1, 8, 0), encode_tbl(true, 0, false, 9, 9, 0),
         encode_tbl(true, 0, false, 2, 10, 0)},
        {encode_tbl(true, 0, false, 1, 8, 0), encode_tbl(true, 0, false, 0, 9, 0),
         encode_tbl(true, 0, false, 2, 10, 0)},
        {encode_tbl(true, 0, false, 0, 8, 0), encode_tbl(true, 0, false, 1, 9, 0)},
        {encode_tbl(true, 0, false, 1, 8, 0), encode_tbl(true, 0, false, 2, 1, 0)},
        {encode_tbl(true, 0, false, 1, 8, 0), encode_tbl(true, 0, false, 8, 9, 0)},
        {encode_tbl(false, 0, false, 1, 8, 0), encode_tbl(true, 0, false, 2, 9, 0),
         encode_tbl(false, 0, false, 3, 10, 0)},
        {encode_tbl(true, 0, false, 1, 8, 0), encode_tbl(true, 0, false, 1, 9, 0)},
        {encode_tbl(true, 2, false, 1, 4, 0), encode_tbl(true, 0, false, 2, 9, 3)},
        {encode_tbl(true, 3, false, 1, 4, 0), encode_tbl(true, 1, false, 2, 8, 3),
         encode_tbl(true, 1, false, 8, 8, 3), encode_tbl(true, 1, true, 10, 4, 0)},
    };

    for (const int knob : {0, static_cast<int>(neon::neon_no_tbl_dest)}) {
        neon::neon_set_knobs_for_testing(knob);
        for (const int level : levels()) {
            for (std::size_t si = 0; si < std::size(seqs); ++si) {
                for (unsigned iter = 0; iter < 4; ++iter) {
                    const unsigned limit = si >= 9 ? 64u : 16u;
                    const GuestContext ctx = make_tbl_ctx(limit);
                    unsigned vpaddusb_cnt = 0, rip_loads = 0, temps = 0;
                    const std::string label = "tbl_seq[" + std::to_string(si) + "] lvl=" + std::to_string(level) +
                                              " knob=" + std::to_string(knob);
                    FX_REQUIRE(run_pinned_tbl_sequence(ctx, seqs[si], level, label, &vpaddusb_cnt, &rip_loads, &temps));
                    if (level >= 1 && knob == 0 && iter == 0) {
                        // Seq 0..2, 5, 7: all share v0 without clobbering it -> only 1 vpaddusb!
                        if (si == 0 || si == 1 || si == 2 || si == 5 || si == 7) FX_CHECK_EQ(vpaddusb_cnt, 1u);
                        // Seq 3: TBL0+TBL1 share old v0 (1 vpaddusb), TBL2 uses new v0 (1 vpaddusb) -> 2 total!
                        if (si == 3) FX_CHECK_EQ(vpaddusb_cnt, 2u);
                        // Seq 9: count==3 hoists splat8(0x70) and count==1 reuses it -> 1 load of 0x70 + 2 of 16 = 3!
                        if (si == 9) FX_CHECK(rip_loads <= 3u);
                        // Seq 10: count==4 (2 loads: c70+c16) + count==2x3 (reusing c70 where quiet) -> reduced temps!
                        if (si == 10) FX_CHECK(temps <= 9u);
                    }
                }
            }
        }
    }
    // Single-instruction count==2 disjoint TBL uses only 1 temp on AVX+ (down from 4).
    if (cpu_features().avx && cpu_features().os_avx) {
        neon::neon_set_knobs_for_testing(0);
        const std::uint32_t tbl2[1] = {encode_tbl(true, 1, false, 1, 4, 0)};
        unsigned temps = 0;
        FX_REQUIRE(run_pinned_tbl_sequence(make_tbl_ctx(32), tbl2, 1, "tbl2_temp_count", nullptr, nullptr, &temps));
        FX_CHECK_EQ(temps, 1u);
    }
}

FX_TEST(neon_lowering_perm_copy_pure_vex_on_avx) {
    // Verify DUP (general), UMOV, SMOV, and INS (element) match the oracle across
    // all feature levels and emit zero legacy non-VEX 0x66 0x0F SSE encodings on AVX+.
    const std::uint32_t words[] = {
        0x4e010c20u, // DUP v0.16b, w1
        0x4e020c20u, // DUP v0.8h, w1
        0x4e040c20u, // DUP v0.4s, w1
        0x4e080c20u, // DUP v0.2d, x1
        0x0e040c20u, // DUP v0.2s, w1
        0x0e013c20u, // UMOV w0, v1.b[0]
        0x0e063c20u, // UMOV w0, v1.h[1]
        0x0e043c20u, // UMOV w0, v1.s[0]
        0x0e0c3c20u, // UMOV w0, v1.s[1]
        0x4e083c20u, // UMOV x0, v1.d[0]
        0x4e183c20u, // UMOV x0, v1.d[1]
        0x4e012c20u, // SMOV x0, v1.b[0]
        0x0e062c20u, // SMOV w0, v1.h[1]
        0x6e031420u, // INS v0.b[1], v1.b[2]
    };
    std::uint64_t state = 0x9e37u;
    for (const auto w : words) {
        FX_REQUIRE(run_word(w, special_context(rnd(state), 0), "perm_copy_vex"));
        if (cpu_features().avx && cpu_features().os_avx) {
            const auto bytes = emit_bytes(emit_neon, w, 1, true);
            bool has_legacy_sse = false;
            for (std::size_t i = 0; i + 2 < bytes.size(); ++i) {
                if (bytes[i] == 0x66 && bytes[i + 1] == 0x0f &&
                    (bytes[i + 2] == 0x6e || bytes[i + 2] == 0x7e || bytes[i + 2] == 0xc5 || bytes[i + 2] == 0x3a)) {
                    has_legacy_sse = true;
                    break;
                }
            }
            FX_CHECK(!has_legacy_sse);
        }
    }
}
