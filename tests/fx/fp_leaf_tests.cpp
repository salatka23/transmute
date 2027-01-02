// Exercise the real translator, cross-region register convention and runtime
// together. Both halves of v0-v3 change on each side of an FP host call.
#include "fx/testing/test.hpp"
#include "fx/translator/translator.hpp"
#include "transmute/fx/context.hpp"
#include "transmute/fx/process.hpp"

#include <windows.h>

#include <bit>
#include <cstdint>
#include <cstring>

using namespace transmute::fx;

namespace {

void increment_vectors(GuestContext& ctx) {
    for (unsigned v = 0; v < 4; ++v)
        for (auto& bits : ctx.v[v])
            bits = std::bit_cast<std::uint64_t>(std::bit_cast<double>(bits) + 1.0);
}

bool FX_GENERATED_ABI leaf(GuestContext& ctx) {
    if (!ctx.x[1]) return false;
    increment_vectors(ctx);
    ctx.x[0] = 1;
    return true;
}

bool FX_GENERATED_ABI integer_leaf(GuestContext& ctx) {
    if (!ctx.x[1]) return false;
    ctx.x[0] = 3;
    return true;
}

void FX_GENERATED_ABI fallback(GuestContext& ctx, void*) {
    increment_vectors(ctx);
    ctx.x[0] = 2;
    if (ctx.x[2] && translator_register_convention().pc_indexed_returns) {
        // A nested call can replace the continuation with a different key
        // at the same index. Give it a valid but wrong jump target: taking
        // that hit would return to the host without the second guest FADD.
        const auto lr = ctx.x[30];
        auto& slot = ctx.rsb[(lr >> 2) & (kRsbEntries - 1)];
        const auto& outer = ctx.rsb[(kReturnToHostPc >> 2) & (kRsbEntries - 1)];
        FX_CHECK_EQ(slot.guest_return, lr);
        FX_CHECK_EQ(outer.guest_return, kReturnToHostPc);
        slot = {lr + 4 * kRsbEntries, outer.host_entry};
    }
}

} // namespace

FX_TEST(host_leaves_preserve_live_vectors_on_success_and_fallback) {
    RuntimeOptions options;
    options.enable_translation_cache = false;
    options.preload_cached_regions = false;
    runtime_initialize(options);

    constexpr std::uint32_t code[] = {
        0xa9bf7bfdu,                                        // stp x29, x30, [sp, #-16]!
        0x4e60d400u, 0x4e61d421u, 0x4e62d442u, 0x4e63d463u, // fadd vN.2d, vN.2d, vN.2d (N = 0..3)
        0xd63f0000u,                                        // blr x0
        0x4e60d400u, 0x4e61d421u, 0x4e62d442u, 0x4e63d463u, // double the returned lanes
        0xa8c17bfdu, 0xd65f03c0u,                           // ldp x29, x30, [sp], #16; ret
    };
    auto* memory = VirtualAlloc(nullptr, 0x3000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    FX_REQUIRE(memory != nullptr);
    std::memcpy(memory, code, sizeof(code));
    const auto entry = reinterpret_cast<std::uint64_t>(memory);
    const auto fp_target = entry + 0x1000;
    const auto integer_target = entry + 0x2000;
    register_guest_code_memory(entry, 0x3000);
    register_host_fp_leaf(fp_target, &leaf, &fallback, nullptr);
    register_host_gpr_leaf(integer_target, &integer_leaf, &fallback, nullptr);
    auto& ctx = ensure_thread_context();
    for (unsigned n = 0; n < 128; ++n) {
        const bool integer = (n & 2) != 0;
        const bool accepted = (n & 1) != 0;
        const auto initial = [n](unsigned v, unsigned lane) { return double(8 * n + 2 * v + lane + 1); };
        for (unsigned v = 0; v < 4; ++v)
            for (unsigned lane = 0; lane < 2; ++lane)
                ctx.v[v][lane] = std::bit_cast<std::uint64_t>(initial(v, lane));
        ctx.x[0] = integer ? integer_target : fp_target;
        ctx.x[1] = accepted;
        ctx.x[2] = n & 4;
        call_guest_prepared(ctx, entry);
        FX_CHECK_EQ(ctx.x[0], !accepted ? 2u : integer ? 3u : 1u);
        // A successful integer call leaves the guest's vectors untouched.
        // Both the FP call and the full fallback add one before the second FADD.
        const double delta = integer && accepted ? 0.0 : 2.0;
        for (unsigned v = 0; v < 4; ++v)
            for (unsigned lane = 0; lane < 2; ++lane)
                FX_CHECK_EQ(std::bit_cast<double>(ctx.v[v][lane]), 4.0 * initial(v, lane) + delta);
    }
    unregister_host_entry(integer_target);
    unregister_host_entry(fp_target);
    unregister_guest_code_memory(entry, 0x3000);
    VirtualFree(memory, 0, MEM_RELEASE);
}
