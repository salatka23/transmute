#include "win64/runtime/once.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <condition_variable>

namespace transmute::win64 {
namespace {

struct OnceWaiter {
    const InitOnce* owner{};
    Va address{};
    std::condition_variable* cv{};
    OnceWaiter* prev{};
    OnceWaiter* next{};
    bool linked{};
};

// Per-InitOnce intrusive waiter registry guarded by each InitOnce's own
// mutex_ (all callers hold mutex_ on the same `owner`, and only access nodes
// belonging to their bucket). Using a per-thread condvar wakes only threads
// waiting on the exact completed INIT_ONCE instead of thundering-herd
// broadcasting `changed_` across unrelated INIT_ONCE initializations.
struct WaiterRegistry {
    std::mutex lock;
    OnceWaiter* head{};
    OnceWaiter* tail{};

    void link(OnceWaiter& w) noexcept {
        std::lock_guard g(lock);
        w.prev = tail;
        w.next = nullptr;
        if (tail) tail->next = &w;
        else head = &w;
        tail = &w;
        w.linked = true;
    }
    void unlink(OnceWaiter& w) noexcept {
        std::lock_guard g(lock);
        if (!w.linked) return;
        if (w.prev) w.prev->next = w.next;
        else head = w.next;
        if (w.next) w.next->prev = w.prev;
        else tail = w.prev;
        w.prev = w.next = nullptr;
        w.linked = false;
    }
    void wake(const InitOnce* owner, Va address) noexcept {
        std::lock_guard g(lock);
        for (auto* w = head; w; w = w->next) {
            if (w->owner == owner && w->address == address) w->cv->notify_one();
        }
    }
    void wake_all(const InitOnce* owner) noexcept {
        std::lock_guard g(lock);
        for (auto* w = head; w; w = w->next) {
            if (w->owner == owner) w->cv->notify_one();
        }
    }
};

WaiterRegistry& waiter_registry() {
    static WaiterRegistry registry;
    return registry;
}

std::condition_variable& once_wait_cv() {
    thread_local std::condition_variable cv;
    return cv;
}

} // namespace

bool InitOnce::supports(std::string_view name) {
    if (name.size() < 16 || !name.starts_with("InitOnce")) return false;
    switch (name[8]) {
    case 'E': return name == "InitOnceExecuteOnce";
    case 'B': return name == "InitOnceBeginInitialize";
    case 'C': return name == "InitOnceComplete";
    case 'I': return name == "InitOnceInitialize";
    default: return false;
    }
}

void InitOnce::request_stop() {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    waiter_registry().wake_all(this);
    changed_.notify_all();
}

std::optional<Va> InitOnce::dispatch(std::string_view name, Call& c, Va thread) {
    if (!supports(name)) return std::nullopt;
    constexpr unsigned check = 1, asynchronous = 2, failed = 4;
    constexpr Va sync_pending = 1, complete = 2, async_pending = 3;
    // High bit of the owner slot marks that at least one waiter slept on this
    // INIT_ONCE, avoiding unnecessary condvar wakeups on uncontended runs.
    constexpr Va has_waiter = Va{1} << 63;

    const Va once = c.arg(0);
    auto& memory = c.memory;
    auto fail = [&](unsigned code = 87) -> Va { c.error(code); return 0; };
    if (!once || (once & (sizeof(Va) - 1))) return fail();

    const char op = name[8];
    const bool execute = op == 'E';
    const bool begin = op == 'B';
    if (execute || begin) {
        const auto flags = execute ? 0u : static_cast<unsigned>(c.arg(1));
        if ((flags != 0 && flags != check && flags != asynchronous) ||
            (execute ? !c.arg(1) : !c.arg(2))) return fail();
        // Lock-free acquire fast path for completed one-time initializations
        // and non-blocking INIT_ONCE_CHECK_ONLY queries. Memory::read/write
        // provide acquire/release ordering in ordered mode.
        const auto state = memory.read<Va>(once);
        if ((state & 3) == complete) {
            const auto pending = execute ? 0 : c.arg(2);
            const auto output = c.arg(3);
            if (pending) memory.write<unsigned>(pending, 0);
            if (output) memory.write(output, state & ~Va{3});
            return 1;
        }
        if (flags == check) return fail(31);
    }

    std::unique_lock lock(mutex_);
    auto publish = [&](Va value) {
        memory.write(once, value);
        bool wake = false;
        if (const auto it = owners_.find(once); it != owners_.end()) {
            wake = (it->second & has_waiter) != 0;
            owners_.erase(it);
        }
        if (wake) waiter_registry().wake(this, once);
    };
    if (op == 'I') {
        publish(0);
        return 0;
    }
    const auto flags = execute ? 0u : static_cast<unsigned>(c.arg(1));
    if (op == 'C') {
        const auto state = memory.read<Va>(once);
        const auto context = c.arg(2);
        if ((context & 3) || (flags == failed && context) ||
            (flags != 0 && flags != failed && flags != asynchronous)) return fail();
        if (!state && flags == failed) return fail(31); // nothing was begun
        if (state != (flags == asynchronous ? async_pending : sync_pending)) return fail();
        publish(flags == failed ? 0 : context | complete);
        return 1;
    }

    const auto output = c.arg(3);
    const auto pending = execute ? 0 : c.arg(2);
    for (;;) {
        const auto state = memory.read<Va>(once);
        if ((state & 3) == complete) {
            if (pending) memory.write<unsigned>(pending, 0);
            if (output) memory.write(output, state & ~Va{3});
            return 1;
        }
        if (flags == check) return fail(31);
        if (!state || (state == async_pending && flags == asynchronous)) {
            if (pending) memory.write<unsigned>(pending, 1);
            if (flags == asynchronous) {
                memory.write(once, async_pending);
                return 1;
            }
            memory.write(once, sync_pending);
            owners_[once] = thread & ~has_waiter;
            if (!execute) return 1;
            break;
        }
        const auto it = owners_.find(once);
        if (state != sync_pending || flags == asynchronous || it == owners_.end())
            return fail();
        if ((it->second & ~has_waiter) == (thread & ~has_waiter)) return fail(1131); // recursive synchronous attempt
        if (stopping_) return fail(995);
        it->second |= has_waiter;
        auto& cv = once_wait_cv();
        OnceWaiter waiter{this, once, &cv};
        waiter_registry().link(waiter);
        struct Unlink {
            OnceWaiter& w;
            ~Unlink() { waiter_registry().unlink(w); }
        } unlink_guard{waiter};
        cv.wait(lock);
    }

    // The callback gets the caller's own context pointer, and sees what is
    // stored there. Without one it still gets somewhere to write.
    // Never hold the process monitor across guest code. Other objects can
    // finish, including an independently initialized object in this callback.
    lock.unlock();
    Va slot = 0, context = 0;
    bool ok = false;
    try {
        if (!output) slot = vm_.allocate(sizeof(Va), true);
        if (const auto target = output ? output : slot) {
            ok = static_cast<unsigned>(c.callback(c.arg(1), std::array<Va, 3>{once, c.arg(2), target})) != 0;
            context = memory.read<Va>(target);
        }
        if (slot) vm_.release(slot);
    } catch (...) {
        if (slot) vm_.release(slot);
        lock.lock();
        publish(0);
        throw;
    }
    lock.lock();
    if (!ok || (context & 3)) {
        publish(0);
        if (!output && !slot) return fail(8);
        if (ok) return fail();
        return 0; // callback's last error belongs to the guest
    }
    publish(context | complete);
    return 1;
}

} // namespace transmute::win64
