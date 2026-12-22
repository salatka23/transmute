#include "win64/runtime/user_sync.hpp"

#include "win64/abi/call.hpp"

#include <os/lock.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <thread>
#include <unordered_map>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Identity = std::thread::id;
using Parker = UserSync::Parker;
using Deadline = Parker::Deadline;
constexpr Word infinite = 0xffffffff;
constexpr Word invalid_parameter = 87, not_owner = 288, timed_out = 1460;

class SpinLock {
public:
    void lock() { os_unfair_lock_lock(&lock_); }
    void unlock() { os_unfair_lock_unlock(&lock_); }
private:
    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
};
using ShardLock = std::unique_lock<SpinLock>;

struct Sleeper {
    std::shared_ptr<Parker> parker;
    bool shared{};
    bool signalled{}; // under the shard's lock
    Va key{};
};

struct UserLock {
    bool critical{};
    Identity owner;
    // A slim lock has no owner: any thread may release it, as programs that
    // hand a lock from one thread to another expect.
    Word depth{}, waiting_writers{}, readers{};
    std::deque<Sleeper*> queue;
    std::atomic<bool> busy{}; // a hint for spinning
    Va debug{}; // the record a critical section was made with

    bool idle() const { return !depth && !readers; }
    bool ready(Identity who, bool shared) const {
        if (shared) return !depth && !waiting_writers;
        return (critical && depth && owner == who) || idle();
    }
};
using User = std::shared_ptr<UserLock>;
using Wakes = std::vector<std::shared_ptr<Parker>>;

// Both tables hash the address. A power-of-two count keeps the choice cheap.
constexpr unsigned shard_count = 64;
constexpr std::size_t purge_size = 4096;
struct alignas(128) LockShard {
    SpinLock mutex;
    std::unordered_map<Va,User> locks;
    std::size_t purge_at{purge_size};
};
struct alignas(128) QueueShard {
    SpinLock mutex;
    std::vector<Sleeper*> sleepers; // oldest first
};
unsigned shard_of(Va key) { return unsigned((key >> 3) * 0x9e3779b97f4a7c15ull >> 58); }
static_assert(shard_count == 1u << 6);

const std::shared_ptr<Parker>& own_parker() {
    thread_local const auto parker = std::make_shared<Parker>();
    return parker;
}

std::optional<Deadline> deadline(Word milliseconds) {
    if (milliseconds == infinite) return std::nullopt;
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
}

// A holder usually leaves within a microsecond or two, less than the cost of
// putting this thread to sleep and waking it.
void spin(const UserLock& user) {
    for (unsigned i = 0; i < 200 && user.busy.load(std::memory_order_relaxed); ++i) __builtin_arm_isb(15);
}

// Removes from the queue the sleepers that may go on now. They compete for
// the lock again, so a wake-up is never a hand-over.
void collect(UserLock& user, Wakes& wakes) {
    if (user.queue.empty() || user.depth) return;
    if (user.waiting_writers) {
        if (user.readers) return;
        const auto writer = std::ranges::find_if(user.queue,[](const Sleeper* item) { return !item->shared; });
        if (writer == user.queue.end()) return; // it is already on its way
        (*writer)->signalled = true;
        wakes.push_back((*writer)->parker);
        user.queue.erase(writer);
        return;
    }
    for (auto* item : user.queue) {
        item->signalled = true;
        wakes.push_back(item->parker);
    }
    user.queue.clear();
}
void deliver(Wakes& wakes) { for (const auto& parker : wakes) parker->signal(); }

} // namespace

void UserSync::Parker::signal() {
    {
        std::lock_guard lock(mutex_);
        token_ = true;
    }
    changed_.notify_one();
}

void UserSync::Parker::wait(std::optional<Deadline> deadline) {
    std::unique_lock lock(mutex_);
    const auto ready = [&] { return token_; };
    if (deadline) changed_.wait_until(lock,*deadline,ready);
    else changed_.wait(lock,ready);
    token_ = false;
}

constexpr Va force_debug_info = 0x10000000; // RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO

struct UserSync::Impl {
    Blocking& blocking;
    std::array<LockShard,shard_count> locks;
    std::array<QueueShard,shard_count> conditions, addresses;

    explicit Impl(Blocking& blocking) : blocking(blocking) {}

    // LockCount, RecursionCount and OwningThread. No host identities or
    // pointers are stored in the guest CRITICAL_SECTION. Writing before the
    // state changes leaves the lock alone when the guest page faults.
    // A slim lock holds 1 while it is owned, 16*n+1 for n readers, 0 when free.
    void publish(Call& call, Va key, const UserLock& user, Word depth, Word readers = 0) {
        if (!user.critical) {
            call.memory.write(key,depth ? Va{1} : readers ? Va{readers} << 4 | 1 : Va{0});
            return;
        }
        const Va id = !depth ? 0 : call.has_thread() ? call.thread_id() : blocking.thread_id();
        call.memory.write(key + 8,std::array<Va,2>{(Va{depth} << 32) | Word(depth - 1),id});
    }

    User* find_lock(LockShard& shard, Call& call, Va key, bool critical) {
        auto it = shard.locks.find(key);
        if (it != shard.locks.end() && it->second->critical != critical) {
            // The memory of an idle lock may have been reused.
            if (critical || !it->second->idle() || !it->second->queue.empty()) return nullptr;
            shard.locks.erase(it);
            it = shard.locks.end();
        }
        if (it == shard.locks.end()) {
            if (critical) return nullptr;
            // The memory is the state of a lock that was not seen before. A
            // program may have copied or written it.
            const auto word = call.memory.read<Va>(key);
            if (word && ((word & 15) != 1 || word >> 36)) return nullptr;
            if (shard.locks.size() >= shard.purge_at) { // slim locks have no end of life
                std::erase_if(shard.locks,[](const auto& item) {
                    const auto& user = *item.second;
                    return !user.critical && user.idle() && user.queue.empty() && item.second.use_count() == 1;
                });
                shard.purge_at = std::max(purge_size,2*shard.locks.size());
            }
            it = shard.locks.emplace(key,std::make_shared<UserLock>()).first; // static SRWLOCK_INIT
            it->second->depth = word == 1;
            it->second->readers = Word(word >> 4);
            it->second->busy = word != 0;
        }
        return &it->second;
    }

    void take(Call& call, Va key, UserLock& user, Identity who, bool shared) {
        if (shared) {
            publish(call,key,user,0,user.readers + 1);
            ++user.readers;
        } else {
            publish(call,key,user,user.depth + 1);
            user.owner = who;
            ++user.depth;
        }
        user.busy.store(true,std::memory_order_relaxed);
    }

    // The caller holds the shard's lock. Zero or an error code.
    Word release(Call& call, Va key, UserLock& user, bool shared, Wakes& wakes) {
        const auto who = std::this_thread::get_id();
        if (shared) {
            if (!user.readers) return not_owner;
            publish(call,key,user,0,user.readers - 1);
            --user.readers;
        } else {
            if (!user.depth && !user.critical && !user.readers && call.memory.read<Va>(key) == 1)
                user.depth = 1; // the program wrote the word itself
            if (!user.depth || (user.critical && user.owner != who)) return not_owner;
            publish(call,key,user,user.depth - 1);
            if (!--user.depth) user.owner = {};
        }
        if (user.idle()) {
            user.busy.store(false,std::memory_order_relaxed);
            collect(user,wakes);
        }
        return 0;
    }

    Result acquire(Call& call, Va key, bool critical, bool shared, bool attempt) {
        auto& shard = locks[shard_of(key)];
        const auto who = std::this_thread::get_id();
        ShardLock guard(shard.mutex);
        const auto found = find_lock(shard,call,key,critical);
        if (!found) return {0,invalid_parameter};
        if ((*found)->ready(who,shared)) {
            take(call,key,**found,who,shared);
            return {1};
        }
        if (!critical && (*found)->queue.empty() && !(*found)->waiting_writers && !call.memory.read<Va>(key)) {
            // Its memory was cleared, or reused for a new lock, while held.
            (*found)->depth = (*found)->readers = 0;
            take(call,key,**found,who,shared);
            return {1};
        }
        if (attempt) return {0};
        const auto user = *found; // survives a concurrent initialization
        contend(guard,call,key,*user,shared);
        return {1};
    }

    void contend(ShardLock& guard, Call& call, Va key, UserLock& user, bool shared) {
        const auto who = std::this_thread::get_id();
        bool counted = false;
        for (unsigned round = 0;; ++round) {
            if (user.ready(who,shared)) {
                take(call,key,user,who,shared);
                if (counted) --user.waiting_writers;
                return;
            }
            if (!round) {
                guard.unlock();
                spin(user);
                guard.lock();
                continue;
            }
            Sleeper sleeper{own_parker(),shared};
            if (!shared && !counted) {
                counted = true;
                ++user.waiting_writers;
            }
            // A thread that lost the race after its wake-up keeps its turn.
            if (round > 1) user.queue.push_front(&sleeper);
            else user.queue.push_back(&sleeper);
            guard.unlock();
            try {
                blocking.begin(sleeper.parker,false);
                sleeper.parker->wait(std::nullopt);
                blocking.end();
            } catch (...) {
                Wakes wakes;
                guard.lock();
                std::erase(user.queue,&sleeper);
                if (counted) --user.waiting_writers;
                collect(user,wakes); // pass on a wake-up this thread cannot use
                guard.unlock();
                deliver(wakes);
                throw;
            }
            guard.lock();
            if (!sleeper.signalled) std::erase(user.queue,&sleeper);
        }
    }

    Result unlock(Call& call, Va key, bool critical, bool shared) {
        auto& shard = locks[shard_of(key)];
        Wakes wakes;
        Word error;
        {
            ShardLock guard(shard.mutex);
            const auto found = find_lock(shard,call,key,critical);
            if (!found) return {0,invalid_parameter};
            error = release(call,key,**found,shared,wakes);
        }
        deliver(wakes);
        return {0,error};
    }

    // Sleeps until a wake-up selects this entry of the queue.
    bool park(QueueShard& shard, Sleeper& sleeper, Word milliseconds) {
        const auto until = deadline(milliseconds);
        const auto remove = [&] {
            ShardLock guard(shard.mutex);
            if (!sleeper.signalled) std::erase(shard.sleepers,&sleeper);
            return sleeper.signalled;
        };
        try {
            for (;;) {
                {
                    ShardLock guard(shard.mutex);
                    if (sleeper.signalled) return true;
                }
                if (until && std::chrono::steady_clock::now() >= *until) return remove();
                if (!blocking.begin(sleeper.parker,until.has_value())) return remove();
                sleeper.parker->wait(until);
                blocking.end();
            }
        } catch (...) {
            remove();
            throw;
        }
    }

    void wake(QueueShard& shard, Va key, bool all) {
        Wakes wakes;
        {
            ShardLock guard(shard.mutex);
            for (auto it = shard.sleepers.begin(); it != shard.sleepers.end();) {
                if ((*it)->key != key) { ++it; continue; }
                (*it)->signalled = true;
                wakes.push_back((*it)->parker);
                it = shard.sleepers.erase(it);
                if (!all) break;
            }
        }
        deliver(wakes);
    }

    Result sleep(Call& call, bool critical) {
        // (condition, lock, milliseconds[, flags])
        const auto condition = call.arg(0), key = call.arg(1);
        const auto milliseconds = Word(call.arg(2));
        const auto flags = critical ? 0 : Word(call.arg(3));
        if (flags > 1) return {0,invalid_parameter};
        auto& shard = locks[shard_of(key)];
        auto& queue = conditions[shard_of(condition)];
        Sleeper sleeper{own_parker(),false,false,condition};
        Wakes wakes;
        {
            ShardLock guard(shard.mutex);
            const auto found = find_lock(shard,call,key,critical);
            if (!found) return {0,invalid_parameter};
            auto& user = **found;
            if (critical && user.depth != 1) return {0,invalid_parameter};
            // Registering while the lock is still held means that a wake-up
            // by the next owner cannot be lost.
            {
                ShardLock waiting(queue.mutex);
                queue.sleepers.push_back(&sleeper);
            }
            const auto withdraw = [&] {
                ShardLock waiting(queue.mutex);
                std::erase(queue.sleepers,&sleeper);
            };
            Word error;
            try { error = release(call,key,user,flags,wakes); }
            catch (...) { withdraw(); throw; }
            if (error) { withdraw(); return {0,error}; }
        }
        deliver(wakes);
        const auto signalled = park(queue,sleeper,milliseconds);
        const auto again = acquire(call,key,critical,flags,false);
        if (again.error) return again;
        return signalled ? Result{1} : Result{0,timed_out};
    }

    Result wait_address(Call& call) {
        // (address, compare address, size, milliseconds)
        const auto key = call.arg(0), size = call.arg(2);
        if (size != 1 && size != 2 && size != 4 && size != 8) return {0,invalid_parameter};
        Va actual{}, expected{};
        call.memory.read(call.arg(1),&expected,size);
        auto& queue = addresses[shard_of(key)];
        Sleeper sleeper{own_parker(),false,false,key};
        {
            // The store that precedes a wake-up is either seen here or its
            // wake-up finds this entry.
            ShardLock guard(queue.mutex);
            call.memory.read(key,&actual,size);
            if (actual != expected) return {1};
            queue.sleepers.push_back(&sleeper);
        }
        return park(queue,sleeper,Word(call.arg(3))) ? Result{1} : Result{0,timed_out};
    }

    // RTL_CRITICAL_SECTION_DEBUG, which programs ask for to name their locks in
    // its spare fields. The memory is kept for the next section.
    static constexpr std::size_t debug_size = 48;
    std::mutex debug_mutex;
    std::vector<Va> debug_free;
    Va debug_record(Call& call, Va section) {
        std::lock_guard guard(debug_mutex);
        if (debug_free.empty()) {
            constexpr std::size_t block = 4096;
            const auto base = blocking.allocate(block);
            if (!base) return 0;
            for (auto at = block / debug_size; at--;) debug_free.push_back(base + at * debug_size);
        }
        const auto record = debug_free.back();
        call.memory.write(record,std::array<Va,6>{0,section,record + 16,record + 16,0,0});
        debug_free.pop_back();
        return record;
    }

    Result initialize(Call& call, bool critical, Word spin_count, bool debug = false) {
        const auto key = call.arg(0);
        auto user = std::make_shared<UserLock>();
        user->critical = critical;
        // Without a debug record current Windows says so with -1.
        if (debug) user->debug = debug_record(call,key);
        if (critical) call.memory.write(key,std::array<Va,5>{user->debug ? user->debug : ~Va{},0xffffffff,0,0,spin_count});
        else call.memory.write(key,Va{0});
        auto& shard = locks[shard_of(key)];
        ShardLock guard(shard.mutex);
        shard.locks.insert_or_assign(key,std::move(user));
        return {1};
    }

    Result destroy(Call& call) {
        const auto key = call.arg(0);
        auto& shard = locks[shard_of(key)];
        ShardLock guard(shard.mutex);
        const auto it = shard.locks.find(key);
        if (it == shard.locks.end() || !it->second->critical || it->second->depth || it->second->waiting_writers)
            return {0,invalid_parameter};
        if (it->second->debug) {
            std::lock_guard debug_guard(debug_mutex);
            debug_free.push_back(it->second->debug);
        }
        shard.locks.erase(it);
        call.memory.write(key,std::array<Va,5>{});
        return {0};
    }

    Result set_spin(Call& call) {
        const auto key = call.arg(0);
        auto& shard = locks[shard_of(key)];
        ShardLock guard(shard.mutex);
        if (!find_lock(shard,call,key,true)) return {0,invalid_parameter};
        const auto old = call.memory.read<Word>(key + 32);
        call.memory.write(key + 32,Va{Word(call.arg(1))});
        return {old};
    }
};

UserSync::UserSync(Blocking& blocking) : impl_(std::make_unique<Impl>(blocking)) {}
UserSync::~UserSync() = default;

std::optional<UserSync::Op> UserSync::find(std::string_view name) {
    static constexpr std::pair<std::string_view,Op> names[]{
        {"InitializeCriticalSection",Op::InitializeSection},{"InitializeCriticalSectionEx",Op::InitializeSectionEx},
        {"InitializeCriticalSectionAndSpinCount",Op::InitializeSectionSpin},
        {"DeleteCriticalSection",Op::DeleteSection},{"SetCriticalSectionSpinCount",Op::SetSpin},
        {"EnterCriticalSection",Op::EnterSection},{"TryEnterCriticalSection",Op::TryEnterSection},
        {"LeaveCriticalSection",Op::LeaveSection},{"InitializeSRWLock",Op::InitializeLock},
        {"AcquireSRWLockShared",Op::AcquireShared},{"AcquireSRWLockExclusive",Op::AcquireExclusive},
        {"TryAcquireSRWLockShared",Op::TryAcquireShared},{"TryAcquireSRWLockExclusive",Op::TryAcquireExclusive},
        {"ReleaseSRWLockShared",Op::ReleaseShared},{"ReleaseSRWLockExclusive",Op::ReleaseExclusive},
        {"InitializeConditionVariable",Op::InitializeCondition},{"SleepConditionVariableCS",Op::SleepSection},
        {"SleepConditionVariableSRW",Op::SleepLock},{"WakeConditionVariable",Op::WakeOne},
        {"WakeAllConditionVariable",Op::WakeAll},{"WaitOnAddress",Op::WaitAddress},
        {"WakeByAddressSingle",Op::WakeAddressOne},{"WakeByAddressAll",Op::WakeAddressAll},
    };
    const auto it = std::ranges::find(names,name,&std::pair<std::string_view,Op>::first);
    return it == std::end(names) ? std::nullopt : std::optional(it->second);
}

UserSync::Result UserSync::invoke(Op op, Call& call) {
    auto& impl = *impl_;
    const auto key = call.arg(0);
    switch (op) {
    case Op::InitializeSection: return impl.initialize(call,true,0);
    case Op::InitializeSectionSpin: return impl.initialize(call,true,Word(call.arg(1)));
    case Op::InitializeSectionEx: return impl.initialize(call,true,Word(call.arg(1)),call.arg(2) & force_debug_info);
    case Op::DeleteSection: return impl.destroy(call);
    case Op::SetSpin: return impl.set_spin(call);
    case Op::EnterSection: return impl.acquire(call,key,true,false,false);
    case Op::TryEnterSection: return impl.acquire(call,key,true,false,true);
    case Op::LeaveSection: return impl.unlock(call,key,true,false);
    case Op::InitializeLock: return impl.initialize(call,false,0);
    case Op::AcquireShared: return impl.acquire(call,key,false,true,false);
    case Op::AcquireExclusive: return impl.acquire(call,key,false,false,false);
    case Op::TryAcquireShared: return impl.acquire(call,key,false,true,true);
    case Op::TryAcquireExclusive: return impl.acquire(call,key,false,false,true);
    case Op::ReleaseShared: return impl.unlock(call,key,false,true);
    case Op::ReleaseExclusive: return impl.unlock(call,key,false,false);
    case Op::InitializeCondition: call.memory.write(key,Va{0}); return {};
    case Op::SleepSection: return impl.sleep(call,true);
    case Op::SleepLock: return impl.sleep(call,false);
    case Op::WakeOne: impl.wake(impl.conditions[shard_of(key)],key,false); return {};
    case Op::WakeAll: impl.wake(impl.conditions[shard_of(key)],key,true); return {};
    case Op::WaitAddress: return impl.wait_address(call);
    case Op::WakeAddressOne: impl.wake(impl.addresses[shard_of(key)],key,false); return {};
    case Op::WakeAddressAll: impl.wake(impl.addresses[shard_of(key)],key,true); return {};
    }
    return {0,invalid_parameter};
}

} // namespace transmute::win64
