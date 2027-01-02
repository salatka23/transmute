// fp family tests: lowerings from the SIMD&FP cost audit (owner: fp).
//
// Pooled FMOV immediates, pooled masks for FNMUL/FABD/FACGE/FACGT, UCVTF on
// 32-bit lanes through one FMA, SCVTF/UCVTF S from a SIMD register without a
// GPR round trip, and 64-bit vector conversions of sources known zero above
// bit 64. Each runs against the reference interpreter with the new lowering
// and with the old one (TRANSMUTE_FX_FP=oldimm,oldmask,oldcvt through
// fp_set_knobs_for_testing), on edge values (NaNs, +-0, +-Inf, denormals,
// integer rounding and range boundaries) in every FPCR mode (RMode x FZ),
// through the memory, aliasing, memory-source and known-zero-upper contexts
// (check_batch); the integer -> float conversions also compare FPSR.
#include "fx/translator/emit_fp_tests.hpp"
#include "fx/translator/emit_fp_internal.hpp"

#include <cstdio>
#include <tuple>
#include <utility>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::fptest;

namespace {

constexpr int kOldBits = fpx::fp_old_imm | fpx::fp_old_mask | fpx::fp_old_cvt;

// Runs `body` with the new lowerings, then with the old ones.
template <class F> void for_both_lowerings(F&& body) {
    for (const int bits : {0, kOldBits}) {
        fp_set_knobs_for_testing(bits);
        body(bits == 0 ? "new" : "old");
    }
    fp_set_knobs_for_testing(-1);
}

void set_lane(GuestContext& c, unsigned r, unsigned es, unsigned i, std::uint64_t value) {
    const unsigned per = 64 / es;
    auto& half = c.v[r][i / per];
    if (es == 64) { half = value; return; }
    const unsigned shift = (i % per) * es;
    const std::uint64_t mask = ((1ULL << es) - 1) << shift;
    half = (half & ~mask) | ((value << shift) & mask);
}

// Every ordered pair of specials in lanes of V1/V2, every FPCR mode; some
// contexts have V1/V2/V3 zero above bit 64 (64-bit vector forms).
std::vector<GuestContext> special_pairs(unsigned es, bool snan) {
    std::vector<std::uint64_t> list;
    for (auto v : specials(es))
        if (snan || !is_snan(v, es)) list.push_back(v);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> pairs;
    for (auto a : list)
        for (auto b : list) pairs.emplace_back(a, b);
    const unsigned lanes = 128 / es;
    std::vector<GuestContext> out;
    Rng rng(es * 7 + 3);
    for (const auto fpcr : fpcr_modes()) {
        for (std::size_t i = 0; i < pairs.size(); i += lanes) {
            GuestContext c = testing::random_context(rng.next());
            fill_vectors(c, rng, es, snan);
            c.fpcr = fpcr;
            for (unsigned l = 0; l < lanes; ++l) {
                const auto& p = pairs[(i + l) % pairs.size()];
                set_lane(c, 1, es, l, p.first);
                set_lane(c, 2, es, l, p.second);
            }
            if (rng.below(3) == 0)
                for (unsigned r : {1u, 2u, 3u}) c.v[r][1] = 0;
            out.push_back(c);
        }
    }
    return out;
}

// Integer lanes at rounding and range boundaries of u32/s32 -> single.
std::vector<GuestContext> integer_contexts() {
    static const std::uint32_t ints[] = {
        0u, 1u, 2u, 3u, 0x7fu, 0x80u, 0xffu, 0x7fffu, 0x8000u, 0xffffu, 0x10000u, 0x10001u, 0x00ffffffu,
        0x01000000u, 0x01000001u, 0x01000002u, 0x01000003u, 0x01ffffffu, 0x02000001u, 0x7fffff80u, 0x7fffffbfu,
        0x7fffffc0u, 0x7fffffc1u, 0x7fffffffu, 0x80000000u, 0x80000001u, 0x80000080u, 0x80000081u, 0xffffff7fu,
        0xffffff80u, 0xffffff81u, 0xffffffbfu, 0xffffffc0u, 0xfffffffeu, 0xffffffffu, 0xfffe8001u, 0x0001ffffu};
    std::vector<GuestContext> out;
    Rng rng(11);
    const unsigned n = static_cast<unsigned>(std::size(ints));
    for (const auto fpcr : fpcr_modes()) {
        for (unsigned i = 0; i < n; ++i) {
            GuestContext c = testing::random_context(rng.next());
            c.fpcr = fpcr;
            for (unsigned r = 0; r < 4; ++r)
                for (unsigned l = 0; l < 4; ++l) set_lane(c, r, 32, l, ints[(i + 5 * r + 3 * l) % n]);
            set_lane(c, 1, 32, 0, ints[i]);
            if (i % 3 == 0) c.v[1][1] = 0;                                     // zero above 64
            if (i % 5 == 0) c.v[1][1] = 0, c.v[1][0] &= 0xffffffffULL;         // zero above 32
            out.push_back(c);
        }
    }
    return out;
}

CheckOptions with_fpsr(CheckOptions o) {
    o.compare_fpsr = true;
    o.fpsr_mask = 0x1f;
    return o;
}

struct KnobScope {
    explicit KnobScope(int bits) { fp_set_knobs_for_testing(bits); }
    ~KnobScope() { fp_set_knobs_for_testing(-1); }
};

enum class Probe { normal, pair, clamp, numeric_clamp, select, sign_select, fma132, reduction, compare_select, cvtt_slot };

// Exercise the region-only guards and cold stubs with the family harness.
// The min/max tests supply V1 and V2 as known splats, leaving V3 dynamic.
struct DeferredFp final : EmitContext {
    using Gp = x64::Gp;
    using Xmm = x64::Xmm;
    testing::MemoryEmitContext mem;
    const GuestContext& input;
    std::vector<std::function<void()>> cold;
    unsigned temps = 0, conditions = 0;
    Probe probe = Probe::normal;
    Gp sign = Gp::none;
    Xmm factor{};

    DeferredFp(x64::Assembler& a, const GuestContext& c) : mem(a, c.pc), input(c) {}
    x64::Assembler& as() override { return mem.as(); }
    std::uint64_t pc() const override { return mem.pc(); }
    Gp read_gpr(unsigned i, bool sp) override { return mem.read_gpr(i, sp); }
    Gp write_gpr(unsigned i, bool sp) override { return mem.write_gpr(i, sp); }
    Gp copy_gpr(unsigned i, bool sp) override { return mem.copy_gpr(i, sp); }
    Gp temp_gpr() override { return mem.temp_gpr(); }
    Gp temp_gpr_prefer(Gp preferred) override {
        // The chain has no other GPR operands. Let it keep EFLAGS live.
        return preferred == Gp::rcx ? preferred : Gp::none;
    }
    Xmm read_vec(unsigned i) override { return mem.read_vec(i); }
    Xmm write_vec(unsigned i) override { return probe == Probe::fma132 && i == 1 ? factor : mem.write_vec(i); }
    VecSrc vsrc(unsigned i) override {
        if (probe == Probe::cvtt_slot) return {{}, x64::ptr(Gp::r15, v_disp(i)), true};
        if (probe == Probe::fma132) {
            if (i == 1) return {factor, {}, false};
            if (i == 2) return {{}, x64::ptr(Gp::r15, v_disp(i)), true};
        }
        return {read_vec(i), {}, false};
    }
    Xmm temp_vec() override { ++temps; return mem.temp_vec(); }
    void clobber_host_flags() override { mem.clobber_host_flags(); }
    void set_flags(FlagsProducer p) override { mem.set_flags(p); }
    void set_nzcv(Gp g) override { mem.set_nzcv(g); }
    Gp get_nzcv() override { return mem.get_nzcv(); }
    x64::Cond condition(unsigned c) override { ++conditions; return mem.condition(c); }
    Gp sign_mask(unsigned cond, unsigned, bool& inverted) const override {
        inverted = cond == 5;
        return sign;
    }
    bool vec_slot(unsigned i, x64::Mem& slot) override {
        if (probe != Probe::sign_select) return false;
        slot = x64::ptr(Gp::r15, v_disp(i));
        return true;
    }
    bool vec_fp_non_nan(unsigned i, unsigned, unsigned) override { return probe == Probe::numeric_clamp && i == 3; }
    bool host_flags_live() const override { return probe != Probe::pair && probe != Probe::numeric_clamp; }
    void mark_may_fault() override { mem.mark_may_fault(); }
    Gp call_helper(unsigned id, std::initializer_list<HelperArg> args, HelperEffects effects) override {
        return mem.call_helper(id, args, effects);
    }
    bool can_defer_cold() const override { return true; }
    void defer_cold(std::function<void()> fn) override { cold.push_back(std::move(fn)); }
    unsigned vec_scratch_avail() const override { return 16; }
    bool vec_fp_const(unsigned i, unsigned es, unsigned width, std::uint64_t& bits, unsigned) override {
        if (i != 1 && i != 2) return false;
        if (width == 128 && input.v[i][0] != input.v[i][1]) return false;
        if (width >= 64 && es == 32 && (input.v[i][0] >> 32) != static_cast<std::uint32_t>(input.v[i][0])) return false;
        bits = input.v[i][0] & (es == 64 ? ~0ULL : 0xffffffffu);
        return true;
    }
};

void check_deferred(const std::vector<std::uint32_t>& words, GuestContext ctx, const char* label,
                    bool no_vec_temps = false, Probe probe = Probe::normal) {
    const auto opt = with_fpsr(exact_opt());
    ctx.fpsr = 0x08000002u;   // QC in the context, sticky DZC in MXCSR
    GuestContext expected = ctx;
    for (auto w : words) {
        if (probe == Probe::reduction) {
            FX_REQUIRE(w == words.front() ? ref_pairwise_vector(w, expected) : ref_pairwise_scalar(w, expected));
            expected.pc += 4;
        } else if ((probe == Probe::clamp || probe == Probe::numeric_clamp) && (w & 0xff000000u) == 0x1e000000u) {
            FX_REQUIRE(ref_scalar_minmax(w, expected));
            expected.pc += 4;
        } else {
            FX_REQUIRE(testing::oracle_step(expected, w));
        }
    }
    constexpr std::uint32_t mrs = 0xd53b443cu;   // mrs x28, fpsr
    FX_REQUIRE(testing::oracle_step(expected, mrs));
    x64::Assembler a;
    DeferredFp emit(a, ctx);
    emit.probe = probe;
    a.sub(64, x64::Gp::rsp, 40);
    if (probe == Probe::sign_select) emit.sign = emit.mem.read_gpr(10);
    if (probe == Probe::fma132) {
        emit.factor = emit.mem.write_vec(1);
        a.movdqu(emit.factor, x64::ptr(x64::Gp::r15, v_disp(1)));
    }
    const bool flags = words.size() > 1 && emit.host_flags_live() && probe != Probe::select &&
                       probe != Probe::compare_select;
    if (flags) a.cmp(32, x64::Gp::rax, x64::Gp::rax);
    const auto start = a.size();
    FX_REQUIRE(fp_emit(emit, words) == words.size());   // the whole chain must fuse
    if (probe == Probe::cvtt_slot) {
        // VCVTTSS2SI / VCVTTSD2SI with a context operand, then CMP + JO.
        FX_REQUIRE(a.size() >= start + 5);
        FX_CHECK(a.data()[start] == 0xc4 && a.data()[start + 3] == 0x2c && a.data()[start + 4] < 0xc0);
        FX_CHECK_EQ(emit.cold.size(), 1u);
    }
    if (no_vec_temps) FX_CHECK_EQ(emit.temps, 0u);
    if (probe == Probe::reduction) FX_CHECK_EQ(emit.temps, 1u);
    if (probe == Probe::compare_select) {
        FX_CHECK_EQ(emit.conditions, 0u);
        FX_CHECK_EQ(emit.temps, 1u);
    }
    if (probe == Probe::select || probe == Probe::sign_select) {
        FX_CHECK_EQ(emit.conditions, probe == Probe::select ? 1u : 0u);
        FX_CHECK_EQ(emit.temps, (fpx::fp_knob_bits() & fpx::fp_select_mask) ? 2u : 1u);
    }
    if (probe == Probe::pair || probe == Probe::clamp) FX_CHECK_EQ(emit.cold.size(), 1u);
    if (probe == Probe::numeric_clamp) FX_CHECK(emit.cold.empty());
    if (probe == Probe::pair) {
        // Two VCMP*_EQ_UQ against RIP-relative zero, never against the
        // other input (which would divert all ordinary ties).
        unsigned zero_guards = 0;
        for (auto i = start; i + 6 < a.size(); ++i)
            if (a.data()[i] == 0xc2 && (a.data()[i + 1] & 0xc7) == 5 && a.data()[i + 6] == fpx::pred_eq_uq)
                ++zero_guards;
        FX_CHECK_EQ(zero_guards, 2u);
    }
    if (probe == Probe::fma132) {
        bool found = false;
        for (auto i = start; i + 4 < a.size(); ++i)
            if (a.data()[i] == 0xc4 && (a.data()[i + 1] & 31) == 2 && (a.data()[i + 3] & 0xf9) == 0x99 &&
                a.data()[i + 4] < 0xc0) found = true;
        FX_CHECK(found);
    }
    if (flags) {
        const auto result = emit.mem.write_gpr(27);
        a.mov_imm(result, 0);
        a.setcc(x64::Cond::e, result);
        expected.x[27] = 1;   // CMP's ZF survives the fast path and cold stub
    }
    emit.mem.end_instruction();
    emit.mem.begin_instruction(ctx.pc + words.size() * 4);
    FX_REQUIRE(fp_emit(emit.mem, std::span(&mrs, 1)) == 1);
    emit.mem.end_instruction();
    a.add(64, x64::Gp::rsp, 40);
    a.ret();
    for (auto& fn : emit.cold) fn();
    a.finalize();
    const auto mxcsr = fp_mxcsr_for_state(ctx.fpcr, ctx.fpsr);
    ctx.fpsr &= ~0x1fu;
    testing::Snippet(a.bytes()).run(ctx, mxcsr);
    ctx.pc += (words.size() + 1) * 4;
    // IDC is not mirrored by MXCSR.
    expected.x[28] &= ~0x80ULL;
    FX_CHECK(compare_fp(expected, ctx, opt, ctx.fpcr, label));
}

} // namespace

FX_TEST(fp_compare_select_preserves_flags_and_raw_operands) {
    if (!fp_host_features().avx) return;
    const KnobScope knobs(0);
    for (unsigned ft : {0u, 1u}) {
        const unsigned es = ft ? 64 : 32;
        const auto sign = 1ULL << (es - 1);
        const auto one = ft ? d2b(1) : f2b(1);
        const auto inf = ft ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto qnan = inf | (ft ? 1ULL << 51 : 1ULL << 22) | 3;
        for (const auto fpcr : fpcr_modes()) {
            auto c = testing::random_context(fpcr + es);
            c.fpcr = fpcr;
            for (const auto x : {0ULL, sign, 1ULL, sign | 1, one, sign | one, inf, qnan, inf | 7}) {
                set_lane(c, 1, es, 0, x);
                set_lane(c, 2, es, 0, sign);
                set_lane(c, 3, es, 0, sign | inf | 5);   // selected sNaN is never quieted
                set_lane(c, 4, es, 0, 1);                // nor is a selected subnormal flushed
                for (unsigned op : {0u, 16u}) {
                    check_deferred({enc::fcmp(ft, 1, 0, op | 8)}, c, "FCMP[E] zero", true);
                    for (unsigned cond = 0; cond < 14; ++cond) {
                        const auto cmp = enc::fcmp(ft, 1, 2, op);
                        for (auto sel : {enc::fcsel(ft, 3, 3, 4, cond), enc::fcsel(ft, 2, 1, 2, cond)})
                            check_deferred({cmp, sel}, c, "FCMP[E] and FCSEL", false, Probe::compare_select);
                        FX_REQUIRE(!testing::current_failures());
                    }
                }
            }
        }
    }
}

FX_TEST(fp_faddp_reduction_one_shuffle) {
    if (!fp_host_features().avx) return;
    const KnobScope knobs(0);
    for (const auto fpcr : fpcr_modes()) {
        auto c = testing::random_context(fpcr);
        c.fpcr = fpcr;
        for (unsigned rd : {1u, 2u}) {
            const std::vector<std::uint32_t> words{
                enc::v3(1, 1, 0, 0x1a, rd, 1, 1), enc::spair(1, 0, 0xd, rd, rd)};
            for (const auto x : specials(32)) {
                for (unsigned i = 0; i < 4; ++i) {
                    c.v[1][0] = 0x3f800000bf800000ull;
                    c.v[1][1] = 0x8000000000000000ull;
                    set_lane(c, 1, 32, i, x);
                    check_deferred(words, c, "FADDP reduction", false, Probe::reduction);
                    FX_REQUIRE(!testing::current_failures());
                }
            }
        }
    }
}

FX_TEST(fp_wave1_ucvtf_2d_rounding) {
    const KnobScope knobs(0);
    const auto opt = with_fpsr(exact_opt());
    std::vector<std::uint64_t> inputs{0, 1, ~0ULL, ~0ULL - 1023, ~0ULL - 1024};
    for (unsigned bit : {32u, 52u, 53u, 63u}) {
        const auto v = 1ULL << bit;
        for (auto x : {v - 1, v, v + 1}) inputs.push_back(x);
    }
    // Both significand parities and either side of every half-ULP boundary.
    for (unsigned bit = 53; bit <= 63; ++bit) {
        const auto half = 1ULL << (bit - 53);
        for (auto mid : {(1ULL << bit) + half, (1ULL << bit) + 3 * half})
            for (auto x : {mid - 1, mid, mid + 1}) inputs.push_back(x);
    }
    for (unsigned rd : {1u, 3u}) {
        const auto word = enc::v2(1, 1, 1, 0x1d, rd, 1);
        if (fp_host_features().avx) FX_CHECK_EQ(emitted_instructions(word, false), 6u);
        for (auto fpcr : fpcr_modes()) {
            GuestContext ctx = testing::random_context(fpcr);
            ctx.fpcr = fpcr;
            for (unsigned i = 0; i < inputs.size(); ++i) {
                ctx.v[1][i & 1] = inputs[i];
                ctx.v[1][1 - (i & 1)] = 1;   // exact partner cannot hide missing IXC
                FX_REQUIRE(check_word(word, ctx, opt, "UCVTF.2D"));
                if (i < 17)
                    FX_REQUIRE(check_word(enc::vshift(1, 1, 64, 0x1c, rd, 1), ctx, opt, "UCVTF.2D #64"));
            }
        }
    }
}

FX_TEST(fp_wave1_minmax_pair_guard_and_clamps) {
    if (!fp_host_features().avx) return;
    const KnobScope knobs(fpx::fp_pair_guard);
    for (unsigned ft : {0u, 1u}) {
        const unsigned es = ft ? 64 : 32;
        const auto sign = 1ULL << (es - 1);
        const auto one = ft ? d2b(1) : f2b(1);
        const auto inf = ft ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto qnan = inf | (ft ? 1ULL << 51 : 1ULL << 22) | 3;
        const auto snan = sign | inf | 7;
        const std::uint64_t values[] = {one, one + 1, sign | one, 0, sign, 1, sign | 1, inf, qnan, snan};
        for (auto fpcr : fpcr_modes()) {
            GuestContext ctx = testing::random_context(fpcr + es);
            ctx.fpcr = fpcr;
            for (auto a : values) {
                for (auto b : values) {
                    for (unsigned i = 0; i < 128 / es; ++i) {
                        set_lane(ctx, 4, es, i, a);
                        set_lane(ctx, 5, es, i, b);
                        set_lane(ctx, 6, es, i, b);
                        set_lane(ctx, 7, es, i, a);
                    }
                    for (auto op : {0x18u, 0x1eu})
                        check_deferred({enc::v3(1, 0, ft + 2, op, 5, 5, 4), enc::v3(1, 0, ft, op, 4, 7, 6)},
                                       ctx, "independent minmax", false, Probe::pair);
                    FX_REQUIRE(!testing::current_failures());
                }
                for (unsigned i = 0; i < 128 / es; ++i) {
                    set_lane(ctx, 1, es, i, sign | one);
                    set_lane(ctx, 2, es, i, one);
                    set_lane(ctx, 3, es, i, i ? sign | 1 : a);
                }
                check_deferred({enc::fp2(4, ft, 3, 1, 3), enc::fp2(5, ft, 4, 3, 2)},
                               ctx, "scalar clamp live intermediate", false, Probe::clamp);
                check_deferred({enc::fp2(5, ft, 3, 3, 2), enc::fp2(4, ft, 3, 1, 3)},
                               ctx, "scalar reverse clamp", false, Probe::clamp);
                check_deferred({enc::v3(1, 0, ft, 0x1e, 3, 3, 1), enc::v3(1, 0, ft + 2, 0x1e, 4, 2, 3)},
                               ctx, "vector clamp live intermediate", false, Probe::clamp);
                if (!is_nan(a, es)) {
                    check_deferred({enc::fp2(4, ft, 3, 3, 1), enc::fp2(5, ft, 3, 3, 2)},
                                   ctx, "scalar clamp no guard", true, Probe::numeric_clamp);
                    check_deferred({enc::v3(1, 0, ft + 2, 0x1e, 4, 3, 2), enc::v3(1, 0, ft, 0x1e, 3, 1, 4)},
                                   ctx, "vector reverse clamp no guard", true, Probe::numeric_clamp);
                }
                if (!ft) {
                    ctx.v[3][1] = 0x7f8000017f800001ULL;
                    ctx.v[1][0] = 0;
                    check_deferred({enc::v3(0, 0, 0, 0x1e, 3, 3, 1), enc::v3(0, 0, 2, 0x1e, 3, 2, 3)},
                                   ctx, "2S clamp inactive signaling NaNs", false, Probe::clamp);
                }
                FX_REQUIRE(!testing::current_failures());
            }
        }
    }
}

FX_TEST(fp_wave1_fcsel_shared_predicate) {
    if (!fp_host_features().avx) return;
    Rng rng(421);
    for (const int bits : {0, static_cast<int>(fpx::fp_select_mask)}) {
        const KnobScope knobs(bits);
        for (unsigned ft : {0u, 1u}) {
            for (unsigned nzcv = 0; nzcv < 16; ++nzcv) {
                auto ctx = testing::random_context(rng.next());
                ctx.nzcv = nzcv << 28;
                fill_vectors(ctx, rng, ft ? 64 : 32);
                const auto sign = 1ULL << (ft ? 63 : 31);
                ctx.x[10] = (rng.next() & ~sign) | ((nzcv & 8) ? sign : 0);
                for (unsigned cond : {4u, 5u, 12u}) {
                    const std::vector<std::uint32_t> words{
                        enc::fcsel(ft, 3, 3, 4, cond), enc::fcsel(ft, 5, 2, 5, cond),
                        enc::fcsel(ft, 6, 3, 5, cond), enc::fcsel(ft, 6, 6, 3, cond ^ 1),
                        enc::fcsel(ft, 7, 6, 1, cond), enc::fcsel(ft, 8, 7, 5, cond)};
                    check_deferred(words, ctx, "shared FCSEL", false, cond == 12 ? Probe::select : Probe::sign_select);
                    if (cond != 12)
                        check_deferred({words.front()}, ctx, "single sign FCSEL", false, Probe::sign_select);
                    FX_REQUIRE(!testing::current_failures());
                }
            }
        }
    }
}

FX_TEST(fp_wave1_fma132_memory_factor) {
    if (!fp_host_features().fma) return;
    const KnobScope knobs(0);
    for (unsigned ft : {0u, 1u}) {
        const auto one = ft ? d2b(1) : f2b(1);
        const auto inf = ft ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto nan = inf | (ft ? 1ULL << 51 : 1ULL << 22) | 123;
        for (auto fpcr : fpcr_modes()) {
            auto ctx = testing::random_context(fpcr);
            ctx.fpcr = fpcr;
            for (auto v : {0ULL, 1ULL, one, one + 1, inf - 1, inf, nan, inf | 42}) {
                set_lane(ctx, 1, ft ? 64 : 32, 0, one + 1);
                set_lane(ctx, 2, ft ? 64 : 32, 0, v);
                set_lane(ctx, 3, ft ? 64 : 32, 0, one);
                for (unsigned neg : {0u, 1u}) {
                    for (unsigned sub : {0u, 1u}) {
                        for (unsigned n : {1u, 2u})
                            check_deferred({enc::fp3(neg, sub, ft, 1, n, 3 - n, 3)}, ctx,
                                           "FMA132 memory factor", true, Probe::fma132);
                    }
                }
                FX_REQUIRE(!testing::current_failures());
            }
        }
    }
}

FX_TEST(fp_lowering_minmax_chain_constant_subnormals) {
    if (!fp_host_features().avx || !fpx::fp_on(fpx::fp_old_minmax) || fpx::fp_tiny_before_on()) return;
    for (unsigned ft : {0u, 1u}) {
        const unsigned es = ft ? 64 : 32;
        const auto sign = 1ULL << (es - 1);
        const auto inf = ft ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto quiet = ft ? 1ULL << 51 : 1ULL << 22;
        for (auto fpcr : fpcr_modes()) {
            GuestContext ctx = testing::random_context(fpcr + es);
            ctx.fpcr = fpcr;
            for (auto a : {0ULL, 1ULL, sign, sign | 1}) {
                for (auto b : {0ULL, 1ULL, sign, sign | 1}) {
                    for (unsigned i = 0; i < 128 / es; ++i) {
                        set_lane(ctx, 1, es, i, a);
                        set_lane(ctx, 2, es, i, b);
                        set_lane(ctx, 3, es, i, inf | ((a & 1) && !(i & 1) ? 0 : quiet) | 3);
                    }
                    for (unsigned op : {0x18u, 0x1eu}) {
                        // Keep both constant orders and both signed-zero results live.
                        check_deferred({enc::v3(1, 0, ft, op, 4, 1, 2), enc::v3(1, 0, ft, op, 5, 2, 1),
                                        enc::v3(1, 0, ft + 2, op, 6, 1, 2), enc::v3(1, 0, ft + 2, op, 7, 2, 1)},
                                       ctx, "minmax constant zero ties");
                        if (b == 0) {
                            check_deferred({enc::v3(1, 0, ft, op, 4, 1, 2), enc::v2(1, 1, ft + 2, 0x0f, 5, 1),
                                            enc::v3(1, 0, ft + 2, op, 6, 3, 1), enc::v3(1, 0, ft, op, 7, 1, 3)},
                                           ctx, "minmax FNEG and NaNs");
                        }
                    }
                }
            }
        }
    }
}

FX_TEST(fp_lowering_fcvtz_range_and_flags) {
    const auto opt = with_fpsr(exact_opt());
    for (unsigned ft : {0u, 1u}) {
        const unsigned es = ft ? 64 : 32;
        const auto sign = 1ULL << (es - 1);
        const auto inf = ft ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto bits = [ft](double x) { return ft ? d2b(x) : f2b(static_cast<float>(x)); };
        std::vector<std::uint64_t> inputs = {0, sign, 1, sign | 1, bits(-0.5), bits(-1.5), bits(1.5),
                                             inf - 1, inf, sign | inf, inf | 1, inf | (ft ? 1ULL << 51 : 1ULL << 22)};
        for (double x : {-1.0, -0x1p31, 0x1p31, 0x1p32, -0x1p63, 0x1p63, 0x1p64}) {
            inputs.push_back(bits(x) - 1);
            inputs.push_back(bits(x));
            inputs.push_back(bits(x) + 1);
        }
        for (auto fpcr : fpcr_modes()) {
            GuestContext mixed = testing::random_context(fpcr);
            mixed.fpcr = fpcr;
            set_lane(mixed, 1, es, 0, bits(-0.5));
            set_lane(mixed, 1, es, 1, bits(ft ? 0x1p63 : 0x1p31));
            if (!ft) {
                set_lane(mixed, 1, es, 2, bits(-1.0));
                set_lane(mixed, 1, es, 3, bits(0x1p32));
            }
            check_deferred({enc::v2(1, 1, ft + 2, 0x1b, 1, 1)}, mixed, "fcvtzu mixed lanes");
            for (auto v : inputs) {
                GuestContext ctx = testing::random_context(v + fpcr);
                ctx.fpcr = fpcr;
                // Other active lanes are exact, so they cannot hide a missing exception.
                ctx.v[1][0] = v;
                ctx.v[1][1] = 0;
                for (unsigned sf : {0u, 1u}) {
                    const auto uns = enc::fpint(sf, ft, 3, 1, 0, 1);
                    const auto sig = enc::fpint(sf, ft, 3, 0, 0, 1);
                    FX_REQUIRE(check_word(uns, ctx, opt, "fcvtzu GPR"));
                    FX_REQUIRE(check_word(sig, ctx, opt, "fcvtzs GPR"));
                    check_deferred({uns}, ctx, "fcvtzu GPR deferred");
                    check_deferred({sig}, ctx, "fcvtzs GPR deferred", true);
                    if (fp_features().avx && fpx::fp_on(fpx::fp_no_slot))
                        check_deferred({sig}, ctx, "fcvtzs context slot", false, Probe::cvtt_slot);
                }
                const auto packed = enc::v2(1, 1, ft + 2, 0x1b, 1, 1);
                check_deferred({packed}, ctx, "fcvtzu packed deferred");
                FX_REQUIRE(check_word(packed, ctx, opt, "fcvtzu packed"));
                FX_REQUIRE(check_word(enc::s2(1, ft + 2, 0x1b, 1, 1), ctx, opt, "fcvtzu SIMD scalar"));
                if (!ft) {
                    ctx.v[1][1] = 0x7f8000017f800001ULL;
                    FX_REQUIRE(check_word(enc::v2(0, 1, 2, 0x1b, 1, 1), ctx, opt, "fcvtzu 2s"));
                    ctx.v[1][1] = 0;
                }
                FeatureScope scope(sse_only());
                FX_REQUIRE(check_word(packed, ctx, opt, "fcvtzu packed SSE"));
                FX_REQUIRE(check_word(enc::fpint(1, ft, 3, 1, 0, 1), ctx, opt, "fcvtzu X SSE"));
            }
        }
    }
}

FX_TEST(fp_lowering_fmov_immediates_all_values) {
    std::vector<GuestContext> ctxs;
    Rng rng(21);
    for (unsigned i = 0; i < 3; ++i) {
        GuestContext c = testing::random_context(rng.next());
        fill_vectors(c, rng, 32);
        c.fpcr = fpcr_modes()[rng.below(8)];
        ctxs.push_back(c);
    }
    for_both_lowerings([&](const char* which) {
        unsigned n = 0;
        for (unsigned imm = 0; imm < 256; ++imm) {
            for (unsigned ft : {0u, 1u}) n += check_batch(enc::fmov_imm(ft, 5, imm), ctxs, exact_opt(), "fmov scalar imm");
            for (unsigned q : {0u, 1u}) n += check_batch(enc::vfmov(q, 0, 0, imm, 6), ctxs, exact_opt(), "fmov 2s/4s imm");
            n += check_batch(enc::vfmov(1, 1, 0, imm, 7), ctxs, exact_opt(), "fmov 2d imm");
        }
        std::printf("    %s: %u contexts\n", which, n);
        FX_CHECK_EQ(n, 256u * 5u * static_cast<unsigned>(ctxs.size()));
    });
}

FX_TEST(fp_lowering_integer_to_float_edges) {
    const auto ctxs = integer_contexts();
    const CheckOptions opt = with_fpsr(fp_opt(32));
    for_both_lowerings([&](const char* which) {
        unsigned n = 0;
        for (unsigned u : {0u, 1u}) {
            for (unsigned q : {0u, 1u})
                for (const auto [rd, rn] : {std::pair{3u, 1u}, std::pair{1u, 1u}})
                    n += check_batch(enc::v2(q, u, 0, 0x1d, rd, rn), ctxs, opt, u ? "ucvtf 2s/4s" : "scvtf 2s/4s");
            for (const auto [rd, rn] : {std::pair{3u, 1u}, std::pair{1u, 1u}})
                n += check_batch(enc::s2(u, 0, 0x1d, rd, rn), ctxs, opt, u ? "ucvtf s,s" : "scvtf s,s");
        }
        std::printf("    %s: %u contexts\n", which, n);
        FX_CHECK_EQ(n, 12u * static_cast<unsigned>(ctxs.size()));
    });
}

FX_TEST(fp_scvtf_scaled_lanes_and_flags) {
    // The high pair is deliberately inexact. It must not raise IXC when
    // converting just the two exact low lanes, including in-place SCVTF.
    auto states = integer_contexts();
    for (const auto fpcr : fpcr_modes()) {
        auto c = testing::random_context(fpcr);
        c.fpcr = fpcr;
        c.fpsr = 0;
        c.v[1][0] = 0x8000000000000001ull;
        c.v[1][1] = 0x7fffffff01000001ull;
        states.push_back(c);
    }
    for_both_lowerings([&](const char*) {
        for (const unsigned rd : {0u, 1u}) {
            for (const unsigned q : {0u, 1u})
                for (const unsigned fbits : {1u, 15u, 32u}) {
                    const auto word = enc::vshift(q, 0, 64 - fbits, 0x1c, rd, 1);
                    FX_CHECK_EQ(check_batch(word, states, with_fpsr(fp_opt(32)), "scaled SCVTF S"), states.size());
                }
            const auto word = enc::v2(1, 0, 1, 0x1d, rd, 1);
            FX_CHECK_EQ(check_batch(word, states, with_fpsr(fp_opt(64)), "SCVTF D high lane"), states.size());
        }
    });
}

FX_TEST(fp_reciprocal_step_accumulator_aliases) {
    for (const unsigned es : {32u, 64u}) {
        const auto one = es == 32 ? 0x3f800000ull : 0x3ff0000000000000ull;
        const auto inf = es == 32 ? 0x7f800000ull : 0x7ff0000000000000ull;
        const auto sign = 1ull << (es - 1);
        std::vector<GuestContext> states;
        for (const auto fpcr : fpcr_modes())
            for (const auto a : {0ull, sign, one, one + 1, one | sign, inf})
                for (const auto b : {0ull, sign, one + 3, one | sign}) {
                    auto c = testing::random_context(a ^ b);
                    c.fpcr = fpcr;
                    c.fpsr = 0;
                    for (unsigned lane = 0; lane < 128 / es; ++lane) {
                        set_lane(c, 1, es, lane, lane & 1 ? b : a);
                        set_lane(c, 2, es, lane, lane & 1 ? a : b);
                    }
                    states.push_back(c);
                }
        for (unsigned rd : {0u, 1u, 2u})
            for (unsigned op : {0u, 2u}) {
                const auto word = enc::v3(1, 0, op + (es == 64), 0x1f, rd, 1, 2);
                FX_CHECK_EQ(check_batch(word, states, with_fpsr(fp_opt(es)), "reciprocal step alias"), states.size());
            }
    }
}

FX_TEST(fp_lowering_float_to_int_2s_specials) {
    // FCVT[NMPZA][SU] .2S, sources sometimes known zero above bit 64.
    struct Op { unsigned u, a, opc; };
    static const Op ops[] = {{0, 0, 0x1a}, {0, 0, 0x1b}, {0, 1, 0x1a}, {0, 1, 0x1b}, {0, 0, 0x1c},
                             {1, 0, 0x1a}, {1, 0, 0x1b}, {1, 1, 0x1a}, {1, 1, 0x1b}, {1, 0, 0x1c}};
    const auto ctxs = special_pairs(32, true);
    for_both_lowerings([&](const char* which) {
        unsigned n = 0;
        for (const auto& o : ops)
            for (const auto [rd, rn] : {std::pair{3u, 1u}, std::pair{1u, 1u}})
                n += check_batch(enc::v2(0, o.u, o.a << 1, o.opc, rd, rn), ctxs, exact_opt(), "fcvt* 2s");
        std::printf("    %s: %u contexts\n", which, n);
        FX_CHECK_EQ(n, 20u * static_cast<unsigned>(ctxs.size()));
    });
}

FX_TEST(fp_lowering_masks_special_pairs) {
    for_both_lowerings([&](const char* which) {
        for (unsigned es : {32u, 64u}) {
            const unsigned ft = es == 64 ? 1 : 0, sz = es == 64 ? 1 : 0;
            const auto ctxs = special_pairs(es, true);
            unsigned n = 0;
            for (const auto& [rd, rn, rm] : {std::tuple{3u, 1u, 2u}, std::tuple{1u, 1u, 2u}, std::tuple{2u, 1u, 2u}}) {
                n += check_batch(enc::fp2(8, ft, rd, rn, rm), ctxs, fp_opt(es), "fnmul");
                n += check_batch(enc::s3(1, 2 | sz, 0x1a, rd, rn, rm), ctxs, fp_opt(es), "fabd scalar");
                for (unsigned q : {0u, 1u}) {
                    if (es == 64 && !q) continue;
                    n += check_batch(enc::v3(q, 1, 2 | sz, 0x1a, rd, rn, rm), ctxs, fp_opt(es), "fabd vector");
                    for (unsigned a : {0u, 1u})
                        n += check_batch(enc::v3(q, 1, (a << 1) | sz, 0x1d, rd, rn, rm), ctxs, with_fpsr(exact_opt()),
                                         a ? "facgt vector" : "facge vector");
                }
                for (unsigned a : {0u, 1u})
                    n += check_batch(enc::s3(1, (a << 1) | sz, 0x1d, rd, rn, rm), ctxs, with_fpsr(exact_opt()),
                                     a ? "facgt scalar" : "facge scalar");
            }
            std::printf("    %s %s: %u contexts\n", which, es == 32 ? "S" : "D", n);
            FX_CHECK(n > 0);
        }
    });
}

namespace {

bool has_legacy_movups(const std::vector<std::uint8_t>& code, std::size_t from) {
    for (std::size_t i = from; i + 2 < code.size(); ++i) {
        if (code[i] == 0x0f && (code[i + 1] == 0x10 || code[i + 1] == 0x11)) {
            const bool vex2 = i >= 2 && code[i - 2] == 0xc5;
            const bool vex3 = i >= 3 && code[i - 3] == 0xc4;
            if (!vex2 && !vex3) return true;
        }
    }
    return false;
}

struct Wave3DeferredFp final : EmitContext {
    using Gp = x64::Gp;
    using Xmm = x64::Xmm;
    testing::MemoryEmitContext mem;
    const GuestContext& input;
    std::vector<std::function<void()>> cold;
    bool flags_live{};
    bool quiet_inputs{};
    bool sz_dead{};
    std::uint32_t const_mask{};

    Wave3DeferredFp(x64::Assembler& a, const GuestContext& c) : mem(a, c.pc), input(c) {}
    x64::Assembler& as() override { return mem.as(); }
    std::uint64_t pc() const override { return mem.pc(); }
    Gp read_gpr(unsigned i, bool sp) override { return mem.read_gpr(i, sp); }
    Gp write_gpr(unsigned i, bool sp) override { return mem.write_gpr(i, sp); }
    Gp copy_gpr(unsigned i, bool sp) override { return mem.copy_gpr(i, sp); }
    Gp temp_gpr() override { return mem.temp_gpr(); }
    Gp temp_gpr_prefer(Gp preferred) override { return preferred == Gp::rcx ? preferred : Gp::none; }
    Xmm read_vec(unsigned i) override { return mem.read_vec(i); }
    Xmm write_vec(unsigned i) override { return mem.write_vec(i); }
    Xmm temp_vec() override { return mem.temp_vec(); }
    void clobber_host_flags() override { mem.clobber_host_flags(); }
    void set_flags(FlagsProducer p) override { mem.set_flags(p); }
    void set_nzcv(Gp g) override { mem.set_nzcv(g); }
    Gp get_nzcv() override { return mem.get_nzcv(); }
    x64::Cond condition(unsigned c) override { return mem.condition(c); }
    void mark_may_fault() override { mem.mark_may_fault(); }
    Gp call_helper(unsigned id, std::initializer_list<HelperArg> args, HelperEffects effects) override {
        return mem.call_helper(id, args, effects);
    }
    bool host_flags_live() const override { return flags_live; }
    bool vec_fp_quiet(unsigned, unsigned) override { return quiet_inputs; }
    bool vec_sz_dead_after(unsigned, unsigned, unsigned) const override { return sz_dead; }
    bool can_defer_cold() const override { return true; }
    void defer_cold(std::function<void()> fn) override { cold.push_back(std::move(fn)); }
    unsigned vec_scratch_avail() const override { return 16; }
    bool vec_fp_const(unsigned i, unsigned es, unsigned width, std::uint64_t& bits, unsigned) override {
        if (!((const_mask >> i) & 1u)) return false;
        if (width == 128 && input.v[i][0] != input.v[i][1]) return false;
        if (width >= 64 && es == 32 && (input.v[i][0] >> 32) != static_cast<std::uint32_t>(input.v[i][0])) return false;
        bits = input.v[i][0] & (es == 64 ? ~0ULL : 0xffffffffu);
        return true;
    }
};

void check_wave3_deferred(const std::vector<std::uint32_t>& words, GuestContext ctx, bool flags_live,
                          bool quiet_inputs, bool sz_dead, std::uint32_t const_mask, const char* label,
                          bool check_no_zero_guard = false, unsigned expected_pair_guards = 0) {
    const auto opt = with_fpsr(exact_opt());
    ctx.fpsr = 0x08000002u;
    GuestContext expected = ctx;
    for (const auto w : words) {
        if ((w & 0xff000000u) == 0x1e000000u) {
            FX_REQUIRE(ref_scalar_minmax(w, expected));
            expected.pc += 4;
        } else {
            FX_REQUIRE(testing::oracle_step(expected, w));
        }
    }
    constexpr std::uint32_t mrs = 0xd53b443cu;   // mrs x28, fpsr
    FX_REQUIRE(testing::oracle_step(expected, mrs));
    x64::Assembler a;
    Wave3DeferredFp emit(a, ctx);
    emit.flags_live = flags_live;
    emit.quiet_inputs = quiet_inputs;
    emit.sz_dead = sz_dead;
    emit.const_mask = const_mask;
    a.sub(64, x64::Gp::rsp, 40);
    if (flags_live) a.cmp(32, x64::Gp::rax, x64::Gp::rax);
    const auto start = a.size();
    FX_REQUIRE(fp_emit(emit, words) == words.size());
    const auto hot_end = a.size();
    if (flags_live) {
        const auto res = emit.mem.write_gpr(27);
        a.mov_imm(res, 0);
        a.setcc(x64::Cond::e, res);
        expected.x[27] = 1;
    }
    emit.mem.end_instruction();
    emit.mem.begin_instruction(ctx.pc + words.size() * 4);
    FX_REQUIRE(fp_emit(emit.mem, std::span(&mrs, 1)) == 1);
    emit.mem.end_instruction();
    a.add(64, x64::Gp::rsp, 40);
    a.ret();
    const auto cold_start = a.size();
    for (auto& fn : emit.cold) fn();
    a.finalize();
    FX_CHECK(!has_legacy_movups(a.bytes(), cold_start));
    if (check_no_zero_guard) {
        unsigned zero_guards = 0;
        for (auto i = start; i + 6 < hot_end; ++i)
            if (a.data()[i] == 0xc2 && (a.data()[i + 1] & 0xc7) == 5 && a.data()[i + 6] == fpx::pred_eq_uq)
                ++zero_guards;
        FX_CHECK_EQ(zero_guards, 0u);
    }
    if (expected_pair_guards) {
        unsigned pair_guards = 0;
        for (auto i = start; i + 2 < hot_end; ++i)
            if (a.data()[i] == 0xc2 && (a.data()[i + 1] & 0xc0) == 0xc0 && a.data()[i + 2] == fpx::pred_eq_uq)
                ++pair_guards;
        FX_CHECK_EQ(pair_guards, expected_pair_guards);
    }
    const auto mxcsr = fp_mxcsr_for_state(ctx.fpcr, ctx.fpsr);
    ctx.fpsr &= ~0x1fu;
    testing::Snippet(a.bytes()).run(ctx, mxcsr);
    ctx.pc += (words.size() + 1) * 4;
    expected.x[28] &= ~0x80ULL;
    if (sz_dead) {
        // When sign-of-zero is declared unobservable, normalize -0.0 -> +0.0 in
        // both expected and actual vector outputs while keeping all other bits exact.
        const unsigned es = ((words[0] >> 22) & 1u) ? 64u : 32u;
        const std::uint64_t sign = 1ULL << (es - 1);
        for (unsigned r = 0; r < 32; ++r) {
            for (unsigned i = 0; i < 128 / es; ++i) {
                const unsigned per = 64 / es;
                const unsigned shift = (i % per) * es;
                const std::uint64_t mask = es == 64 ? ~0ULL : 0xffffffffULL;
                const std::uint64_t ev = (expected.v[r][i / per] >> shift) & mask;
                const std::uint64_t av = (ctx.v[r][i / per] >> shift) & mask;
                if ((ev & ~sign) == 0 && (av & ~sign) == 0) {
                    set_lane(expected, r, es, i, 0);
                    set_lane(ctx, r, es, i, 0);
                }
            }
        }
    }
    FX_CHECK(compare_fp(expected, ctx, opt, ctx.fpcr, label));
}

} // namespace

FX_TEST(fp_minmax_independent_pairs_and_arithmetic) {
    if (!fp_host_features().avx) return;
    const KnobScope knobs(0);
    for (const unsigned ft : {0u, 1u}) {
        const unsigned es = ft ? 64 : 32;
        const auto sign = 1ULL << (es - 1);
        const auto one = ft ? d2b(1) : f2b(1);
        const auto inf = ft ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto qnan = inf | (ft ? 1ULL << 51 : 1ULL << 22) | 3;
        for (const auto fpcr : fpcr_modes()) {
            auto c = testing::random_context(fpcr + es);
            c.fpcr = fpcr;
            for (const auto x : {0ULL, sign, 1ULL, sign | 1, one, inf, qnan, inf | 7}) {
                for (unsigned lane = 0; lane < 128 / es; ++lane) {
                    // Opposite zeros in the suffix even when each input pair
                    // is strictly ordered. V5/V6 can tie, including under DAZ.
                    const std::uint64_t values[] = {0, sign | one, sign, sign | one, x, sign, one, one + 1};
                    for (unsigned r = 0; r < 8; ++r) set_lane(c, r + 1, es, lane, values[r]);
                }
                for (unsigned op : {0x18u, 0x1eu}) {
                    // The two-op guard must allow finite nonzero ties and
                    // repair opposite zeros (including FZ) or NaNs exactly.
                    // Repeat with live flags to exercise the JRCXZ path.
                    const std::vector<std::uint32_t> independent{
                        enc::v3(1, 0, ft + 2, op, 5, 5, 6), enc::v3(1, 0, ft, op, 4, 7, 8)};
                    auto tied = c;
                    set_lane(tied, 8, es, 0, one);
                    check_deferred(independent, tied, "two disjoint pairs", false, Probe::pair);
                    check_wave3_deferred(independent, tied, true, false, false, 0, "disjoint pairs live NZCV");
                    const std::vector<std::uint32_t> pairs{
                        enc::v3(1, 0, ft, op, 1, 1, 2), enc::v3(1, 0, ft, op, 3, 3, 4),
                        enc::v3(1, 0, ft + 2, op, 5, 5, 6), enc::v3(1, 0, ft + 2, op, 7, 7, 8),
                        enc::v3(1, 0, ft, op, 1, 1, 3), enc::v3(1, 0, ft + 2, op, 7, 5, 7)};
                    check_wave3_deferred(pairs, c, false, false, false, 0, "disjoint minmax prefix", true, 4);
                    for (unsigned sub : {0u, 2u}) {
                        const std::vector<std::uint32_t> mixed{
                            enc::v3(1, 0, ft, op, 9, 1, 5), enc::v3(1, 0, ft + 2, op, 10, 1, 5),
                            enc::v3(1, 0, ft + sub, 0x1a, 11, 5, 7),
                            enc::v3(1, 0, ft, op, 9, 9, 3), enc::v3(1, 0, ft + 2, op, 3, 10, 3)};
                        for (bool live : {false, true})
                            check_wave3_deferred(mixed, c, live, false, false, 0, "arithmetic between minmax pairs");
                    }
                    FX_REQUIRE(!testing::current_failures());
                }
            }
            // A sum/difference can produce a NaN even from ordered inputs.
            // Do not share the initial guard with a min/max that reads it.
            for (unsigned sub : {0u, 2u}) {
                const std::uint32_t dependent[]{
                    enc::v3(1, 0, ft, 0x1e, 9, 1, 2), enc::v3(1, 0, ft + 2, 0x1e, 10, 3, 4),
                    enc::v3(1, 0, ft + sub, 0x1a, 11, 5, 7), enc::v3(1, 0, ft, 0x1e, 9, 9, 11)};
                x64::Assembler a;
                Wave3DeferredFp emit(a, c);
                FX_CHECK_EQ(fp_emit(emit, dependent), 2u);
            }
        }
    }
}

FX_TEST(fp_wave3_minmax_zero_spill_cold_and_vex) {
    if (!fp_host_features().avx) return;
    const KnobScope knobs(0);
    for (const unsigned ft : {0u, 1u}) {
        const unsigned es = ft ? 64u : 32u;
        const auto sign = 1ULL << (es - 1);
        const auto one = ft ? d2b(1) : f2b(1);
        const auto two = ft ? d2b(2) : f2b(2);
        const auto inf = ft ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto qnan = inf | (ft ? 1ULL << 51 : 1ULL << 22) | 5u;
        const auto snan = sign | inf | 9u;
        const std::uint64_t vals[] = {0, sign, 1, sign | 1, one, sign | one, inf, qnan, snan};
        for (const auto fpcr : {0u, 1u << 24, 3u << 22}) {
            GuestContext base = testing::random_context(fpcr + es + 77);
            base.fpcr = fpcr;
            for (const auto a : vals) {
                for (const auto b : vals) {
                    auto ctx = base;
                    for (unsigned i = 0; i < 128 / es; ++i) {
                        set_lane(ctx, 1, es, i, a);
                        set_lane(ctx, 2, es, i, b);
                        set_lane(ctx, 3, es, i, i == 0 ? a : two);
                        set_lane(ctx, 4, es, i, b);
                    }
                    const bool quiet = !is_snan(a, es) && !is_snan(b, es);
                    for (const bool flags_live : {false, true}) {
                        // Single deferred scalar and vector FMAX/FMIN/FMAXNM/FMINNM (distinct & aliased).
                        for (const unsigned op : {4u, 5u, 6u, 7u}) {
                            check_wave3_deferred({enc::fp2(op, ft, 3, 1, 2)}, ctx, flags_live, quiet, false, 0,
                                                 "w3 deferred scalar");
                            check_wave3_deferred({enc::fp2(op, ft, 1, 1, 2)}, ctx, flags_live, quiet, false, 0,
                                                 "w3 deferred scalar alias");
                        }
                        for (const unsigned op : {0x18u, 0x1eu}) {
                            for (const unsigned hi : {0u, 2u}) {
                                check_wave3_deferred({enc::v3(1, 0, ft + hi, op, 3, 1, 2)}, ctx, flags_live, quiet,
                                                     false, 0, "w3 deferred vec");
                                check_wave3_deferred({enc::v3(1, 0, ft + hi, op, 1, 1, 2)}, ctx, flags_live, quiet,
                                                     true, 0, "w3 deferred vec alias sz_dead");
                            }
                        }
                    }
                    // Constant-operand deferred single (V1 constant, V2 dynamic).
                    if (!is_nan(a, es) && (a == 0 || a == sign || a == one)) {
                        check_wave3_deferred({enc::fp2(6, ft, 3, 2, 1)}, ctx, false, false, false, 1u << 1,
                                             "w3 const scalar fmaxnm");
                        check_wave3_deferred({enc::v3(1, 0, ft + 2, 0x18, 3, 2, 1)}, ctx, false, false, false, 1u << 1,
                                             "w3 const vec fminnm");
                        check_wave3_deferred({enc::v3(1, 0, ft, 0x1e, 2, 2, 1)}, ctx, false, false, false, 1u << 1,
                                             "w3 const vec fmax alias");
                    }
                    FX_REQUIRE(!testing::current_failures());
                }
            }
            // Embree BVH4-style 4-op FMINNM/FMAXNM slab chain: no zero_guard, VEX cold stub, exact on +-0/qNaN/sNaN.
            const std::uint64_t chain_vals[] = {0, sign, one, sign | one, qnan, snan};
            for (const auto a : chain_vals) {
                for (const auto b : chain_vals) {
                    auto ctx = base;
                    for (unsigned i = 0; i < 128 / es; ++i) {
                        set_lane(ctx, 4, es, i, a);
                        set_lane(ctx, 5, es, i, b);
                        set_lane(ctx, 6, es, i, i & 1 ? sign : one);
                        set_lane(ctx, 7, es, i, i & 1 ? 0 : two);
                    }
                    const std::vector<std::uint32_t> chain = {
                        enc::v3(1, 0, ft + 2, 0x18, 3, 4, 5),   // FMINNM v3, v4, v5
                        enc::v3(1, 0, ft,     0x18, 8, 4, 5),   // FMAXNM v8, v4, v5
                        enc::v3(1, 0, ft + 2, 0x18, 3, 3, 6),   // FMINNM v3, v3, v6
                        enc::v3(1, 0, ft,     0x18, 8, 8, 7),   // FMAXNM v8, v8, v7
                    };
                    check_wave3_deferred(chain, ctx, false, false, false, 0, "w3 embree chain flags_dead", true);
                    check_wave3_deferred(chain, ctx, true, false, false, 0, "w3 embree chain flags_live", true);
                    FX_REQUIRE(!testing::current_failures());
                }
            }
        }
    }
}
