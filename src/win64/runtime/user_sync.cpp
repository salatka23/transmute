#include "win64/runtime/user_sync.hpp"

#include "win64/abi/call.hpp"

#include <os/lock.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Identity = std::uint64_t;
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

// Unique, non-zero host thread token without calling pthread_self() on every lock op.
Identity current_owner() {
    static std::atomic<Identity> next{1};
    thread_local const Identity id = next.fetch_add(1, std::memory_order_relaxed);
    return id;
}

struct Sleeper {
    std::shared_ptr<Parker> parker;
    Sleeper* prev{};
    Sleeper* next{};
    Va key{};
    bool shared{};
    std::atomic<bool> signalled{false};
    bool queued{};
};

// Zero-allocation intrusive doubly-linked list for waiter queues.
struct SleeperList {
    Sleeper* head{};
    Sleeper* tail{};

    bool empty() const { return head == nullptr; }

    void push_back(Sleeper* item) {
        item->prev = tail;
        item->next = nullptr;
        if (tail) tail->next = item;
        else head = item;
        tail = item;
        item->queued = true;
    }

    void push_front(Sleeper* item) {
        item->prev = nullptr;
        item->next = head;
        if (head) head->prev = item;
        else tail = item;
        head = item;
        item->queued = true;
    }

    void remove(Sleeper* item) {
        if (!item->queued) return;
        if (item->prev) item->prev->next = item->next;
        else head = item->next;
        if (item->next) item->next->prev = item->prev;
        else tail = item->prev;
        item->prev = nullptr;
        item->next = nullptr;
        item->queued = false;
    }
};

struct UserLock {
    std::atomic<std::uint32_t> refs{1};
    std::atomic<bool> busy{false}; // a hint for spinning
    bool critical{};
    // A slim lock has no owner: any thread may release it, as programs that
    // hand a lock from one thread to another expect.
    Word depth{}, waiting_writers{}, readers{}, owner_tid{};
    Identity owner{};
    Va debug{}; // the record a critical section was made with
    SleeperList queue{};
    UserLock* free_next{};

    bool idle() const { return !depth && !readers; }
    bool ready(Identity who, bool shared) const {
        if (shared) return !depth && !waiting_writers;
        return (critical && depth && owner == who) || idle();
    }
    void reset() {
        busy.store(false, std::memory_order_relaxed);
        critical = false;
        depth = waiting_writers = readers = owner_tid = 0;
        owner = 0;
        debug = 0;
        queue = {};
        free_next = nullptr;
    }
};

inline void retain(UserLock* user) {
    user->refs.fetch_add(1, std::memory_order_relaxed);
}
inline void release_ref(UserLock* user) {
    if (user->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete user;
}

struct LockGuardRef {
    UserLock* ptr{};
    explicit LockGuardRef(UserLock* p) : ptr(p) { retain(ptr); }
    ~LockGuardRef() { release_ref(ptr); }
    LockGuardRef(const LockGuardRef&) = delete;
    LockGuardRef& operator=(const LockGuardRef&) = delete;
};

// Stack-buffered wake list avoiding heap allocations on common 1..8 thread wakes.
struct Wakes {
    std::array<std::shared_ptr<Parker>, 8> local;
    std::size_t count{};
    std::vector<std::shared_ptr<Parker>> overflow;

    void push(const std::shared_ptr<Parker>& parker) {
        if (count < local.size()) {
            local[count++] = parker;
            return;
        }
        overflow.push_back(parker);
    }

    void deliver() {
        for (std::size_t i = 0; i < count; ++i) local[i]->signal();
        for (const auto& parker : overflow) parker->signal();
    }
};

// Both tables hash the address. A power-of-two count keeps the choice cheap.
constexpr unsigned shard_count = 128;
constexpr std::size_t purge_size = 4096;
constexpr std::size_t max_shard_free = 64;

unsigned shard_of(Va key) { return unsigned((key >> 3) * 0x9e3779b97f4a7c15ull >> 57); }
static_assert(shard_count == 1u << 7);

// Open-addressed linear-probing table with backward-shift deletion and
// per-shard UserLock recycling (no node allocations, no integer modulo).
struct alignas(128) LockShard {
    struct Slot {
        Va key{};
        UserLock* user{};
    };
    SpinLock mutex;
    // Guarded by mutex. Cache the user, not a vector slot (grow moves slots).
    Slot recent{};
    std::vector<Slot> slots;
    std::size_t count{};
    std::size_t purge_at{purge_size};
    UserLock* free_head{};
    std::size_t free_count{};

    ~LockShard() {
        for (auto& s : slots)
            if (s.user) release_ref(s.user);
        while (free_head) {
            auto* next = free_head->free_next;
            delete free_head;
            free_head = next;
        }
    }

    static inline std::size_t hash_slot(Va key, std::size_t mask) {
        return static_cast<std::size_t>(((key >> 3) * 0x9e3779b97f4a7c15ull) >> 32) & mask;
    }

    UserLock* alloc_lock() {
        if (free_head) {
            auto* u = free_head;
            free_head = u->free_next;
            --free_count;
            u->free_next = nullptr;
            return u;
        }
        return new UserLock();
    }

    void recycle(UserLock* u) {
        if (recent.user == u) recent = {};
        if (u->refs.load(std::memory_order_acquire) == 1) {
            if (free_count < max_shard_free) {
                u->reset();
                u->free_next = free_head;
                free_head = u;
                ++free_count;
                return;
            }
            delete u;
            return;
        }
        release_ref(u);
    }

    Slot* find(Va key) {
        if (slots.empty()) return nullptr;
        const auto mask = slots.size() - 1;
        auto idx = hash_slot(key, mask);
        while (slots[idx].user) {
            if (slots[idx].key == key) return &slots[idx];
            idx = (idx + 1) & mask;
        }
        return nullptr;
    }

    void grow(std::size_t new_cap) {
        std::vector<Slot> next(new_cap);
        const auto mask = new_cap - 1;
        for (const auto& s : slots) {
            if (!s.user) continue;
            auto idx = hash_slot(s.key, mask);
            while (next[idx].user) idx = (idx + 1) & mask;
            next[idx] = s;
        }
        slots = std::move(next);
    }

    UserLock* insert(Va key, UserLock* user) {
        if ((count + 1) * 2 > slots.size()) grow(slots.empty() ? 32 : slots.size() * 2);
        const auto mask = slots.size() - 1;
        auto idx = hash_slot(key, mask);
        while (slots[idx].user) {
            if (slots[idx].key == key) {
                auto* old = slots[idx].user;
                slots[idx].user = user;
                recycle(old);
                return user;
            }
            idx = (idx + 1) & mask;
        }
        slots[idx] = {key, user};
        ++count;
        return user;
    }

    void erase_slot(Slot* target) {
        const auto mask = slots.size() - 1;
        auto cur = static_cast<std::size_t>(target - slots.data());
        slots[cur] = {};
        --count;
        for (auto next = (cur + 1) & mask; slots[next].user; next = (next + 1) & mask) {
            const auto home = hash_slot(slots[next].key, mask);
            if (((cur - home) & mask) < ((next - home) & mask)) {
                slots[cur] = slots[next];
                slots[next] = {};
                cur = next;
            }
        }
    }

    void purge_idle_slim() {
        std::vector<Slot> kept;
        kept.reserve(count);
        for (auto& s : slots) {
            if (!s.user) continue;
            auto* u = s.user;
            if (!u->critical && u->idle() && u->queue.empty() && u->refs.load(std::memory_order_acquire) == 1) {
                recycle(u);
                continue;
            }
            kept.push_back(s);
        }
        count = kept.size();
        std::size_t new_cap = 32;
        while (new_cap < count * 2) new_cap *= 2;
        slots.assign(new_cap, Slot{});
        const auto mask = new_cap - 1;
        for (const auto& s : kept) {
            auto idx = hash_slot(s.key, mask);
            while (slots[idx].user) idx = (idx + 1) & mask;
            slots[idx] = s;
        }
        purge_at = std::max(purge_size, 2 * count);
    }
};

struct alignas(128) QueueShard {
    SpinLock mutex;
    SleeperList sleepers; // oldest first
    std::atomic<std::uint32_t> waiters{0};
};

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
        for (Sleeper* item = user.queue.head; item; item = item->next) {
            if (item->shared) continue;
            user.queue.remove(item);
            wakes.push(item->parker);
            item->signalled.store(true, std::memory_order_release);
            return;
        }
        return; // it is already on its way
    }
    while (Sleeper* item = user.queue.head) {
        user.queue.remove(item);
        wakes.push(item->parker);
        item->signalled.store(true, std::memory_order_release);
    }
}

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
    if (deadline) changed_.wait_until(lock, *deadline, ready);
    else changed_.wait(lock, ready);
    token_ = false;
}

constexpr Va force_debug_info = 0x10000000; // RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO

struct UserSync::Impl {
    Blocking& blocking;
    std::array<LockShard, shard_count> locks;
    std::array<QueueShard, shard_count> conditions, addresses;

    explicit Impl(Blocking& blocking) : blocking(blocking) {}

    // LockCount, RecursionCount and OwningThread. No host identities or
    // pointers are stored in the guest CRITICAL_SECTION. Writing before the
    // state changes leaves the lock alone when the guest page faults.
    // A slim lock holds 1 while it is owned, 16*n+1 for n readers, 0 when free.
    [[gnu::always_inline]] void publish(Call& call, Va key, UserLock& user, Word depth, Word readers = 0) {
        if (!user.critical) {
            call.memory.write(key, depth ? Va{1} : readers ? (Va{readers} << 4) | 1 : Va{0});
            return;
        }
        Va id = 0;
        if (depth) {
            if (depth == 1)
                user.owner_tid = call.has_thread() ? call.thread_id() : blocking.thread_id();
            id = user.owner_tid;
        }
        call.memory.write(key + 8, std::array<Va, 2>{(Va{depth} << 32) | Word(depth - 1), id});
    }

    UserLock* find_lock(LockShard& shard, Call& call, Va key, bool critical) {
        if (key && shard.recent.key == key && shard.recent.user->critical == critical)
            return shard.recent.user;
        return lookup(shard, call, key, critical);
    }

    [[gnu::noinline]] UserLock* lookup(LockShard& shard, Call& call, Va key, bool critical) {
        auto* slot = key ? shard.find(key) : nullptr;
        if (slot && slot->user->critical != critical) {
            // The memory of an idle lock may have been reused.
            if (critical || !slot->user->idle() || !slot->user->queue.empty()) return nullptr;
            auto* old = slot->user;
            shard.erase_slot(slot);
            shard.recycle(old);
            slot = nullptr;
        }
        if (!slot) {
            if (critical) return nullptr;
            // The memory is the state of a lock that was not seen before. A
            // program may have copied or written it.
            const auto word = call.memory.read<Va>(key);
            if (word && ((word & 15) != 1 || word >> 36)) return nullptr;
            if (shard.count >= shard.purge_at) shard.purge_idle_slim(); // slim locks have no end of life
            auto* user = shard.alloc_lock(); // static SRWLOCK_INIT
            user->depth = word == 1;
            user->readers = Word(word >> 4);
            user->busy.store(word != 0, std::memory_order_relaxed);
            shard.insert(key, user);
            shard.recent = {key, user};
            return user;
        }
        shard.recent = *slot;
        return slot->user;
    }

    void take(Call& call, Va key, UserLock& user, Identity who, bool shared) {
        if (shared) {
            publish(call, key, user, 0, user.readers + 1);
            ++user.readers;
        } else {
            publish(call, key, user, user.depth + 1);
            user.owner = who;
            ++user.depth;
        }
        user.busy.store(true, std::memory_order_relaxed);
    }

    // The caller holds the shard's lock. Zero or an error code.
    [[gnu::always_inline]] Word release(Call& call, Va key, UserLock& user, bool shared) {
        if (shared) {
            if (!user.readers) return not_owner;
            publish(call, key, user, 0, user.readers - 1);
            --user.readers;
        } else {
            if (!user.depth && !user.critical && !user.readers && call.memory.read<Va>(key) == 1)
                user.depth = 1; // the program wrote the word itself
            if (!user.depth || (user.critical && user.owner != current_owner())) return not_owner;
            publish(call, key, user, user.depth - 1);
            if (!--user.depth) user.owner = 0;
        }
        if (user.idle()) user.busy.store(false, std::memory_order_relaxed);
        return 0;
    }

    Result acquire(Call& call, Va key, bool critical, bool shared, bool attempt) {
        auto& shard = locks[shard_of(key)];
        const Identity who = critical ? current_owner() : 0;
        ShardLock guard(shard.mutex);
        auto* user = find_lock(shard, call, key, critical);
        if (!user) return {0, invalid_parameter};
        if (user->ready(who, shared)) {
            take(call, key, *user, who, shared);
            return {1};
        }
        if (!critical && user->queue.empty() && !user->waiting_writers && !call.memory.read<Va>(key)) {
            // Its memory was cleared, or reused for a new lock, while held.
            user->depth = user->readers = 0;
            take(call, key, *user, who, shared);
            return {1};
        }
        if (attempt) return {0};
        contend(guard, call, key, *user, who, shared);
        return {1};
    }

    [[gnu::noinline]] void contend(ShardLock& guard, Call& call, Va key, UserLock& user, Identity who, bool shared) {
        LockGuardRef hold(&user); // survives a concurrent initialization
        bool counted = false;
        for (unsigned round = 0;; ++round) {
            if (user.ready(who, shared)) {
                take(call, key, user, who, shared);
                if (counted) --user.waiting_writers;
                return;
            }
            if (!round) {
                guard.unlock();
                spin(user);
                guard.lock();
                continue;
            }
            Sleeper sleeper{own_parker(), nullptr, nullptr, 0, shared, false, false};
            if (!shared && !counted) {
                counted = true;
                ++user.waiting_writers;
            }
            // A thread that lost the race after its wake-up keeps its turn.
            if (round > 1) user.queue.push_front(&sleeper);
            else user.queue.push_back(&sleeper);
            guard.unlock();
            try {
                blocking.begin(sleeper.parker, false);
                sleeper.parker->wait(std::nullopt);
                blocking.end();
            } catch (...) {
                Wakes wakes;
                guard.lock();
                user.queue.remove(&sleeper);
                if (counted) --user.waiting_writers;
                collect(user, wakes); // pass on a wake-up this thread cannot use
                guard.unlock();
                wakes.deliver();
                throw;
            }
            guard.lock();
            if (!sleeper.signalled.load(std::memory_order_relaxed)) user.queue.remove(&sleeper);
        }
    }

    Result unlock(Call& call, Va key, bool critical, bool shared) {
        auto& shard = locks[shard_of(key)];
        ShardLock guard(shard.mutex);
        auto* user = find_lock(shard, call, key, critical);
        if (!user) return {0, invalid_parameter};
        const auto error = release(call, key, *user, shared);
        if (!error && user->idle() && !user->queue.empty()) wake_lock(guard, *user);
        return {0, error};
    }

    // Keep construction and destruction of the list of shared_ptrs entirely
    // off the uncontended release path. Select waiters under the shard lock.
    [[gnu::noinline]] void wake_lock(ShardLock& guard, UserLock& user) {
        Wakes wakes;
        collect(user, wakes);
        guard.unlock();
        wakes.deliver();
    }

    // Sleeps until a wake-up selects this entry of the queue.
    bool park(QueueShard& shard, Sleeper& sleeper, Word milliseconds) {
        if (!milliseconds) {
            ShardLock guard(shard.mutex);
            if (sleeper.signalled.load(std::memory_order_relaxed)) return true;
            if (sleeper.queued) {
                shard.sleepers.remove(&sleeper);
                shard.waiters.fetch_sub(1, std::memory_order_release);
            }
            return false;
        }
        const auto until = deadline(milliseconds);
        const auto remove = [&] {
            if (sleeper.signalled.load(std::memory_order_acquire)) return true;
            ShardLock guard(shard.mutex);
            if (!sleeper.signalled.load(std::memory_order_relaxed)) {
                if (sleeper.queued) {
                    shard.sleepers.remove(&sleeper);
                    shard.waiters.fetch_sub(1, std::memory_order_release);
                }
                return false;
            }
            return true;
        };
        try {
            for (;;) {
                if (sleeper.signalled.load(std::memory_order_acquire)) return true;
                if (until && std::chrono::steady_clock::now() >= *until) return remove();
                if (!blocking.begin(sleeper.parker, until.has_value())) return remove();
                sleeper.parker->wait(until);
                blocking.end();
            }
        } catch (...) {
            remove();
            throw;
        }
    }

    void wake(QueueShard& shard, Va key, bool all) {
        // Full fence pairs with the waiter's seq_cst waiters increment before
        // re-checking the guest value or releasing its lock, preventing lost wakeups.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!shard.waiters.load(std::memory_order_acquire)) return;
        wake_waiters(shard, key, all);
    }

    [[gnu::noinline]] void wake_waiters(QueueShard& shard, Va key, bool all) {
        Wakes wakes;
        {
            ShardLock guard(shard.mutex);
            for (Sleeper* item = shard.sleepers.head; item;) {
                Sleeper* next = item->next;
                if (item->key != key) {
                    item = next;
                    continue;
                }
                shard.sleepers.remove(item);
                shard.waiters.fetch_sub(1, std::memory_order_release);
                // park() may return without taking the shard lock as soon as
                // it observes signalled. Take our own reference first.
                wakes.push(item->parker);
                item->signalled.store(true, std::memory_order_release);
                if (!all) break;
                item = next;
            }
        }
        wakes.deliver();
    }

    Result sleep(Call& call, bool critical) {
        // (condition, lock, milliseconds[, flags])
        const auto condition = call.arg(0), key = call.arg(1);
        const auto milliseconds = Word(call.arg(2));
        const auto flags = critical ? 0 : Word(call.arg(3));
        if (flags > 1) return {0, invalid_parameter};
        auto& shard = locks[shard_of(key)];
        auto& queue = conditions[shard_of(condition)];
        Sleeper sleeper{own_parker(), nullptr, nullptr, condition, false, false, false};
        Wakes wakes;
        {
            ShardLock guard(shard.mutex);
            auto* user = find_lock(shard, call, key, critical);
            if (!user) return {0, invalid_parameter};
            if (critical && user->depth != 1) return {0, invalid_parameter};
            // Registering while the lock is still held means that a wake-up
            // by the next owner cannot be lost.
            {
                ShardLock waiting(queue.mutex);
                queue.waiters.fetch_add(1, std::memory_order_seq_cst);
                queue.sleepers.push_back(&sleeper);
            }
            const auto withdraw = [&] {
                ShardLock waiting(queue.mutex);
                if (sleeper.queued) {
                    queue.sleepers.remove(&sleeper);
                    queue.waiters.fetch_sub(1, std::memory_order_release);
                }
            };
            Word error;
            try {
                error = release(call, key, *user, flags != 0);
                if (!error && user->idle()) collect(*user, wakes);
            }
            catch (...) { withdraw(); throw; }
            if (error) { withdraw(); return {0, error}; }
        }
        wakes.deliver();
        const auto signalled = park(queue, sleeper, milliseconds);
        const auto again = acquire(call, key, critical, flags != 0, false);
        if (again.error) return again;
        return signalled ? Result{1} : Result{0, timed_out};
    }

    Result wait_address(Call& call, Va key) {
        // (address, compare address, size, milliseconds)
        const auto size = call.arg(2);
        // Compare at the requested width, with the same aligned atomic
        // loads as Memory::read in ordered mode. Alignment also proves the
        // operand cannot straddle a page. Recheck under the queue lock below.
        const auto compare = [&]<class T>(T) -> Result {
            const auto view = call.memory.flat();
            const auto read = [&](Va address) -> T {
                if (view.base && address < flat_span && !(address & (sizeof(T) - 1)) &&
                    (__atomic_load_n(&view.table[address / page_size], __ATOMIC_RELAXED) & fast_read))
                    return __atomic_load_n(reinterpret_cast<const T*>(view.base + address), __ATOMIC_ACQUIRE);
                return call.memory.read<T>(address);
            };
            const auto value = read(call.arg(1));
            if (read(key) != value) return {1};
            const auto milliseconds = Word(call.arg(3));
            if (!milliseconds) return {0, timed_out};
            return park_address(call, key, sizeof(T), value, milliseconds);
        };
        switch (size) {
        case 4: return compare(Word{});
        case 8: return compare(Va{});
        case 2: return compare(std::uint16_t{});
        case 1: return compare(std::uint8_t{});
        default: return {0, invalid_parameter};
        }
    }

    [[gnu::noinline]] Result park_address(Call& call, Va key, Va size, Va expected, Word milliseconds) {
        Va actual{};
        auto& queue = addresses[shard_of(key)];
        Sleeper sleeper{own_parker(), nullptr, nullptr, key, false, false, false};
        {
            // The store that precedes a wake-up is either seen here or its
            // wake-up finds this entry (ordered via seq_cst waiters increment).
            ShardLock guard(queue.mutex);
            queue.waiters.fetch_add(1, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            try {
                call.memory.read(key, &actual, size);
            } catch (...) {
                queue.waiters.fetch_sub(1, std::memory_order_release);
                throw;
            }
            if (actual != expected) {
                queue.waiters.fetch_sub(1, std::memory_order_release);
                return {1};
            }
            queue.sleepers.push_back(&sleeper);
        }
        return park(queue, sleeper, milliseconds) ? Result{1} : Result{0, timed_out};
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
        call.memory.write(record, std::array<Va, 6>{0, section, record + 16, record + 16, 0, 0});
        debug_free.pop_back();
        return record;
    }

    Result initialize(Call& call, bool critical, Word spin_count, bool debug = false) {
        const auto key = call.arg(0);
        if (!critical) {
            call.memory.write(key, Va{0});
            auto& shard = locks[shard_of(key)];
            ShardLock guard(shard.mutex);
            if (auto* slot = shard.find(key)) {
                auto* old = slot->user;
                shard.erase_slot(slot);
                shard.recycle(old);
            }
            return {1};
        }
        // Without a debug record current Windows says so with -1.
        const Va debug_addr = debug ? debug_record(call, key) : 0;
        call.memory.write(key, std::array<Va, 5>{debug_addr ? debug_addr : ~Va{}, 0xffffffff, 0, 0, spin_count});
        auto& shard = locks[shard_of(key)];
        ShardLock guard(shard.mutex);
        auto* user = shard.alloc_lock();
        user->critical = true;
        user->debug = debug_addr;
        shard.insert(key, user);
        return {1};
    }

    Result destroy(Call& call) {
        const auto key = call.arg(0);
        auto& shard = locks[shard_of(key)];
        ShardLock guard(shard.mutex);
        auto* slot = key ? shard.find(key) : nullptr;
        if (!slot || !slot->user->critical || slot->user->depth || slot->user->waiting_writers)
            return {0, invalid_parameter};
        auto* user = slot->user;
        if (user->debug) {
            std::lock_guard debug_guard(debug_mutex);
            debug_free.push_back(user->debug);
        }
        shard.erase_slot(slot);
        shard.recycle(user);
        call.memory.write(key, std::array<Va, 5>{});
        return {0};
    }

    Result set_spin(Call& call) {
        const auto key = call.arg(0);
        auto& shard = locks[shard_of(key)];
        ShardLock guard(shard.mutex);
        if (!find_lock(shard, call, key, true)) return {0, invalid_parameter};
        const auto old = call.memory.read<Word>(key + 32);
        call.memory.write(key + 32, Va{Word(call.arg(1))});
        return {old};
    }
};

UserSync::UserSync(Blocking& blocking) : impl_(std::make_unique<Impl>(blocking)) {}
UserSync::~UserSync() = default;

std::optional<UserSync::Op> UserSync::find(std::string_view name) {
    if (name.size() < 13) return std::nullopt;
    switch (name[0]) {
    case 'A':
        if (name == "AcquireSRWLockExclusive") return Op::AcquireExclusive;
        if (name == "AcquireSRWLockShared") return Op::AcquireShared;
        break;
    case 'R':
        if (name == "ReleaseSRWLockExclusive") return Op::ReleaseExclusive;
        if (name == "ReleaseSRWLockShared") return Op::ReleaseShared;
        break;
    case 'E':
        if (name == "EnterCriticalSection") return Op::EnterSection;
        break;
    case 'L':
        if (name == "LeaveCriticalSection") return Op::LeaveSection;
        break;
    case 'T':
        if (name == "TryEnterCriticalSection") return Op::TryEnterSection;
        if (name == "TryAcquireSRWLockExclusive") return Op::TryAcquireExclusive;
        if (name == "TryAcquireSRWLockShared") return Op::TryAcquireShared;
        break;
    case 'W':
        if (name == "WaitOnAddress") return Op::WaitAddress;
        if (name == "WakeByAddressSingle") return Op::WakeAddressOne;
        if (name == "WakeByAddressAll") return Op::WakeAddressAll;
        if (name == "WakeConditionVariable") return Op::WakeOne;
        if (name == "WakeAllConditionVariable") return Op::WakeAll;
        break;
    case 'S':
        if (name == "SleepConditionVariableSRW") return Op::SleepLock;
        if (name == "SleepConditionVariableCS") return Op::SleepSection;
        if (name == "SetCriticalSectionSpinCount") return Op::SetSpin;
        break;
    case 'I':
        if (name == "InitializeSRWLock") return Op::InitializeLock;
        if (name == "InitializeCriticalSection") return Op::InitializeSection;
        if (name == "InitializeCriticalSectionAndSpinCount") return Op::InitializeSectionSpin;
        if (name == "InitializeCriticalSectionEx") return Op::InitializeSectionEx;
        if (name == "InitializeConditionVariable") return Op::InitializeCondition;
        break;
    case 'D':
        if (name == "DeleteCriticalSection") return Op::DeleteSection;
        break;
    default: break;
    }
    return std::nullopt;
}

UserSync::Result UserSync::invoke(Op op, Call& call) {
    auto& impl = *impl_;
    const auto key = call.arg(0);
    switch (op) {
    case Op::InitializeSection: return impl.initialize(call, true, 0);
    case Op::InitializeSectionSpin: return impl.initialize(call, true, Word(call.arg(1)));
    case Op::InitializeSectionEx: return impl.initialize(call, true, Word(call.arg(1)), (call.arg(2) & force_debug_info) != 0);
    case Op::DeleteSection: return impl.destroy(call);
    case Op::SetSpin: return impl.set_spin(call);
    case Op::EnterSection: return impl.acquire(call, key, true, false, false);
    case Op::TryEnterSection: return impl.acquire(call, key, true, false, true);
    case Op::LeaveSection: return impl.unlock(call, key, true, false);
    case Op::InitializeLock: return impl.initialize(call, false, 0);
    case Op::AcquireShared: return impl.acquire(call, key, false, true, false);
    case Op::AcquireExclusive: return impl.acquire(call, key, false, false, false);
    case Op::TryAcquireShared: return impl.acquire(call, key, false, true, true);
    case Op::TryAcquireExclusive: return impl.acquire(call, key, false, false, true);
    case Op::ReleaseShared: return impl.unlock(call, key, false, true);
    case Op::ReleaseExclusive: return impl.unlock(call, key, false, false);
    case Op::InitializeCondition: call.memory.write(key, Va{0}); return {};
    case Op::SleepSection: return impl.sleep(call, true);
    case Op::SleepLock: return impl.sleep(call, false);
    case Op::WakeOne: impl.wake(impl.conditions[shard_of(key)], key, false); return {};
    case Op::WakeAll: impl.wake(impl.conditions[shard_of(key)], key, true); return {};
    case Op::WaitAddress: return impl.wait_address(call, key);
    case Op::WakeAddressOne: impl.wake(impl.addresses[shard_of(key)], key, false); return {};
    case Op::WakeAddressAll: impl.wake(impl.addresses[shard_of(key)], key, true); return {};
    }
    return {0, invalid_parameter};
}

} // namespace transmute::win64
