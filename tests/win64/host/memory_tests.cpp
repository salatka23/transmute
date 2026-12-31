#include "win64/memory.hpp"
#include "win64/host/darwin/guard_faults.hpp"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

void discard_test() {
    Memory m;
    m.map(base, page_size, rw);
    m.map(second, 16 * page_size, rw, MappingOrigin::GuestAllocation);
    reject([&] { m.discard(base, page_size, DiscardMode::RequireReadWrite); });
    reject([&] { m.discard(second, 0, DiscardMode::RequireReadWrite); });
    reject([&] { m.discard(second + 1, page_size, DiscardMode::RequireReadWrite); });
    reject([&] { m.discard(second + 15 * page_size, 2 * page_size, DiscardMode::PreserveRights); });
    // Deliberately offset the guest allocation base from a host page boundary.
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < 16; ++i) {
        for (unsigned end = i + 1; end <= 16; ++end) {
            std::array<Va, 16> tags;
            for (unsigned index = 0; index < 16; ++index) {
                const auto p = second + index * page_size;
                m.write(p, Va{index + 1});
                m.write(p + page_size - 8, Va{index + 1});
                tags[index] = m.generation(p);
            }
            m.discard(second + i * page_size, (end - i) * page_size, DiscardMode::RequireReadWrite);
            for (unsigned index = 0; index < 16; ++index) {
                const auto p = second + index * page_size;
                const bool changed = index >= i && index < end;
                const auto expected = changed ? 0u : index + 1;
                check((tags[index] != m.generation(p)) == changed &&
                      m.code_page(p).origin == MappingOrigin::GuestAllocation &&
                      m.read<Va>(p) == expected && m.read<Va>(p+page_size-8) == expected,
                      "guest discard crossed a subpage boundary");
            }
        }
    }
    const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start);
    std::printf("guest_discard_ranges=136 elapsed_us=%.1f\n", elapsed.count());

    m.unmap(fourth, page_size);
    m.map(fourth, page_size, rw, MappingOrigin::GuestAllocation);
    m.write(third, 71u);
    m.write(fourth, 72u);
    reject([&] { m.discard(third, 2 * page_size, DiscardMode::PreserveRights); });
    check(m.read<unsigned>(third) == 71 && m.read<unsigned>(fourth) == 72, "cross-allocation discard");
}

Va resident_bytes() {
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    check(task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                    reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS, "resident size");
    return info.resident_size;
}

void decommit_cost() {
    constexpr Va size = 16 * 1024 * 1024;
    Memory m;
    m.map(base, size, rw, MappingOrigin::GuestAllocation);
    for (Va offset = 0; offset < size; offset += page_size) m.write(base + offset, offset + 1);
    const auto before = resident_bytes();
    const auto start = std::chrono::steady_clock::now();
    m.discard(base, size, DiscardMode::Decommit);
    const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start);
    const auto after = resident_bytes();
    check(m.rights(base) == None && m.rights(base + size - 1) == None, "decommit rights");
    m.protect(base, size, Read | Execute);
    for (Va offset = 0; offset < size; offset += page_size)
        check(!m.read<Va>(base + offset), "decommit page contents");
    // Process-wide resident size fluctuates; check correctness separately.
    std::printf("decommit_bytes=%llu elapsed_us=%.1f resident_before=%llu resident_after=%llu\n",
                size, elapsed.count(), before, after);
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

void translation_test() {
    // All four page numbers compete for the same direct-mapped slot.
    // The full page tag must select the correct backing at address zero,
    // a high guest address, and on both sides of a partial unmap.
    Memory m;
    constexpr Va stride=256*page_size;
    constexpr Va pages[]{0,stride,base,Va{1}<<42};
    for (Va a : pages) {
        m.map(a,3*page_size,rw);
        m.write(a+3,a+7);
        m.write(a+page_size+3,a+11);
    }
    for (Va a : pages) {
        check(m.read<Va>(a+3)==a+7,"read through colliding guest page");
        const auto middle=a+page_size;
        check(m.read<Va>(middle+3)==a+11,"wrong middle page");
        m.unmap(middle,page_size);
        fault(middle+3,Read,false,[&]{m.read<Va>(middle+3);});
        m.map(middle,page_size,rw|Guard);
        Va out{};
        fault(middle+3,Write,true,[&]{m.read_for_update(middle+3,&out,8);});
        m.read_for_update(middle+3,&out,8);
        check(!out && m.read<Va>(a+3)==a+7,"stale mapping after reuse");
        m.protect(middle,page_size,Read);
        fault(middle+3,Write,false,[&]{m.write(middle+3,0u);});
        m.unmap(a,3*page_size);
        check(!m.mapped(a) && !m.mapped(middle),"unmapped backing still reachable");
    }
}

void code_revision_test() {
    Memory m;
    const auto& revision=m.code_revision();
    const auto image=m.image_revision()->load();
    m.map(base,page_size,rw|Execute,MappingOrigin::GuestAllocation);
    m.map(second,page_size,rw);
    auto last=revision.load();
    m.write(base+5,Va{17});
    check(revision.load()==last,"untranslated executable page invalidated code");
    m.generation(base);
    auto changed=[&] {
        const auto value=revision.load();
        check(value>last,"missed private executable mutation");
        last=value;
        m.generation(base);
    };
    m.write(second+5,Va{17});
    check(revision.load()==last,"nonexecutable data invalidated code");
    m.write(base+5,Va{18});
    changed();
    m.atomic_update(base+3,4,[](Va n){return n+1;});
    changed();
    m.write(second-1,std::uint16_t{0x5566});
    changed();
    m.flush_line(base+7);
    changed();
    m.flush(base+8,1);
    changed();
    m.flush(0,0);
    changed();
    m.discard(base,page_size,DiscardMode::PreserveRights);
    changed();
    m.protect(base,page_size,Execute|Guard);
    changed();
    std::uint8_t byte{};
    fault(base,Execute,true,[&]{m.fetch(base,&byte,1);});
    changed();
    m.unmap(base,page_size);
    changed();
    check(m.image_revision()->load()==image,"guest allocation changed image revision");
}

void image_revision_test() {
    Memory m;
    const auto& image = *m.image_revision();
    auto last = image.load();
    m.map(base, page_size, rw | Execute);
    m.map(second, page_size, rw | Execute, MappingOrigin::GuestAllocation);
    m.write(base, 1u);
    m.generation(second);
    m.protect(second, page_size, rw);
    check(image.load() == last, "untranslated image or guest JIT changed image revision");
    auto changed = [&] {
        check(image.load() > last, "missed translated image mutation");
        last = image.load();
    };
    m.generation(base);
    m.write(base, 2u);
    changed();
    m.write(base, 3u);
    check(image.load() == last, "image invalidated twice without retranslation");
    m.generation(base);
    m.flush_line(base);
    changed();
    m.generation(base);
    m.flush(0, 0);
    changed();
    m.generation(base);
    m.protect(base, 2 * page_size, Read | Execute);
    changed();
    m.generation(base);
    m.generation(second);
    m.unmap(base, 2 * page_size);
    changed();
    m.order_accesses();
    check(image.load() == last, "ordering transition changed image revision");
}

void fault_table_test() {
    constexpr std::uintptr_t start = 0x12340000;
    constexpr host::GuardFaultSite sites[]{{0, 32}, {8, 40}, {16, 48}};
    constexpr host::GuardFaultSite more[]{{24, 56}};
    check(host::add_slab(start, 64, sites) && host::add_slab(start, 64, more), "fault site publication");
    check(!host::add_slab(start, 64, sites) && !host::add_slab(start + 32, 64, sites), "overlapping sites");
    for (std::size_t i = 0; i <= 64; ++i) {
        const auto expected = i < 32 && !(i & 7) ? start + i + 32 : 0;
        check(host::lookup_fault_redirect(start + i) == expected, "inexact fault site lookup");
    }
    host::remove_slab(start);
    check(!host::lookup_fault_redirect(start), "retired slab remained visible");
}

#if defined(__APPLE__) && defined(__aarch64__)
// Exercise both previous-handler signatures before any Memory installs
// the process-wide handlers. Keep the test dispositions in a child.
void signal_chain_test() {
    const auto pid = fork();
    check(pid >= 0, "signal test fork");
    if (!pid) {
        static volatile sig_atomic_t seen;
        struct sigaction action{};
        action.sa_handler = [](int signal) { seen = signal; };
        if (sigaction(SIGSEGV, &action, nullptr)) _exit(1);
        action.sa_flags = SA_SIGINFO;
        action.sa_sigaction = [](int signal, siginfo_t* info, void* context) {
            if (info && info->si_signo == signal && context) seen = signal;
        };
        if (sigaction(SIGBUS, &action, nullptr) || !host::install_signal_handlers() ||
            !host::install_signal_handlers()) _exit(2);
        for (const int signal : {SIGSEGV, SIGBUS}) {
            if (sigaction(signal, nullptr, &action) ||
                (action.sa_flags & (SA_SIGINFO | SA_ONSTACK)) != (SA_SIGINFO | SA_ONSTACK) ||
                raise(signal) || seen != signal) _exit(3);
        }
        _exit(0);
    }
    int status{};
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    check(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, "previous signal handlers");
}

// Independently exercise a real faulting instruction and its return path.
// w1 == 0 reads, otherwise store w1. A redirected access returns -1.
extern "C" int guard_probe(std::byte*, unsigned);
asm(R"(
    .text
    .p2align 2
    .globl _guard_probe
_guard_probe:
    cbnz w1, 1f
    ldrb w0, [x0]
    ret
1:  strb w1, [x0]
    mov w0, w1
    ret
    mov w0, #-1
    ret
)");

struct TestView : MemoryView, MemoryFence {
    std::byte* ptr;
    Va version{};
    bool cow{};
    TestView() {
        ptr = static_cast<std::byte*>(mmap(nullptr, 4 * page_size, PROT_READ | PROT_WRITE,
                                           MAP_ANON | MAP_PRIVATE, -1, 0));
        check(ptr != MAP_FAILED, "test view allocation");
    }
    ~TestView() override { munmap(ptr, 4 * page_size); }
    std::span<std::byte> bytes() const noexcept override { return {ptr, 4 * page_size}; }
    MemoryFence& fence() const noexcept override { return const_cast<TestView&>(*this); }
    bool copy_on_write() const noexcept override { return cow; }
    Va revision() const noexcept override { return version; }
    void changed() noexcept override { ++version; }
    void flush(std::size_t, std::size_t) override {}
    Key key() const noexcept override { return {}; }
    Va stamp() const noexcept override { return 0; }
    void lock() override {}
    void unlock() noexcept override {}
};

void guard_window_test() {
    if (getpagesize() != 16384) return;
    check(!setenv("TRANSMUTE_GUARD_WINDOW", "0", 1), "guard environment");
    {
        Memory disabled;
        check(!disabled.guard_window_enabled() && !disabled.guard_base() && !disabled.guard_limit(),
              "disabled window exposed a base");
    }
    check(!setenv("TRANSMUTE_GUARD_WINDOW", "1", 1), "guard environment");
    Memory m;
    if (m.ordered()) {
        check(!m.guard_window_enabled(), "ordered memory exposed plain alias");
        return;
    }
    constexpr Va span = Va{1} << 43, chunk = Va{1} << 36, size = 4 * page_size;
    const auto g = reinterpret_cast<std::uintptr_t>(m.guard_base());
    check(g == (Va{1} << 44) && m.guard_limit() == span && !m.guard_contains(base, 1), "initial sparse window");
    {
        Memory other;
        check(!other.guard_window_enabled() && !other.guard_base() && !other.guard_limit(), "window collision");
    }
    const auto probe_pc = reinterpret_cast<std::uintptr_t>(&guard_probe);
    constexpr host::GuardFaultSite sites[]{{4, 24}, {12, 24}};
    check(host::add_slab(probe_pc, 32, sites), "guard probe registration");
    auto probe = [g](Va address, unsigned value = 0) {
        return guard_probe(reinterpret_cast<std::byte*>(g + address), value);
    };
    check(probe(Va{0} - 65536) == -1 && probe(span + 65535) == -1, "window margins");
    m.map(base, size, rw, MappingOrigin::GuestAllocation);
    check(m.guard_contains(0, chunk) && !m.guard_contains(chunk - 1, 2) &&
          !m.guard_contains(span, 1) && !m.guard_contains(base, UINT64_MAX), "sparse chunk bounds");
    m.write(base, 42u);
    check(probe(base) == 42 && probe(base, 73) == 73 && m.read<unsigned>(base) == 73, "alias coherence");
    m.protect(second, page_size, Read);
    check(probe(base) == -1 && probe(fourth, 5) == -1, "mixed rights");
    m.protect(base, size, Read);
    check(probe(base) == 73 && probe(base, 9) == -1 && m.read<unsigned>(base) == 73, "read-only alias");
    m.protect(base, size, rw | WriteWatch);
    check(probe(base) == -1 && probe(base, 7) == -1, "write watch");
    m.protect(base, size, rw);
    m.protect(third, page_size, rw | Guard);
    check(probe(base) == -1 && probe(third) == -1, "guarded neighbor");
    fault(third, Read, true, [&] { m.read<unsigned>(third); });
    check(probe(base) == 73, "guard consumption");
    m.discard(base, size, DiscardMode::PreserveRights);
    check(probe(base) == 0 && probe(base, 91) == 91 && m.read<unsigned>(base) == 91, "discard alias");
    m.discard(base, size, DiscardMode::Decommit);
    check(probe(base) == -1, "decommitted alias");
    m.protect(base, size, rw | Execute);
    check(probe(base, 12) == 12, "untranslated executable alias");
    m.generation(second);
    m.generation(fourth);
    const auto revision = m.code_revision().load();
    check(probe(base) == 12 && probe(base, 9) == -1, "translated neighbor writable");
    m.write(second, 5u);
    check(m.code_revision().load() > revision && probe(second) == 5 && probe(second, 7) == -1,
          "remaining translation lost protection");
    m.flush_line(fourth);
    check(probe(base, 19) == 19, "last translated page did not release protection");
    m.unmap(second, page_size);
    check(probe(base) == -1 && probe(second) == -1, "partial unmap");
    m.map(second, page_size, rw | Execute);
    if (m.flat().base) check(probe(base) == 19 && probe(second) == 0, "neighbor alias after remap");
    m.unmap(base, size);
    check(probe(base) == -1, "unmapped alias");
    auto view = std::make_shared<TestView>();
    m.map_view(base, rw, view);
    m.write(base, 17u);
    check(view->version && probe(base, 10) == -1, "view revision bypass");
    if (m.flat().base) check(probe(base) == 17, "shared view alias");
    m.unmap(base, size);
    view->cow = true;
    m.map_view(base, rw, view);
    m.write(base, 18u);
    check(probe(base) == -1 && m.read<unsigned>(base) == 18 && view->ptr[0] == std::byte{17}, "COW alias");
    m.unmap(base, size);
    m.map(base, size, rw);
    check(probe(base) == 0, "fresh alias retained old backing");
    m.map(span - size, size, rw);
    check(m.guard_contains(span - size, size) && probe(span - 1, 2) == 2, "last chunk");

    // Force a late collision. G must neither overwrite the host allocation
    // nor leave working aliases for code that retained the old base.
    auto collision = static_cast<mach_vm_address_t>(g + chunk);
    check(mach_vm_map(mach_task_self(), &collision, size, 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE,
                      VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE) == KERN_SUCCESS, "collision setup");
    auto* sentinel = reinterpret_cast<volatile unsigned*>(collision);
    *sentinel = 0x12345678;
    m.map(chunk, size, rw);
    check(!m.guard_window_enabled() && !m.guard_base() && !m.guard_limit() && !m.guard_contains(0, chunk) &&
          *sentinel == 0x12345678 && probe(base) == -1 && m.read<unsigned>(chunk) == 0, "late collision");
    mach_vm_deallocate(mach_task_self(), collision, size);
    host::remove_slab(probe_pc);
}
#endif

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
#if defined(__APPLE__) && defined(__aarch64__)
    signal_chain_test();
#endif
    access_test();
    discard_test();
    decommit_cost();
    ranges_test();
    translation_test();
    code_revision_test();
    image_revision_test();
    fault_table_test();
    atomic_test();
#if defined(__APPLE__) && defined(__aarch64__)
    guard_window_test();
#endif
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "memory: %s\n", e.what());
    return 1;
}
