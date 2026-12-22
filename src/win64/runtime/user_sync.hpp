#pragma once

#include "win64/memory.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;

// Critical sections, slim reader/writer locks, condition variables and
// WaitOnAddress. They live in guest memory and have no handles, so they need
// neither the thread monitor nor its broadcast: each address belongs to one
// of a set of shards, an uncontended operation takes only that shard's lock,
// and a release wakes only a thread that can go on.
class UserSync {
public:
    // One sleeping thread. A signal may arrive late, after the thread has gone
    // on to sleep for another reason, so every sleeper checks its own state.
    class Parker {
    public:
        using Deadline = std::chrono::steady_clock::time_point;
        void signal();
        void wait(std::optional<Deadline> deadline);
    private:
        std::mutex mutex_;
        std::condition_variable changed_;
        bool token_{};
    };

    // The thread table's part in a wait. `begin` marks the calling thread as
    // blocked and keeps the parker to interrupt it. It returns false when
    // nothing can wake the thread any more and the wait has a time limit.
    // Both throw when the process stops or the thread was terminated.
    class Blocking {
    public:
        virtual bool begin(const std::shared_ptr<Parker>& parker, bool timed) = 0;
        virtual void end() = 0;
        virtual std::uint32_t thread_id() = 0;
        virtual Va allocate(std::size_t bytes) = 0; // zeroed guest memory, or null
    protected:
        ~Blocking() = default;
    };

    enum class Op : std::uint8_t {
        InitializeSection, InitializeSectionSpin, InitializeSectionEx, DeleteSection, SetSpin, EnterSection, TryEnterSection, LeaveSection,
        InitializeLock, AcquireShared, AcquireExclusive, TryAcquireShared, TryAcquireExclusive,
        ReleaseShared, ReleaseExclusive,
        InitializeCondition, SleepSection, SleepLock, WakeOne, WakeAll,
        WaitAddress, WakeAddressOne, WakeAddressAll,
    };
    static std::optional<Op> find(std::string_view name);

    struct Result {
        Va value{};
        std::uint32_t error{}; // nonzero: the call failed with this last error
    };
    explicit UserSync(Blocking& blocking);
    ~UserSync();
    // Guest memory faults propagate.
    Result invoke(Op op, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
