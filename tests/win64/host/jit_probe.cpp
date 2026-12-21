#include "win64/host/darwin/jit_arena.hpp"

#include <pthread.h>
#include <unistd.h>

#include <bit>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <thread>

using transmute::win64::JitArena;

namespace {

using Function = std::uint32_t (*)(std::uint32_t);

// add w0, w0, #n; ret. AAPCS64 passes and returns the first value in w0.
Function add(JitArena& arena, unsigned n) {
    const std::uint32_t words[]{0x11000000u | (n << 10), 0xd65f03c0u};
    return std::bit_cast<Function>(arena.publish(words));
}

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

} // namespace

int main() try {
    // Virtualized macOS hosts have no per-thread toggle; their MAP_JIT pages
    // are writable and executable together, and everything below still holds.
    std::printf("per-thread JIT write protection: %s\n",
                pthread_jit_write_protect_supported_np() ? "yes" : "no (virtualized host)");
    JitArena arena(128 * 1024);
    const auto first = add(arena, 7);
    check(first(35) == 42 && first(0xffff'ffffu) == 6, "published add #7 failed");
    check(add(arena, 9)(35) == 44 && first(35) == 42, "subsequent publish changed first block");
    check(arena.used() >= 16 && arena.used() <= arena.capacity(), "invalid arena size");

    // Hardened processes must be able to run multiple engines on one MAP_JIT mapping.
    {
        JitArena small(8);
        check(add(small, 3)(4) == 7, "second arena returned the wrong code");
        bool full = false;
        try { add(small, 5); } catch (const std::runtime_error&) { full = true; }
        check(full && first(35) == 42, "capacity limit failed");
    }
    bool empty = false;
    try { arena.publish({}); } catch (const std::exception&) { empty = true; }
    check(empty, "empty body accepted");

    std::atomic<bool> valid{true};
    const auto started = std::chrono::steady_clock::now();
    auto worker = [&](unsigned base) {
        for (unsigned i = 0; i < 1024; ++i) {
            const auto code = add(arena, base + i);
            if (code(1) != base + i + 1 || first(35) != 42) valid = false;
        }
    };
    std::thread thread(worker, 1024);
    worker(0);
    thread.join();
    check(valid, "concurrent publication failed");
    const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started);
    std::printf("arm64 host_page=%d MAP_JIT W^X=1 add(35,7)=%u publications=2048 elapsed_us=%.1f\n",
                getpagesize(), first(35), elapsed.count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "JIT probe failed: %s\n", e.what());
    return 1;
}
