#include "win64/host/darwin/guard_faults.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <new>
#include <thread>

#if defined(__APPLE__) && defined(__aarch64__)
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>
#endif

namespace transmute::win64::host {
namespace {

struct Slab {
    std::uintptr_t base;
    std::size_t size, capacity;
    GuardFaultSite* sites;
    std::atomic<std::size_t> count{};

    ~Slab() { delete[] sites; }
};

// At most 1 GiB / 64 KiB arenas in the process JIT mapping. Never move a
// live slot while a reader might be scanning it. Only writers take the lock.
constexpr std::size_t max_slabs = 16384;
constinit std::atomic<Slab*> slabs[max_slabs]{};
constinit std::atomic<std::size_t> extent{}, generation{}, readers[2]{};
static_assert(std::atomic<Slab*>::is_always_lock_free && std::atomic<std::size_t>::is_always_lock_free);
// Lives as long as the slab registry. No destructor to register at launch.
[[clang::no_destroy]] constinit std::mutex writers;

void replace(std::size_t index, Slab* next) noexcept {
    // Flip after unpublishing. With seq_cst reader admission and pointer
    // loads, only readers in the old generation could see the old pointer.
    // New lookups can proceed without delaying reclamation.
    if (auto* old = slabs[index].exchange(next)) {
        const auto previous = generation.fetch_xor(1);
        while (readers[previous].load()) std::this_thread::yield();
        delete old;
    }
}

#if defined(__APPLE__) && defined(__aarch64__)
struct sigaction previous_segv{}, previous_bus{};

void fault_handler(int signal, siginfo_t* info, void* context) {
    auto& pc = static_cast<ucontext_t*>(context)->uc_mcontext->__ss.__pc;
    if (const auto redirect = lookup_fault_redirect(pc)) {
        pc = redirect;
        return;
    }
    const auto& previous = signal == SIGSEGV ? previous_segv : previous_bus;
    if (previous.sa_handler == SIG_IGN) return;
    if (previous.sa_handler == SIG_DFL) {
        // Restore the default action and deliver to this same thread.
        if (sigaction(signal, &previous, nullptr) || raise(signal)) _exit(128 + signal);
    } else if (previous.sa_flags & SA_SIGINFO) {
        previous.sa_sigaction(signal, info, context);
    } else {
        previous.sa_handler(signal);
    }
}
#endif

} // namespace

bool add_slab(std::uintptr_t base, std::size_t size, std::span<const GuardFaultSite> sites) {
    if (!base || (base & 3) || size < 4 || size > UINTPTR_MAX - base || sites.empty()) return false;
    for (std::size_t i = 0; i < sites.size(); ++i) {
        const auto [pc, slow] = sites[i];
        if (((pc | slow) & 3) || pc > size - 4 || slow > size - 4 || pc == slow ||
            (i && sites[i - 1].fault_pc_off >= pc)) return false;
    }

    std::lock_guard lock(writers);
    const auto limit = extent.load();
    auto slot = limit;
    Slab* old = nullptr;
    // Consecutive publications normally append to the newest arena.
    for (std::size_t i = limit; i-- > 0;) {
        auto* slab = slabs[i].load();
        if (!slab) {
            if (slot == limit) slot = i;
        } else if (slab->base == base && slab->size == size) {
            old = slab;
            slot = i;
            break;
        } else if (base < slab->base + slab->size && slab->base < base + size) {
            return false;
        }
    }
    if (slot == max_slabs) return false;
    const auto count = old ? old->count.load() : 0;
    if (count && old->sites[count - 1].fault_pc_off >= sites.front().fault_pc_off) return false;
    const auto total = count + sites.size();
    if (old && total <= old->capacity) {
        std::copy(sites.begin(), sites.end(), old->sites + count);
        old->count.store(total, std::memory_order_release);
    } else {
        // Avoid copying the growing site list and waiting for readers on
        // each of the first preload batches. The array is uninitialized,
        // so only published records touch physical pages.
        const auto initial = std::min<std::size_t>(size / 256, 32768);
        const auto capacity = std::max({total, count * 2, initial});
        auto* next = new (std::nothrow) Slab{base, size, capacity, nullptr};
        if (!next) return false;
        next->sites = new (std::nothrow) GuardFaultSite[capacity];
        if (!next->sites) {
            delete next;
            return false;
        }
        if (old) std::copy_n(old->sites, count, next->sites);
        std::copy(sites.begin(), sites.end(), next->sites + count);
        next->count.store(total, std::memory_order_relaxed);
        replace(slot, next);
        if (slot == limit) extent.store(limit + 1);
    }
    return true;
}

void remove_slab(std::uintptr_t base) noexcept {
    std::lock_guard lock(writers);
    auto limit = extent.load();
    for (std::size_t i = 0; i < limit; ++i) {
        auto* slab = slabs[i].load();
        if (!slab || slab->base != base) continue;
        replace(i, nullptr);
        while (limit && !slabs[limit - 1].load()) --limit;
        extent.store(limit);
        return;
    }
}

std::uintptr_t lookup_fault_redirect(std::uintptr_t pc) noexcept {
    // Recheck admission before dereferencing any slab. A signal interrupting
    // publication never has to wait for the interrupted thread.
    auto group = generation.load();
    for (;;) {
        readers[group].fetch_add(1);
        const auto current = generation.load();
        if (group == current) break;
        readers[group].fetch_sub(1);
        group = current;
    }
    std::uintptr_t redirect = 0;
    const auto limit = extent.load();
    for (std::size_t i = 0; i < limit; ++i) {
        const auto* slab = slabs[i].load();
        if (!slab || pc - slab->base >= slab->size) continue;
        const auto offset = pc - slab->base;
        // A published slab is never empty. Select the last candidate
        // at or below pc, keeping the loop trip count independent of pc.
        auto count = slab->count.load(std::memory_order_acquire);
        const auto* site = slab->sites;
        while (count > 1) {
            const auto half = count / 2;
            if (site[half].fault_pc_off <= offset) site += half;
            count -= half;
        }
        if (site->fault_pc_off == offset) redirect = slab->base + site->slow_stub_off;
        break;
    }
    readers[group].fetch_sub(1);
    return redirect;
}

bool install_signal_handlers() noexcept {
#if defined(__APPLE__) && defined(__aarch64__)
    static const bool installed = [] {
        // Initialize both chain targets before either handler can run.
        if (sigaction(SIGSEGV, nullptr, &previous_segv) || sigaction(SIGBUS, nullptr, &previous_bus))
            return false;
        struct sigaction action{};
        action.sa_sigaction = fault_handler;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        action.sa_mask = previous_segv.sa_mask;
        if (sigaction(SIGSEGV, &action, nullptr)) return false;
        action.sa_mask = previous_bus.sa_mask;
        if (!sigaction(SIGBUS, &action, nullptr)) return true;
        sigaction(SIGSEGV, &previous_segv, nullptr);
        return false;
    }();
    return installed;
#else
    return false;
#endif
}

} // namespace transmute::win64::host
