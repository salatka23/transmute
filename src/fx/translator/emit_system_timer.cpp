// CNTVCT_EL0 support (owner: atomics/system).
//
// CNTFRQ_EL0 reports kSystemCounterFrequency. With an invariant TSC the inline
// sequence computes (rdtsc * multiplier) >> 32, reading the multiplier through
// GuestContext::helpers[helper_system_timer_data] so translated bytes stay
// machine-independent within a process. Calibration is deferred lazily until
// the first guest counter read (or timer_multiplier() query) so processes that
// never read CNTVCT_EL0/CNTPCT_EL0 pay zero startup cost; warm-cached regions
// invoke TimerData::ensure on first use if multiplier is still 0. Without an
// invariant TSC, helper_counter scales the host tick counter (host::ticks) to
// the same nominal rate. emit_counter emits the fence for self-synchronized
// reads before either RDTSC or the helper call, independent of how the host
// implements ticks().
#include "fx/translator/emit_system_internal.hpp"
#include "fx/host/time.hpp"

#include "transmute/intrinsics.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>

namespace transmute::fx::system_detail {
namespace {

std::uint64_t mul_div(std::uint64_t a, std::uint64_t b, std::uint64_t c) {
    std::uint64_t high;
    const std::uint64_t low = multiply_128(a, b, &high);
    std::uint64_t remainder;
    return divide_128(high, low, c, &remainder);
}

std::uint64_t measure_tsc_hz() {
    int r[4]{};
    cpuid(r, 0);
    const int max_leaf = r[0];
    if (max_leaf >= 0x15) {
        cpuid(r, 0x15);
        const auto denominator = static_cast<std::uint32_t>(r[0]);
        const auto numerator = static_cast<std::uint32_t>(r[1]);
        const auto crystal = static_cast<std::uint32_t>(r[2]);
        if (denominator && numerator && crystal) {
            return static_cast<std::uint64_t>(crystal) * numerator / denominator;
        }
    }
    if (max_leaf >= 0x16) {
        cpuid(r, 0x16);
        const auto base_mhz = static_cast<std::uint32_t>(r[0]) & 0xffffu;
        if (base_mhz >= 100u) {
            return static_cast<std::uint64_t>(base_mhz) * 1'000'000ULL;
        }
    }
    if (max_leaf >= 1) {
        cpuid(r, 1);
        if ((static_cast<std::uint32_t>(r[2]) & (1u << 31)) != 0) {
            cpuid(r, 0x40000000);
            const auto hv_max = static_cast<std::uint32_t>(r[0]);
            char sig[12];
            std::memcpy(sig + 0, &r[1], 4);
            std::memcpy(sig + 4, &r[2], 4);
            std::memcpy(sig + 8, &r[3], 4);
            const bool known_hv =
                std::memcmp(sig, "KVMKVMKVM\0\0\0", 12) == 0 ||
                std::memcmp(sig, "VMwareVMware", 12) == 0;
            if (known_hv && hv_max >= 0x40000010u) {
                cpuid(r, 0x40000010);
                const auto tsc_khz = static_cast<std::uint32_t>(r[0]);
                if (tsc_khz != 0) {
                    return static_cast<std::uint64_t>(tsc_khz) * 1'000ULL;
                }
            }
        }
    }
    const std::uint64_t frequency = host::tick_frequency();
    // Median of three 250 us windows (~0.75 ms total) against the host tick
    // counter: rejects single-window preemption outliers while remaining well
    // within 0.5% accuracy on 10 MHz+ monotonic host clocks.
    const std::uint64_t window =
        frequency >= 1'000'000ULL ? frequency / 4000ULL : std::max<std::uint64_t>(frequency / 500ULL, 1ULL);
    std::uint64_t samples[3]{};
    for (int attempt = 0; attempt < 3; ++attempt) {
        const std::uint64_t start = host::ticks();
        const auto tsc0 = read_tsc();
        const auto target = start + window;
        std::uint64_t now;
        do { now = host::ticks(); } while (now < target);
        const auto tsc1 = read_tsc();
        if (tsc1 > tsc0) samples[attempt] = mul_div(tsc1 - tsc0, frequency, now - start);
    }
    std::sort(samples, samples + 3);
    return samples[1];
}

FX_GENERATED_ABI std::uint64_t ensure_timer_multiplier();

using EnsureTimerMultiplierFn = std::uint64_t (FX_GENERATED_ABI*)();

struct alignas(64) TimerData {
    std::uint64_t multiplier;
    EnsureTimerMultiplierFn ensure;
};
static_assert(offsetof(TimerData, multiplier) == 0);
static_assert(offsetof(TimerData, ensure) == 8);
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free);

constinit TimerData g_timer_data{0, &ensure_timer_multiplier};
std::once_flag g_timer_once;

void init_timer_multiplier() {
    std::call_once(g_timer_once, [] {
        const auto hz = measure_tsc_hz();
        const std::uint64_t mult = hz >= kSystemCounterFrequency ? (kSystemCounterFrequency << 32) / hz : 0;
        std::atomic_ref<std::uint64_t>(g_timer_data.multiplier).store(mult, std::memory_order_release);
    });
}

FX_GENERATED_ABI std::uint64_t ensure_timer_multiplier() {
    init_timer_multiplier();
    return std::atomic_ref<std::uint64_t>(g_timer_data.multiplier).load(std::memory_order_acquire);
}

} // namespace

std::uint64_t timer_multiplier() {
    if (const auto mult = std::atomic_ref<std::uint64_t>(g_timer_data.multiplier).load(std::memory_order_acquire);
        mult != 0) {
        return mult;
    }
    return ensure_timer_multiplier();
}

const void* timer_data_address() { return &g_timer_data; }

std::uint64_t helper_counter(GuestContext*) {
    static const std::uint64_t frequency = host::tick_frequency();
    return mul_div(host::ticks(), kSystemCounterFrequency, frequency);
}

} // namespace transmute::fx::system_detail
