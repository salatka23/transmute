#include <pthread.h>
#include "win64/host/darwin/jit_arena.hpp"

#include <mach/arm/thread_status.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace {

enum class Probe { read, write, illegal };
// Standalone probe only. No process-wide signal handlers in the runtime.
alignas(16) std::byte signal_stack[SIGSTKSZ];
sigjmp_buf checkpoint;
volatile sig_atomic_t armed, received, code, alternate, writing;
std::atomic<std::uintptr_t> pc, fault_address;
static_assert(std::atomic<std::uintptr_t>::is_always_lock_free);

void handler(int signal, siginfo_t* info, void* raw) {
    if (!armed) _exit(128 + signal);
    const auto* context = static_cast<ucontext_t*>(raw)->uc_mcontext;
    const auto sp = reinterpret_cast<std::uintptr_t>(&signal);
    const auto low = reinterpret_cast<std::uintptr_t>(signal_stack);
    alternate = sp >= low && sp < low + sizeof(signal_stack);
    received = signal;
    code = info->si_code;
    fault_address.store(reinterpret_cast<std::uintptr_t>(info->si_addr), std::memory_order_relaxed);
    pc.store(arm_thread_state64_get_pc(context->__ss), std::memory_order_relaxed);
    writing = !!(context->__es.__esr & (1u << 6)); // Data Abort WnR
    armed = 0;
    siglongjmp(checkpoint, 1);
}

bool install_handlers() {
    stack_t alternate_stack{};
    alternate_stack.ss_sp = signal_stack;
    alternate_stack.ss_size = sizeof(signal_stack);
    if (sigaltstack(&alternate_stack, nullptr)) return false;
    struct sigaction action{};
    action.sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (auto signal : {SIGSEGV, SIGBUS, SIGILL})
        if (sigaction(signal, &action, nullptr)) return false;
    return true;
}

bool expect_fault(const char* label, Probe operation, const void* address, int expected) {
    if (sigsetjmp(checkpoint, 1) == 0) {
        armed = 1;
        switch (operation) {
        case Probe::read: __asm__ volatile ("ldrb wzr, [%0]" :: "r"(address) : "memory"); break;
        case Probe::write: __asm__ volatile ("strb wzr, [%0]" :: "r"(address) : "memory"); break;
        case Probe::illegal: __asm__ volatile ("udf #0"); break;
        }
        armed = 0;
        std::fprintf(stderr, "%s did not fault\n", label);
        return false;
    }
    const auto expected_address = operation == Probe::illegal ? pc.load() : reinterpret_cast<std::uintptr_t>(address);
    std::printf("%s signal=%d code=%d altstack=%d write=%d address_ok=%d\n",
                label, received, code, alternate, writing, fault_address == expected_address);
    return expected == received && alternate && pc && expected_address == fault_address &&
           (operation == Probe::illegal || (operation == Probe::write) == writing);
}

} // namespace

int main() {
    const auto size = static_cast<std::size_t>(getpagesize());
    auto* pages = static_cast<std::byte*>(mmap(nullptr, 2 * size, PROT_NONE,
                                               MAP_ANON | MAP_PRIVATE, -1, 0));
    if (pages == MAP_FAILED || !install_handlers()) {
        std::perror("fault probe initialization");
        return 1;
    }
    transmute::win64::JitArena arena;
    const std::uint32_t answer[]{0x52800540, 0xd65f03c0}; // mov w0,#42; ret
    const auto* entry = arena.publish(answer);
    const auto run = std::bit_cast<int(*)()>(entry);
    const auto start = std::chrono::steady_clock::now();
    if (run() != 42) return 1;
    // Virtualized hosts have no per-thread JIT write protection: their
    // MAP_JIT pages stay writable, so only real hardware can check the fault.
    if (pthread_jit_write_protect_supported_np()) {
        if (!expect_fault("jit-rx", Probe::write, entry, SIGBUS) || run() != 42) return 1;
    } else {
        std::printf("jit-rx skipped: no per-thread JIT write protection (virtualized host)\n");
    }
    if (!expect_fault("guard", Probe::read, pages + 31, SIGBUS)) return 1;
    if (mprotect(pages, size, PROT_READ | PROT_WRITE)) return 1;
    pages[31] = std::byte{17};
    if (mprotect(pages, size, PROT_READ)) return 1;
    if (!expect_fault("smc", Probe::write, pages + 31, SIGBUS) || pages[31] != std::byte{17}) return 1;
    if (munmap(pages, 2 * size)) return 1;
    if (!expect_fault("unmapped", Probe::read, pages, SIGSEGV)) return 1;
    if (!expect_fault("udf", Probe::illegal, nullptr, SIGILL)) return 1;
    std::printf("five_faults_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
}
