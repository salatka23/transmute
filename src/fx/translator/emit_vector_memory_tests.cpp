// Differential tests: SIMD&FP loads and stores against host memory, every
// addressing and writeback form, SP base, structures and lanes (owner: neon).
#include "fx/translator/emit_neon_internal.hpp"
#include "fx/translator/emit_neon_test_util.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace transmute::fx;
using namespace transmute::fx::neon_test;

namespace {

constexpr std::size_t kBufferSize = 256 * 1024;
constexpr std::size_t kBaseOffset = 96 * 1024;

Buffer& buffer() {
    static Buffer b(kBufferSize);
    return b;
}

void fill_buffer(std::uint64_t seed) {
    std::uint64_t state = seed;
    auto* p = reinterpret_cast<std::uint64_t*>(buffer().data());
    for (std::size_t i = 0; i < kBufferSize / 8; ++i) p[i] = rnd(state);
}

MemoryRange whole() { return {buffer().data(), kBufferSize}; }

void report_declined(const char* label, std::uint32_t word, Outcome outcome) {
    char text[112];
    std::snprintf(text, sizeof(text), "%s 0x%08x: valid encoding declined (oracle %s)", label, word,
                  outcome == Outcome::declined ? "implements it" : "declines too");
    testing::report_failure(__FILE__, __LINE__, text);
}

// Context whose Xn (or SP for 31) points into the buffer.
GuestContext memory_context(std::uint64_t seed, unsigned rn, std::int64_t bias = 0) {
    auto ctx = special_context(seed, static_cast<unsigned>(seed % 4));
    ctx.x[rn] = buffer().address() + kBaseOffset + static_cast<std::uint64_t>(bias);
    return ctx;
}

bool run_one(std::uint32_t word, const GuestContext& ctx, const char* label, bool expect_valid = true) {
    const auto outcome = check(emit_vector_memory, ctx, word, label, whole());
    if (outcome == Outcome::declined || outcome == Outcome::both_declined) {
        if (expect_valid) report_declined(label, word, outcome);
        return false;
    }
    return outcome == Outcome::ok;
}

// (size, opc) pairs of the single-register forms: B H S D Q, load and store.
struct Access { unsigned size, opc, bytes; };
constexpr Access kAccesses[] = {
    {0, 0, 1}, {0, 1, 1}, {1, 0, 2}, {1, 1, 2}, {2, 0, 4}, {2, 1, 4}, {3, 0, 8}, {3, 1, 8}, {0, 2, 16}, {0, 3, 16},
};

} // namespace

FX_TEST(vector_ldr_str_unsigned_offset) {
    fill_buffer(1);
    std::uint64_t state = 42;
    for (const auto acc : kAccesses)
        for (unsigned s = 0; s < 24; ++s) {
            const unsigned rt = static_cast<unsigned>(rnd(state) % 32);
            const unsigned rn = s % 4 == 0 ? 31 : static_cast<unsigned>(rnd(state) % 31);
            const unsigned imm12 = s % 5 == 0 ? 4095 : static_cast<unsigned>(rnd(state) % 512);
            const std::uint32_t word = (acc.size << 30) | 0x3d000000u | (acc.opc << 22) | (imm12 << 10) | (rn << 5) | rt;
            if (!run_one(word, memory_context(rnd(state), rn), "ldr_str_uimm")) break;
        }
    print_stats("after ldr_str_uimm");
}

FX_TEST(vector_ldr_str_unscaled_pre_post) {
    fill_buffer(2);
    std::uint64_t state = 43;
    for (const auto acc : kAccesses)
        for (const unsigned mode : {0u, 1u, 3u})
            for (unsigned s = 0; s < 16; ++s) {
                const unsigned rt = static_cast<unsigned>(rnd(state) % 32);
                const unsigned rn = s % 4 == 0 ? 31 : static_cast<unsigned>(rnd(state) % 31);
                const unsigned imm9 = static_cast<unsigned>(rnd(state) % 512);
                const std::uint32_t word = (acc.size << 30) | 0x3c000000u | (acc.opc << 22) | (imm9 << 12) |
                                           (mode << 10) | (rn << 5) | rt;
                if (!run_one(word, memory_context(rnd(state), rn), "ldr_str_imm9")) break;
            }
    print_stats("after ldr_str_imm9");
}

FX_TEST(vector_ldr_str_s_preserve_bits_and_clear_upper_lanes) {
    fill_buffer(18);
    auto ctx = memory_context(420, 1);
    ctx.v[0][0] = ctx.v[0][1] = ~0ull;
    const std::uint32_t words[]{0xbd400420u, 0xbd000820u};   // LDR S0,[X1,#4], STR S0,[X1,#8]
    for (const auto bits : {0x80000000u, 0x7f800123u, 0xffc00321u, 1u}) {
        std::memcpy(buffer().data() + kBaseOffset + 4, &bits, sizeof(bits));
        FX_REQUIRE(check_sequence(emit_vector_memory, ctx, words, "scalar S load/store", whole()));
    }
}

FX_TEST(vector_ldr_str_register_offset) {
    fill_buffer(3);
    std::uint64_t state = 44;
    for (const auto acc : kAccesses)
        for (const unsigned option : {2u, 3u, 6u, 7u})
            for (unsigned sbit = 0; sbit < 2; ++sbit)
                for (unsigned s = 0; s < 8; ++s) {
                    const unsigned rt = static_cast<unsigned>(rnd(state) % 32);
                    const unsigned rn = s % 4 == 0 ? 31 : static_cast<unsigned>(rnd(state) % 31);
                    unsigned rm = static_cast<unsigned>(rnd(state) % 31);
                    if (rm == rn) rm = (rm + 1) % 31;
                    const std::uint32_t word = (acc.size << 30) | 0x3c200800u | (acc.opc << 22) | (rm << 16) |
                                               (option << 13) | (sbit << 12) | (rn << 5) | rt;
                    auto ctx = memory_context(rnd(state), rn);
                    const auto index = static_cast<std::int64_t>(rnd(state) % 2001) - 1000;
                    const auto junk_high = rnd(state) << 32;
                    switch (option) {
                    case 2: ctx.x[rm] = junk_high | static_cast<std::uint32_t>(index < 0 ? -index : index); break;
                    case 6: ctx.x[rm] = junk_high | static_cast<std::uint32_t>(index); break;
                    default: ctx.x[rm] = static_cast<std::uint64_t>(index); break;
                    }
                    if (!run_one(word, ctx, "ldr_str_reg")) break;
                }
    print_stats("after ldr_str_reg");
}

FX_TEST(vector_ldr_literal) {
    fill_buffer(4);
    std::uint64_t state = 45;
    for (unsigned opc = 0; opc < 3; ++opc)
        for (unsigned s = 0; s < 16; ++s) {
            const unsigned rt = static_cast<unsigned>(rnd(state) % 32);
            const auto imm19 = static_cast<std::uint32_t>(static_cast<std::int32_t>(rnd(state) % 4001) - 2000) & 0x7ffff;
            const std::uint32_t word = (opc << 30) | 0x1c000000u | (imm19 << 5) | rt;
            auto ctx = memory_context(rnd(state), 0);
            ctx.pc = buffer().address() + kBaseOffset;
            if (!run_one(word, ctx, "ldr_literal")) break;
        }
    print_stats("after ldr_literal");
}

FX_TEST(vector_ldp_stp) {
    fill_buffer(5);
    std::uint64_t state = 46;
    for (unsigned opc = 0; opc < 3; ++opc)
        for (unsigned mode = 0; mode < 4; ++mode)
            for (unsigned l = 0; l < 2; ++l)
                for (unsigned s = 0; s < 16; ++s) {
                    const unsigned rt = static_cast<unsigned>(rnd(state) % 32);
                    unsigned rt2 = static_cast<unsigned>(rnd(state) % 32);
                    if (l && rt2 == rt) rt2 = (rt + 1) % 32;   // LDP Rt == Rt2 is UNPREDICTABLE
                    const unsigned rn = s % 4 == 0 ? 31 : static_cast<unsigned>(rnd(state) % 31);
                    const unsigned imm7 = static_cast<unsigned>(rnd(state) % 128);
                    const std::uint32_t word = (opc << 30) | 0x2c000000u | (mode << 23) | (l << 22) | (imm7 << 15) |
                                               (rt2 << 10) | (rn << 5) | rt;
                    if (!run_one(word, memory_context(rnd(state), rn), "ldp_stp")) break;
                }
    print_stats("after ldp_stp");
}

FX_TEST(vector_ld_st_multiple) {
    fill_buffer(6);
    // Both structure lowerings (TRANSMUTE_FX_NEON=oldstruct: every chunk in a temp).
    struct RestoreKnobs { ~RestoreKnobs() { neon::neon_set_knobs_for_testing(-1); } } restore;
    for (const int knobs : {0, static_cast<int>(neon::neon_old_struct)}) {
    neon::neon_set_knobs_for_testing(knobs);
    std::uint64_t state = 47;
    for (const unsigned opcode : {0x0u, 0x2u, 0x4u, 0x6u, 0x7u, 0x8u, 0xau})
        for (unsigned l = 0; l < 2; ++l)
            for (unsigned size = 0; size < 4; ++size)
                for (unsigned q = 0; q < 2; ++q)
                    for (unsigned post = 0; post < 3; ++post) {   // 0 none, 1 imm, 2 register
                        const bool structured = opcode == 0x0 || opcode == 0x4 || opcode == 0x8;
                        const bool valid = !(structured && size == 3 && !q);
                        for (unsigned s = 0; s < 6; ++s) {
                            const unsigned rt = s == 0 ? 30 : static_cast<unsigned>(rnd(state) % 32);
                            const unsigned rn = s % 3 == 0 ? 31 : static_cast<unsigned>(rnd(state) % 31);
                            unsigned rm = post == 1 ? 31 : static_cast<unsigned>(rnd(state) % 31);
                            if (post == 2 && rm == rn) rm = (rm + 1) % 31;
                            std::uint32_t word = (q << 30) | 0x0c000000u | (l << 22) | (opcode << 12) | (size << 10) |
                                                 (rn << 5) | rt;
                            if (post) word |= 0x00800000u | (rm << 16);
                            auto ctx = memory_context(rnd(state), rn);
                            if (post == 2) ctx.x[rm] = static_cast<std::uint64_t>(static_cast<std::int64_t>(rnd(state) % 257) - 128);
                            if (!run_one(word, ctx, "ld_st_multiple", valid)) break;
                        }
                    }
    }
    print_stats("after ld_st_multiple");
}

// LD3/ST3 {Vt.4S-Vt+2.4S}, [Xn]{, #48 | Xm}; post: 0 none, 1 immediate, 2 x7.
namespace {
std::uint32_t struct3s(bool load, unsigned rt, unsigned rn, unsigned post = 0) {
    std::uint32_t word = 0x4c004800u | (load ? 1u << 22 : 0u) | (rn << 5) | rt;
    if (post) word |= 0x00800000u | ((post == 1 ? 31u : 7u) << 16);
    return word;
}

struct RestoreNeonKnobs { ~RestoreNeonKnobs() { neon::neon_set_knobs_for_testing(-1); } };

// An access that touches a no-access page once: the handler records what the
// code had done by then, opens the page and resumes the access.
struct StructFault {
    std::uint8_t* pages{};       // two pages
    unsigned closed{};           // the no-access one
    const GuestContext* live{};
    GuestContext start{};
    unsigned hits{};
    bool registers_kept{};
    std::vector<std::uint8_t> open;   // contents of the other page at the fault
} g_struct_fault;

LONG CALLBACK struct_fault_handler(EXCEPTION_POINTERS* info) {
    auto& f = g_struct_fault;
    const auto& record = *info->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !f.pages) return EXCEPTION_CONTINUE_SEARCH;
    auto* page = f.pages + 4096 * f.closed;
    if (record.ExceptionInformation[1] - reinterpret_cast<ULONG_PTR>(page) >= 4096) return EXCEPTION_CONTINUE_SEARCH;
    ++f.hits;
    f.registers_kept = std::memcmp(f.live->x, f.start.x, sizeof f.start.x) == 0 &&
                       std::memcmp(f.live->v, f.start.v, sizeof f.start.v) == 0;
    const auto* other = f.pages + 4096 * (1 - f.closed);
    std::memcpy(f.open.data(), other, 4096);
    DWORD old = 0;
    return VirtualProtect(page, 4096, PAGE_READWRITE, &old) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

// Expose one deferred destination to the emitter. The standard test contexts
// conservatively report every vector as pinned, even when they stage writes.
class DeferredLoad final : public EmitContext {
public:
    DeferredLoad(EmitContext& base, unsigned deferred) : base_(base), deferred_(deferred) {}
    x64::Assembler& as() override { return base_.as(); }
    std::uint64_t pc() const override { return base_.pc(); }
    x64::Gp read_gpr(unsigned i, bool sp) override { return base_.read_gpr(i, sp); }
    x64::Gp write_gpr(unsigned i, bool sp) override { return base_.write_gpr(i, sp); }
    x64::Gp copy_gpr(unsigned i, bool sp) override { return base_.copy_gpr(i, sp); }
    x64::Gp temp_gpr() override { ++gprs; return base_.temp_gpr(); }
    x64::Xmm read_vec(unsigned i) override { return base_.read_vec(i); }
    x64::Xmm write_vec(unsigned i) override { return base_.write_vec(i); }
    x64::Xmm temp_vec() override { ++temps; return base_.temp_vec(); }
    bool vec_write_deferred(unsigned i) const override { return i == deferred_; }
    void clobber_host_flags() override { base_.clobber_host_flags(); }
    void set_flags(FlagsProducer p) override { base_.set_flags(p); }
    void set_nzcv(x64::Gp v) override { base_.set_nzcv(v); }
    x64::Gp get_nzcv() override { return base_.get_nzcv(); }
    x64::Cond condition(unsigned c) override { return base_.condition(c); }
    void mark_may_fault() override { ++marks; base_.mark_may_fault(); }
    x64::Gp call_helper(unsigned id, std::initializer_list<HelperArg> args, HelperEffects effects) override {
        return base_.call_helper(id, args, effects);
    }
    unsigned gprs{}, temps{}, marks{};
private:
    EmitContext& base_;
    unsigned deferred_;
};

template <unsigned Deferred>
unsigned emit_deferred(EmitContext& ctx, std::span<const std::uint32_t> words) {
    DeferredLoad load(ctx, Deferred);
    const unsigned n = emit_vector_memory(load, words);
    FX_CHECK_EQ(load.temps, 0u);
    if (neon::features().avx2) FX_CHECK_EQ(load.gprs, 0u);
    FX_CHECK_EQ(load.marks, (words.front() & 0x20000000u) ? 2u : 4u);
    return n;
}

unsigned emit_structure(EmitContext& ctx, std::span<const std::uint32_t> words) {
    DeferredLoad load(ctx, 32);
    const unsigned n = emit_vector_memory(load, words);
    FX_CHECK(load.temps <= 1);
    return n;
}
} // namespace

FX_TEST(vector_load_deferred_endpoints_and_faults) {
    // V30 and V1 are the endpoints (structures wrap through V31 and V0).
    // Protect either page in turn, then resume and check the whole state,
    // including the post-index update and all unaffected lanes.
    struct Allocation {
        std::uint8_t* pages = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        void* handler = AddVectoredExceptionHandler(1, struct_fault_handler);
        ~Allocation() {
            g_struct_fault.pages = nullptr;
            if (handler) RemoveVectoredExceptionHandler(handler);
            if (pages) VirtualFree(pages, 0, MEM_RELEASE);
            neon_set_feature_level(-1);
        }
    } mem;
    FX_REQUIRE(mem.pages && mem.handler);
    for (unsigned i = 0; i < 8192; ++i) mem.pages[i] = static_cast<std::uint8_t>(i * 43 + 17);
    struct Load { std::uint32_t word; unsigned bytes; };
    const Load loads[] = {
        {0x2cc1043eu, 8}, {0x6cc1043eu, 16}, {0xacc1043eu, 32},   // LDP S/D/Q
        {0x4cdf203eu, 64}, {0x0cdf203eu, 32},                     // LD1 x4
        {0x4dffe03eu, 4}, {0x0dffe43eu, 8}, {0x4dffe83eu, 16}, {0x4dffec3eu, 32},   // LD4R
        {0x4dff3c3eu, 4}, {0x4dff783eu, 8}, {0x4dffb03eu, 16}, {0x4dffa43eu, 32},   // LD4 lane
    };
    for (const int level : levels()) {
        neon_set_feature_level(level);
        for (const auto [word, bytes] : loads)
            for (const auto family : {emit_vector_memory, emit_deferred<30>, emit_deferred<1>})
                for (const unsigned closed : {0u, 1u})
                    for (const unsigned before : {1u, bytes / 2, bytes - 1}) {
                        auto start = special_context(word + before, 2);
                        start.x[1] = reinterpret_cast<std::uint64_t>(mem.pages) + 4096 - before;
                        auto expected = start, actual = start;
                        FX_REQUIRE(testing::oracle_step(expected, word));
                        g_struct_fault = {mem.pages, closed, &actual, start, 0, false, std::vector<std::uint8_t>(4096)};
                        DWORD old;
                        FX_REQUIRE(VirtualProtect(mem.pages + closed * 4096, 4096, PAGE_NOACCESS, &old));
                        FX_REQUIRE(run(actual, family, std::span(&word, 1)));
                        g_struct_fault.pages = nullptr;
                        FX_REQUIRE(g_struct_fault.hits == 1 && g_struct_fault.registers_kept);
                        FX_REQUIRE(testing::compare_contexts(expected, actual, "deferred load fault"));
                    }
    }
}

FX_TEST(vector_ld3_ld4_in_place_transpose) {
    fill_buffer(67);
    for (const auto op : {0x4c404000u, 0x4c404400u, 0x4c400000u, 0x4c400400u, 0x4c400800u})
        for (unsigned rt : {0u, 28u, 29u, 30u, 31u}) {
            const auto word = op | (1u << 5) | rt;
            FX_REQUIRE(run_one(word, memory_context(word, 1, rt % 7), "LD3/LD4 transpose"));
        }
}

FX_TEST(vector_interleaved_single_scratch) {
    fill_buffer(68);
    for (const auto op : {0x0c408000u, 0x0c408400u, 0x0c408800u, 0x4c408000u, 0x4c408400u, 0x4c408800u,
                          0x4c408c00u, 0x4c404c00u, 0x4c400c00u, 0x4c004c00u, 0x4c000c00u})
        for (const unsigned rt : {0u, 29u, 30u, 31u}) {
            const auto word = op | (1u << 5) | rt;
            const auto ctx = memory_context(word, 1, rt % 7);
            FX_REQUIRE(check(emit_structure, ctx, word, "interleave scratch", whole()) == Outcome::ok);
        }
}

// Every first register (30 and 31 wrap to v0/v1), base form and post-index,
// aligned and not, in both lowerings.
FX_TEST(vector_ld3_st3_4s_registers_and_writeback) {
    fill_buffer(61);
    RestoreNeonKnobs restore;
    for (const int knobs : {0, static_cast<int>(neon::neon_old_struct)}) {
        neon::neon_set_knobs_for_testing(knobs);
        for (const bool load : {true, false})
            for (unsigned rt = 0; rt < 32; ++rt)
                for (unsigned post = 0; post < 3; ++post) {
                    const unsigned rn = rt % 3 == 0 ? 31 : rt % 7;   // SP, x0-x6
                    auto ctx = memory_context(6100 + rt * 3 + post, rn, rt % 5);
                    ctx.x[7] = static_cast<std::uint64_t>(std::int64_t{-96});
                    run_one(struct3s(load, rt, rn, post), ctx, load ? "ld3.4s" : "st3.4s");
                }
    }
}

// Five shuffles for LD3.4S, six for ST3.4S, no PSHUFB; the old lowering has
// nine PSHUFBs either way.
FX_TEST(vector_ld3_st3_4s_shuffle_count) {
    RestoreNeonKnobs restore;
    for (const int level : levels()) {
        if (level == 0) continue;   // counts VEX encodings
        for (const bool load : {true, false}) {
            const auto count = [&](int knobs) {
                neon::neon_set_knobs_for_testing(knobs);
                const auto code = emit_bytes(emit_vector_memory, struct3s(load, 0, 1), level, true);
                struct { unsigned shufps, pshufb; std::size_t bytes; } n{0, 0, code.size()};
                for (std::size_t k = 0; k + 4 < code.size(); ++k) {
                    if (code[k] == 0xc5) n.shufps += (code[k + 1] & 3) == 0 && code[k + 2] == 0xc6;
                    if (code[k] != 0xc4) continue;
                    n.shufps += (code[k + 1] & 31) == 1 && (code[k + 2] & 3) == 0 && code[k + 3] == 0xc6;
                    n.pshufb += (code[k + 1] & 31) == 2 && (code[k + 2] & 3) == 1 && code[k + 3] == 0x00;
                }
                return n;
            };
            const auto now = count(0), before = count(static_cast<int>(neon::neon_old_struct));
            FX_CHECK_EQ(now.shufps, load ? 5u : 6u);
            FX_CHECK_EQ(now.pshufb, 0u);
            FX_CHECK_EQ(before.pshufb, 9u);
            FX_CHECK(now.bytes < before.bytes);
        }
    }
}

// The 48 bytes cross into (or start in) a no-access page at every offset: no
// guest register changes before the fault, the stores before it were done in
// address order, and the resumed access completes like the reference.
FX_TEST(vector_ld3_st3_4s_faulting_chunks) {
    auto* pages = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    FX_REQUIRE(pages);
    const auto fill = [&] { for (unsigned k = 0; k < 8192; ++k) pages[k] = static_cast<std::uint8_t>(k * 37 + (k >> 8) + 11); };
    struct RestoreLevel { ~RestoreLevel() { neon_set_feature_level(-1); } } restore;
    auto* handler = AddVectoredExceptionHandler(1, struct_fault_handler);
    unsigned failures = 0;
    for (const int level : levels()) {
        neon_set_feature_level(level);
        for (const bool load : {true, false})
            for (const unsigned closed : {0u, 1u})
                for (unsigned before = 1; before < 48 && failures < 4; ++before) {   // bytes on the first page
                    const auto word = struct3s(load, 30, 1, before % 2);
                    auto start = special_context(6200 + before, 2);
                    start.x[1] = reinterpret_cast<std::uint64_t>(pages) + 4096 - before;
                    fill();
                    const std::vector<std::uint8_t> initial(pages, pages + 8192);
                    auto expected = start;
                    FX_REQUIRE(testing::oracle_step(expected, word));
                    const std::vector<std::uint8_t> after(pages, pages + 8192);
                    fill();
                    auto actual = start;
                    g_struct_fault = {pages, closed, &actual, start, 0, false, std::vector<std::uint8_t>(4096)};
                    DWORD old = 0;
                    FX_REQUIRE(VirtualProtect(pages + 4096 * closed, 4096, PAGE_NOACCESS, &old));
                    const bool ran = run(actual, emit_vector_memory, std::span<const std::uint32_t>(&word, 1));
                    g_struct_fault.pages = nullptr;
                    auto open = initial;   // the other page at the fault: whole chunks stored before it
                    if (!load && closed == 1)
                        std::copy_n(after.begin() + 4096 - before, before / 16 * 16, open.begin() + 4096 - before);
                    const bool ok = ran && g_struct_fault.hits == 1 && g_struct_fault.registers_kept &&
                                    std::memcmp(g_struct_fault.open.data(), open.data() + 4096 * (1 - closed), 4096) == 0 &&
                                    std::memcmp(pages, after.data(), 8192) == 0 &&
                                    testing::compare_contexts(expected, actual, load ? "ld3.4s fault" : "st3.4s fault");
                    if (ok) continue;
                    ++failures;
                    char text[128];
                    std::snprintf(text, sizeof text, "%s.4s, level %d, page %u closed, %u bytes on the first: %u faults",
                                  load ? "ld3" : "st3", level, closed, before, g_struct_fault.hits);
                    testing::report_failure(__FILE__, __LINE__, text);
                }
    }
    RemoveVectoredExceptionHandler(handler);
    VirtualFree(pages, 0, MEM_RELEASE);
}

FX_TEST(vector_ld_st_single_and_replicate) {
    fill_buffer(7);
    std::uint64_t state = 48;
    for (unsigned l = 0; l < 2; ++l)
        for (unsigned r = 0; r < 2; ++r)
            for (unsigned opcode = 0; opcode < 8; ++opcode)
                for (unsigned sbit = 0; sbit < 2; ++sbit)
                    for (unsigned size = 0; size < 4; ++size)
                        for (unsigned q = 0; q < 2; ++q)
                            for (unsigned post = 0; post < 3; ++post) {
                                bool valid;
                                if (opcode >= 6) valid = l && !sbit;
                                else if ((opcode >> 1) == 0) valid = true;
                                else if ((opcode >> 1) == 1) valid = (size & 1) == 0;
                                else valid = size == 0 || (size == 1 && !sbit);
                                for (unsigned s = 0; s < 3; ++s) {
                                    const unsigned rt = s == 0 ? 31 : static_cast<unsigned>(rnd(state) % 32);
                                    const unsigned rn = s == 1 ? 31 : static_cast<unsigned>(rnd(state) % 31);
                                    unsigned rm = post == 1 ? 31 : static_cast<unsigned>(rnd(state) % 31);
                                    if (post == 2 && rm == rn) rm = (rm + 1) % 31;
                                    std::uint32_t word = (q << 30) | 0x0d000000u | (l << 22) | (r << 21) |
                                                         (opcode << 13) | (sbit << 12) | (size << 10) | (rn << 5) | rt;
                                    if (post) word |= 0x00800000u | (rm << 16);
                                    auto ctx = memory_context(rnd(state), rn);
                                    if (post == 2)
                                        ctx.x[rm] = static_cast<std::uint64_t>(static_cast<std::int64_t>(rnd(state) % 257) - 128);
                                    if (!run_one(word, ctx, "ld_st_single", valid)) break;
                                }
                            }
    print_stats("after ld_st_single");
}

// LD2/LD3/LD4 against explicitly interleaved data, then ST2/ST3/ST4 back.
FX_TEST(vector_structure_round_trip) {
    for (unsigned count = 2; count <= 4; ++count)
        for (unsigned size = 0; size < 4; ++size)
            for (unsigned q = 0; q < 2; ++q) {
                if (size == 3 && !q) continue;
                const unsigned esize = 1u << size, lanes = (q ? 16u : 8u) / esize;
                auto* mem = buffer().data() + kBaseOffset;
                // element e of structure i holds (e << 6) | i (truncated to the element).
                for (unsigned i = 0; i < lanes; ++i)
                    for (unsigned e = 0; e < count; ++e) {
                        const std::uint64_t value = 0x0101010101010101ULL * ((e << 6) | i);
                        std::memcpy(mem + (i * count + e) * esize, &value, esize);
                    }
                const unsigned opcode = count == 2 ? 0x8 : count == 3 ? 0x4 : 0x0;
                const std::uint32_t ld = (q << 30) | 0x0c400000u | (opcode << 12) | (size << 10) | (1u << 5) | 3u;
                auto ctx = memory_context(9, 1);
                GuestContext loaded = ctx;
                FX_REQUIRE(run(loaded, emit_vector_memory, std::span<const std::uint32_t>(&ld, 1)));
                for (unsigned e = 0; e < count; ++e)
                    for (unsigned i = 0; i < lanes; ++i) {
                        std::uint64_t got = 0;
                        std::memcpy(&got, reinterpret_cast<const std::uint8_t*>(loaded.v[3 + e]) + i * esize, esize);
                        const std::uint64_t mask = esize == 8 ? ~0ULL : (1ULL << (8 * esize)) - 1;
                        FX_CHECK_EQ(got, (0x0101010101010101ULL * ((e << 6) | i)) & mask);
                    }
                // Store back to a different place and compare bytes.
                const std::uint32_t st = (q << 30) | 0x0c000000u | (opcode << 12) | (size << 10) | (2u << 5) | 3u;
                loaded.x[2] = buffer().address() + kBaseOffset + 4096;
                loaded.pc = ctx.pc;
                FX_REQUIRE(run(loaded, emit_vector_memory, std::span<const std::uint32_t>(&st, 1)));
                FX_CHECK(std::memcmp(mem, mem + 4096, count * lanes * esize) == 0);
            }
}

// On AVX+ hosts, every vector load/store/extract in emit_vector_memory emits
// VEX encodings (no legacy SSE movdqu/movq/movd/pextr*/movhps mixed with VEX).
FX_TEST(vector_memory_vex_encoding_on_avx) {
    struct Restore { ~Restore() { neon_set_feature_level(-1); } } restore;
    const std::uint32_t words[] = {
        0x3d400420u,   // LDR B0, [X1, #1]
        0x3d000420u,   // STR B0, [X1, #1]
        0x7d400420u,   // LDR H0, [X1, #2]
        0x7d000420u,   // STR H0, [X1, #2]
        0xbd400420u,   // LDR S0, [X1, #4]
        0xbd000420u,   // STR S0, [X1, #4]
        0xfd400420u,   // LDR D0, [X1, #8]
        0xfd000420u,   // STR D0, [X1, #8]
        0x3dc00420u,   // LDR Q0, [X1, #16]
        0x3d800420u,   // STR Q0, [X1, #16]
        0xad408420u,   // LDP Q0, Q1, [X1]
        0xad008420u,   // STP Q0, Q1, [X1]
        0x0d40cc20u,   // LD1R {V0.1D}, [X1]
        0x0d000020u,   // ST1 {V0.B}[0], [X1]
        0x0d004020u,   // ST1 {V0.H}[0], [X1]
        0x4d008020u,   // ST1 {V0.S}[2], [X1]
        0x4d008420u,   // ST1 {V0.D}[1], [X1]
    };
    for (const int level : levels()) {
        if (level < 1) continue;
        for (const std::uint32_t w : words) {
            const auto code = emit_bytes(emit_vector_memory, w, level, true);
            bool has_vex = false;
            bool has_legacy_sse = false;
            for (std::size_t i = 0; i < code.size(); ++i) {
                if (code[i] == 0xc4 || code[i] == 0xc5) { has_vex = true; break; }
            }
            for (std::size_t i = 0; i + 1 < code.size(); ++i) {
                if (code[i] != 0x0f) continue;
                const auto op = code[i + 1];
                const bool is_vec_op = op == 0x6e || op == 0x7e || op == 0x6f || op == 0x7f || op == 0xd6 ||
                                       op == 0x17 || op == 0x3a;
                if (!is_vec_op) continue;
                const bool vex2 = i >= 2 && code[i - 2] == 0xc5;
                const bool vex3 = i >= 3 && code[i - 3] == 0xc4;
                if (!vex2 && !vex3) has_legacy_sse = true;
            }
            FX_CHECK(has_vex);
            FX_CHECK(!has_legacy_sse);
        }
    }
}
