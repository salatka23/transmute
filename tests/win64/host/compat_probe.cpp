// Optional macOS 27 SDK probe. Run probes in throwaway child processes so
// ABI state, address layout and thread memory ordering never reach the host.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/SecTask.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/arch/arm64.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <initializer_list>

extern char** environ;

namespace {

void print_entitlement(SecTaskRef self, CFStringRef key, const char* label) {
    CFErrorRef error{};
    auto* value = SecTaskCopyValueForEntitlement(self, key, &error);
    std::printf("%s=%s error=%ld\n", label,
                value ? (CFEqual(value, kCFBooleanTrue) ? "yes" : "other") : "absent",
                error ? static_cast<long>(CFErrorGetCode(error)) : 0L);
    if (error) CFRelease(error);
    if (value) CFRelease(value);
}

void trap(int signal) {
    // No OS/library calls in x18 mode, apart from the two switches.
    if (os_custom_x18_abi_enabled()) os_set_custom_x18_abi_enabled(false);
    _exit(128 + signal);
}

int child(const char* mode) {
    if (!std::strcmp(mode, "pages")) {
        std::printf("child_page_size=%d\n", getpagesize());
        return 0;
    }
    if (!std::strcmp(mode, "layout")) {
        mach_vm_address_t va = 0x7ffe0000;
        const auto size = static_cast<mach_vm_size_t>(getpagesize());
        // VM_FLAGS_FIXED without VM_FLAGS_OVERWRITE never replaces a mapping.
        auto kr = mach_vm_allocate(mach_task_self(), &va, size, VM_FLAGS_FIXED);
        std::printf("KUSER_SHARED_DATA_address_0x7ffe0000=%d (%s)\n", kr, mach_error_string(kr));
        if (kr == KERN_SUCCESS) mach_vm_deallocate(mach_task_self(), va, size);
        return 0;
    }
    for (auto sig : {SIGTRAP, SIGILL, SIGABRT}) signal(sig, trap);
    if (!std::strcmp(mode, "tso")) {
        const auto kr = thread_set_x86_64_compat(1);
        const auto restore = kr == KERN_SUCCESS ? thread_set_x86_64_compat(0) : -1;
        std::printf("thread_set_x86_64_compat(1)=%d (%s) restore(-1=unused)=%d\n", kr, mach_error_string(kr), restore);
        return 0;
    }
    if (!std::strcmp(mode, "x18")) {
        if (os_custom_x18_abi_enabled()) return 2;
        os_set_custom_x18_abi_enabled(true);
        const bool active = os_custom_x18_abi_enabled();
        os_set_custom_x18_abi_enabled(false);
        std::printf("os_set_custom_x18_abi_enabled=%d restored=%d\n", active, !os_custom_x18_abi_enabled());
        return 0;
    }
    return 2;
}

void probe(const char* executable, const char* mode, bool use_4k = false) {
    posix_spawnattr_t attr{};
    int error = posix_spawnattr_init(&attr);
    if (error) {
        std::printf("%s init: %d (%s)\n", mode, error, std::strerror(error));
        return;
    }
    if (use_4k) {
        error = posix_spawnattr_set_4k_page_size_np(&attr);
        std::printf("posix_spawnattr_set_4k_page_size_np=%d\n", error);
    }
    pid_t pid{};
    char* args[]{const_cast<char*>(executable), const_cast<char*>(mode), nullptr};
    if (!error) error = posix_spawn(&pid, executable, nullptr, &attr, args, environ);
    posix_spawnattr_destroy(&attr);
    if (error) {
        std::printf("%s spawn=%d (%s)\n", mode, error, std::strerror(error));
        return;
    }
    int status{};
    pid_t result;
    do { result = waitpid(pid, &status, 0); } while (result == -1 && errno == EINTR);
    if (result == -1) std::perror("waitpid");
    else if (WIFSIGNALED(status)) std::printf("%s killed_signal=%d\n", mode, WTERMSIG(status));
    else if (WEXITSTATUS(status) >= 128) std::printf("%s trapped_signal=%d\n", mode, WEXITSTATUS(status) - 128);
    else std::printf("%s exit=%d\n", mode, WEXITSTATUS(status));
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 2) return child(argv[1]);
    std::printf("host_page_size=%d os_cross_arch_is_supported(x86_64)=%d\n", getpagesize(),
                os_cross_arch_is_supported(OS_CROSS_ARCH_X86_64));
    auto self = SecTaskCreateFromSelf(nullptr);
    if (!self) return 1;
    print_entitlement(self, CFSTR("com.apple.developer.cross-architecture-support"), "cross-architecture-support");
    print_entitlement(self, CFSTR("com.apple.developer.cross-architecture-support-unmanaged"),
                      "cross-architecture-support-unmanaged");
    CFRelease(self);
    probe(argv[0], "pages", true);
    probe(argv[0], "tso");
    probe(argv[0], "x18");
    probe(argv[0], "layout");
    if (argc == 3 && !std::strcmp(argv[1], "--layout")) {
        std::puts("x86_64_layout_emulation + 64 KiB PAGEZERO");
        probe(argv[2], "layout");
        probe(argv[2], "pages", true);
    }
}
