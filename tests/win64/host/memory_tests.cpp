#include "win64/memory.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;

namespace {

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

template<class F> void fault(Va address, unsigned access, bool guard, F&& f) {
    try { f(); } catch (const MemoryFault& e) {
        check(e.address == address && e.access == access && e.guard == guard, "wrong fault details");
        return;
    }
    throw std::runtime_error("missing memory fault");
}

template<class F> void reject(F&& f) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error("bad range accepted");
}

constexpr Va base = 0x1'4000'0000;
constexpr Va second = base + page_size;
constexpr Va third = second + page_size;
constexpr Va fourth = third + page_size;
constexpr unsigned rw = Read | Write;

void access_test() {
    Memory m;
    reject([&] { m.map(base + 1, page_size, rw); });
    reject([&] { m.map(base, page_size + 1, rw); });
    reject([&] { m.map(base, 0, rw); });
    reject([&] { m.map(base, 4096, 32); });
    reject([&] { m.map(UINT64_MAX - page_size + 1, page_size, rw); });
    m.map(base, 4 * page_size, rw);
    reject([&] { m.map(second, 4 * page_size, Read); });
    check(!m.mapped(fourth + page_size), "overlap left a partial mapping");
    check(m.read<Va>(base + 3) == 0, "fresh memory must be zeroed");

    // Four different rights inside a single 16 KiB host page.
    check(m.protect(second, page_size, Read) == rw, "wrong prior protection");
    m.protect(third, page_size, Execute);
    m.protect(fourth, page_size, None);
    check(m.rights(base + 3) == rw && m.rights(second) == Read &&
          m.rights(third + 37) == Execute && m.rights(fourth) == None &&
          m.mapped(fourth), "sub-page protection leakage");
    std::uint8_t code = 123;
    m.fetch(third, &code, 1);
    check(code == 0, "wrong execute-only byte");
    fault(base + 17, Execute, false, [&] { m.fetch(base + 17, &code, 1); });
    fault(third, Read, false, [&] { m.read<std::uint8_t>(third); });
    fault(fourth, Write, false, [&] { m.write(fourth, 5u); });

    m.write(second - 4, std::uint32_t{0x44332211});
    auto generation = m.generation(base);
    fault(second, Write, false, [&] { m.write(second - 4, UINT64_MAX); });
    check(m.read<Va>(second - 4) == 0x44332211 && m.generation(base) == generation,
          "partial store or invalidation on fault");
    m.protect(second, page_size, rw);
    m.write(second - 3, Va{0x0807060504030201});
    check(m.read<std::uint16_t>(second - 1) == 0x0403 &&
          m.read<std::uint32_t>(second + 1) == 0x08070605, "unaligned little-endian access");
    check(m.generation(base) != generation, "write missed generation change");

    m.protect(second, page_size, rw | Guard);
    fault(second, Write, true, [&] { m.write(second - 1, 0u); });
    check(m.rights(second) == rw && m.read<std::uint16_t>(second - 1) == 0x0403,
          "guard must clear before retry without a partial store");
    m.write(second - 1, 0u);
    m.protect(third, page_size, Execute | Guard);
    fault(third + 9, Execute, true, [&] { m.fetch(third + 9, &code, 1); });
    m.fetch(third + 9, &code, 1);
    m.protect(fourth, page_size, Read | Guard);
    fault(fourth, Read, true, [&] { m.read<Va>(fourth); });
    check(m.read<Va>(fourth) == 0, "read guard did not clear");
}

void ranges_test() {
    Memory m;
    m.map(base, 4 * page_size, rw);
    m.write(second, 0xaaffu);
    m.write(third, 0x7733u);
    const auto old = m.generation(second);
    m.unmap(second, page_size);
    check(!m.mapped(second) && m.rights(second) == None && !m.generation(second), "unmap failed");
    check(m.read<unsigned>(third) == 0x7733u, "unmap clobbered next page");
    fault(second, Read, false, [&] { m.read<Va>(second - 1); });
    reject([&] { m.protect(base, 3 * page_size, Read); });
    reject([&] { m.unmap(base, 3 * page_size); });
    check(m.rights(base) == rw && m.mapped(third), "range validation was not atomic");
    m.map(second, page_size, rw);
    check(m.generation(second) != old && m.read<unsigned>(second) == 0, "stale remapped page");
    m.write(third - 2, Va{0x7766554433221100});
    check(m.read<Va>(third - 2) == 0x7766554433221100, "cross-mapping write");
    const auto a = m.generation(base), b = m.generation(second), c = m.generation(third);
    m.flush(second - 1, 2);
    check(m.generation(base) != a && m.generation(second) != b && m.generation(third) == c,
          "flush range missed or touched an extra page");
    m.flush(0, 0);
    check(m.generation(third) != c, "whole-cache flush missed a page");
    m.unmap(base, 4 * page_size);
    check(!m.mapped(base) && !m.mapped(second) && !m.mapped(fourth), "multi-region unmap");
}

void atomic_test() {
    Memory m;
    m.map(base, 2 * page_size, rw);
    const auto both = m.region(base + 1);
    check(both.base == base && both.end == third && both.allocation_base == base &&
          both.rights == rw, "uniform guest region");
    const auto hole = m.region(base - 1);
    check(!hole.allocation_base && hole.end == base, "free guest region");
    constexpr Va address = second - 2;
    auto increment = [](Va value) { return value + 1; };
    for (auto bytes : {1u, 2u, 4u, 8u}) {
        m.write(address, UINT64_MAX);
        auto before = m.atomic_update(address, bytes, increment);
        const auto mask = UINT64_MAX >> (64 - 8 * bytes);
        check(before == mask && m.read<Va>(address) == ~mask, "atomic width or wraparound");
    }
    reject([&] { m.atomic_update(address, 3, increment); });
    m.protect(second, page_size, Read);
    const auto split = m.region(second);
    check(split.base == second && split.allocation_base == base && split.end == third &&
          split.rights == Read && m.region(base).end == second, "split guest region");
    bool called = false;
    fault(second, Write, false, [&] {
        m.atomic_update(address, 4, [&](Va v) { called = true; return v; });
    });
    check(!called, "atomic transform ran before validation");
    m.protect(second, page_size, rw);
    m.write(address, Va{0});
    const auto start = std::chrono::steady_clock::now();
    auto worker = [&] {
        for (int i = 0; i < 10'000; ++i) m.atomic_update(address, 8, increment);
    };
    std::thread thread(worker);
    worker();
    thread.join();
    check(m.read<Va>(address) == 20'000, "lost atomic updates");
    const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start);
    std::printf("guest_page=%llu atomic_cross_page_updates=20000 elapsed_us=%.1f\n", page_size, elapsed.count());
}

} // namespace

int main() try {
    access_test();
    ranges_test();
    atomic_test();
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "memory: %s\n", e.what());
    return 1;
}
