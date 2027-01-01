#include "win64/runtime/stl_sync.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/threads.hpp"
#include "win64/runtime/vm.hpp"

#include <os/lock.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Op = UserSync::Op;
constexpr unsigned ok = 0, no_memory = 1, timed_out = 2, busy = 3, error = 4;
constexpr unsigned infinite = UINT32_MAX;

// Public x64 ABI storage. The object can be initialized in guest code at
// compile time. Never use an address in it as a native mutex or thread ID.
constexpr unsigned mutex_size = 80, cv_size = 72, srw_offset = 16, cv_offset = 8;
constexpr unsigned owner_offset = 72, recursive = 0x100;
struct Owner { unsigned id, count; };
static_assert(sizeof(Owner) == 8);

class FastLock {
    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
public:
    void lock() noexcept { os_unfair_lock_lock(&lock_); }
    void unlock() noexcept { os_unfair_lock_unlock(&lock_); }
};

enum class StlOp : std::uint8_t {
    None,
    MtxInitInSitu, MtxDestroyInSitu, MtxInit, MtxDestroy, MtxCurrentOwns,
    MtxLock, MtxTrylock, MtxTimedlock, MtxUnlock,
    CndInitInSitu, CndInit, CndDestroyInSitu, CndDestroy,
    CndWait, CndTimedwait, CndSignal, CndBroadcast,
    CndRegisterAtThreadExit, CndUnregisterAtThreadExit, CndDoBroadcastAtThreadExit,
    ThrdCreate, ThrdStart, ThrdJoin, ThrdDetach, ThrdSleep, XtimeGetTicks,
    SmtxLockShared, SmtxUnlockShared, SmtxTryLockShared,
    SmtxLockExclusive, SmtxUnlockExclusive, SmtxTryLockExclusive,
};

StlOp find_stl_op(Name name) noexcept {
    if (name.size() < 9 || name[0] != '_') return StlOp::None;
    switch (name[1]) {
    case 'M':
        switch (name.size()) {
        case 9:  if (name == "_Mtx_lock") return StlOp::MtxLock;
                 if (name == "_Mtx_init") return StlOp::MtxInit;
                 break;
        case 11: if (name == "_Mtx_unlock") return StlOp::MtxUnlock; break;
        case 12: if (name == "_Mtx_trylock") return StlOp::MtxTrylock;
                 if (name == "_Mtx_destroy") return StlOp::MtxDestroy;
                 break;
        case 14: if (name == "_Mtx_timedlock") return StlOp::MtxTimedlock; break;
        case 17: if (name == "_Mtx_init_in_situ") return StlOp::MtxInitInSitu;
                 if (name == "_Mtx_current_owns") return StlOp::MtxCurrentOwns;
                 break;
        case 20: if (name == "_Mtx_destroy_in_situ") return StlOp::MtxDestroyInSitu; break;
        default: break;
        }
        return StlOp::None;
    case 'C':
        switch (name.size()) {
        case 9:  if (name == "_Cnd_wait") return StlOp::CndWait;
                 if (name == "_Cnd_init") return StlOp::CndInit;
                 break;
        case 11: if (name == "_Cnd_signal") return StlOp::CndSignal; break;
        case 12: if (name == "_Cnd_destroy") return StlOp::CndDestroy; break;
        case 14: if (name == "_Cnd_broadcast") return StlOp::CndBroadcast;
                 if (name == "_Cnd_timedwait") return StlOp::CndTimedwait;
                 break;
        case 17: if (name == "_Cnd_init_in_situ") return StlOp::CndInitInSitu; break;
        case 20: if (name == "_Cnd_destroy_in_situ") return StlOp::CndDestroyInSitu; break;
        case 28: if (name == "_Cnd_register_at_thread_exit") return StlOp::CndRegisterAtThreadExit; break;
        case 30: if (name == "_Cnd_unregister_at_thread_exit") return StlOp::CndUnregisterAtThreadExit; break;
        case 32: if (name == "_Cnd_do_broadcast_at_thread_exit") return StlOp::CndDoBroadcastAtThreadExit; break;
        default: break;
        }
        return StlOp::None;
    case 'S':
        switch (name.size()) {
        case 17: if (name == "_Smtx_lock_shared") return StlOp::SmtxLockShared; break;
        case 19: if (name == "_Smtx_unlock_shared") return StlOp::SmtxUnlockShared; break;
        case 20: if (name == "_Smtx_lock_exclusive") return StlOp::SmtxLockExclusive; break;
        case 21: if (name == "_Smtx_try_lock_shared") return StlOp::SmtxTryLockShared; break;
        case 22: if (name == "_Smtx_unlock_exclusive") return StlOp::SmtxUnlockExclusive; break;
        case 24: if (name == "_Smtx_try_lock_exclusive") return StlOp::SmtxTryLockExclusive; break;
        default: break;
        }
        return StlOp::None;
    case 'T':
        switch (name.size()) {
        case 10: if (name == "_Thrd_join") return StlOp::ThrdJoin; break;
        case 11: if (name == "_Thrd_start") return StlOp::ThrdStart;
                 if (name == "_Thrd_sleep") return StlOp::ThrdSleep;
                 break;
        case 12: if (name == "_Thrd_create") return StlOp::ThrdCreate;
                 if (name == "_Thrd_detach") return StlOp::ThrdDetach;
                 break;
        default: break;
        }
        return StlOp::None;
    case 'X':
        if (name == "_Xtime_get_ticks") return StlOp::XtimeGetTicks;
        return StlOp::None;
    default:
        return StlOp::None;
    }
}

// Absolute UTC deadlines have 64-bit seconds followed by 32-bit nanoseconds.
// Round a positive sub-millisecond wait up, without overflowing for dates
// outside the range of a host nanosecond time_point.
unsigned remaining(Memory& memory, Va deadline) {
    using namespace std::chrono;
    const auto now = system_clock::now().time_since_epoch();
    const auto whole = duration_cast<seconds>(now);
    const auto secs = memory.read<std::int64_t>(deadline);
    const auto nanos = memory.read<std::int32_t>(deadline + 8);
    if (secs < whole.count()) return 0;
    if (secs > whole.count() + infinite / 1000 + 1) return infinite - 1;
    const auto diff = seconds(secs - whole.count()) + nanoseconds(nanos) - (now - whole);
    return static_cast<unsigned>(std::clamp<std::int64_t>(ceil<milliseconds>(diff).count(), 0, infinite - 1));
}

struct Notification { Va condition, mutex, ready; };

constexpr unsigned pending_shards = 16;
constexpr unsigned timed_shards = 64;

unsigned pending_shard_of(unsigned tid) noexcept {
    return (tid * 2654435761u) >> 28;
}
static_assert(pending_shards == 1u << 4);

unsigned timed_shard_of(Va address) noexcept {
    return static_cast<unsigned>(((address >> 3) * 0x9e3779b97f4a7c15ull) >> 58);
}
static_assert(timed_shards == 1u << 6);

struct PendingItem {
    unsigned tid;
    Notification note;
};

struct alignas(128) PendingShard {
    FastLock lock;
    std::atomic<std::uint32_t> count{0};
    std::vector<PendingItem> items;
};

struct alignas(128) TimedShard {
    std::atomic<std::uint32_t> waiters{0};
};

} // namespace

struct StlSync::Impl {
    Memory& memory;
    VirtualMemory& vm;
    std::array<PendingShard, pending_shards> pending;
    std::array<TimedShard, timed_shards> timed;
    std::mutex one_mutex;
    std::atomic<Va> held_sentinel{0};

    Impl(Memory& m, VirtualMemory& v) : memory(m), vm(v) {}

    // Lazily allocate a guest word containing 1 so _Mtx_timedlock can sleep
    // interruptibly on UserSync::WaitAddress(mutex + srw_offset, sentinel, 8, ms)
    // instead of polling Sleep(1).
    Va sentinel() {
        if (const Va existing = held_sentinel.load(std::memory_order_acquire)) return existing;
        std::lock_guard guard(one_mutex);
        if (const Va existing = held_sentinel.load(std::memory_order_relaxed)) return existing;
        const Va slot = vm.allocate(sizeof(Va), true);
        if (!slot) return 0;
        memory.write<Va>(slot, 1);
        held_sentinel.store(slot, std::memory_order_release);
        return slot;
    }

    Va invoke(ThreadApi& threads, Name name, std::span<const Va> args, unsigned* failure = nullptr) {
        Call request(memory, args);
        const auto result = threads.dispatch(name, request);
        if (failure) *failure = result ? request.error() : 6;
        return result.value_or(0);
    }

    Va sync(ThreadApi& threads, Op op, std::span<const Va> args, unsigned* failure = nullptr) {
        Call request(memory, args);
        const auto result = threads.user_sync(op, request);
        if (failure) *failure = request.error();
        return result;
    }

    bool owns(Va mutex, unsigned tid) const {
        const auto owner = memory.read<Owner>(mutex + owner_offset);
        return owner.id == tid && owner.count;
    }

    unsigned unlock(ThreadApi& threads, Va mutex, unsigned tid) {
        const auto state = mutex + owner_offset;
        auto owner = memory.read<Owner>(state);
        if (owner.id != tid || !owner.count) return error;
        if (!--owner.count) {
            owner.id = UINT32_MAX;
            memory.write(state, owner);
            const std::array<Va, 1> args{mutex + srw_offset};
            sync(threads, Op::ReleaseExclusive, args);
            if (timed[timed_shard_of(mutex)].waiters.load(std::memory_order_acquire))
                sync(threads, Op::WakeAddressOne, args);
            return ok;
        }
        memory.write(state, owner);
        return ok;
    }

    unsigned lock(ThreadApi& threads, Va mutex, unsigned tid, bool attempt, Va deadline) {
        const auto state = mutex + owner_offset;
        const auto owner = memory.read<Owner>(state);
        if (owner.id == tid && owner.count) {
            const auto mode = memory.read<unsigned>(mutex);
            if (!(mode & recursive) || owner.count >= INT32_MAX) return deadline ? timed_out : busy;
            memory.write(state, Owner{tid, owner.count + 1});
            return ok;
        }
        memory.check_write(state, sizeof(Owner));
        const std::array<Va, 1> srw_args{mutex + srw_offset};
        unsigned failure{};
        if (!deadline) {
            if (!sync(threads, attempt ? Op::TryAcquireExclusive : Op::AcquireExclusive, srw_args, &failure))
                return failure ? error : busy;
            memory.write(state, Owner{tid, 1});
            return ok;
        }
        // Timed lock: fast uncontended try first, then interruptible WaitAddress
        // woken immediately by unlock() without 1 ms Sleep(1) polling.
        if (sync(threads, Op::TryAcquireExclusive, srw_args, &failure)) {
            memory.write(state, Owner{tid, 1});
            return ok;
        }
        if (failure) return error;
        auto ms = remaining(memory, deadline);
        if (!ms) return timed_out;
        auto& shard = timed[timed_shard_of(mutex)];
        shard.waiters.fetch_add(1, std::memory_order_seq_cst);
        struct Guard {
            TimedShard& s;
            ~Guard() { s.waiters.fetch_sub(1, std::memory_order_release); }
        } guard{shard};
        const Va one = sentinel();
        for (;;) {
            if (sync(threads, Op::TryAcquireExclusive, srw_args, &failure)) {
                memory.write(state, Owner{tid, 1});
                return ok;
            }
            if (failure) return error;
            ms = remaining(memory, deadline);
            if (!ms) return timed_out;
            if (one) {
                // Bound each wait slice so a lock released via _Cnd_wait still
                // wakes promptly while ordinary _Mtx_unlock wakes immediately.
                const std::array<Va, 4> wait_args{mutex + srw_offset, one, sizeof(Va), std::min(ms, 2u)};
                sync(threads, Op::WaitAddress, wait_args);
            } else {
                const std::array<Va, 1> sleep_args{1};
                invoke(threads, "Sleep", sleep_args);
            }
        }
    }

    unsigned wait(ThreadApi& threads, Va condition, Va mutex, unsigned tid, unsigned timeout) {
        const auto state = mutex + owner_offset;
        const auto owner = memory.read<Owner>(state);
        if (owner.id != tid || owner.count != 1) return error;
        memory.write(state, Owner{UINT32_MAX, 0});
        unsigned failure{};
        const std::array<Va, 4> args{condition + cv_offset, mutex + srw_offset, timeout, 0};
        const auto result = sync(threads, Op::SleepLock, args, &failure);
        // A timeout also returns with the lock owned by this thread.
        memory.write(state, owner);
        return result ? ok : failure == 1460 ? timed_out : error;
    }

    void discard(unsigned tid) {
        auto& shard = pending[pending_shard_of(tid)];
        if (!shard.count.load(std::memory_order_acquire)) return;
        std::lock_guard guard(shard.lock);
        std::erase_if(shard.items, [tid](const PendingItem& item) { return item.tid == tid; });
        shard.count.store(static_cast<std::uint32_t>(shard.items.size()), std::memory_order_release);
    }

    void thread_exit(ThreadApi& threads, unsigned tid) {
        auto& shard = pending[pending_shard_of(tid)];
        if (!shard.count.load(std::memory_order_acquire)) return;
        std::vector<Notification> todo;
        {
            std::lock_guard guard(shard.lock);
            std::size_t keep = 0;
            for (std::size_t i = 0; i < shard.items.size(); ++i) {
                if (shard.items[i].tid == tid) {
                    todo.push_back(shard.items[i].note);
                } else {
                    if (keep != i) shard.items[keep] = shard.items[i];
                    ++keep;
                }
            }
            shard.items.resize(keep);
            shard.count.store(static_cast<std::uint32_t>(keep), std::memory_order_release);
        }
        for (auto item : todo) {
            if (item.ready) memory.write<unsigned>(item.ready, 1);
            unlock(threads, item.mutex, tid);
            const std::array<Va, 1> args{item.condition + cv_offset};
            sync(threads, Op::WakeAll, args);
        }
    }
};

StlSync::StlSync(Memory& memory, VirtualMemory& vm) : impl_(std::make_unique<Impl>(memory, vm)) {}
StlSync::~StlSync() = default;

bool StlSync::supports(Name name) {
    return find_stl_op(name) != StlOp::None;
}

void StlSync::discard(unsigned tid) { impl_->discard(tid); }
void StlSync::thread_exit(ThreadApi& threads, unsigned tid) { impl_->thread_exit(threads, tid); }

Va StlSync::dispatch(Name name, Call& c, ThreadApi& threads, unsigned tid) {
    auto& d = *impl_;
    const auto op = find_stl_op(name);
    switch (op) {
    case StlOp::MtxLock:
        return d.lock(threads, c.arg(0), tid, false, 0);
    case StlOp::MtxUnlock:
        return d.unlock(threads, c.arg(0), tid);
    case StlOp::MtxTrylock:
        return d.lock(threads, c.arg(0), tid, true, 0);
    case StlOp::MtxTimedlock:
        return d.lock(threads, c.arg(0), tid, false, c.arg(1));
    case StlOp::MtxCurrentOwns:
        return d.owns(c.arg(0), tid);
    case StlOp::SmtxLockShared: {
        const std::array<Va, 1> args{c.arg(0)};
        return d.sync(threads, Op::AcquireShared, args);
    }
    case StlOp::SmtxUnlockShared: {
        const std::array<Va, 1> args{c.arg(0)};
        return d.sync(threads, Op::ReleaseShared, args);
    }
    case StlOp::SmtxTryLockShared: {
        const std::array<Va, 1> args{c.arg(0)};
        return d.sync(threads, Op::TryAcquireShared, args);
    }
    case StlOp::SmtxLockExclusive: {
        const std::array<Va, 1> args{c.arg(0)};
        return d.sync(threads, Op::AcquireExclusive, args);
    }
    case StlOp::SmtxUnlockExclusive: {
        const std::array<Va, 1> args{c.arg(0)};
        return d.sync(threads, Op::ReleaseExclusive, args);
    }
    case StlOp::SmtxTryLockExclusive: {
        const std::array<Va, 1> args{c.arg(0)};
        return d.sync(threads, Op::TryAcquireExclusive, args);
    }
    case StlOp::CndWait:
        return d.wait(threads, c.arg(0), c.arg(1), tid, infinite);
    case StlOp::CndTimedwait:
        return d.wait(threads, c.arg(0), c.arg(1), tid, remaining(d.memory, c.arg(2)));
    case StlOp::CndSignal: {
        const std::array<Va, 1> args{c.arg(0) + cv_offset};
        d.sync(threads, Op::WakeOne, args);
        return ok;
    }
    case StlOp::CndBroadcast: {
        const std::array<Va, 1> args{c.arg(0) + cv_offset};
        d.sync(threads, Op::WakeAll, args);
        return ok;
    }
    case StlOp::XtimeGetTicks: {
        using ticks = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;
        return std::chrono::duration_cast<ticks>(std::chrono::system_clock::now().time_since_epoch()).count();
    }
    case StlOp::MtxInitInSitu:
    case StlOp::MtxInit:
    case StlOp::CndInitInSitu:
    case StlOp::CndInit: {
        const bool mutex = op == StlOp::MtxInit || op == StlOp::MtxInitInSitu;
        const bool heap = op == StlOp::MtxInit || op == StlOp::CndInit;
        const auto p = c.arg(0);
        const auto size = mutex ? mutex_size : cv_size;
        d.memory.check_write(p, heap ? sizeof(Va) : size);
        const Va addr = heap ? d.vm.allocate(size, true) : p;
        if (!addr) return no_memory;
        if (mutex) {
            d.memory.write<unsigned>(addr, static_cast<unsigned>(c.arg(1)));
            d.memory.write(addr + owner_offset, Owner{UINT32_MAX, 0});
            const std::array<Va, 1> args{addr + srw_offset};
            d.sync(threads, Op::InitializeLock, args);
        } else {
            const std::array<Va, 1> args{addr + cv_offset};
            d.sync(threads, Op::InitializeCondition, args);
        }
        if (heap) d.memory.write(p, addr);
        return ok;
    }
    case StlOp::MtxDestroyInSitu:
    case StlOp::CndDestroyInSitu:
        return ok; // Inline SRW and CV storage needs no destructor.
    case StlOp::MtxDestroy:
    case StlOp::CndDestroy:
        return d.vm.release(c.arg(0)) ? ok : error;
    case StlOp::CndDoBroadcastAtThreadExit:
        d.thread_exit(threads, tid);
        return 0;
    case StlOp::CndRegisterAtThreadExit: {
        auto& shard = d.pending[pending_shard_of(tid)];
        std::lock_guard guard(shard.lock);
        shard.items.push_back({tid, {c.arg(0), c.arg(1), c.arg(2)}});
        shard.count.store(static_cast<std::uint32_t>(shard.items.size()), std::memory_order_release);
        return 0;
    }
    case StlOp::CndUnregisterAtThreadExit: {
        auto& shard = d.pending[pending_shard_of(tid)];
        if (!shard.count.load(std::memory_order_acquire)) return 0;
        const auto p = c.arg(0);
        std::lock_guard guard(shard.lock);
        std::erase_if(shard.items, [tid, p](const PendingItem& item) {
            return item.tid == tid && item.note.mutex == p;
        });
        shard.count.store(static_cast<std::uint32_t>(shard.items.size()), std::memory_order_release);
        return 0;
    }
    case StlOp::ThrdCreate:
    case StlOp::ThrdStart: {
        const auto p = c.arg(0);
        d.memory.check_write(p, 12);
        const std::array<Va, 6> args{0, 0, c.arg(1), c.arg(2), 0, p + 8};
        const auto token = d.invoke(threads, "CreateThread", args);
        if (!token) return error;
        d.memory.write(p, token);
        return ok;
    }
    case StlOp::ThrdJoin:
    case StlOp::ThrdDetach: {
        // The 16-byte Win64 value parameter is passed indirectly.
        const auto token = d.memory.read<Va>(c.arg(0));
        const std::array<Va, 1> token_arg{token};
        const auto target_tid = token ? d.invoke(threads, "GetThreadId", token_arg) : 0;
        if (!target_tid) return error;
        if (op == StlOp::ThrdJoin) {
            if (target_tid == tid) return error;
            unsigned failure{};
            const std::array<Va, 2> wait_args{token, infinite};
            if (d.invoke(threads, "WaitForSingleObject", wait_args, &failure) || failure) return error;
            if (c.arg(1)) {
                const std::array<Va, 2> code_args{token, c.arg(1)};
                if (!d.invoke(threads, "GetExitCodeThread", code_args)) return error;
            }
        }
        return d.invoke(threads, "CloseHandle", token_arg) ? ok : error;
    }
    case StlOp::ThrdSleep: {
        const auto p = c.arg(0);
        while (auto delay = remaining(d.memory, p)) {
            const std::array<Va, 1> sleep_args{delay};
            d.invoke(threads, "Sleep", sleep_args);
        }
        return 0;
    }
    case StlOp::None:
        break;
    }
    throw std::logic_error("unrecognized MSVCP synchronization operation");
}

} // namespace transmute::win64
