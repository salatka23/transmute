#include "fx/host/fault.hpp"
#include "fx/host/vm.hpp"
#include "fx/translator/emit_neon_internal.hpp"
#include "fx/translator/emit_neon_test_util.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::neon_test;

namespace {

std::array<std::uint32_t, 3> mask_sequence(unsigned d, unsigned n, unsigned m, unsigned shifts) {
    return {0x4e201c00u | (m << 16) | (n << 5) | d,
            0x6ea04400u | (shifts << 16) | (d << 5) | d,
            0x4eb1b800u | (d << 5) | d};
}

unsigned consumed(std::span<const std::uint32_t> words) {
    x64::Assembler as;
    testing::MemoryEmitContext ctx(as, 0x140001000);
    ctx.begin_instruction(0x140001000);
    return emit_neon(ctx, words);
}

struct KnobGuard {
    ~KnobGuard() { neon::neon_set_knobs_for_testing(-1); neon_set_feature_level(-1); }
};

} // namespace

FX_TEST(neon_fusion_cmhi_shared_threshold) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    for (unsigned size = 0; size < 3; ++size) {
        const auto cmp = [size](unsigned d, unsigned n, unsigned m) {
            return 0x6e203400u | (size << 22) | (m << 16) | (n << 5) | d;
        };
        for (const auto& pair : {std::array{cmp(0, 0, 2), cmp(1, 1, 2)},
                                 std::array{cmp(3, 0, 2), cmp(2, 1, 2)},
                                 std::array{cmp(3, 0, 2), cmp(0, 1, 2)}}) {
            neon_set_feature_level(-1);
            if (neon::features().avx) FX_CHECK_EQ(consumed(pair), 2u);
            for (unsigned seed = 0; seed < 20; ++seed)
                FX_REQUIRE(check_sequence(emit_neon, special_context(900 + seed, size), pair, "CMHI pair"));
        }
        FX_CHECK_EQ(consumed(std::array{cmp(2, 0, 2), cmp(3, 1, 2)}), 1u);
        FX_CHECK_EQ(consumed(std::array{cmp(1, 0, 2), cmp(3, 1, 2)}), 1u);
        FX_CHECK_EQ(consumed(std::array{cmp(0, 0, 2), cmp(1, 1, 3)}), 1u);
    }
}

FX_TEST(neon_fusion_movemask_consumes_only_safe_spans) {
    KnobGuard guard;
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    neon::neon_set_knobs_for_testing(0);
    const auto words = mask_sequence(2, 2, 0, 1);
    FX_CHECK_EQ(consumed(words), 3u);
    FX_CHECK_EQ(consumed(std::span(words).first(2)), 1u);
    FX_CHECK_EQ(consumed(mask_sequence(2, 2, 0, 2)), 1u); // AND changes the subsequent shift counts.
    auto different_destination = words;
    different_destination[2] ^= 1u;
    FX_CHECK_EQ(consumed(different_destination), 1u); // Intermediate v2 remains guest-visible.
    neon::neon_set_knobs_for_testing(neon::neon_no_mask_fusion);
    FX_CHECK_EQ(consumed(words), 1u);
}

FX_TEST(neon_fusion_jrcxz_encoding_and_range) {
    x64::Assembler as;
    const auto start = as.bound_label(), forward = as.new_label();
    as.jrcxz_short(forward);
    as.jrcxz_short(start);
    as.bind(forward);
    as.finalize();
    const auto bytes = as.bytes();
    FX_REQUIRE(bytes.size() == 4);
    FX_CHECK_EQ(bytes[0], 0xe3);
    FX_CHECK_EQ(bytes[1], 2);
    FX_CHECK_EQ(bytes[2], 0xe3);
    FX_CHECK_EQ(bytes[3], 0xfc);
    x64::Assembler too_far;
    const auto distant = too_far.new_label();
    too_far.jrcxz_short(distant);
    for (unsigned i = 0; i < 128; ++i) too_far.db(0x90);
    too_far.bind(distant);
    bool rejected = false;
    try { too_far.finalize(); } catch (const std::exception&) { rejected = true; }
    FX_CHECK(rejected);
}

FX_TEST(neon_fusion_movemask_fast_and_fallback) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    // Source/destination and source/source aliases, including a mask overwritten
    // by AND. A shift-count/destination alias must use ordinary instructions.
    for (const auto regs : {std::array{2u, 2u, 0u, 1u}, std::array{2u, 0u, 2u, 1u},
                            std::array{2u, 3u, 0u, 1u}, std::array{2u, 3u, 3u, 1u},
                            std::array{2u, 2u, 0u, 0u}, std::array{2u, 2u, 0u, 2u}}) {
        const auto words = mask_sequence(regs[0], regs[1], regs[2], regs[3]);
        for (unsigned seed = 0; seed < 32; ++seed) {
            auto ctx = special_context(seed, 2);
            if (seed < 16) {
                ctx.v[regs[2]][0] = ctx.v[regs[2]][1] = 0x0000000100000001ull;
                ctx.v[regs[3]][0] = 0x0000000100000000ull;
                ctx.v[regs[3]][1] = 0x0000000300000002ull;
            }
            if (!check_sequence(emit_neon, ctx, words, "guarded movemask aliases")) return;
        }
    }
}

FX_TEST(neon_fusion_movemask_signed_low_byte_counts) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    const auto words = mask_sequence(2, 2, 0, 1);
    for (unsigned count = 0; count < 256; ++count) {
        auto ctx = special_context(count + 1000, 2);
        // USHL uses a signed low byte, regardless of the upper 24 bits.
        ctx.v[1][0] = (0x87654300ull | count) | ((0x12345600ull | ((count + 1) & 255)) << 32);
        ctx.v[1][1] = (0xabcdef00ull | count) | ((0xffffff00ull | ((count + 127) & 255)) << 32);
        if (!check_sequence(emit_neon, ctx, words, "guarded movemask shift fallback")) return;
    }
}

namespace {
std::array<std::uint32_t, 4> ushr_sequence(unsigned d, unsigned n, unsigned shifts, unsigned wt) {
    return {0x6f210400u | (n << 5) | d,
            0x6ea04400u | (shifts << 16) | (d << 5) | d,
            0x4eb1b800u | (d << 5) | d,
            0x1e260000u | (d << 5) | wt};
}
} // namespace

FX_TEST(neon_fusion_ushr_movemask_spans) {
    KnobGuard guard;
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    neon::neon_set_knobs_for_testing(0);
    const auto full = ushr_sequence(2, 3, 1, 9);
    FX_CHECK_EQ(consumed(full), 4u);
    FX_CHECK_EQ(consumed(std::span(full).first(3)), 3u);
    FX_CHECK_EQ(consumed(ushr_sequence(2, 3, 2, 9)), 1u);   // USHR writes the shift counts
    auto other_shift = ushr_sequence(2, 3, 1, 9);
    other_shift[0] = 0x6f220400u | (3u << 5) | 2u;            // USHR #30: not a sign-bit extraction
    FX_CHECK_EQ(consumed(other_shift), 1u);
    neon::neon_set_knobs_for_testing(neon::neon_no_mask_fusion);
    FX_CHECK_EQ(consumed(ushr_sequence(2, 3, 1, 9)), 1u);
}

// Every 4-bit lane mask (lanes all ones or zeros, as compares produce) and
// arbitrary lanes, through the inline-guarded short form and the general
// path, for both forms.
FX_TEST(neon_fusion_movemask_all_lane_masks) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    for (const bool ushr : {false, true})
        for (unsigned mask = 0; mask < 16; ++mask)
            for (unsigned variant = 0; variant < 4; ++variant) {
                auto ctx = special_context(mask * 4 + variant + 7000, 2);
                for (unsigned lane = 0; lane < 4; ++lane) {
                    std::uint32_t value = ((mask >> lane) & 1u) ? 0xffffffffu : 0u;
                    if (variant == 3) value ^= 0x5a5a5a5au;   // arbitrary bits: sign and bit 0 differ
                    auto& half = ctx.v[3][lane / 2];
                    half = (half & ~(0xffffffffull << (32 * (lane & 1)))) | (std::uint64_t{value} << (32 * (lane & 1)));
                }
                ctx.v[0][0] = ctx.v[0][1] = variant == 1 ? 0x0000000300000001ull : 0x0000000100000001ull;
                ctx.v[1][0] = variant == 2 ? 0x0000000100000001ull : 0x0000000100000000ull;
                ctx.v[1][1] = 0x0000000300000002ull;
                // Without FMOV (an fp-family word: declined on the levels
                // without the fusion); the region tests cover the extraction.
                if (ushr) {
                    const auto words = ushr_sequence(2, 3, 1, 9);
                    if (!check_sequence(emit_neon, ctx, std::span(words).first(3), "ushr movemask lanes")) return;
                } else {
                    const auto words = mask_sequence(2, 3, 0, 1);
                    if (!check_sequence(emit_neon, ctx, words, "and movemask lanes")) return;
                }
            }
}

namespace {

// SMULL (acc = false) / SMLAL Vd.4S, Vn.4H, Vm.H[index] (q: SMULL2/SMLAL2 from .8H).
std::uint32_t smlal_elem(bool acc, bool q, unsigned d, unsigned n, unsigned m, unsigned index) {
    return (acc ? 0x0f402000u : 0x0f40a000u) | (q ? 1u << 30 : 0u) | (((index >> 1) & 1u) << 21) | ((index & 1u) << 20) |
           (m << 16) | ((index >> 2) << 11) | (n << 5) | d;
}

} // namespace

FX_TEST(neon_fusion_mull_pair_consumes_only_safe_pairs) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    const std::uint32_t pair[] = {smlal_elem(false, false, 4, 1, 0, 0), smlal_elem(true, false, 4, 2, 0, 1)};
    FX_CHECK_EQ(consumed(pair), 2u);
    FX_CHECK_EQ(consumed(std::span(pair).first(1)), 1u);
    const std::uint32_t acc_pair[] = {smlal_elem(true, true, 4, 4, 0, 7), smlal_elem(true, true, 4, 1, 0, 3)};
    FX_CHECK_EQ(consumed(acc_pair), 2u);   // the first may read Vd
    const std::uint32_t reads_vd[] = {pair[0], smlal_elem(true, false, 4, 4, 0, 1)};
    FX_CHECK_EQ(consumed(reads_vd), 1u);   // the second reads the first's result
    const std::uint32_t elem_vd[] = {smlal_elem(false, false, 4, 1, 4, 0), smlal_elem(true, false, 4, 2, 4, 1)};
    FX_CHECK_EQ(consumed(elem_vd), 1u);
    const std::uint32_t mixed_q[] = {pair[0], smlal_elem(true, true, 4, 2, 0, 1)};
    FX_CHECK_EQ(consumed(mixed_q), 1u);
    const std::uint32_t other_d[] = {pair[0], smlal_elem(true, false, 5, 2, 0, 1)};
    FX_CHECK_EQ(consumed(other_d), 1u);
    const std::uint32_t other_m[] = {pair[0], smlal_elem(true, false, 4, 2, 3, 1)};
    FX_CHECK_EQ(consumed(other_m), 1u);
    const std::uint32_t umlal[] = {pair[0], pair[1] | 1u << 29};
    FX_CHECK_EQ(consumed(umlal), 1u);
    neon::neon_set_knobs_for_testing(neon::neon_no_mull_pair);
    FX_CHECK_EQ(consumed(pair), 1u);
}

FX_TEST(neon_fusion_mull_pair_matches_oracle) {
    KnobGuard guard;
    unsigned checked = 0;
    for (const int knobs : {0, static_cast<int>(neon::neon_no_mull_pair | neon::neon_old_mull_elem)}) {
        neon::neon_set_knobs_for_testing(knobs);
        std::uint64_t state = 0x5a11;
        for (unsigned k = 0; k < 400; ++k) {
            // An 8-tap chain (SMULL then seven SMLAL, the dav1d vertical filter
            // shape) with random registers, Q and element indexes; aliasing
            // the accumulator with sources keeps some pairs separate.
            const bool q = rnd(state) & 1;
            const unsigned d = rnd(state) % 6, m = rnd(state) % 6;
            std::vector<std::uint32_t> words;
            for (unsigned tap = 0; tap < 8; ++tap)
                words.push_back(smlal_elem(tap != 0, q, d, rnd(state) % 6, m, rnd(state) % 8));
            auto ctx = special_context(rnd(state), 1);
            if (k % 8 == 0)   // the PMADDWD wrap: every word 0x8000
                for (unsigned r = 0; r < 6; ++r) ctx.v[r][0] = ctx.v[r][1] = 0x8000800080008000ull;
            if (!check_sequence(emit_neon, ctx, words, "mull pair chain")) return;
            ++checked;
        }
    }
    std::printf("    %u chains\n", checked);
}

namespace {

// What a region knows at the start of a span. Every claim must be true of the
// start state, except `dead`: those registers are not compared.
struct Facts {
    std::uint32_t dead{};    // vector registers overwritten before any read after the span
    std::uint32_t lanes{};   // registers holding lane masks
    bool values{};           // vec_fact: exact when the register holds the value
    bool flags_live{true};   // host_flags_live
    bool keeps_flags{};      // the code must not ask to have the flags saved
    bool guarded{};          // adjacent shift and mask mismatch flags in vspill[0]
};

class FactContext final : public EmitContext {
public:
    FactContext(x64::Assembler& as, const GuestContext& start, const Facts& facts)
        : base_(as, start.pc), start_(start), facts_(facts) { base_.begin_instruction(start.pc); }
    void end() { base_.end_instruction(); }

    x64::Assembler& as() override { return base_.as(); }
    [[nodiscard]] std::uint64_t pc() const override { return base_.pc(); }
    x64::Gp read_gpr(unsigned index, bool sp) override { return base_.read_gpr(index, sp); }
    x64::Gp write_gpr(unsigned index, bool sp) override { return base_.write_gpr(index, sp); }
    x64::Gp copy_gpr(unsigned index, bool sp) override { return base_.copy_gpr(index, sp); }
    x64::Gp temp_gpr() override { return base_.temp_gpr(); }
    x64::Xmm read_vec(unsigned index) override { return base_.read_vec(index); }
    x64::Xmm write_vec(unsigned index) override { return base_.write_vec(index); }
    x64::Xmm temp_vec() override { return base_.temp_vec(); }
    void clobber_host_flags() override { flags_clobbered = true; }
    void set_flags(FlagsProducer producer) override { base_.set_flags(producer); }
    void set_nzcv(x64::Gp value) override { base_.set_nzcv(value); }
    x64::Gp get_nzcv() override { return base_.get_nzcv(); }
    x64::Cond condition(unsigned c) override { return base_.condition(c); }
    void mark_may_fault() override { base_.mark_may_fault(); }
    x64::Gp call_helper(unsigned id, std::initializer_list<HelperArg> args, HelperEffects effects) override {
        return base_.call_helper(id, args, effects);
    }
    [[nodiscard]] bool vec_dead_after(unsigned, unsigned index) const override { return ((facts_.dead >> index) & 1u) != 0; }
    [[nodiscard]] bool host_flags_live() const override { return facts_.flags_live; }
    bool vec_lane_masks(unsigned index) override { return ((facts_.lanes >> index) & 1u) != 0; }
    VecFact vec_fact(unsigned index, const VecValue& value) override {
        if (facts_.guarded && index <= 1)
            return {VecFact::K::flag, x64::ptr(x64::Gp::r15, ctx_disp(offsetof(GuestContext, vspill)) +
                                                            (index == 1 ? 0 : 2))};
        if (!facts_.values || start_.v[index][0] != value.lo || start_.v[index][1] != value.hi) return {};
        return {VecFact::K::exact, {}};
    }
    bool can_defer_cold() const override { return facts_.guarded; }
    void defer_cold(std::function<void()> fn) override { cold.push_back(std::move(fn)); }
    std::vector<std::function<void()>> cold;
    bool flags_clobbered{};

private:
    testing::MemoryEmitContext base_;
    const GuestContext& start_;
    Facts facts_;
};

// Emits the span at every feature level (`fused`: it must consume every word)
// and compares with the reference interpreter. With live host flags the code
// must also leave EFLAGS alone unless it asked for them (clobber_host_flags).
bool check_facts(const GuestContext& start, std::span<const std::uint32_t> words, const Facts& facts, const char* label,
                 bool need_avx2 = false) {
    GuestContext expected = start;
    for (const auto w : words)
        if (!testing::oracle_step(expected, w)) {
            testing::report_failure(__FILE__, __LINE__, std::string(label) + ": the oracle lacks a word");
            return false;
        }
    for (const int level : levels()) {
        if (need_avx2 && level < 2) continue;
        neon_set_feature_level(level);
        x64::Assembler as;
        as.sub(64, x64::Gp::rsp, 40);
        as.alu(x64::Alu::cmp, 32, x64::Gp::rsp, x64::Gp::rsp);   // ZF set
        FactContext ctx(as, start, facts);
        if (emit_neon(ctx, words) != words.size()) {
            testing::report_failure(__FILE__, __LINE__, std::string(label) + ": not fused");
            return false;
        }
        ctx.end();
        if (facts.keeps_flags && ctx.flags_clobbered) {
            testing::report_failure(__FILE__, __LINE__, std::string(label) + ": clobbers live host flags");
            return false;
        }
        const auto kept = as.new_label();
        if (!ctx.flags_clobbered) {
            as.jcc(x64::Cond::e, kept);
            as.db(0x0f);
            as.db(0x0b);   // ud2: EFLAGS changed without clobber_host_flags()
            as.bind(kept);
        }
        as.add(64, x64::Gp::rsp, 40);
        as.ret();
        for (auto& fn : ctx.cold) fn();
        as.finalize();
        GuestContext actual = start;
        testing::Snippet(as.bytes()).run(actual);
        actual.pc += 4 * words.size();
        for (unsigned r = 0; r < 32; ++r)
            if ((facts.dead >> r) & 1u) std::copy_n(expected.v[r], 2, actual.v[r]);
        if (!testing::compare_contexts(expected, actual, std::string(label) + " [level " + std::to_string(level) + "]"))
            return false;
    }
    return true;
}

unsigned consumed_with(std::span<const std::uint32_t> words, const Facts& facts) {
    const GuestContext start = special_context(1, 2);
    x64::Assembler as;
    FactContext ctx(as, start, facts);
    return emit_neon(ctx, words);
}

void set_lane(GuestContext& ctx, unsigned reg, unsigned lane, std::uint32_t value) {
    auto& half = ctx.v[reg][lane / 2];
    const unsigned shift = 32 * (lane & 1);
    half = (half & ~(0xffffffffull << shift)) | (std::uint64_t{value} << shift);
}

constexpr std::uint32_t cmlt0_4s(unsigned d, unsigned n) { return 0x4ea0a800u | (n << 5) | d; }
constexpr std::uint32_t ssra31_4s(unsigned d, unsigned n) { return 0x4f211400u | (n << 5) | d; }
constexpr std::uint32_t add_4s(unsigned d, unsigned n, unsigned m) { return 0x4ea08400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t addv_4s(unsigned d, unsigned n) { return 0x4eb1b800u | (n << 5) | d; }
constexpr std::uint32_t fmov_ws(unsigned d, unsigned n) { return 0x1e260000u | (n << 5) | d; }
constexpr std::uint32_t ushl_4s(unsigned d, unsigned n, unsigned m) { return 0x6ea04400u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t and_16b(unsigned d, unsigned n, unsigned m) { return 0x4e201c00u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t orr_16b(unsigned d, unsigned n, unsigned m) { return 0x4ea01c00u | (m << 16) | (n << 5) | d; }
constexpr std::uint32_t bic_16b(unsigned d, unsigned n, unsigned m) { return 0x4e601c00u | (m << 16) | (n << 5) | d; }

} // namespace

FX_TEST(neon_unsigned_compare_no_pool_and_aliases) {
    KnobGuard guard;
    for (unsigned size : {0u, 1u, 2u})
        for (unsigned q : {0u, 1u})
            for (unsigned base : {0x2e203400u, 0x2e203c00u}) {
                const auto cmp = base | (q << 30) | (size << 22) | (2u << 16) | (1u << 5);
                for (int level : levels()) {
                    // The inline form appends a jump and data for every pool reference.
                    FX_CHECK(emit_bytes(emit_neon, cmp, level, false) == emit_bytes(emit_neon, cmp, level, true));
                }
                auto c = special_context(217 + size, size);
                c.v[1][0] = 0xff807f0000000000ull;
                c.v[2][0] = 0x7f80ff0000000000ull;
                c.v[1][1] = 0x80000000ffffffffull;
                c.v[2][1] = 0x7fffffffffffffffull;
                for (unsigned d : {0u, 1u, 2u}) {
                    FX_REQUIRE(check(emit_neon, c, cmp | d, "unsigned compare alias") == Outcome::ok);
                    FX_REQUIRE(check(emit_neon, c, (cmp ^ (3u << 16)) | d, "unsigned compare self") == Outcome::ok);
                }
            }
}

FX_TEST(neon_fusion_unsigned_select) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    for (unsigned size : {0u, 1u, 2u})
        for (unsigned width : {0u, 1u << 30})
            for (unsigned base : {0x2e223420u, 0x2e223c20u}) {
                const auto cmp = base | width | (size << 22);   // V0 = V1 >[=] V2
                auto c = special_context(999 + size, size);
                c.v[1][0] = 0x80000000ffffffffull;
                c.v[2][0] = 0x7fffffffffffffffull;
                for (auto use : {0x2e641c60u, 0x2e621c20u, 0x2e611c40u,   // BSL, MAX, MIN
                                 0x0e231c00u, 0x0e201c60u, 0x0e601c60u,   // AND both orders, BIC
                                 0x2ea01c64u, 0x2ee01c64u, 0x0e201c63u, 0x0e601c63u}) {   // BIT, BIF, in-place AND/BIC
                    const std::uint32_t pair[]{cmp, use | width};
                    const bool overwrite = (use & 31u) == 0;
                    if (overwrite) FX_REQUIRE(check_sequence(emit_neon, c, pair, "unsigned mask alias"));
                    else FX_CHECK_EQ(consumed(pair), 1u);   // live V0
                    FX_REQUIRE(check_facts(c, pair, {.dead = overwrite ? 0u : 1u, .keeps_flags = true}, "unsigned select"));
                }
            }
    for (auto use : {0x2e641c60u, 0x6e641c00u, 0x6e601c60u, 0x6ea01c60u, 0x4e201c00u, 0x4e631c00u})
        FX_CHECK_EQ(consumed(std::array{0x6ea23420u, use}), 1u);   // different Q, mask reused as data
    FX_CHECK_EQ(consumed(std::array{0x6ee23420u, 0x6e641c60u}), 1u);   // .2D
    neon::neon_set_knobs_for_testing(neon::neon_no_mask_fusion);
    FX_CHECK_EQ(consumed(std::array{0x6ea23420u, 0x6e641c60u}), 1u);
}

FX_TEST(neon_fusion_cmhi_movemask) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    const std::uint32_t cmp = 0x6ea43462u;   // CMHI V2.4S, V3.4S, V4.4S
    for (unsigned mask = 0; mask < 16; ++mask) {
        auto c = special_context(170 + mask, 2);
        for (unsigned i = 0; i < 4; ++i) {
            set_lane(c, 0, i, 1);
            set_lane(c, 1, i, i);
            set_lane(c, 3, i, (mask >> i) & 1u ? 0x80000000u : 7u);
            set_lane(c, 4, i, 7u);
        }
        for (auto op : {and_16b(2, 2, 0), bic_16b(2, 0, 2), 0x6f210442u}) {
            const std::uint32_t words[]{cmp, op, ushl_4s(2, 2, 1), addv_4s(2, 2), fmov_ws(8, 2)};
            for (bool live : {false, true})
                FX_REQUIRE(check_facts(c, words, {.values = true, .flags_live = live, .keeps_flags = live}, "CMHI movemask"));
            // Mismatched shift counts and non-unit weights must still use
            // the right polarity in both the AND/BIC and USHR cold paths.
            auto miss = c;
            miss.vspill[0][0] = 0x10001;
            set_lane(miss, 0, 2, 7);
            set_lane(miss, 1, 0, 3);
            FX_REQUIRE(check_facts(miss, words, {.flags_live = false, .guarded = true}, "CMHI guard miss", true));
        }
        const std::uint32_t weighted[]{cmp, and_16b(2, 2, 0), addv_4s(2, 2), fmov_ws(8, 2)};
        for (unsigned i = 0; i < 4; ++i) set_lane(c, 0, i, 1u << i);
        FX_REQUIRE(check_facts(c, weighted, {.values = true, .keeps_flags = true}, "CMHI weighted"));
        set_lane(c, 0, 0, 0x1234);
        c.vspill[0][0] = 0x10000;
        FX_REQUIRE(check_facts(c, weighted, {.flags_live = false, .guarded = true}, "CMHI weighted miss", true));
    }
    // The mask cannot serve as its own weight or shift counts. If a
    // different register receives the sum, a live mask is still observable.
    for (const auto& words : {std::array{cmp, and_16b(2, 2, 2), ushl_4s(2, 2, 1), addv_4s(2, 2)},
                              std::array{cmp, and_16b(5, 2, 0), ushl_4s(2, 5, 2), addv_4s(2, 2)},
                              std::array{cmp, and_16b(5, 2, 0), ushl_4s(5, 5, 1), addv_4s(5, 5)}})
        FX_CHECK_EQ(consumed_with(words, {.guarded = true}), 1u);
}

// Exercise the check and its consumer together for every mismatch mask.
FX_TEST(neon_fusion_movemask_single_flag_all_lanes) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    const auto words = ushr_sequence(2, 2, 1, 13);
    const auto* facts = neon_family_facts();
    FamilyFactWant want[4]{};
    FX_REQUIRE(facts->want(words, want) == 1 && want[0].vec == 1);
    for (bool reg : {false, true}) {
        auto c = special_context(42, 2);
        x64::Assembler a;
        a.sub(64, x64::Gp::rsp, 40);
        testing::MemoryEmitContext load(a, c.pc);
        const auto flag = x64::ptr(x64::Gp::r15, ctx_disp(offsetof(GuestContext, vspill)));
        facts->check(load, reg ? load.read_vec(1) : x64::Xmm{}, reg, x64::ptr(x64::Gp::r15, v_disp(1)),
                     want[0].value, flag);
        load.end_instruction();
        const Facts state{.flags_live = false, .guarded = true};
        FactContext ctx(a, c, state);
        FX_REQUIRE(emit_neon(ctx, words) == words.size() && ctx.cold.size() == 1);
        ctx.end();
        a.add(64, x64::Gp::rsp, 40);
        a.ret();
        for (auto& fn : ctx.cold) fn();
        a.finalize();
        testing::Snippet snippet(a.bytes());
        for (unsigned miss = 0; miss < 16; ++miss) {
            unsigned expected_flag = 0;
            for (unsigned lane = 0; lane < 4; ++lane) {
                if ((miss >> lane) & 1u) expected_flag |= 0xfu << (4 * lane);
                set_lane(c, 1, lane, lane + ((miss >> lane) & 1u));
                set_lane(c, 2, lane, 0x80000000u);
            }
            auto expected = c;
            for (auto word : words) FX_REQUIRE(testing::oracle_step(expected, word));
            snippet.run(c);
            c.pc += 4 * words.size();
            FX_CHECK_EQ(c.vspill[0][0] & 0xffffu, expected_flag);
            FX_REQUIRE(testing::compare_contexts(expected, c, "single movemask guard"));
        }
    }
}

// A following load into Vd can fault before it overwrites the sum. Observe
// both architectural results at that boundary, including the guard miss.
struct MaskFault {
    void* page{};
    const GuestContext* live{};
    std::uint64_t sum{};
    unsigned hits{};
    bool intact{};
} mask_fault;

host::FaultAction observe_mask_fault(host::FaultRecord& record, host::CpuContext&) {
    if (!mask_fault.page || record.code != host::kFaultAccessViolation ||
        record.parameters[1] != reinterpret_cast<std::uintptr_t>(mask_fault.page)) return host::FaultAction::pass;
    const auto& c = *mask_fault.live;
    ++mask_fault.hits;
    mask_fault.intact = c.x[13] == mask_fault.sum && c.v[2][0] == mask_fault.sum && c.v[2][1] == 0;
    return host::vm::protect(mask_fault.page, 4096, host::vm::kReadWrite) ? host::FaultAction::resume
                                                                          : host::FaultAction::pass;
}

FX_TEST(neon_fusion_guarded_mask_then_faulting_overwrite) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    static const bool installed = host::install_fault_handler(observe_mask_fault);
    FX_REQUIRE(installed);
    struct Allocation {
        void* page = host::vm::allocate(nullptr, 4096, host::vm::kReadWrite);
        ~Allocation() {
            mask_fault = {};
            if (page) host::vm::release(page);
        }
    } mem;
    FX_REQUIRE(mem.page);
    const std::uint32_t words[]{and_16b(2, 2, 0), ushl_4s(2, 2, 1), addv_4s(2, 2), fmov_ws(13, 2)};
    const std::uint32_t load = 0x3dc00162u;   // LDR Q2, [X11]
    const Facts facts{.lanes = 1u << 2, .flags_live = false, .guarded = true};
    for (unsigned miss = 0; miss < 4; ++miss) {
        auto c = special_context(42 + miss, 2);
        c.x[11] = reinterpret_cast<std::uint64_t>(mem.page);
        c.vspill[0][0] = (miss & 1) | ((miss & 2) << 15);
        for (unsigned i = 0; i < 4; ++i) {
            set_lane(c, 0, i, miss & 2 ? 3 : 1);
            set_lane(c, 1, i, miss & 1 ? 3 - i : i);
            set_lane(c, 2, i, i == 2 ? 0 : ~0u);
        }
        auto expected = c;
        for (auto w : words) FX_REQUIRE(testing::oracle_step(expected, w));
        mask_fault = {mem.page, &c, expected.x[13]};
        FX_REQUIRE(testing::oracle_step(expected, load));
        x64::Assembler a;
        a.sub(64, x64::Gp::rsp, 40);
        FactContext ctx(a, c, facts);
        FX_REQUIRE(emit_neon(ctx, words) == 4 && ctx.cold.size() == 1);
        ctx.end();
        testing::MemoryEmitContext next(a, c.pc + 16);
        next.begin_instruction(c.pc + 16);
        FX_REQUIRE(emit_vector_memory(next, std::span(&load, 1)) == 1);
        next.end_instruction();
        a.add(64, x64::Gp::rsp, 40);
        a.ret();
        for (auto& fn : ctx.cold) fn();
        a.finalize();
        FX_REQUIRE(host::vm::protect(mem.page, 4096, host::vm::kNoAccess));
        testing::Snippet(a.bytes()).run(c);
        c.pc += 20;
        FX_REQUIRE(mask_fault.hits == 1 && mask_fault.intact);
        FX_REQUIRE(testing::compare_contexts(expected, c, "guarded mask and resumed load"));
    }
}

FX_TEST(neon_fusion_copy_update) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    const std::uint32_t mov = orr_16b(4, 5, 5);
    const std::uint32_t bsl = 0x6e601c00u | (7u << 16) | (6u << 5) | 4;
    const std::uint32_t select[] = {mov, bsl};
    const Facts mask{.lanes = 1u << 5, .keeps_flags = true};
    FX_CHECK_EQ(consumed_with(select, {}), 1u);   // no proof of full lane masks
    for (const auto& words : {std::array{orr_16b(4, 5, 3), bsl}, std::array{mov, bsl ^ (2u << 5)},
                              std::array{mov, bsl ^ (3u << 16)}, std::array{mov, bsl ^ 1u}})
        FX_CHECK_EQ(consumed_with(words, mask), 1u);

    // Interleaving the upper halves overwrites V5. The low halves must
    // both come from the original pair.
    const std::uint32_t zip = 0x4ec07800u | (7u << 16) | (5u << 5) | 5;
    const std::uint32_t ins = 0x6e180400u | (7u << 5) | 4;
    const std::uint32_t both[] = {mov, zip, ins};
    FX_CHECK_EQ(consumed(std::span(both).first(2)), 1u);
    for (unsigned m : {4u, 5u}) {
        const std::uint32_t alias[] = {mov, zip ^ ((7u ^ m) << 16), ins ^ ((7u ^ m) << 5)};
        FX_CHECK_EQ(consumed(alias), 1u);
    }
    for (unsigned bits = 0; bits < 16; ++bits) {
        auto ctx = special_context(bits + 77, 2);
        for (unsigned i = 0; i < 4; ++i) set_lane(ctx, 5, i, (bits >> i) & 1u ? ~0u : 0u);
        if (!check_facts(ctx, select, mask, "copy + BSL", true)) return;
        if (!check_facts(ctx, both, {.keeps_flags = true}, "copy + ZIP2 + INS", true)) return;
    }
    neon_set_feature_level(0);
    FX_CHECK_EQ(consumed_with(select, mask), 1u);
    FX_CHECK_EQ(consumed(both), 1u);
}

FX_TEST(neon_scalar_lane_copies_and_zero_high_half) {
    auto c = special_context(91, 2);
    c.v[4][0] = 0x7f80000180000000ull;
    c.v[4][1] = ~0ull;
    c.v[5][0] = 0x01234567ffc00001ull;
    for (const auto w : {0x6e0404a4u,   // INS V4.S[0], V5.S[0] keeps V4.S[1..3]
                         0x4e181fe4u})  // INS V4.D[1], XZR keeps V4.D[0]
        FX_REQUIRE(check(emit_neon, c, w, "low lane copy and high half clear") == Outcome::ok);
    for (const unsigned size : {2u, 3u}) {
        c.v[4][0] = size == 2 ? 0x80000000ull : 0x8000000000000000ull;
        c.v[4][1] = 0;
        for (const unsigned rd : {4u, 5u}) {
            const auto w = 0x5e000400u | (1u << (16 + size)) | (4u << 5) | rd;
            FX_REQUIRE(check(emit_neon, c, w, "scalar DUP of a zero-extended lane") == Outcome::ok);
        }
    }
}

FX_TEST(neon_fusion_insert_and_zero_lane) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j)
            for (unsigned k = 0; k < 4; ++k)
                for (unsigned src : {4u, 5u})
                    for (bool clear_first : {false, true}) {
                        const auto clear = 0x4e041fe4u | (i << 19);
                        const auto ins = 0x6e040404u | (j << 19) | (k << 13) | (src << 5);
                        const std::uint32_t words[]{clear_first ? clear : ins, clear_first ? ins : clear};
                        const bool fuse = i != j && !(src == 4 && clear_first && k == i);
                        neon_set_feature_level(2);
                        FX_CHECK_EQ(consumed(words), fuse ? 2u : 1u);
                        if (!fuse) continue;
                        const auto ctx = special_context(ins ^ clear, 2);
                        if (!check_facts(ctx, words, {.keeps_flags = true}, "INS and WZR", true)) return;
                    }
    neon_set_feature_level(2);
    for (const auto other : {0x6e0c04a5u, 0x4e0c1ca4u, 0x6e0804a4u}) {
        const std::uint32_t words[]{0x4e041fe4u, other};   // other Vd, nonzero GPR, D lane
        FX_CHECK_EQ(consumed(words), 1u);
    }
}

// AND|BIC|USHR; USHL; ADDV [; FMOV] with each instruction writing its own
// register: fused only when the intermediate ones are dead.
FX_TEST(neon_fusion_movemask_split_registers) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    const std::uint32_t split[] = {and_16b(4, 3, 0), ushl_4s(5, 4, 1), addv_4s(6, 5), fmov_ws(9, 6)};
    const std::uint32_t t4 = 1u << 4, t5 = 1u << 5;
    FX_CHECK_EQ(consumed_with(split, {.dead = t4 | t5}), 4u);
    FX_CHECK_EQ(consumed_with(split, {.dead = t4}), 1u);
    FX_CHECK_EQ(consumed_with(split, {.dead = t5}), 1u);
    const std::uint32_t other_source[] = {split[0], ushl_4s(5, 3, 1), split[2]};
    FX_CHECK_EQ(consumed_with(other_source, {.dead = ~0u}), 1u);
    const std::uint32_t other_sum[] = {split[0], split[1], addv_4s(6, 4)};
    FX_CHECK_EQ(consumed_with(other_sum, {.dead = ~0u}), 1u);
    const std::uint32_t counts_written[] = {and_16b(1, 3, 0), ushl_4s(5, 1, 1), addv_4s(6, 5)};
    FX_CHECK_EQ(consumed_with(counts_written, {.dead = ~0u}), 1u);

    // {t0, t1, d}: destinations of the three instructions (the last ones
    // overwrite the sources); lanes in v3, ones in v0, counts in v1.
    static constexpr unsigned kRegs[][3] = {{2, 2, 2}, {4, 4, 6}, {4, 5, 6}, {4, 5, 4}, {4, 5, 5},
                                            {3, 3, 3}, {4, 1, 6}, {4, 1, 1}, {0, 0, 0}, {4, 3, 0}};
    for (const auto& r : kRegs)
        for (unsigned form = 0; form < 3; ++form)
            for (unsigned mask = 0; mask < 16; ++mask)
                for (unsigned variant = 0; variant < 5; ++variant) {
                    // 0: lane masks, all proven; 1: arbitrary lanes, values proven; 2: nothing
                    // proven, values right; 3: wrong ones; 4: wrong counts.
                    auto ctx = special_context(mask * 5 + variant + 100 * form, 2);
                    for (unsigned lane = 0; lane < 4; ++lane) {
                        const std::uint32_t value = ((mask >> lane) & 1u) ? 0xffffffffu : 0u;
                        set_lane(ctx, 3, lane, variant == 0 ? value : value ^ (0x5a5a5a5au + lane));
                        set_lane(ctx, 0, lane, variant == 3 && lane == 2 ? 3u : 1u);
                        set_lane(ctx, 1, lane, variant == 4 && lane == 1 ? 0xffu : lane);
                    }
                    const std::uint32_t first = form == 0   ? and_16b(r[0], 3, 0)
                                                : form == 1 ? bic_16b(r[0], 0, 3)
                                                            : 0x6f210400u | (3u << 5) | r[0];
                    const std::uint32_t words[] = {first, ushl_4s(r[1], r[0], 1), addv_4s(r[2], r[1]), fmov_ws(9, r[2])};
                    Facts facts{.lanes = variant == 0 ? 1u << 3 : 0u, .values = variant < 2};
                    for (const unsigned t : {r[0], r[1]})
                        if (t != r[2]) facts.dead |= 1u << t;
                    if (!check_facts(ctx, std::span(words).first(3), facts, "split movemask", true)) return;
                    if (!check_facts(ctx, words, facts, "split movemask, extracted", true)) return;
                    facts.dead |= 1u << r[2];
                    if (!check_facts(ctx, words, facts, "split movemask, dead sum", true)) return;
                }
}

// The BIC form through the shared harness (nothing proven, every register the
// same): ordinary and wrong operands, all levels.
FX_TEST(neon_fusion_movemask_bic_fallback) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    const std::uint32_t words[] = {bic_16b(2, 0, 3), ushl_4s(2, 2, 1), addv_4s(2, 2)};
    for (unsigned seed = 0; seed < 64; ++seed) {
        auto ctx = special_context(seed + 300, 2);
        if (seed & 1) ctx.v[0][0] = ctx.v[0][1] = 0x0000000100000001ull;
        if (seed & 2) {
            ctx.v[1][0] = 0x0000000100000000ull;
            ctx.v[1][1] = 0x0000000300000002ull;
        }
        if (!check_sequence(emit_neon, ctx, words, "bic movemask")) return;
    }
}

FX_TEST(neon_fusion_mask_count_consumes_only_safe_spans) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    const std::uint32_t t = 1u << 4, a = 1u << 1, b = 1u << 2;
    const std::uint32_t count[] = {cmlt0_4s(4, 1), ssra31_4s(4, 2), addv_4s(4, 4), fmov_ws(9, 4)};
    FX_CHECK_EQ(consumed(count), 4u);                          // proven by the instructions alone
    FX_CHECK_EQ(consumed(std::span(count).first(3)), 3u);
    FX_CHECK_EQ(consumed(std::span(count).first(2)), 1u);
    const std::uint32_t split[] = {count[0], count[1], addv_4s(5, 4), fmov_ws(9, 5)};
    FX_CHECK_EQ(consumed(split), 1u);                          // v4 stays visible
    FX_CHECK_EQ(consumed_with(split, {.dead = t}), 4u);
    const std::uint32_t other_shift[] = {count[0], 0x4f221400u | (2u << 5) | 4u, count[2]};   // SSRA #30
    FX_CHECK_EQ(consumed(other_shift), 1u);
    const std::uint32_t other_acc[] = {count[0], ssra31_4s(5, 2), count[2]};
    FX_CHECK_EQ(consumed(other_acc), 1u);
    const std::uint32_t usra[] = {count[0], count[1] | 1u << 29, count[2]};
    FX_CHECK_EQ(consumed(usra), 1u);
    // SSRA onto, or ADD of, registers that must be lane masks.
    FX_CHECK_EQ(consumed_with(std::span(count).subspan(1), {}), 1u);
    FX_CHECK_EQ(consumed_with(std::span(count).subspan(1), {.lanes = t}), 3u);
    const std::uint32_t add[] = {add_4s(4, 1, 2), count[2], count[3]};
    FX_CHECK_EQ(consumed_with(add, {.lanes = a}), 1u);
    FX_CHECK_EQ(consumed_with(add, {.lanes = b}), 1u);
    FX_CHECK_EQ(consumed_with(add, {.lanes = a | b}), 3u);
    neon::neon_set_knobs_for_testing(neon::neon_no_mask_fusion);
    FX_CHECK_EQ(consumed(count), 1u);
}

FX_TEST(neon_fusion_mask_count_matches_oracle) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    for (unsigned masks = 0; masks < 256; ++masks)
        for (const bool flags_live : {false, true}) {
            auto ctx = special_context(masks + 900, 2);
            for (unsigned lane = 0; lane < 8; ++lane)   // v1, v2: lane masks; v6, v7: the same signs, other bits
                for (const unsigned base : {1u, 6u}) {
                    const bool set = (masks >> lane) & 1u;
                    const std::uint32_t noise = base == 6 ? (0x12345678u * (lane + masks + 1)) & 0x7fffffffu : 0u;
                    set_lane(ctx, base + lane / 4, lane % 4, set ? 0xffffffffu ^ noise : noise);
                }
            ctx.v[4][0] = ctx.v[1][0];
            ctx.v[4][1] = ctx.v[1][1];
            struct Case { std::vector<std::uint32_t> words; std::uint32_t lanes; unsigned acc; };
            const Case cases[] = {
                {{cmlt0_4s(4, 6), ssra31_4s(4, 7)}, 0, 4},
                {{cmlt0_4s(6, 6), ssra31_4s(6, 7)}, 0, 6},       // overwrites a source
                {{cmlt0_4s(7, 6), ssra31_4s(7, 7)}, 0, 7},       // SSRA reads CMLT's result
                {{ssra31_4s(4, 7)}, 1u << 4, 4},
                {{ssra31_4s(4, 4)}, 1u << 4, 4},
                {{add_4s(5, 1, 2)}, 6u, 5},
                {{add_4s(2, 1, 2)}, 6u, 2},
                {{add_4s(1, 1, 1)}, 2u, 1},
            };
            for (const auto& c : cases)
                for (const unsigned d : {c.acc, 8u}) {
                    auto words = c.words;
                    words.push_back(addv_4s(d, c.acc));
                    Facts facts{.dead = d == c.acc ? 0u : 1u << c.acc, .lanes = c.lanes, .flags_live = flags_live,
                                .keeps_flags = flags_live};
                    if (!check_facts(ctx, words, facts, "mask count")) return;
                    words.push_back(fmov_ws(9, d));
                    if (!check_facts(ctx, words, facts, "mask count, extracted")) return;
                    facts.dead |= 1u << d;
                    if (!check_facts(ctx, words, facts, "mask count, dead sum")) return;
                }
            // Through the shared harness too (register aliasing, memory sources).
            const std::uint32_t plain[] = {cmlt0_4s(4, 6), ssra31_4s(4, 7), addv_4s(4, 4)};
            if (flags_live && masks % 16 == 0 && !check_sequence(emit_neon, ctx, plain, "mask count aliases")) return;
        }
}

// ADDV Sd, Vn.4S; FMOV Wt, Sd: fused only when Vd is dead.
FX_TEST(neon_fusion_addv_extract) {
    KnobGuard guard;
    neon::neon_set_knobs_for_testing(0);
    const std::uint32_t words[] = {addv_4s(4, 3), fmov_ws(9, 4)};
    FX_CHECK_EQ(consumed(words), 1u);
    FX_CHECK_EQ(consumed_with(words, {.dead = 1u << 3}), 1u);
    FX_CHECK_EQ(consumed_with(words, {.dead = 1u << 4}), 2u);
    const std::uint32_t other[] = {words[0], fmov_ws(9, 3)};
    FX_CHECK_EQ(consumed_with(other, {.dead = ~0u}), 1u);
    const std::uint32_t fmov_x[] = {words[0], 0x9e660000u | (4u << 5) | 9u};   // FMOV X9, D4
    FX_CHECK_EQ(consumed_with(fmov_x, {.dead = ~0u}), 1u);
    for (unsigned seed = 0; seed < 64; ++seed) {
        const auto ctx = special_context(seed + 40, 2);
        if (!check_facts(ctx, words, {.dead = 1u << 4}, "addv + fmov")) return;
        const std::uint32_t same[] = {addv_4s(4, 4), fmov_ws(9, 4)};
        if (!check_facts(ctx, same, {.dead = 1u << 4}, "addv + fmov, in place")) return;
        const std::uint32_t sink[] = {addv_4s(4, 3), fmov_ws(31, 4)};
        if (!check_facts(ctx, sink, {.dead = 1u << 4}, "addv + fmov wzr")) return;
    }
}

namespace {

constexpr std::uint32_t shrn_8b_4(unsigned d, unsigned n) { return 0x0f0c8400u | (n << 5) | d; }
constexpr std::uint32_t fmov_xd(unsigned d, unsigned n) { return 0x9e660000u | (n << 5) | d; }
constexpr std::uint32_t umov_xd0(unsigned d, unsigned n) { return 0x4e083c00u | (n << 5) | d; }
constexpr std::uint32_t cmeq_16b(unsigned d, unsigned n, unsigned m) { return 0x6e208c00u | (m << 16) | (n << 5) | d; }
// TST Xn, #0x8888888888888888 (ANDS XZR, Xn, N=0, immr=1, imms=0x38)
constexpr std::uint32_t tst_x_88(unsigned n) { return 0xf201e01fu | (n << 5); }
// ANDS Xd, Xn, #0x8888888888888888
constexpr std::uint32_t ands_x_88(unsigned d, unsigned n) { return 0xf201e000u | (n << 5) | d; }
// AND Xd, Xn, #0x8888888888888888
constexpr std::uint32_t and_x_88(unsigned d, unsigned n) { return 0x9201e000u | (n << 5) | d; }
// TST Xn, #0xff (ANDS XZR, Xn, N=1, immr=0, imms=7 -> fits signed int32)
constexpr std::uint32_t tst_x_ff(unsigned n) { return 0xf2401c1fu | (n << 5); }
// TST Xn, Xn (ANDS XZR, Xn, Xn)
constexpr std::uint32_t tst_x_self(unsigned n) { return 0xea00001fu | (n << 16) | (n << 5); }
// CMP Xn, #0 (SUBS XZR, Xn, #0)
constexpr std::uint32_t cmp_x_0(unsigned n) { return 0xf100001fu | (n << 5); }
// CBNZ Xn, #16
constexpr std::uint32_t cbnz_x(unsigned n) { return 0xb5000080u | n; }
// ADD Xd, Xn, #16
constexpr std::uint32_t add_x_16(unsigned d, unsigned n) { return 0x91004000u | (n << 5) | d; }
// MOVZ Xd, #imm16 / MOVK Xd, #imm16
constexpr std::uint32_t movz_x(unsigned d, unsigned imm16) { return 0xd2800000u | ((imm16 & 0xffffu) << 5) | d; }
constexpr std::uint32_t movk_x(unsigned d, unsigned imm16) { return 0xf2800000u | ((imm16 & 0xffffu) << 5) | d; }
// B.NE #imm / B #imm / LDR Xt, [Xn]
constexpr std::uint32_t b_ne(unsigned imm19) { return 0x54000001u | ((imm19 & 0x7ffffu) << 5); }
constexpr std::uint32_t b_imm(unsigned imm26) { return 0x14000000u | (imm26 & 0x03ffffffu); }
constexpr std::uint32_t ldr_x0(unsigned t, unsigned n) { return 0xf9400000u | (n << 5) | t; }

class DeferredFactContext final : public EmitContext {
public:
    DeferredFactContext(x64::Assembler& as, const GuestContext& start, const Facts& facts, bool defer = true,
                        unsigned scratch_avail = 6, bool alias_vecs = false)
        : base_(as, start.pc), facts_(facts), defer_(defer), scratch_avail_(scratch_avail), alias_vecs_(alias_vecs) {
        base_.begin_instruction(start.pc);
    }
    void end() { base_.end_instruction(); }

    x64::Assembler& as() override { return base_.as(); }
    [[nodiscard]] std::uint64_t pc() const override { return base_.pc(); }
    x64::Gp read_gpr(unsigned index, bool sp) override { return base_.read_gpr(index, sp); }
    x64::Gp write_gpr(unsigned index, bool sp) override {
        if (index < 32u) gpr_writes |= 1u << index;
        return base_.write_gpr(index, sp);
    }
    x64::Gp copy_gpr(unsigned index, bool sp) override { return base_.copy_gpr(index, sp); }
    x64::Gp temp_gpr() override { return base_.temp_gpr(); }
    x64::Xmm read_vec(unsigned index) override {
        return alias_vecs_ ? x64::xmm(index & 15u) : base_.read_vec(index);
    }
    x64::Xmm write_vec(unsigned index) override {
        return alias_vecs_ ? x64::xmm(index & 15u) : base_.write_vec(index);
    }
    x64::Xmm temp_vec() override { return base_.temp_vec(); }
    void clobber_host_flags() override { flags_clobbered = true; base_.clobber_host_flags(); }
    void set_flags(FlagsProducer producer) override { base_.set_flags(producer); }
    void set_nzcv(x64::Gp value) override { base_.set_nzcv(value); }
    x64::Gp get_nzcv() override { return base_.get_nzcv(); }
    x64::Cond condition(unsigned c) override { return base_.condition(c); }
    void mark_may_fault() override { base_.mark_may_fault(); }
    x64::Gp call_helper(unsigned id, std::initializer_list<HelperArg> args, HelperEffects effects) override {
        return base_.call_helper(id, args, effects);
    }
    [[nodiscard]] unsigned vec_scratch_avail() const override { return scratch_avail_; }
    [[nodiscard]] bool vec_dead_after(unsigned, unsigned index) const override { return ((facts_.dead >> index) & 1u) != 0; }
    [[nodiscard]] bool host_flags_live() const override { return facts_.flags_live; }
    [[nodiscard]] bool can_defer_cold() const override { return defer_; }
    void defer_cold(std::function<void()> fn) override { cold.push_back(std::move(fn)); }

    std::vector<std::function<void()>> cold;
    bool flags_clobbered{};
    std::uint32_t gpr_writes{};

private:
    testing::MemoryEmitContext base_;
    Facts facts_;
    bool defer_{true};
    unsigned scratch_avail_{6};
    bool alias_vecs_{false};
};

bool check_shrn_run(const GuestContext& start, std::span<const std::uint32_t> words,
                    unsigned expected_consumed, const Facts& facts, bool defer, const char* label) {
    GuestContext expected = start;
    for (unsigned i = 0; i < expected_consumed; ++i)
        if (!testing::oracle_step(expected, words[i])) {
            testing::report_failure(__FILE__, __LINE__, std::string(label) + ": oracle lacks word");
            return false;
        }
    for (const int level : levels()) {
        if (level < 1) continue;
        neon_set_feature_level(level);
        x64::Assembler as;
        as.sub(64, x64::Gp::rsp, 40);
        DeferredFactContext ctx(as, start, facts, defer);
        const auto got = emit_neon(ctx, words);
        if (got != expected_consumed) {
            testing::report_failure(__FILE__, __LINE__, std::string(label) + ": unexpected consumed count");
            return false;
        }
        ctx.end();
        as.add(64, x64::Gp::rsp, 40);
        as.ret();
        for (auto& fn : ctx.cold) fn();
        as.finalize();
        GuestContext actual = start;
        testing::Snippet(as.bytes()).run(actual);
        actual.pc += 4u * expected_consumed;
        for (unsigned r = 0; r < 32; ++r)
            if ((facts.dead >> r) & 1u) std::copy_n(expected.v[r], 2, actual.v[r]);
        const std::string tag = std::string(label) + (defer ? " [deferred" : " [inline") +
                                " level " + std::to_string(level) + "]";
        if (!testing::compare_contexts(expected, actual, tag)) return false;
    }
    return true;
}

} // namespace

FX_TEST(neon_fusion_shrn_movemask_spans) {
    KnobGuard guard;
    neon_set_feature_level(1);
    if (!neon::features().avx) return;
    neon::neon_set_knobs_for_testing(0);

    const std::uint32_t tst_seq[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13)};
    FX_CHECK_EQ(consumed(tst_seq), 3u);
    const std::uint32_t umov_seq[] = {shrn_8b_4(0, 15), umov_xd0(13, 0), tst_x_88(13)};
    FX_CHECK_EQ(consumed(umov_seq), 3u);
    const std::uint32_t ands_seq[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), ands_x_88(14, 13)};
    FX_CHECK_EQ(consumed(ands_seq), 3u);
    const std::uint32_t and_seq[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), and_x_88(14, 13)};
    FX_CHECK_EQ(consumed_with(and_seq, {.flags_live = true}), 1u);   // AND must not clobber live flags
    FX_CHECK_EQ(consumed_with(and_seq, {.flags_live = false}), 3u);
    const std::uint32_t and_sp[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), and_x_88(31, 13)};
    FX_CHECK_EQ(consumed_with(and_sp, {.flags_live = false}), 1u);   // Rd=31 is SP for AND, never fuse
    const std::uint32_t self_seq[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_self(13)};
    FX_CHECK_EQ(consumed(self_seq), 3u);
    const std::uint32_t cmp_seq[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), cmp_x_0(13)};
    FX_CHECK_EQ(consumed(cmp_seq), 3u);
    const std::uint32_t peek_cbnz[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), cbnz_x(13)};
    FX_CHECK_EQ(consumed_with(peek_cbnz, {.flags_live = false}), 2u);   // branch is peeked, never consumed
    const std::uint32_t peek_sched[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), add_x_16(8, 8), cbnz_x(13)};
    FX_CHECK_EQ(consumed_with(peek_sched, {.flags_live = false}), 2u);
    const std::uint32_t dead_vd[] = {shrn_8b_4(0, 15), fmov_xd(13, 0)};
    FX_CHECK_EQ(consumed_with(dead_vd, {.dead = 0u, .flags_live = true}), 1u);
    FX_CHECK_EQ(consumed_with(dead_vd, {.dead = 1u << 0, .flags_live = true}), 2u);

    // Prefix AND.16B and CMEQ.16B fusions (ripgrep packedpair / memchr / teddy).
    const std::uint32_t and_pref[] = {and_16b(15, 15, 14), shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13)};
    FX_CHECK_EQ(consumed_with(and_pref, {.dead = 0u}), 1u);            // v15 live after: keep AND separate
    FX_CHECK_EQ(consumed_with(and_pref, {.dead = 1u << 15}), 4u);      // v15 dead: vptest v15, v14
    const std::uint32_t and_same[] = {and_16b(0, 15, 14), shrn_8b_4(0, 0), fmov_xd(13, 0), tst_x_88(13)};
    FX_CHECK_EQ(consumed_with(and_same, {.dead = 0u}), 4u);            // vc == vd: overwritten by SHRN
    const std::uint32_t cmeq_pref[] = {cmeq_16b(15, 15, 13), shrn_8b_4(0, 15), fmov_xd(12, 0), tst_x_88(12)};
    FX_CHECK_EQ(consumed_with(cmeq_pref, {.dead = 0u}), 4u);           // CMEQ fuses even with vc live

    // Reject wrong shift, SHRN2, XZR, and nomaskfusion knob.
    const std::uint32_t wrong_shift[] = {0x0f0d8400u | (15u << 5), fmov_xd(13, 0), tst_x_88(13)};   // SHRN #3
    FX_CHECK_EQ(consumed(wrong_shift), 1u);
    const std::uint32_t shrn2[] = {0x4f0c8400u | (15u << 5), fmov_xd(13, 0), tst_x_88(13)};
    FX_CHECK_EQ(consumed(shrn2), 1u);
    const std::uint32_t xzr[] = {shrn_8b_4(0, 15), fmov_xd(31, 0), tst_x_88(31)};
    FX_CHECK_EQ(consumed(xzr), 1u);
    neon::neon_set_knobs_for_testing(neon::neon_no_mask_fusion);
    FX_CHECK_EQ(consumed(tst_seq), 1u);
    FX_CHECK_EQ(consumed_with(and_pref, {.dead = 1u << 15}), 1u);
    FX_CHECK_EQ(consumed_with(cmeq_pref, {.dead = 0u}), 1u);
}

FX_TEST(neon_fusion_shrn_movemask_matches_oracle) {
    KnobGuard guard;
    neon_set_feature_level(1);
    if (!neon::features().avx) return;
    neon::neon_set_knobs_for_testing(0);

    // Zero (hot path), low-nibble-only (shifts out to 0), byte-lane masks, Teddy bucket masks, arbitrary bytes.
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 8> vecs = {{
        {0ULL, 0ULL},
        {0x0001000200030004ULL, 0x0005000600070008ULL},
        {0x000000ff00000000ULL, 0x0000000000000000ULL},
        {0x0000000000000000ULL, 0xff00000000000000ULL},
        {0xffffffffffffffffULL, 0xffffffffffffffffULL},
        {0x0102040810204080ULL, 0x8040201008040201ULL},
        {0x0008000000000010ULL, 0x0000800000000000ULL},
        {0xfedcba9876543210ULL, 0x0123456789abcdefULL},
    }};

    for (std::size_t idx = 0; idx < vecs.size(); ++idx) {
        auto ctx = special_context(static_cast<std::uint64_t>(idx) + 4200, 2);
        ctx.v[15][0] = vecs[idx].first;
        ctx.v[15][1] = vecs[idx].second;
        ctx.v[14][0] = (idx % 2 == 0) ? ~vecs[idx].first : vecs[idx].first;
        ctx.v[14][1] = (idx % 2 == 0) ? ~vecs[idx].second : vecs[idx].second;
        ctx.v[13][0] = (idx % 3 == 0) ? vecs[idx].first ^ 0x0101010101010101ULL : vecs[idx].first;
        ctx.v[13][1] = (idx % 3 == 0) ? vecs[idx].second ^ 0x0101010101010101ULL : vecs[idx].second;

        // Standalone SHRN + FMOV/UMOV + tails (both inline check_sequence and deferred cold stubs).
        const std::vector<std::vector<std::uint32_t>> seqs = {
            {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13)},
            {shrn_8b_4(15, 15), umov_xd0(13, 15), tst_x_88(13)},          // vd == vn
            {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_ff(13)},             // 32-bit imm
            {shrn_8b_4(0, 15), fmov_xd(13, 0), ands_x_88(13, 13)},        // xd2 == xd
            {shrn_8b_4(0, 15), fmov_xd(13, 0), ands_x_88(14, 13)},        // xd2 != xd
            {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_self(13)},
            {shrn_8b_4(0, 15), fmov_xd(13, 0), cmp_x_0(13)},
            {cmeq_16b(15, 15, 13), shrn_8b_4(0, 15), fmov_xd(12, 0), tst_x_88(12)},
            {cmeq_16b(0, 15, 13), shrn_8b_4(0, 0), fmov_xd(12, 0), ands_x_88(14, 12)},
            {and_16b(0, 15, 14), shrn_8b_4(0, 0), fmov_xd(12, 0), tst_x_88(12)},
        };
        for (const auto& s : seqs) {
            for (const bool defer : {false, true}) {
                if (!check_shrn_run(ctx, s, static_cast<unsigned>(s.size()), {.dead = 0u, .flags_live = true}, defer,
                                    "shrn movemask live"))
                    return;
                if (!check_shrn_run(ctx, s, static_cast<unsigned>(s.size()),
                                    {.dead = (1u << 0) | (1u << 15), .flags_live = false}, defer,
                                    "shrn movemask dead"))
                    return;
            }
        }
        // Prefix AND.16B with distinct dead vc + dead/live vd.
        const std::uint32_t and_dead[] = {and_16b(12, 15, 14), shrn_8b_4(0, 12), fmov_xd(11, 0), tst_x_88(11)};
        for (const bool defer : {false, true}) {
            if (!check_shrn_run(ctx, and_dead, 4u, {.dead = 1u << 12, .flags_live = false}, defer, "and+shrn live vd"))
                return;
            if (!check_shrn_run(ctx, and_dead, 4u, {.dead = (1u << 12) | (1u << 0), .flags_live = false}, defer,
                                "and+shrn dead vd"))
                return;
            // Non-flag-setting AND and peeked CBNZ (flags_live = false).
            const std::uint32_t and_nf[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), and_x_88(14, 13)};
            if (!check_shrn_run(ctx, and_nf, 3u, {.dead = 1u << 0, .flags_live = false}, defer, "shrn+and noflags"))
                return;
            const std::uint32_t peek[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), cbnz_x(13)};
            if (!check_shrn_run(ctx, peek, 2u, {.dead = 1u << 0, .flags_live = false}, defer, "shrn+fmov peek cbnz"))
                return;
        }
        // Flag-free dead-Vd 2-word SHRN + FMOV with live host flags preserved (AVX+ levels).
        const std::uint32_t pair[] = {shrn_8b_4(0, 15), fmov_xd(13, 0)};
        if (!check_facts(ctx, pair, {.dead = 1u << 0, .flags_live = true, .keeps_flags = true},
                         "shrn+fmov dead vd keeps flags", true))
            return;
    }
}

FX_TEST(neon_fusion_movemask_uses_vex_on_avx) {
    KnobGuard guard;
    neon_set_feature_level(2);
    if (!neon::features().avx2) return;
    neon::neon_set_knobs_for_testing(0);

    auto start = special_context(77, 2);
    start.v[0][0] = start.v[0][1] = 0x0000000100000001ull;
    start.v[1][0] = 0x0000000100000000ull;
    start.v[1][1] = 0x0000000300000002ull;
    const std::uint32_t words[] = {and_16b(2, 3, 0), ushl_4s(2, 2, 1), addv_4s(2, 2), fmov_ws(9, 2)};
    x64::Assembler as;
    FactContext ctx(as, start, {.dead = 1u << 2, .lanes = 1u << 3, .values = true});
    FX_CHECK_EQ(emit_neon(ctx, words), 4u);
    ctx.end();
    as.finalize();
    const auto bytes = as.bytes();
    bool found_legacy_movmskps = false;
    for (std::size_t i = 0; i + 1 < bytes.size(); ++i) {
        if (bytes[i] == 0x0fu && bytes[i + 1] == 0x50u) found_legacy_movmskps = true;
    }
    FX_CHECK(!found_legacy_movmskps);
}

FX_TEST(neon_fusion_shrn_cmeq2_spans) {
    KnobGuard guard;
    neon_set_feature_level(1);
    if (!neon::features().avx) return;
    neon::neon_set_knobs_for_testing(0);

    // Exact ripgrep packedpair shape (rg.exe+0x159538): CMEQ + CMEQ + AND + SHRN + FMOV + ANDS.
    const std::uint32_t rg_seq[] = {cmeq_16b(2, 2, 0), cmeq_16b(3, 3, 1), and_16b(2, 2, 3),
                                    shrn_8b_4(2, 2),  fmov_xd(15, 2),    ands_x_88(1, 15)};
    FX_CHECK_EQ(consumed_with(rg_seq, {.dead = 0u}), 6u);

    // memchr2 shape: CMEQ + CMEQ + ORR (swapped operands) + SHRN + FMOV + TST.
    const std::uint32_t orr_seq[] = {cmeq_16b(4, 2, 0), cmeq_16b(5, 3, 1), orr_16b(6, 5, 4),
                                     shrn_8b_4(2, 6),   fmov_xd(12, 2),    tst_x_88(12)};
    FX_CHECK_EQ(consumed_with(orr_seq, {.dead = 0u}), 1u);           // v6 live != vd: reject
    FX_CHECK_EQ(consumed_with(orr_seq, {.dead = 1u << 6}), 6u);      // v6 dead: fuse all 6

    // Reject dependent second CMEQ, same CMEQ destination, ORR MOV, no tail, tight XMM pool, and knob.
    const std::uint32_t dep_cmeq[] = {cmeq_16b(4, 2, 0), cmeq_16b(5, 4, 1), and_16b(2, 4, 5),
                                      shrn_8b_4(2, 2),   fmov_xd(12, 2),    tst_x_88(12)};
    FX_CHECK_EQ(consumed_with(dep_cmeq, {.dead = ~0u}), 1u);
    const std::uint32_t same_vc[] = {cmeq_16b(4, 2, 0), cmeq_16b(4, 3, 1), and_16b(2, 4, 4),
                                     shrn_8b_4(2, 2),   fmov_xd(12, 2),    tst_x_88(12)};
    FX_CHECK_EQ(consumed_with(same_vc, {.dead = ~0u}), 1u);
    const std::uint32_t orr_mov[] = {cmeq_16b(4, 2, 0), cmeq_16b(5, 3, 1), orr_16b(2, 4, 4),
                                     shrn_8b_4(2, 2),   fmov_xd(12, 2),    tst_x_88(12)};
    FX_CHECK_EQ(consumed_with(orr_mov, {.dead = ~0u}), 1u);
    const std::uint32_t no_tail[] = {cmeq_16b(2, 2, 0), cmeq_16b(3, 3, 1), and_16b(2, 2, 3),
                                     shrn_8b_4(2, 2),   fmov_xd(15, 2)};
    FX_CHECK_EQ(consumed_with(no_tail, {.dead = ~0u, .flags_live = true}), 1u);

    // Scratch XMM budget guard: 2 pair loads + 2 temps = 4 > 3 -> decline cleanly.
    {
        const auto start = special_context(1, 2);
        x64::Assembler as;
        DeferredFactContext tight(as, start, {.dead = (1u << 2) | (1u << 4) | (1u << 5) | (1u << 6)}, true, 3);
        FX_CHECK_EQ(emit_neon(tight, orr_seq), 1u);
    }

    neon::neon_set_knobs_for_testing(neon::neon_no_mask_fusion);
    FX_CHECK_EQ(consumed_with(rg_seq, {.dead = 0u}), 1u);
    FX_CHECK_EQ(consumed_with(orr_seq, {.dead = 1u << 6}), 1u);
}

FX_TEST(neon_fusion_shrn_cmeq2_matches_oracle) {
    KnobGuard guard;
    neon_set_feature_level(1);
    if (!neon::features().avx) return;
    neon::neon_set_knobs_for_testing(0);

    const std::array<std::pair<std::uint64_t, std::uint64_t>, 8> vecs = {{
        {0ULL, 0ULL},
        {0x0001000200030004ULL, 0x0005000600070008ULL},
        {0x6162636465666768ULL, 0x696a6b6c6d6e6f70ULL},
        {0x000000ff00000000ULL, 0x0000000000000000ULL},
        {0xffffffffffffffffULL, 0xffffffffffffffffULL},
        {0x0102040810204080ULL, 0x8040201008040201ULL},
        {0x6161616161616161ULL, 0x6161616161616161ULL},
        {0xfedcba9876543210ULL, 0x0123456789abcdefULL},
    }};

    for (std::size_t idx = 0; idx < vecs.size(); ++idx) {
        auto ctx = special_context(static_cast<std::uint64_t>(idx) + 8400, 2);
        ctx.v[0][0] = ctx.v[0][1] = 0x6161616161616161ULL;   // needle byte 0 ('a')
        ctx.v[1][0] = ctx.v[1][1] = 0x6262626262626262ULL;   // needle byte 1 ('b')
        ctx.v[2][0] = vecs[idx].first;
        ctx.v[2][1] = vecs[idx].second;
        ctx.v[3][0] = (idx % 2 == 0) ? vecs[idx].first ^ 0x0303030303030303ULL : vecs[idx].first;
        ctx.v[3][1] = (idx % 2 == 0) ? vecs[idx].second ^ 0x0303030303030303ULL : vecs[idx].second;

        struct Case {
            std::vector<std::uint32_t> words;
            unsigned expected_consumed;
            std::uint32_t dead;
            bool flags_live;
        };
        const std::vector<Case> cases = {
            // ripgrep packedpair: v2=vc=vd live, v3=vc2 live.
            {{cmeq_16b(2, 2, 0), cmeq_16b(3, 3, 1), and_16b(2, 2, 3), shrn_8b_4(2, 2), fmov_xd(15, 2),
              ands_x_88(1, 15)},
             6u, 0u, true},
            // Same with v3 dead and v2 dead.
            {{cmeq_16b(2, 2, 0), cmeq_16b(3, 3, 1), and_16b(2, 2, 3), shrn_8b_4(2, 2), fmov_xd(15, 2),
              ands_x_88(1, 15)},
             6u, (1u << 2) | (1u << 3), false},
            // memchr2 ORR with both vc1 and vc2 live, vd dead (tests keep_vc1 && keep_vc2 && drop_vd).
            {{cmeq_16b(4, 2, 0), cmeq_16b(5, 3, 1), orr_16b(6, 4, 5), shrn_8b_4(6, 6), fmov_xd(12, 6),
              tst_x_88(12)},
             6u, 1u << 6, true},
            // vd aliases va2 (v3), vc1 dead, vc2 dead, vd live (tests !aliases_cmeq2(dst) fallback).
            {{cmeq_16b(4, 2, 0), cmeq_16b(5, 3, 1), orr_16b(4, 5, 4), shrn_8b_4(3, 4), umov_xd0(12, 3),
              tst_x_self(12)},
             6u, (1u << 4) | (1u << 5), true},
            // vc2 aliases va1 (v2), both vc1 and vc2 dead, cmp_zero tail.
            {{cmeq_16b(4, 2, 0), cmeq_16b(2, 3, 1), and_16b(4, 4, 2), shrn_8b_4(4, 4), fmov_xd(12, 4),
              cmp_x_0(12)},
             6u, 1u << 2, true},
            // Non-flag AND tail and peeked CBNZ tail.
            {{cmeq_16b(2, 2, 0), cmeq_16b(3, 3, 1), orr_16b(2, 2, 3), shrn_8b_4(2, 2), fmov_xd(12, 2),
              and_x_88(14, 12)},
             6u, 1u << 3, false},
            {{cmeq_16b(2, 2, 0), cmeq_16b(3, 3, 1), and_16b(2, 2, 3), shrn_8b_4(2, 2), fmov_xd(12, 2),
              cbnz_x(12)},
             5u, 1u << 3, false},
        };
        for (const auto& c : cases) {
            for (const bool defer : {false, true}) {
                if (!check_shrn_run(ctx, c.words, c.expected_consumed,
                                    {.dead = c.dead, .flags_live = c.flags_live}, defer, "cmeq2 shrn movemask"))
                    return;
            }
        }
    }
}

FX_TEST(neon_fusion_shrn_dead_gpr_flags_and_inplace) {
    KnobGuard guard;
    neon_set_feature_level(1);
    if (!neon::features().avx) return;
    neon::neon_set_knobs_for_testing(0);

    const auto hot_emit = [](std::span<const std::uint32_t> words, const Facts& facts,
                             std::uint32_t& gpr_writes_out, bool alias_vecs = false) -> std::vector<std::uint8_t> {
        const auto start = special_context(19, 2);
        x64::Assembler as;
        neon_begin_region(as);
        DeferredFactContext ctx(as, start, facts, true, 6, alias_vecs);
        const auto n = emit_neon(ctx, words);
        FX_CHECK(n >= 3u);
        const std::size_t hot_end = as.size();
        ctx.end();
        for (auto& fn : ctx.cold) fn();
        neon_end_region(as);
        as.finalize();
        gpr_writes_out = ctx.gpr_writes;
        const auto bytes = as.bytes();
        return std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(hot_end));
    };

    // 1. In-place SHRN V15.8B, V15.8H, #4 (vd == vn) skips hot vpxor even when V15 is live.
    const std::uint32_t out_of_place[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13)};
    const std::uint32_t in_place[] = {shrn_8b_4(15, 15), fmov_xd(13, 15), tst_x_88(13)};
    std::uint32_t w0 = 0, w1 = 0;
    const auto hot_oop = hot_emit(out_of_place, {.dead = 0u}, w0, true);
    const auto hot_ip = hot_emit(in_place, {.dead = 0u}, w1, true);
    FX_CHECK(hot_ip.size() < hot_oop.size());

    // 2. Dead xd + dead xd2 + dead flags skip both write_gpr calls and both hot xors.
    const std::uint32_t live_ands[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), ands_x_88(14, 13)};
    const std::uint32_t dead_ands[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), ands_x_88(14, 13),
                                       movz_x(13, 0),   movz_x(14, 0),  cmp_x_0(8)};
    std::uint32_t wl = 0, wd = 0;
    const auto hot_live_ands = hot_emit(live_ands, {.dead = 1u << 0}, wl);
    const auto hot_dead_ands = hot_emit(dead_ands, {.dead = 1u << 0}, wd);
    FX_CHECK_EQ(wl & ((1u << 13) | (1u << 14)), (1u << 13) | (1u << 14));
    FX_CHECK_EQ(wd & ((1u << 13) | (1u << 14)), 0u);
    FX_CHECK(hot_dead_ands.size() < hot_live_ands.size());

    // 3. B.NE followed by CMP (flags_dead_or_zf_only) skips the flag-fixing xor too;
    //    live flags after dead xd keeps the flag-fixing xor (exact CF=0) without writing xd.
    const std::uint32_t dead_xd_live_flags[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13),
                                                movz_x(13, 0),   b_imm(4)};
    const std::uint32_t dead_xd_zf_only[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13),
                                             b_ne(8),          add_x_16(8, 8), cmp_x_0(8)};
    const std::uint32_t dead_xd_and_zf[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13),
                                            movz_x(13, 0),    b_ne(8),        cmp_x_0(8)};
    std::uint32_t wlf = 0, wzf = 0, wdz = 0;
    const auto hot_lf = hot_emit(dead_xd_live_flags, {.dead = 1u << 0}, wlf);
    const auto hot_zf = hot_emit(dead_xd_zf_only, {.dead = 1u << 0}, wzf);
    const auto hot_dz = hot_emit(dead_xd_and_zf, {.dead = 1u << 0}, wdz);
    FX_CHECK_EQ(wlf & (1u << 13), 0u);         // xd skipped, but xor emitted on temp for CF=0
    FX_CHECK_EQ(wzf & (1u << 13), 1u << 13);   // B.NE stops gpr_dead_in_block: xd stays live!
    FX_CHECK_EQ(wdz & (1u << 13), 0u);         // xd dead before B.NE, flags ZF-only -> 0 xors!
    FX_CHECK(hot_dz.size() < hot_lf.size());
    (void)hot_zf;

    // 4. MOVK (reads Rd) and foldable ADD before LDR (may fault) must NOT treat xd as dead.
    const std::uint32_t movk_after[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13), movk_x(13, 1), b_imm(4)};
    const std::uint32_t fold_ldr[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), tst_x_88(13), add_x_16(13, 8), ldr_x0(9, 13)};
    std::uint32_t wmk = 0, wfl = 0;
    (void)hot_emit(movk_after, {.dead = 1u << 0}, wmk);
    (void)hot_emit(fold_ldr, {.dead = 1u << 0}, wfl);
    FX_CHECK_EQ(wmk & (1u << 13), 1u << 13);
    FX_CHECK_EQ(wfl & (1u << 13), 1u << 13);

    // 5. Execution checks: dead-xd2 ANDS preserves xd + exact NZCV on both zero and non-zero inputs;
    //    dead-xd with live flags preserves exact NZCV (CF=0) on zero input!
    const std::uint32_t dead_xd2_only[] = {shrn_8b_4(0, 15), fmov_xd(13, 0), ands_x_88(14, 13),
                                           movz_x(14, 0),   b_imm(4)};
    for (const std::pair<std::uint64_t, std::uint64_t> vec :
         {std::pair{0ULL, 0ULL}, std::pair{0x000000ff00000000ULL, 0x0000000000000000ULL},
          std::pair{0x0008000000000010ULL, 0x0000800000000000ULL}}) {
        auto ctx = special_context(vec.first ^ 0x99u, 2);
        ctx.v[15][0] = vec.first;
        ctx.v[15][1] = vec.second;
        for (const bool defer : {false, true}) {
            // dead_xd_live_flags: compare everything except x13 (dead); NZCV must match bit-exact!
            {
                GuestContext expected = ctx;
                for (unsigned i = 0; i < 3u; ++i) FX_REQUIRE(testing::oracle_step(expected, dead_xd_live_flags[i]));
                x64::Assembler as;
                as.sub(64, x64::Gp::rsp, 40);
                DeferredFactContext dctx(as, ctx, {.dead = 1u << 0}, defer);
                FX_CHECK_EQ(emit_neon(dctx, dead_xd_live_flags), 3u);
                dctx.end();
                as.add(64, x64::Gp::rsp, 40);
                as.ret();
                for (auto& fn : dctx.cold) fn();
                as.finalize();
                GuestContext actual = ctx;
                testing::Snippet(as.bytes()).run(actual);
                actual.pc += 12u;
                actual.x[13] = expected.x[13];
                std::copy_n(expected.v[0], 2, actual.v[0]);
                if (!testing::compare_contexts(expected, actual, "dead xd live flags")) return;
            }
            // dead_xd2_only: x13 is live (unmasked SHRN), x14 is dead, NZCV is live (masked ANDS)!
            {
                GuestContext expected = ctx;
                for (unsigned i = 0; i < 3u; ++i) FX_REQUIRE(testing::oracle_step(expected, dead_xd2_only[i]));
                x64::Assembler as;
                as.sub(64, x64::Gp::rsp, 40);
                DeferredFactContext dctx(as, ctx, {.dead = 0u}, defer);
                FX_CHECK_EQ(emit_neon(dctx, dead_xd2_only), 3u);
                dctx.end();
                as.add(64, x64::Gp::rsp, 40);
                as.ret();
                for (auto& fn : dctx.cold) fn();
                as.finalize();
                GuestContext actual = ctx;
                testing::Snippet(as.bytes()).run(actual);
                actual.pc += 12u;
                actual.x[14] = expected.x[14];
                if (!testing::compare_contexts(expected, actual, "dead xd2 live xd+nzcv")) return;
            }
            // dead_xd_and_zf: on zero path ZF==1; on non-zero path ALL 4 NZCV bits match exact!
            {
                GuestContext expected = ctx;
                for (unsigned i = 0; i < 3u; ++i) FX_REQUIRE(testing::oracle_step(expected, dead_xd_and_zf[i]));
                x64::Assembler as;
                as.sub(64, x64::Gp::rsp, 40);
                DeferredFactContext dctx(as, ctx, {.dead = 1u << 0}, defer);
                FX_CHECK_EQ(emit_neon(dctx, dead_xd_and_zf), 3u);
                dctx.end();
                as.add(64, x64::Gp::rsp, 40);
                as.ret();
                for (auto& fn : dctx.cold) fn();
                as.finalize();
                GuestContext actual = ctx;
                testing::Snippet(as.bytes()).run(actual);
                actual.pc += 12u;
                actual.x[13] = expected.x[13];
                std::copy_n(expected.v[0], 2, actual.v[0]);
                if (vec.first == 0ULL && vec.second == 0ULL) {
                    FX_CHECK_EQ((actual.nzcv >> 30) & 1u, 1u);   // ZF == 1 on hot zero path
                    actual.nzcv = expected.nzcv;
                }
                if (!testing::compare_contexts(expected, actual, "dead xd + zf-only flags")) return;
            }
        }
    }
}
