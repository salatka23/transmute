// Fibers (CreateFiber(Ex), ConvertThreadToFiber(Ex), SwitchToFiber,
// DeleteFiber, ConvertFiberToThread) as described on Microsoft Learn.
//
// A fiber is a saved guest register file plus its own stack. The guest
// object is a page whose first pointer is the fiber parameter, so the
// GetFiberData/GetCurrentFiber intrinsics (TEB+0x20) work unchanged.
// A switch saves the caller's register file as it was on entry to the
// SwitchToFiber service (RSP at the return address) and loads the target's;
// completing the service then returns into the target. A fiber resumes at the
// same host callback depth it was suspended from.
#include "win64/runtime/runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
constexpr Va teb_fiber = 0x20, teb_base = 0x08, teb_limit = 0x10, teb_deallocation = 0x1478;

enum class FiberOp : std::uint8_t {
    None, Create, CreateEx, ConvertToFiber, ConvertToFiberEx, ConvertToThread, Switch, Delete
};

FiberOp classify(Name name) noexcept {
    switch (name.size()) {
    case 11:
        if (name == "CreateFiber") return FiberOp::Create;
        if (name == "DeleteFiber") return FiberOp::Delete;
        return FiberOp::None;
    case 13:
        if (name == "SwitchToFiber") return FiberOp::Switch;
        if (name == "CreateFiberEx") return FiberOp::CreateEx;
        return FiberOp::None;
    case 20:
        if (name == "ConvertThreadToFiber") return FiberOp::ConvertToFiber;
        if (name == "ConvertFiberToThread") return FiberOp::ConvertToThread;
        return FiberOp::None;
    case 22:
        if (name == "ConvertThreadToFiberEx") return FiberOp::ConvertToFiberEx;
        return FiberOp::None;
    default:
        return FiberOp::None;
    }
}

struct Fiber {
    Cpu cpu{};
    GuestThread::Stack stack{};
    Va base{}, limit{}, deallocation{};
    Va allocation{}, allocation_size{}; // object page plus stack, or the object page alone
    bool converted{};
};

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    __builtin_arm_isb(15);
#elif defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#endif
}

class StripedRWLock {
    static constexpr std::size_t stripe_count = 32;
    struct alignas(128) Stripe { std::atomic<std::uint32_t> readers{0}; };
    std::array<Stripe, stripe_count> stripes_{};
    alignas(128) std::atomic<bool> writer_active_{false};
    std::atomic<bool> writer_waiting_{false};
    std::mutex writer_mutex_;
    std::mutex wait_mutex_;
    std::condition_variable reader_cv_;
    std::condition_variable drain_cv_;

    static std::size_t own_stripe() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t slot = next.fetch_add(1, std::memory_order_relaxed) & (stripe_count - 1);
        return slot;
    }
    [[gnu::noinline]] void wait_for_writer() {
        std::unique_lock lk(wait_mutex_);
        reader_cv_.wait(lk, [&] { return !writer_active_.load(std::memory_order_acquire); });
    }
    [[gnu::noinline]] void wake_writer() {
        std::lock_guard lk(wait_mutex_);
        drain_cv_.notify_one();
    }

public:
    std::size_t lock_shared() {
        const auto idx = own_stripe();
        auto& s = stripes_[idx];
        for (;;) {
            if (writer_active_.load(std::memory_order_acquire)) { wait_for_writer(); continue; }
            s.readers.fetch_add(1, std::memory_order_seq_cst);
            if (!writer_active_.load(std::memory_order_seq_cst)) return idx;
            if (s.readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
            wait_for_writer();
        }
    }
    void unlock_shared(std::size_t idx) {
        if (stripes_[idx].readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
    }
    void lock() {
        writer_mutex_.lock();
        writer_active_.store(true, std::memory_order_seq_cst);
        for (auto& s : stripes_) {
            if (s.readers.load(std::memory_order_seq_cst) == 0) continue;
            for (unsigned spin = 0; spin < 200; ++spin) {
                if (s.readers.load(std::memory_order_acquire) == 0) break;
                cpu_relax();
            }
            if (s.readers.load(std::memory_order_acquire) != 0) {
                std::unique_lock lk(wait_mutex_);
                writer_waiting_.store(true, std::memory_order_seq_cst);
                drain_cv_.wait(lk, [&] { return s.readers.load(std::memory_order_seq_cst) == 0; });
                writer_waiting_.store(false, std::memory_order_relaxed);
            }
        }
    }
    void unlock() {
        {
            std::lock_guard lk(wait_mutex_);
            writer_active_.store(false, std::memory_order_release);
        }
        reader_cv_.notify_all();
        writer_mutex_.unlock();
    }
    struct ReadGuard {
        StripedRWLock& lock;
        std::size_t stripe;
        explicit ReadGuard(StripedRWLock& l) : lock(l), stripe(l.lock_shared()) {}
        ~ReadGuard() { lock.unlock_shared(stripe); }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    };
    struct WriteGuard {
        StripedRWLock& lock;
        bool held{true};
        explicit WriteGuard(StripedRWLock& l) : lock(l) { lock.lock(); }
        ~WriteGuard() { if (held) lock.unlock(); }
        void unlock() { if (held) { held = false; lock.unlock(); } }
        void relock() { if (!held) { lock.lock(); held = true; } }
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
    };
};

// Striped shared-read / exclusive-write fiber table with stable heap-owned
// Fiber records so concurrent SwitchToFiber calls on distinct host threads
// scale linearly with zero reader cache-line contention.
struct FiberTable {
    StripedRWLock lock;
    std::atomic<std::size_t> count{0};
    std::unordered_map<Va, std::unique_ptr<Fiber>> fibers;
};
FiberTable& fiber_table() {
    static FiberTable table;
    return table;
}

} // namespace

bool Runtime::fiber_export(std::string_view library, std::string_view name) {
    return (library == "kernel32.dll" || library == "kernelbase.dll") && classify(name) != FiberOp::None;
}

bool Runtime::is_fiber(Va teb) {
    auto& table = fiber_table();
    if (!table.count.load(std::memory_order_acquire)) return false;
    const auto current = memory_.read<Va>(teb + teb_fiber);
    if (!current) return false;
    StripedRWLock::ReadGuard guard(table.lock);
    return table.fibers.contains(current);
}

std::optional<Va> Runtime::fiber_api(std::string_view name, Call& c, GuestThread& t) {
    const auto op = classify(name);
    if (op == FiberOp::None) return std::nullopt;
    auto& table = fiber_table();
    const Va teb = t.cpu.gs_base;

    // Hot path: SwitchToFiber takes only a striped ReadGuard because each fiber
    // is executed by at most one thread at a time and Fiber pointers are stable.
    if (op == FiberOp::Switch) {
        const Va target = c.arg(0);
        const Va current = memory_.read<Va>(teb + teb_fiber);
        StripedRWLock::ReadGuard guard(table.lock);
        const auto cur_it = current ? table.fibers.find(current) : table.fibers.end();
        const auto dst_it = table.fibers.find(target);
        if (cur_it == table.fibers.end() || dst_it == table.fibers.end()) { c.error(87); return 0; }
        if (target == current) return 0;
        auto& saved = *cur_it->second;
        saved.cpu = t.cpu;
        saved.stack = t.stack;
        saved.base = memory_.read<Va>(teb + teb_base);
        saved.limit = memory_.read<Va>(teb + teb_limit);
        saved.deallocation = memory_.read<Va>(teb + teb_deallocation);
        const auto& next = *dst_it->second;
        const auto gs = t.cpu.gs_base, fs = t.cpu.fs_base;
        const auto processor = t.cpu.tsc_aux;
        t.cpu = next.cpu;
        t.cpu.gs_base = gs;
        t.cpu.fs_base = fs;
        t.cpu.tsc_aux = processor;
        t.stack = next.stack;
        memory_.write<Va>(teb + teb_base, next.base);
        memory_.write<Va>(teb + teb_limit, next.limit);
        memory_.write<Va>(teb + teb_deallocation, next.deallocation);
        memory_.write<Va>(teb + teb_fiber, target);
        return 0;
    }

    auto allocate = [&](Va bytes) -> Va {
        const std::array<Va, 4> args{0, bytes, 0x3000, 4}; // MEM_COMMIT|MEM_RESERVE, PAGE_READWRITE
        Call request(memory_, args);
        return vm_.dispatch("VirtualAlloc", request).value_or(0);
    };
    auto release = [&](Va address) {
        const std::array<Va, 3> args{address, 0, 0x8000}; // MEM_RELEASE
        Call request(memory_, args);
        vm_.dispatch("VirtualFree", request);
    };

    if (op == FiberOp::Create || op == FiberOp::CreateEx) {
        const bool extended = op == FiberOp::CreateEx;
        Va reserve = extended ? c.arg(1) : c.arg(0);
        const Va start = c.arg(extended ? 3 : 1), parameter = c.arg(extended ? 4 : 2);
        if (!start) { c.error(87); return 0; }
        if (!reserve) reserve = 1u << 20;
        reserve = std::clamp<Va>((reserve + 0xffff) & ~Va{0xffff}, 64u << 10, 256u << 20);
        Va exit_stub = 0;
        {
            std::lock_guard crt_lock(crt_mutex_);
            exit_stub = crt_data_["compat.fiber_exit"];
        }
        if (!exit_stub) {
            const Va registered = register_service("kernel32.dll", "ExitThread");
            std::lock_guard crt_lock(crt_mutex_);
            auto& slot = crt_data_["compat.fiber_exit"];
            if (!slot) slot = registered;
            exit_stub = slot;
        }
        const Va allocation = allocate(reserve + page_size);
        if (!allocation) { c.error(8); return 0; }
        // Object page at the bottom, then the stack growing down from the top.
        const Va object = allocation, bottom = allocation + page_size, top = allocation + page_size + reserve;
        memory_.write<Va>(object, parameter);
        auto fiber = std::make_unique<Fiber>();
        fiber->allocation = allocation;
        fiber->allocation_size = reserve + page_size;
        fiber->cpu.mxcsr = t.cpu.mxcsr;
        fiber->cpu.x87 = t.cpu.x87;
        fiber->cpu.rflags = 0x202;
        fiber->cpu.x87.control = 0x27f;
        // Completing SwitchToFiber pops the start address; the routine
        // then sees the exit stub as its return address and 32 home bytes.
        memory_.write<Va>(top - 48, start);
        memory_.write<Va>(top - 40, exit_stub);
        fiber->cpu.gpr[Rsp] = top - 48;
        fiber->cpu.gpr[Rcx] = parameter;
        fiber->stack = {bottom, top, bottom, 0, false};
        fiber->base = top;
        fiber->limit = bottom;
        fiber->deallocation = bottom;
        StripedRWLock::WriteGuard guard(table.lock);
        table.fibers.emplace(object, std::move(fiber));
        table.count.fetch_add(1, std::memory_order_release);
        return object;
    }

    StripedRWLock::WriteGuard guard(table.lock);
    const Va current = memory_.read<Va>(teb + teb_fiber);
    const bool on_fiber = current && table.fibers.contains(current);

    if (op == FiberOp::ConvertToFiber || op == FiberOp::ConvertToFiberEx) {
        if (on_fiber) { c.error(1280); return 0; } // ERROR_ALREADY_FIBER
        guard.unlock();
        const Va object = allocate(page_size);
        if (!object) { c.error(8); return 0; }
        memory_.write<Va>(object, c.arg(0));
        auto fiber = std::make_unique<Fiber>();
        fiber->converted = true;
        fiber->allocation = object;
        fiber->allocation_size = page_size;
        guard.relock();
        table.fibers.emplace(object, std::move(fiber));
        table.count.fetch_add(1, std::memory_order_release);
        memory_.write<Va>(teb + teb_fiber, object);
        return object;
    }
    if (op == FiberOp::ConvertToThread) {
        if (!on_fiber) { c.error(1281); return 0; } // ERROR_ALREADY_THREAD
        auto it = table.fibers.find(current);
        const bool converted = it->second->converted;
        const Va allocation = it->second->allocation;
        table.fibers.erase(it);
        table.count.fetch_sub(1, std::memory_order_release);
        memory_.write<Va>(teb + teb_fiber, 0);
        guard.unlock();
        if (converted) release(allocation);
        return 1;
    }
    // DeleteFiber
    const Va target = c.arg(0);
    auto found = table.fibers.find(target);
    if (found == table.fibers.end()) { c.error(87); return 0; }
    if (target == current) {
        // The running fiber deleting itself ends its thread.
        guard.unlock();
        t.cpu.gpr[Rcx] = 0;
        return tls_api("ExitThread", c, t);
    }
    const Va allocation = found->second->allocation;
    table.fibers.erase(found);
    table.count.fetch_sub(1, std::memory_order_release);
    guard.unlock();
    release(allocation);
    return 0;
}

} // namespace transmute::win64
