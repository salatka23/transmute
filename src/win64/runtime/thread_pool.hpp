#pragma once

#include "win64/memory.hpp"

#include <condition_variable>
#include <mutex>
#include <span>
#include <string_view>

namespace transmute::win64 {

class Call;
struct ThreadFailure { unsigned error; };

// The thread and pool APIs share the same process monitor. Reserving an
// event or semaphore and scheduling its callback must be one atomic action.
class ThreadPool {
public:
    using Ready = std::function<bool()>;
    using Notify = std::function<void()>;
    struct Host {
        std::mutex& mutex;
        std::condition_variable& changed;
        const bool& stopping;
        Notify check_stop;
        std::function<Ready(Va)> wait_source;
        std::function<Notify(Va)> completion_event;
        // Only execute() runs outside the monitor, with a guest TEB and stack.
        std::function<void(Va, std::span<const Va>)> execute;
        std::function<void(std::exception_ptr)> failure;
    };
    explicit ThreadPool(Host host);
    ~ThreadPool();
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    static bool supports(std::string_view name);
    Va dispatch(std::unique_lock<std::mutex>& lock, std::string_view name, Call& call, Ready source = {});
    void join_all();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
