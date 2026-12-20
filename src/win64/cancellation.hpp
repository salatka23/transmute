#pragma once

#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <utility>

namespace transmute::win64 {

// One process-wide stop request releases all synchronous guest I/O. The
// runtime outlives every waiter. Registration and destruction serialize
// with notification so a wakeup can safely use a stack-owned pipe or CV.
class Cancellation {
    using Actions=std::list<std::function<void()>>;
    std::mutex mutex_;
    std::atomic<bool> stopping_{};
    Actions pending_;
public:
    bool stop_requested() const noexcept { return stopping_.load(std::memory_order_acquire); }

    void request_stop() {
        std::lock_guard lock(mutex_);
        if (!stopping_.exchange(true,std::memory_order_acq_rel))
            for (auto& action : pending_) action();
    }

    // Register before taking any lock the notification needs, and release
    // such locks before unregistering. Actions only wake the wait primitive.
    class Wake {
        Cancellation& source_;
        Actions::iterator position_;
    public:
        Wake(Cancellation& source,std::function<void()> action) : source_(source) {
            std::lock_guard lock(source.mutex_);
            position_=source.pending_.insert(source.pending_.end(),std::move(action));
            if (source.stop_requested()) (*position_)();
        }
        Wake(const Wake&)=delete;
        Wake& operator=(const Wake&)=delete;
        ~Wake() {
            std::lock_guard lock(source_.mutex_);
            source_.pending_.erase(position_);
        }
    };
};
} // namespace transmute::win64
