// Thread pool services built on ThreadPool (thread_pool.cpp), from the
// Microsoft Learn threadpoolapiset.h reference:
//  - Actions that a callback asks for on its return. They run on the
//    callback's own guest thread, which owns the locks they release.
//  - Asynchronous I/O callbacks. One completion port serves all pool I/O
//    objects; its guest threads wait on it and grow while callbacks block.
//  - NTDLL's Tp* functions, which KERNEL32 wraps on Windows.
#include "win64/runtime/service_util.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <unordered_map>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Context = CoreOps::Context;
constexpr std::string_view K = "kernel32.dll", T = "ntdll.dll", P = "pool.service";
constexpr unsigned invalid_parameter = 87;
constexpr Va status_invalid_parameter = 0xc000000d;

// Process-wide count of registered WhenCallbackReturns actions across live
// PoolState instances so callback_returned() skips core_mutex_ and s.mutex on
// every thread/callback exit when no return action is pending.
std::atomic<std::uint32_t> pending_return_actions{0};

struct Action {
    std::string_view name;
    std::vector<Va> args;
};
struct Io {
    Va file{}, callback{}, context{};
    bool legacy{};      // BindIoCompletionCallback: (error, bytes, overlapped)
    bool native{};      // TpAllocIoCompletion: an IO_STATUS_BLOCK pointer replaces error and bytes
    unsigned expected{}, running{}, waiters{};
    bool closed{};
};
struct PoolState {
    std::mutex mutex;
    std::condition_variable io_changed;
    std::unordered_map<Va, std::vector<Action>> actions; // by callback instance
    std::unordered_map<Va, std::shared_ptr<Io>> io;      // by completion key
    std::unordered_map<Va, std::array<Va, 2>> stacks;    // reserve and commit, by pool
    Va port{}, next = 0x54000000, instance = 0x55000000;
    unsigned idle{}, threads{};

    ~PoolState() {
        std::uint32_t leftover = 0;
        for (const auto& [_, list] : actions) leftover += static_cast<std::uint32_t>(list.size());
        if (leftover) pending_return_actions.fetch_sub(leftover, std::memory_order_release);
    }
};
PoolState& pool_state(std::mutex& guard, std::map<std::string, std::shared_ptr<void>, std::less<>>& states) {
    std::lock_guard lock(guard);
    if (const auto it = states.find(std::string_view("pool")); it != states.end() && it->second)
        return *std::static_pointer_cast<PoolState>(it->second);
    auto created = std::make_shared<PoolState>();
    auto& ref = *created;
    states.insert_or_assign(std::string("pool"), std::move(created));
    return ref;
}
Va status_of(unsigned error) {
    switch (error) {
    case 0: return 0;
    case 6: return 0xc0000008;   // STATUS_INVALID_HANDLE
    case 8: return 0xc0000017;   // STATUS_NO_MEMORY
    case 998: return 0xc0000005; // STATUS_ACCESS_VIOLATION
    default: return status_invalid_parameter;
    }
}

} // namespace

void CoreOps::callback_returned(Runtime& runtime, GuestThread& thread, Va instance) {
    if (!pending_return_actions.load(std::memory_order_acquire)) return;
    auto& s = pool_state(runtime.core_mutex_, runtime.core_state_);
    std::vector<Action> actions;
    {
        std::lock_guard lock(s.mutex);
        const auto it = s.actions.find(instance);
        if (it == s.actions.end()) return;
        actions = std::move(it->second);
        s.actions.erase(it);
        if (!actions.empty())
            pending_return_actions.fetch_sub(static_cast<std::uint32_t>(actions.size()), std::memory_order_release);
    }
    const auto module = runtime.load(thread, K, true);
    for (const auto& action : actions) thread.call(runtime.resolve(thread, module, action.name, 0, true), action.args);
}

std::span<const CoreOps::Entry> CoreOps::pool() {
    static constexpr auto state = [](Context& x) -> PoolState& { return pool_state(x.r.core_mutex_, x.r.core_state_); };
    static constexpr auto later = [](Context& x, std::string_view name, std::vector<Va> args) -> Va {
        if (!x.arg(0)) return 0;
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        s.actions[x.arg(0)].push_back({name, std::move(args)});
        pending_return_actions.fetch_add(1, std::memory_order_release);
        return 0;
    };
    static constexpr Handler set_event = [](Context& x) { return later(x, "SetEvent", {x.arg(1)}); };
    static constexpr Handler release_semaphore = [](Context& x) { return later(x, "ReleaseSemaphore", {x.arg(1), x.arg32(2), 0}); };
    static constexpr Handler release_mutex = [](Context& x) { return later(x, "ReleaseMutex", {x.arg(1)}); };
    static constexpr Handler leave_section = [](Context& x) { return later(x, "LeaveCriticalSection", {x.arg(1)}); };
    static constexpr Handler free_library = [](Context& x) { return later(x, "FreeLibrary", {x.arg(1)}); };

    static constexpr auto start_thread = [](Context& x) -> bool {
        const auto entry = x.r.register_service(P, "wait", false);
        const auto thread = invoke(x, K, "CreateThread", {0, 0, entry, 0, 0, 0});
        if (!thread) return false;
        invoke(x, K, "CloseHandle", {thread});
        return true;
    };
    // Attach a file to the pool's completion port under a new key.
    static constexpr auto attach = [](Context& x, std::shared_ptr<Io> io) -> Va {
        auto& s = state(x);
        Va port, key;
        bool start;
        {
            std::lock_guard lock(s.mutex);
            port = s.port;
        }
        if (!port) {
            port = invoke(x, K, "CreateIoCompletionPort", {~Va{}, 0, 0, 0});
            if (!port) return 0;
            std::lock_guard lock(s.mutex);
            if (s.port) port = s.port; // another thread was first; its port serves both
            else s.port = port;
        }
        {
            std::lock_guard lock(s.mutex);
            key = s.next += 16;
            s.io.emplace(key, io);
            start = !s.threads;
            if (start) { ++s.threads; ++s.idle; }
        }
        if ((start && !start_thread(x)) || !invoke(x, K, "CreateIoCompletionPort", {io->file, port, key, 0})) {
            const auto error = x.c.error();
            std::lock_guard lock(s.mutex);
            s.io.erase(key);
            x.c.error(error);
            return 0;
        }
        return key;
    };
    static constexpr Handler io_start = [](Context& x) -> Va {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        if (const auto it = s.io.find(x.arg(0)); it != s.io.end() && !it->second->legacy) ++it->second->expected;
        return 0;
    };
    static constexpr Handler io_cancel = [](Context& x) -> Va {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        if (const auto it = s.io.find(x.arg(0)); it != s.io.end() && !it->second->legacy) {
            auto& io = *it->second;
            if (io.expected) {
                --io.expected;
                if (io.waiters && !io.expected && !io.running) s.io_changed.notify_all();
            }
        }
        return 0;
    };
    static constexpr Handler io_close = [](Context& x) -> Va {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        if (const auto it = s.io.find(x.arg(0)); it != s.io.end() && !it->second->legacy) {
            auto& io = *it->second;
            io.closed = true;
            if (!io.expected && !io.running) s.io.erase(it);
        }
        return 0;
    };
    static constexpr Handler io_wait = [](Context& x) -> Va {
        auto& s = state(x);
        std::unique_lock lock(s.mutex);
        const auto it = s.io.find(x.arg(0));
        if (it == s.io.end() || it->second->legacy) return 0;
        auto io = it->second;
        if (x.arg32(1)) io->expected = 0; // cancel callbacks that have not started
        if (!io->expected && !io->running) return 0;
        ++io->waiters;
        struct Guard {
            Io& target;
            ~Guard() { --target.waiters; }
        } guard{*io};
        for (;;) {
            if (x.arg32(1)) io->expected = 0;
            if (!io->expected && !io->running) return 0;
            if (x.t.exited || x.c.stopping()) return 0;
            s.io_changed.wait_for(lock, std::chrono::milliseconds(5));
        }
    };
    static constexpr auto io_create = [](Context& x, Va file, Va callback, Va context, bool native) -> Va {
        if (!callback) { x.c.error(invalid_parameter); return 0; }
        auto io = std::make_shared<Io>();
        io->file = file; io->callback = callback; io->context = context; io->native = native;
        return attach(x, std::move(io));
    };

    // Tp* object constructors: (output, ..., environment) -> NTSTATUS.
    static constexpr auto make = [](Context& x, std::string_view name, std::initializer_list<Va> args) -> Va {
        const auto saved = x.c.error();
        const auto object = invoke(x, K, name, args);
        const auto error = x.c.error();
        x.c.error(saved);
        if (!object) return status_of(error ? error : invalid_parameter);
        x.m.write<Va>(x.arg(0), object);
        return 0;
    };
    static constexpr auto forward = [](Context& x, std::string_view name, unsigned count) -> Va {
        const std::array<Va, 4> a{x.arg(0), x.arg(1), x.arg(2), x.arg(3)};
        const auto module = x.r.load(x.t, K, true);
        return x.c.callback(x.r.resolve(x.t, module, name, 0, true), std::span(a).first(count));
    };

    static constexpr Entry entries[]{
        {K, "SetEventWhenCallbackReturns", set_event}, {T, "TpCallbackSetEventOnCompletion", set_event},
        {K, "ReleaseSemaphoreWhenCallbackReturns", release_semaphore},
        {T, "TpCallbackReleaseSemaphoreOnCompletion", release_semaphore},
        {K, "ReleaseMutexWhenCallbackReturns", release_mutex}, {T, "TpCallbackReleaseMutexOnCompletion", release_mutex},
        {K, "LeaveCriticalSectionWhenCallbackReturns", leave_section},
        {T, "TpCallbackLeaveCriticalSectionOnCompletion", leave_section},
        {K, "FreeLibraryWhenCallbackReturns", free_library}, {T, "TpCallbackUnloadDllOnCompletion", free_library},

        {K, "CreateThreadpoolIo", [](Context& x) -> Va {
            // (file, callback, context, environment)
            return io_create(x, x.arg(0), x.arg(1), x.arg(2), false);
        }},
        {K, "BindIoCompletionCallback", [](Context& x) -> Va {
            // (file, routine, flags)
            if (!x.arg(1)) return x.fail(invalid_parameter);
            auto io = std::make_shared<Io>();
            io->file = x.arg(0); io->callback = x.arg(1); io->legacy = true;
            return attach(x, std::move(io)) ? 1 : 0;
        }},
        {K, "StartThreadpoolIo", io_start}, {T, "TpStartAsyncIoOperation", io_start},
        {K, "CancelThreadpoolIo", io_cancel}, {T, "TpCancelAsyncIoOperation", io_cancel},
        {K, "CloseThreadpoolIo", io_close}, {T, "TpReleaseIoCompletion", io_close},
        {K, "WaitForThreadpoolIoCallbacks", io_wait}, {T, "TpWaitForIoCompletion", io_wait},
        {T, "TpAllocIoCompletion", [](Context& x) -> Va {
            // (output, file, callback, context, environment)
            const auto io = io_create(x, x.arg(1), x.arg(2), x.arg(3), true);
            if (!io) return status_of(x.c.error());
            x.m.write<Va>(x.arg(0), io);
            return 0;
        }},
        {P, "wait", [](Context& x) -> Va {
            const auto out = scratch(x, 32);
            auto& s = state(x);
            for (;;) {
                x.m.write(out.address, std::array<Va, 4>{});
                const auto success = Dword(invoke(x, K, "GetQueuedCompletionStatus",
                    {s.port, out.address, out.address + 8, out.address + 16, 0xffffffff}));
                const auto error = success ? 0 : x.c.error();
                const auto overlapped = x.m.read<Va>(out.address + 16);
                if (!success && !overlapped) return 0; // the port is gone
                const auto key = x.m.read<Va>(out.address + 8);
                const Va bytes = x.m.read<Dword>(out.address);
                std::shared_ptr<Io> io;
                Va instance = 0;
                bool grow = false;
                {
                    std::lock_guard lock(s.mutex);
                    const auto it = s.io.find(key);
                    if (it == s.io.end()) continue;
                    io = it->second;
                    if (!io->legacy) {
                        if (!io->expected) continue; // canceled
                        --io->expected;
                    }
                    ++io->running;
                    instance = ++s.instance;
                    grow = !--s.idle && s.threads < 64;
                    if (grow) { ++s.threads; ++s.idle; }
                }
                if (grow) start_thread(x);
                if (io->legacy) x.c.callback(io->callback, std::array<Va, 3>{error, bytes, overlapped});
                else if (io->native) {
                    const auto block = scratch(x, 16);
                    x.m.write(block.address, x.m.read<std::array<Va, 2>>(overlapped)); // Internal and InternalHigh
                    x.c.callback(io->callback, std::array<Va, 5>{instance, io->context, overlapped, block.address, key});
                } else x.c.callback(io->callback, std::array<Va, 6>{instance, io->context, overlapped, error, bytes, key});
                callback_returned(x.r, x.t, instance);
                std::lock_guard lock(s.mutex);
                --io->running;
                ++s.idle;
                const bool done = !io->expected && !io->running;
                if (io->waiters && done) s.io_changed.notify_all();
                if (io->closed && done) s.io.erase(key);
            }
        }},

        {T, "TpAllocPool", [](Context& x) { return make(x, "CreateThreadpool", {x.arg(1)}); }},
        {T, "TpAllocCleanupGroup", [](Context& x) { return make(x, "CreateThreadpoolCleanupGroup", {}); }},
        {T, "TpAllocWork", [](Context& x) { return make(x, "CreateThreadpoolWork", {x.arg(1), x.arg(2), x.arg(3)}); }},
        {T, "TpAllocTimer", [](Context& x) { return make(x, "CreateThreadpoolTimer", {x.arg(1), x.arg(2), x.arg(3)}); }},
        {T, "TpAllocWait", [](Context& x) { return make(x, "CreateThreadpoolWait", {x.arg(1), x.arg(2), x.arg(3)}); }},
        {T, "TpSimpleTryPost", [](Context& x) -> Va {
            const auto saved = x.c.error();
            const auto posted = Dword(forward(x, "TrySubmitThreadpoolCallback", 3));
            const auto error = x.c.error();
            x.c.error(saved);
            return posted ? 0 : status_of(error);
        }},
        {T, "TpCallbackMayRunLong", [](Context& x) -> Va {
            const auto saved = x.c.error();
            const auto allowed = Dword(forward(x, "CallbackMayRunLong", 1));
            x.c.error(saved);
            return allowed ? 0 : 0xc0000129; // STATUS_TOO_MANY_THREADS
        }},
        {T, "TpDisassociateCallback", [](Context& x) { return forward(x, "DisassociateCurrentThreadFromCallback", 1); }},
        {T, "TpPostWork", [](Context& x) { return forward(x, "SubmitThreadpoolWork", 1); }},
        {T, "TpWaitForWork", [](Context& x) { return forward(x, "WaitForThreadpoolWorkCallbacks", 2); }},
        {T, "TpReleaseWork", [](Context& x) { return forward(x, "CloseThreadpoolWork", 1); }},
        {T, "TpSetTimer", [](Context& x) { return forward(x, "SetThreadpoolTimer", 4); }},
        {T, "TpIsTimerSet", [](Context& x) { return forward(x, "IsThreadpoolTimerSet", 1); }},
        {T, "TpWaitForTimer", [](Context& x) { return forward(x, "WaitForThreadpoolTimerCallbacks", 2); }},
        {T, "TpReleaseTimer", [](Context& x) { return forward(x, "CloseThreadpoolTimer", 1); }},
        {T, "TpSetWait", [](Context& x) { return forward(x, "SetThreadpoolWait", 3); }},
        {T, "TpWaitForWait", [](Context& x) { return forward(x, "WaitForThreadpoolWaitCallbacks", 2); }},
        {T, "TpReleaseWait", [](Context& x) { return forward(x, "CloseThreadpoolWait", 1); }},
        {T, "TpReleasePool", [](Context& x) { return forward(x, "CloseThreadpool", 1); }},
        {T, "TpReleaseCleanupGroup", [](Context& x) { return forward(x, "CloseThreadpoolCleanupGroup", 1); }},
        {T, "TpReleaseCleanupGroupMembers", [](Context& x) { return forward(x, "CloseThreadpoolCleanupGroupMembers", 3); }},
        {T, "TpSetPoolMaxThreads", [](Context& x) { return forward(x, "SetThreadpoolThreadMaximum", 2); }},
        {T, "TpSetPoolMinThreads", [](Context& x) -> Va {
            return Dword(forward(x, "SetThreadpoolThreadMinimum", 2)) ? 0 : status_invalid_parameter;
        }},
        {T, "TpSetPoolStackInformation", [](Context& x) -> Va {
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            s.stacks[x.arg(0)] = x.m.read<std::array<Va, 2>>(x.arg(1));
            return 0;
        }},
        {T, "TpQueryPoolStackInformation", [](Context& x) -> Va {
            auto& s = state(x);
            {
                std::lock_guard lock(s.mutex);
                if (const auto it = s.stacks.find(x.arg(0)); it != s.stacks.end()) {
                    x.m.write(x.arg(1), it->second);
                    return 0;
                }
            }
            // The program's own stack sizes, from its optional header.
            const auto image = invoke(x, K, "GetModuleHandleW", {0});
            const auto optional = image + x.m.read<Dword>(image + 0x3c) + 24;
            x.m.write(x.arg(1), std::array<Va, 2>{x.m.read<Va>(optional + 72), x.m.read<Va>(optional + 80)});
            return 0;
        }},
    };
    return entries;
}

} // namespace transmute::win64
