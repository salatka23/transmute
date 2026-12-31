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
    const auto far = too_far.new_label();
    too_far.jrcxz_short(far);
    for (unsigned i = 0; i < 128; ++i) too_far.db(0x90);
    too_far.bind(far);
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
        if (!facts_.values || start_.v[index][0] != value.lo || start_.v[index][1] != value.hi) return {};
        return {VecFact::K::exact, {}};
    }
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
constexpr std::uint32_t bic_16b(unsigned d, unsigned n, unsigned m) { return 0x4e601c00u | (m << 16) | (n << 5) | d; }

} // namespace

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
