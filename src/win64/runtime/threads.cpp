#include "win64/runtime/threads.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/runtime/thread_pool.hpp"
#include "win64/runtime/deadline.hpp"
#include "win64/runtime/user_sync.hpp"

#include "win64/abi/call.hpp"
#include "win64/abi/seh.hpp"
#include "win64/host/darwin/metrics.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/host/darwin/shared.hpp"
#include "win64/runtime/handle_transfer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Identity = std::thread::id;
using Lock = std::unique_lock<std::mutex>;
using std::string_view;

constexpr Word wait_failed = 0xffffffff, infinite = 0xffffffff;
constexpr Word wait_abandoned = 0x80, wait_timeout = 258, still_active = 259;
constexpr Word invalid_handle = 6, invalid_parameter = 87;
constexpr Word maximum_suspend_count = 127, signal_refrained = 156; // STATUS_SUSPEND_COUNT_EXCEEDED
constexpr Word synchronize = 0x100000, inherit = 1, protect_from_close = 2;
constexpr Va first_handle = 0x30000, end_handle = 0x40000, current_thread = ~Va{1};
constexpr Va pseudo_handles = ~Va{5}; // process, thread and the four token pseudo handles

using Failure = ThreadFailure;
struct Stop {};
using Terminated = ThreadTerminated;
using darwin::Shared;

// The owner of a mutex: a host thread, and its process's place in the arena.
struct Owner { std::uint64_t thread; std::uint16_t process; };

// Opaque objects carry another service's data and are not waited on, but
// for keyed events.
enum class Kind : std::uint8_t { Thread, Event, Mutex, Semaphore, Timer, External, Opaque };

// Per-thread condition variable for targeted single-object waits and Sleep.
// Avoids waking unrelated parked threads on the global monitor condvar.
std::condition_variable& thread_wait_cv() {
    thread_local std::condition_variable cv;
    return cv;
}

struct DirectWaiter {
    std::condition_variable* cv{};
    DirectWaiter *obj_prev{}, *obj_next{};
    DirectWaiter *all_prev{}, *all_next{};
};

// Thread-only fields live out-of-line so Events, Semaphores, Mutexes, Timers,
// and External wait wrappers stay compact (~160 B instead of >2 KiB).
struct ThreadData {
    host::ThreadClock clock;
    int priority{};
    std::atomic<Word> ideal{64};
    std::u16string description;
    bool completed{};
    bool alerted{};
    // SuspendThread state, all guarded by the monitor except `attention`.
    // The count includes the CREATE_SUSPENDED hold. A suspended thread stops
    // in its own guest loop (parked) or is inside a monitor wait (blocked),
    // so its CPU is stable in either state.
    unsigned suspend_count{}, blocked{};
    bool parked{};
    std::atomic_bool attention{}; // polled by the guest loop between instructions
    GuestThread* guest{};
    std::unique_ptr<Cpu> start;  // context of a thread that has not yet entered its procedure
    std::unique_ptr<Cpu> staged; // SetThreadContext image applied when the thread resumes
    std::shared_ptr<UserSync::Parker> parker; // inside a UserSync wait
    std::optional<Word> terminate; // pending TerminateThread exit code
    Va entry{};
    std::atomic<Va> affinity{0xff};
    std::vector<Va> arguments;
    struct Apc {
        Va callback;
        std::array<Va,3> arguments;
        unsigned count;
        Va timer{};
    };
    std::deque<Apc> apcs;
    std::atomic<std::uint32_t> apc_count{};
    std::function<void()> interrupt; // wakes a wait outside the monitor
    std::condition_variable* sleep_cv{}; // wakes a targeted wait_single or Sleep
    void push(Apc apc) {
        apcs.push_back(std::move(apc));
        apc_count.store(static_cast<std::uint32_t>(apcs.size()), std::memory_order_release);
        if (interrupt) interrupt();
        if (sleep_cv) sleep_cv->notify_one();
    }
    std::atomic_size_t reserved_apcs{};
};

struct Object {
    explicit Object(Kind kind) : kind(kind) {
        if (kind == Kind::Thread) thread = std::make_unique<ThreadData>();
    }
    Kind kind;
    ObjectType type{};
    bool tracked{}; // among the monitor's mutexes
    Word waiters{}; // threads of this process
    Word handle_count{}; // open handles in this process's handle table
    std::atomic<Word> id{};
    Word exit_code{still_active};
    // The state is in the arena while other processes can use the object.
    SyncState own;
    SyncState* state{&own};
    std::shared_ptr<Shared::Share> share;
    std::shared_ptr<void> payload;
    std::u16string path; // in the object namespace
    std::function<bool()> external;
    struct Timer {
        Va id{}, callback{}, argument{};
        time::Deadline due=time::Deadline::max();
        std::chrono::milliseconds period{};
        std::weak_ptr<Object> issuer;
        Word epoch{};                 // of the setting that this process made
        std::shared_ptr<Object> keep; // other processes still use it
    };
    std::unique_ptr<Timer> timer;
    std::unique_ptr<ThreadData> thread;
    DirectWaiter *direct_head{}, *direct_tail{};
    Word direct_count{};

    void link_direct(DirectWaiter& w) noexcept {
        w.obj_prev = direct_tail;
        w.obj_next = nullptr;
        if (direct_tail) direct_tail->obj_next = &w;
        else direct_head = &w;
        direct_tail = &w;
        ++direct_count;
    }
    void unlink_direct(DirectWaiter& w) noexcept {
        if (w.obj_prev) w.obj_prev->obj_next = w.obj_next;
        else direct_head = w.obj_next;
        if (w.obj_next) w.obj_next->obj_prev = w.obj_prev;
        else direct_tail = w.obj_prev;
        w.obj_prev = w.obj_next = nullptr;
        --direct_count;
    }
    void wake_direct(Word count = UINT32_MAX) noexcept {
        for (auto* w = direct_head; w && count; w = w->obj_next, --count) w->cv->notify_one();
    }

    bool owned_by(const Owner& self) const {
        return state->owner == self.thread && state->owner_process == self.process;
    }
    // These two need the arena's lock for an object with a share (StateLock).
    bool ready(const Owner& self) const {
        if (kind == Kind::External) return external();
        if (kind == Kind::Mutex) return !state->owner || owned_by(self);
        if (kind == Kind::Thread) return thread->completed;
        if (kind == Kind::Opaque) return type == ObjectType::KeyedEvent; // always, on Windows too
        return state->count != 0;
    }

    bool acquire(const Owner& self, Word tid) {
        switch (kind) {
        case Kind::Mutex:
            state->owner = self.thread;
            state->owner_process = self.process;
            state->owner_thread = tid;
            ++state->count;
            return std::exchange(state->abandoned, 0);
        case Kind::Event:
        case Kind::Timer:
            if (!state->manual) state->count = 0;
            break;
        case Kind::Semaphore:
            --state->count;
            break;
        case Kind::Thread:
        case Kind::External:
        case Kind::Opaque:
            break;
        }
        return false;
    }
};
using Handle = std::shared_ptr<Object>;

// Exclusive use of the state of some objects. The monitor guards those of
// this process alone; the arena's lock guards the others.
class StateLock {
public:
    explicit StateLock(const Object& object) { if (object.share) hold_.emplace(object.share->arena()); }
    explicit StateLock(std::span<const Handle> objects) {
        for (const auto& object : objects)
            if (object->share) { hold_.emplace(object->share->arena()); return; }
    }
    // Wake the other processes that wait for the object.
    void changed(const Object& object) { if (object.share) hold_->ring(object.share->object().waiters); }
private:
    std::optional<Shared::Hold> hold_;
};

// Handle rights and flags belong to the token. All aliases reference the
// same object, including its event state, APC queue, and thread exit code.
struct Entry {
    Handle object;
    Word access{UINT32_MAX};
    Word flags{};
};

// Compact flat O(1) handle table over [first_handle, end_handle) (16,384 slots
// at stride 4) backed by 2 KiB occupancy, inheritable, and thread bitmaps.
class HandleTable {
public:
    static constexpr std::size_t max_slots = (end_handle - first_handle) >> 2;
    static constexpr std::size_t word_count = max_slots / 64;
    static_assert(max_slots == 16384 && word_count == 256);

    Va insert(const Handle& object, Word access = UINT32_MAX, Word flags = 0, Va exact = 0) {
        std::size_t slot;
        if (exact) {
            if (exact < first_handle || exact >= end_handle || (exact & 3))
                throw Failure{invalid_handle};
            slot = static_cast<std::size_t>((exact - first_handle) >> 2);
            if (is_occupied(slot)) throw Failure{invalid_handle};
        } else {
            slot = alloc_slot();
        }
        ensure_size(slot);
        slots_[slot] = Entry{object, access, flags};
        set_bit(occupied_, slot);
        if (flags & inherit) { set_bit(inheritable_, slot); ++inheritable_count_; }
        if (object->kind == Kind::Thread) { set_bit(threads_, slot); ++thread_count_; }
        ++object->handle_count;
        return first_handle + (Va(slot) << 2);
    }

    Entry* find(Va handle) noexcept {
        const Va masked = handle & ~Va{3};
        if (masked < first_handle || masked >= end_handle) return nullptr;
        const auto slot = static_cast<std::size_t>((masked - first_handle) >> 2);
        return slot < slots_.size() && slots_[slot].object ? &slots_[slot] : nullptr;
    }

    Entry* find_exact(Va handle) noexcept {
        if (handle < first_handle || handle >= end_handle || (handle & 3)) return nullptr;
        const auto slot = static_cast<std::size_t>((handle - first_handle) >> 2);
        return slot < slots_.size() && slots_[slot].object ? &slots_[slot] : nullptr;
    }

    Entry& at(Va handle) {
        auto* e = find(handle);
        if (!e) throw Failure{invalid_handle};
        return *e;
    }

    void set_flags(Va handle, Word mask, Word value) {
        const Va masked = handle & ~Va{3};
        if (masked < first_handle || masked >= end_handle) throw Failure{invalid_handle};
        const auto slot = static_cast<std::size_t>((masked - first_handle) >> 2);
        if (slot >= slots_.size() || !slots_[slot].object) throw Failure{invalid_handle};
        auto& flags = slots_[slot].flags;
        const bool was_inh = (flags & inherit) != 0;
        flags = (flags & ~mask) | (value & mask);
        const bool now_inh = (flags & inherit) != 0;
        if (was_inh != now_inh) {
            if (now_inh) { set_bit(inheritable_, slot); ++inheritable_count_; }
            else { clear_bit(inheritable_, slot); --inheritable_count_; }
        }
    }

    void erase(Va handle) noexcept {
        const Va masked = handle & ~Va{3};
        if (masked < first_handle || masked >= end_handle) return;
        const auto slot = static_cast<std::size_t>((masked - first_handle) >> 2);
        if (slot >= slots_.size() || !slots_[slot].object) return;
        auto& e = slots_[slot];
        if (e.flags & inherit) { clear_bit(inheritable_, slot); --inheritable_count_; }
        if (e.object->kind == Kind::Thread) { clear_bit(threads_, slot); --thread_count_; }
        --e.object->handle_count;
        clear_bit(occupied_, slot);
        e = {};
    }

    std::vector<Va> inheritable() const {
        std::vector<Va> result;
        if (!inheritable_count_) return result;
        result.reserve(inheritable_count_);
        const auto limit = (slots_.size() + 63) >> 6;
        for (std::size_t w = 0; w < limit; ++w) {
            std::uint64_t bits = inheritable_[w];
            while (bits) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                result.push_back(first_handle + (Va((w << 6) | bit) << 2));
                bits &= bits - 1;
            }
        }
        return result;
    }

    Handle find_thread(Word tid) const {
        if (!thread_count_) return nullptr;
        const auto limit = (slots_.size() + 63) >> 6;
        for (std::size_t w = 0; w < limit; ++w) {
            std::uint64_t bits = threads_[w];
            while (bits) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                const auto& obj = slots_[(w << 6) | bit].object;
                if (obj && obj->id.load(std::memory_order_relaxed) == tid) return obj;
                bits &= bits - 1;
            }
        }
        return nullptr;
    }

private:
    std::vector<Entry> slots_;
    std::array<std::uint64_t, word_count> occupied_{};
    std::array<std::uint64_t, word_count> inheritable_{};
    std::array<std::uint64_t, word_count> threads_{};
    std::size_t next_slot_{0};
    Word inheritable_count_{0};
    Word thread_count_{0};

    bool is_occupied(std::size_t slot) const noexcept {
        return (occupied_[slot >> 6] >> (slot & 63)) & 1u;
    }
    static void set_bit(std::array<std::uint64_t, word_count>& map, std::size_t slot) noexcept {
        map[slot >> 6] |= std::uint64_t{1} << (slot & 63);
    }
    static void clear_bit(std::array<std::uint64_t, word_count>& map, std::size_t slot) noexcept {
        map[slot >> 6] &= ~(std::uint64_t{1} << (slot & 63));
    }
    void ensure_size(std::size_t slot) {
        if (slot < slots_.size()) return;
        const auto grow = std::max<std::size_t>(slot + 1, std::max<std::size_t>(64, slots_.size() * 2));
        slots_.resize(std::min<std::size_t>(grow, max_slots));
    }
    std::size_t alloc_slot() {
        const auto start_w = next_slot_ >> 6;
        const auto start_b = next_slot_ & 63;
        const std::uint64_t first_free = (~occupied_[start_w]) & (~std::uint64_t{0} << start_b);
        if (first_free) {
            const auto slot = (start_w << 6) | static_cast<std::size_t>(std::countr_zero(first_free));
            next_slot_ = (slot + 1) & (max_slots - 1);
            return slot;
        }
        for (std::size_t step = 1; step <= word_count; ++step) {
            const auto w = (start_w + step) & (word_count - 1);
            const std::uint64_t free_bits = ~occupied_[w];
            if (free_bits) {
                const auto slot = (w << 6) | static_cast<std::size_t>(std::countr_zero(free_bits));
                next_slot_ = (slot + 1) & (max_slots - 1);
                return slot;
            }
        }
        throw Failure{4}; // ERROR_TOO_MANY_OPEN_FILES
    }
};

// Monotonic per-ThreadApi instance ID for lock-free thread-local self cache.
std::uint64_t next_thread_api_id() noexcept {
    static std::atomic<std::uint64_t> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}

struct ThreadSelfCache {
    std::uint64_t instance{};
    Object* task{};
    bool worker{};
};
ThreadSelfCache& self_cache() noexcept {
    thread_local ThreadSelfCache cache;
    return cache;
}

enum class ThreadOp : std::uint8_t {
    None,
    DuplicateHandle, GetHandleInformation, SetHandleInformation,
    CreateThread, BeginThreadEx, ResumeThread, SuspendThread, TerminateThread,
    GetThreadContext, SetThreadContext, GetThreadId, GetExitCodeThread,
    OpenThread, GetProcessIdOfThread, GetThreadDescription, SetThreadDescription,
    GetThreadGroupAffinity, SetThreadGroupAffinity, GetThreadIdealProcessorEx,
    SetThreadIdealProcessor, SetThreadIdealProcessorEx,
    GetThreadTimes, GetThreadPriority, SetThreadPriority,
    SetThreadAffinityMask, QueueUserAPC, CloseHandle, Sleep, SleepEx, SwitchToThread,
    CreateWaitableTimerA, CreateWaitableTimerW, CreateWaitableTimerExA, CreateWaitableTimerExW,
    OpenWaitableTimerA, OpenWaitableTimerW, SetWaitableTimer, SetWaitableTimerEx, CancelWaitableTimer,
    CreateEventA, CreateEventW, CreateEventExA, CreateEventExW, OpenEventA, OpenEventW,
    SetEvent, ResetEvent, PulseEvent,
    CreateSemaphoreA, CreateSemaphoreW, OpenSemaphoreA, OpenSemaphoreW,
    CreateSemaphoreExA, CreateSemaphoreExW, ReleaseSemaphore,
    CreateMutexA, CreateMutexW, CreateMutexExA, CreateMutexExW, OpenMutexA, OpenMutexW,
    ReleaseMutex,
    WaitForSingleObject, WaitForSingleObjectEx, WaitForMultipleObjects, WaitForMultipleObjectsEx,
    SignalObjectAndWait
};

ThreadOp find_thread_op(string_view name) noexcept {
    switch (name.size()) {
    case 5:
        if (name == "Sleep") return ThreadOp::Sleep;
        return ThreadOp::None;
    case 7:
        if (name == "SleepEx") return ThreadOp::SleepEx;
        return ThreadOp::None;
    case 8:
        if (name == "SetEvent") return ThreadOp::SetEvent;
        return ThreadOp::None;
    case 10:
        if (name == "ResetEvent") return ThreadOp::ResetEvent;
        if (name == "PulseEvent") return ThreadOp::PulseEvent;
        if (name == "OpenThread") return ThreadOp::OpenThread;
        if (name == "OpenEventW") return ThreadOp::OpenEventW;
        if (name == "OpenEventA") return ThreadOp::OpenEventA;
        if (name == "OpenMutexW") return ThreadOp::OpenMutexW;
        if (name == "OpenMutexA") return ThreadOp::OpenMutexA;
        return ThreadOp::None;
    case 11:
        if (name == "CloseHandle") return ThreadOp::CloseHandle;
        if (name == "GetThreadId") return ThreadOp::GetThreadId;
        return ThreadOp::None;
    case 12:
        if (name == "ReleaseMutex") return ThreadOp::ReleaseMutex;
        if (name == "CreateEventW") return ThreadOp::CreateEventW;
        if (name == "CreateEventA") return ThreadOp::CreateEventA;
        if (name == "CreateMutexW") return ThreadOp::CreateMutexW;
        if (name == "CreateMutexA") return ThreadOp::CreateMutexA;
        if (name == "CreateThread") return ThreadOp::CreateThread;
        if (name == "ResumeThread") return ThreadOp::ResumeThread;
        if (name == "QueueUserAPC") return ThreadOp::QueueUserAPC;
        return ThreadOp::None;
    case 13:
        if (name == "SuspendThread") return ThreadOp::SuspendThread;
        return ThreadOp::None;
    case 14:
        if (name == "SwitchToThread") return ThreadOp::SwitchToThread;
        if (name == "CreateEventExW") return ThreadOp::CreateEventExW;
        if (name == "CreateEventExA") return ThreadOp::CreateEventExA;
        if (name == "CreateMutexExW") return ThreadOp::CreateMutexExW;
        if (name == "CreateMutexExA") return ThreadOp::CreateMutexExA;
        if (name == "GetThreadTimes") return ThreadOp::GetThreadTimes;
        if (name == "_beginthreadex") return ThreadOp::BeginThreadEx;
        if (name == "OpenSemaphoreW") return ThreadOp::OpenSemaphoreW;
        if (name == "OpenSemaphoreA") return ThreadOp::OpenSemaphoreA;
        return ThreadOp::None;
    case 15:
        if (name == "DuplicateHandle") return ThreadOp::DuplicateHandle;
        if (name == "TerminateThread") return ThreadOp::TerminateThread;
        return ThreadOp::None;
    case 16:
        if (name == "ReleaseSemaphore") return ThreadOp::ReleaseSemaphore;
        if (name == "CreateSemaphoreW") return ThreadOp::CreateSemaphoreW;
        if (name == "CreateSemaphoreA") return ThreadOp::CreateSemaphoreA;
        if (name == "SetWaitableTimer") return ThreadOp::SetWaitableTimer;
        if (name == "GetThreadContext") return ThreadOp::GetThreadContext;
        if (name == "SetThreadContext") return ThreadOp::SetThreadContext;
        return ThreadOp::None;
    case 17:
        if (name == "GetExitCodeThread") return ThreadOp::GetExitCodeThread;
        if (name == "GetThreadPriority") return ThreadOp::GetThreadPriority;
        if (name == "SetThreadPriority") return ThreadOp::SetThreadPriority;
        return ThreadOp::None;
    case 18:
        if (name == "CreateSemaphoreExW") return ThreadOp::CreateSemaphoreExW;
        if (name == "CreateSemaphoreExA") return ThreadOp::CreateSemaphoreExA;
        if (name == "SetWaitableTimerEx") return ThreadOp::SetWaitableTimerEx;
        if (name == "OpenWaitableTimerW") return ThreadOp::OpenWaitableTimerW;
        if (name == "OpenWaitableTimerA") return ThreadOp::OpenWaitableTimerA;
        return ThreadOp::None;
    case 19:
        if (name == "WaitForSingleObject") return ThreadOp::WaitForSingleObject;
        if (name == "SignalObjectAndWait") return ThreadOp::SignalObjectAndWait;
        if (name == "CancelWaitableTimer") return ThreadOp::CancelWaitableTimer;
        return ThreadOp::None;
    case 20:
        if (name == "GetHandleInformation") return ThreadOp::GetHandleInformation;
        if (name == "SetHandleInformation") return ThreadOp::SetHandleInformation;
        if (name == "GetProcessIdOfThread") return ThreadOp::GetProcessIdOfThread;
        if (name == "GetThreadDescription") return ThreadOp::GetThreadDescription;
        if (name == "SetThreadDescription") return ThreadOp::SetThreadDescription;
        if (name == "CreateWaitableTimerW") return ThreadOp::CreateWaitableTimerW;
        if (name == "CreateWaitableTimerA") return ThreadOp::CreateWaitableTimerA;
        return ThreadOp::None;
    case 21:
        if (name == "WaitForSingleObjectEx") return ThreadOp::WaitForSingleObjectEx;
        if (name == "SetThreadAffinityMask") return ThreadOp::SetThreadAffinityMask;
        return ThreadOp::None;
    case 22:
        if (name == "WaitForMultipleObjects") return ThreadOp::WaitForMultipleObjects;
        if (name == "GetThreadGroupAffinity") return ThreadOp::GetThreadGroupAffinity;
        if (name == "SetThreadGroupAffinity") return ThreadOp::SetThreadGroupAffinity;
        if (name == "CreateWaitableTimerExW") return ThreadOp::CreateWaitableTimerExW;
        if (name == "CreateWaitableTimerExA") return ThreadOp::CreateWaitableTimerExA;
        return ThreadOp::None;
    case 23:
        if (name == "SetThreadIdealProcessor") return ThreadOp::SetThreadIdealProcessor;
        return ThreadOp::None;
    case 24:
        if (name == "WaitForMultipleObjectsEx") return ThreadOp::WaitForMultipleObjectsEx;
        return ThreadOp::None;
    case 25:
        if (name == "GetThreadIdealProcessorEx") return ThreadOp::GetThreadIdealProcessorEx;
        if (name == "SetThreadIdealProcessorEx") return ThreadOp::SetThreadIdealProcessorEx;
        return ThreadOp::None;
    default:
        return ThreadOp::None;
    }
}

Word security_flags(Call& call) {
    const auto address = call.arg(0);
    if (!address) return 0;
    if (call.memory.read<Word>(address) < 24) throw Failure{invalid_parameter};
    // Every guest object belongs to the one guest account, so a descriptor
    // only has to be well formed; it grants nothing further.
    if (const auto descriptor = call.memory.read<Va>(address+8);
        descriptor && call.memory.read<std::uint8_t>(descriptor) != 1) throw Failure{1338};
    return call.memory.read<Word>(address+16) ? inherit : 0;
}


std::u16string object_name(Call& call, Va pointer, bool wide) {
    if (!pointer) return {};
    if (wide) return call.wide(pointer);
    const auto text = call.narrow(pointer);
    std::u16string result;
    result.reserve(text.size());
    for (unsigned char c : text) result.push_back(c);
    return result;
}

bool owns(Va handle) {
    return (handle >= first_handle && handle < end_handle) || handle == current_thread;
}

} // namespace

// One process-local monitor serializes readiness tests and consumption. A
// failed wait-all never consumes a semaphore token, a mutex or an auto event.
// The monitor is never held while executing a guest callback or joining.
struct ThreadApi::Impl final : UserSync::Blocking {
    std::uint64_t instance_id{next_thread_api_id()};

    Impl(RunThread run, VirtualMemory* vm) : run(std::move(run)), vm(vm) {
        main->id.store(1, std::memory_order_relaxed);
        main->thread->clock.start();
        live.emplace(1u, main);
        auto& sc = self_cache();
        sc.instance = instance_id;
        sc.task = main.get();
        sc.worker = false;
    }

    ~Impl() {
        auto& sc = self_cache();
        if (sc.instance == instance_id) sc = {};
    }

    RunThread run;
    VirtualMemory* vm;
    std::function<WaitSource(Va)> external_wait;
    std::mutex mutex;
    std::condition_variable changed;
    DirectWaiter *all_direct_head{}, *all_direct_tail{};
    std::shared_ptr<Shared> arena;
    std::uint16_t home{};      // this process's place in it
    bool shared_mutexes{};     // some thread has owned one
    std::mutex wrappers_mutex; // below: the objects of this process, by place in the arena
    std::map<unsigned,std::weak_ptr<Object>> wrappers;
    HandleTable handles;
    std::vector<std::weak_ptr<Object>> mutexes; // every live mutex, and expired ones until the next sweep
    std::size_t mutex_sweep{64};
    ObjectNames names;
    std::list<std::thread> workers;
    std::map<Identity, Handle> active;
    // Register before launch so ExitThread observes a just-created or
    // suspended child even after its last external handle was closed.
    std::unordered_map<Word, Handle> live;
    Handle main = std::make_shared<Object>(Kind::Thread);
    UserSync user{*this};
    Word next_id = 2;
    std::function<Word()> allocate_id;
    Word new_id() {
        const auto id = allocate_id ? allocate_id() : next_id++;
        if (!id) throw Failure{1816}; // ERROR_NOT_ENOUGH_QUOTA
        return id;
    }
    bool stopping{};
    std::atomic_bool halted{}; // `stopping` for services outside the monitor
    // Every worker has been joined after a process exit. The exiting thread
    // still runs DLL detach code, which may use uncontended locks, events
    // and handles; nothing else can wake a blocked wait any more.
    bool drained{};
    bool contexts{}; // workers publish guest contexts through attach() and begin()
    std::exception_ptr failure;
    std::atomic<Va> next_timer_id{1};
    using Alarm = std::pair<time::Deadline,Va>;
    std::map<Alarm,std::weak_ptr<Object>> alarms;
    std::thread timer_thread;

    void link_all_direct(DirectWaiter& w) noexcept {
        w.all_prev = all_direct_tail;
        w.all_next = nullptr;
        if (all_direct_tail) all_direct_tail->all_next = &w;
        else all_direct_head = &w;
        all_direct_tail = &w;
    }
    void unlink_all_direct(DirectWaiter& w) noexcept {
        if (w.all_prev) w.all_prev->all_next = w.all_next;
        else all_direct_head = w.all_next;
        if (w.all_next) w.all_next->all_prev = w.all_prev;
        else all_direct_tail = w.all_prev;
        w.all_prev = w.all_next = nullptr;
    }

    ThreadPool pool{ThreadPool::Host{
        mutex, changed, stopping,
        [this] { check_stop(); },
        [this](Va handle) {
            const auto object = get(handle, synchronize);
            if (object->kind == Kind::Mutex) throw Failure{invalid_handle};
            return [waiting = std::make_shared<Waiting>(object)] {
                const auto& object = *waiting->object;
                StateLock access(object);
                if (!object.ready({})) return false;
                waiting->object->acquire({},0);
                return true;
            };
        },
        [this](Va handle) {
            auto event = get(handle, Kind::Event, 2);
            return [this, event] { signal(event); };
        },
        [this](Va entry, std::span<const Va> arguments) {
            auto task = std::make_shared<Object>(Kind::Thread);
            {
                std::lock_guard lock(mutex);
                if (stopping) return;
                const auto tid = new_id();
                task->id.store(tid, std::memory_order_relaxed);
                task->thread->entry = entry;
                task->thread->arguments.assign(arguments.begin(), arguments.end());
                live.emplace(tid,task);
            }
            execute(task);
        },
        [this](std::exception_ptr error) {
            if (!failure) failure = error;
            halt();
        }
    }};

    void halt() {
        stopping = true;
        halted.store(true, std::memory_order_release);
        changed.notify_all();
        for (auto* w = all_direct_head; w; w = w->all_next) w->cv->notify_one();
        if (main->thread->sleep_cv) main->thread->sleep_cv->notify_one();
        if (main->thread->parker) main->thread->parker->signal();
        for (const auto& [_, task] : active) {
            if (task->thread->sleep_cv) task->thread->sleep_cv->notify_one();
            if (task->thread->parker) task->thread->parker->signal();
        }
    }

    Va allocate(std::size_t bytes) override { return vm ? vm->allocate(bytes,true) : 0; }

    // The waits of UserSync sleep outside the monitor, but a suspender or
    // terminator finds the thread through it.
    bool begin(const std::shared_ptr<UserSync::Parker>& parker, bool timed) override {
        Lock lock(mutex);
        if (exiting_thread()) {
            if (timed) return false;
            throw Failure{995}; // it would hang
        }
        auto* task = self_raw();
        check_interrupted(*task);
        task->thread->parker = parker;
        ++task->thread->blocked;
        if (task->thread->suspend_count) changed.notify_all();
        return true;
    }
    void end() override {
        Lock lock(mutex);
        auto* task = self_raw();
        task->thread->parker = nullptr;
        --task->thread->blocked;
        check_interrupted(*task);
    }
    Word thread_id() override {
        const auto& sc = self_cache();
        if (sc.instance == instance_id) return sc.task->id.load(std::memory_order_relaxed);
        Lock lock(mutex);
        return self_raw()->id.load(std::memory_order_relaxed);
    }
    void check_interrupted(const Object& task) const {
        check_stop();
        if (task.thread->terminate && &task != main.get()) throw Terminated{*task.thread->terminate};
    }

    Va user_sync(UserSync::Op op, Call& call) {
        try {
            if (halted.load(std::memory_order_acquire)) {
                Lock lock(mutex);
                check_stop();
            }
            const auto result = user.invoke(op,call);
            if (result.error) call.error(result.error);
            return result.value;
        } catch (Failure e) {
            call.error(e.error);
        } catch (const MemoryFault&) {
            call.error(998);
        }
        return 0;
    }

    Object* self_raw() const {
        const auto& sc = self_cache();
        if (sc.instance == instance_id) return sc.task;
        const auto it = active.find(std::this_thread::get_id());
        return it == active.end() ? main.get() : it->second.get();
    }

    bool is_worker() const {
        const auto& sc = self_cache();
        if (sc.instance == instance_id) return sc.worker;
        return active.contains(std::this_thread::get_id());
    }

    Handle self() const {
        const auto& sc = self_cache();
        if (sc.instance == instance_id && !sc.worker) return main;
        const auto it = active.find(std::this_thread::get_id());
        return it == active.end() ? main : it->second;
    }

    Owner identity() const { return {reinterpret_cast<std::uint64_t>(pthread_self()),home}; }

    // A lasting interest in an object, so that other processes wake this one.
    struct Waiting {
        explicit Waiting(Handle target) : object(std::move(target)) { enter(*object); }
        ~Waiting() { leave(*object); }
        Waiting(const Waiting&) = delete;
        Waiting& operator=(const Waiting&) = delete;
        Handle object;
    };
    static void enter(Object& object) {
        if (object.waiters++ || !object.share) return;
        StateLock access(object);
        Shared::mark(object.share->object().waiters,object.share->arena().self());
    }
    static void leave(Object& object) {
        if (--object.waiters || !object.share) return;
        StateLock access(object);
        Shared::mark(object.share->object().waiters,object.share->arena().self(),false);
    }

    static bool shareable(Kind kind) {
        return kind == Kind::Event || kind == Kind::Mutex || kind == Kind::Semaphore || kind == Kind::Timer;
    }
    void attach_share(const Handle& object, std::shared_ptr<Shared::Share> share) {
        std::lock_guard guard(wrappers_mutex);
        object->state = &share->object().sync;
        const auto index = share->index();
        object->share = std::move(share);
        wrappers[index] = object;
    }
    // Moves the state of an object to the arena for another process to use.
    bool promote(const Handle& object) {
        if (object->share) return true;
        if (!arena || !shareable(object->kind)) return false;
        auto made = arena->create({},static_cast<std::uint8_t>(type_of(object->kind)),object->own);
        if (!made.share) return false;
        if (object->kind == Kind::Mutex) shared_mutexes = true;
        attach_share(object,std::move(made.share));
        if (const auto waiters = std::exchange(object->waiters,0)) {
            enter(*object);
            object->waiters = waiters;
        }
        if (object->direct_count) object->wake_direct();
        return true;
    }
    // This process's view of an object in the arena.
    Handle wrap(const Shared::Made& made) {
        std::lock_guard guard(wrappers_mutex);
        const auto index = made.share->index();
        if (const auto it = wrappers.find(index); it != wrappers.end()) {
            if (auto object = it->second.lock(); object && object->share->generation() == made.share->generation()) return object;
        }
        std::erase_if(wrappers,[](const auto& item) { return item.second.expired(); });
        const auto type = static_cast<ObjectType>(made.type);
        const auto kind = type == ObjectType::Event ? Kind::Event : type == ObjectType::Mutant ? Kind::Mutex :
                          type == ObjectType::Semaphore ? Kind::Semaphore : Kind::Timer;
        const auto object = std::make_shared<Object>(kind);
        object->type = type;
        object->share = made.share;
        const auto& item = made.share->object();
        object->state = &made.share->object().sync;
        object->path.assign(item.name,item.units);
        if (kind == Kind::Timer) {
            object->timer = std::make_unique<Object::Timer>();
            object->timer->id = next_timer_id++;
        }
        wrappers[index] = object;
        return object;
    }

    void take(const Handle& object) {
        if (object->kind != Kind::Mutex) return;
        if (object->share) shared_mutexes = true;
        else if (!object->tracked) track_mutex(object);
    }

    Va insert(const Handle& object, Word access = UINT32_MAX, Word flags = 0, Va exact = 0) {
        return handles.insert(object, access, flags, exact);
    }

    Entry& entry(Va handle) {
        return handles.at(handle);
    }

    Handle get(Va handle, Word any = 0) {
        if (handle == current_thread) return self();
        const auto& item = handles.at(handle);
        if (any && !(item.access & any)) throw Failure{5};
        return item.object;
    }

    Handle get(Va handle, Kind kind, Word any = 0) {
        const auto object = get(handle, any);
        if (object->kind != kind) throw Failure{invalid_handle};
        return object;
    }

    // Borrowed lookup while holding `mutex`: avoids shared_ptr refcount traffic
    // on non-blocking operations that never release the lock.
    Object* get_raw(Va handle, Word any = 0) {
        if (handle == current_thread) return self_raw();
        const auto& item = handles.at(handle);
        if (any && !(item.access & any)) throw Failure{5};
        return item.object.get();
    }

    Object* get_raw(Va handle, Kind kind, Word any = 0) {
        auto* object = get_raw(handle, any);
        if (object->kind != kind) throw Failure{invalid_handle};
        return object;
    }

    void cancel_timer(Object::Timer& timer) {
        alarms.erase({timer.due,timer.id});
        timer.due=time::Deadline::max();
        if (auto task=timer.issuer.lock()) {
            std::erase_if(task->thread->apcs,[&](const ThreadData::Apc& item) { return item.timer==timer.id; });
            task->thread->apc_count.store(static_cast<std::uint32_t>(task->thread->apcs.size()), std::memory_order_release);
        }
        timer.issuer.reset();
        timer.callback=0;
        timer.keep.reset();
        changed.notify_all();
    }

    void close(Va token) {
        auto& handle=handles.at(token);
        if (handle.flags & protect_from_close) throw Failure{invalid_handle};
        const auto object=handle.object;
        if (object->timer && object.use_count()==2) {
            auto& timer=*object->timer;
            if (!object->share || timer.due==time::Deadline::max()) cancel_timer(timer);
            else timer.keep=object; // for the other processes
        }
        handles.erase(token);
    }

    // Only the monitor owns the deadline queue. Guest code runs on the
    // issuing thread when it enters an alertable wait, never on this clock
    // thread. Duplicate handles share one signal and one outstanding APC.
    void expire(const Handle& object,time::Deadline now) {
        auto& timer=*object->timer;
        if (object->share) {
            StateLock access(*object);
            // Another process has set the timer since.
            if (object->state->epoch != timer.epoch) { timer.due=time::Deadline::max(); timer.keep.reset(); return; }
        }
        if (timer.callback) {
            auto task=timer.issuer.lock();
            if (!task || task->thread->completed) {
                cancel_timer(timer);
                return;
            }
            if (std::ranges::none_of(task->thread->apcs,[&](const ThreadData::Apc& item) { return item.timer==timer.id; })) {
                const auto utc=time::file_time();
                task->thread->push({timer.callback,{timer.argument,Word(utc),Word(utc>>32)},3,timer.id});
            }
        }
        bool manual = false;
        {
            StateLock access(*object);
            object->state->count=1;
            manual = object->state->manual != 0;
            access.changed(*object);
        }
        if (timer.period.count()) {
            const auto intervals=(now-timer.due)/timer.period+1;
            timer.due+=timer.period*intervals;
            alarms.emplace(Alarm{timer.due,timer.id},object);
        } else {
            timer.due=time::Deadline::max();
            timer.keep.reset();
        }
        if (object->direct_count) object->wake_direct(manual ? UINT32_MAX : 1u);
        if (object->waiters > object->direct_count || timer.callback) changed.notify_all();
    }

    void run_timers() {
        Lock lock(mutex);
        try {
            while (!stopping) {
                if (alarms.empty()) {
                    changed.wait(lock,[&] { return stopping || !alarms.empty(); });
                    continue;
                }
                const auto due=alarms.begin()->first.first;
                const auto now=time::Clock::now();
                if (now<due) { changed.wait_until(lock,due); continue; }
                auto object=alarms.begin()->second.lock();
                alarms.erase(alarms.begin());
                if (object) expire(object,now);
            }
        } catch (...) {
            if (!failure) failure=std::current_exception();
            halt();
        }
    }

    Va set_timer(string_view name,Call& call) {
        const auto object=get(call.arg(0),Kind::Timer,2); // TIMER_MODIFY_STATE
        auto& timer=*object->timer;
        if (name=="CancelWaitableTimer") {
            cancel_timer(timer);
            StateLock access(*object);
            timer.epoch=++object->state->epoch;
            return 1; // Cancel leaves the signaled state unchanged.
        }
        const auto period=static_cast<std::int32_t>(call.arg(2));
        if (!call.arg(1) || period<0) throw Failure{invalid_parameter};
        const auto due=time::deadline(call.memory.read<Va>(call.arg(1)));
        const auto callback=call.arg(3), argument=call.arg(4);
        const auto resume=call.arg(5);
        if (name=="SetWaitableTimerEx" && resume) throw Failure{50};
        if (!timer_thread.joinable() && due!=time::Deadline::max()) {
            try { timer_thread=std::thread([this] { run_timers(); }); }
            catch (const std::system_error&) { throw Failure{8}; }
        }
        cancel_timer(timer);
        timer.period=std::chrono::milliseconds(period);
        timer.due=due;
        timer.callback=callback;
        timer.argument=argument;
        if (callback) timer.issuer=self();
        {
            StateLock access(*object);
            timer.epoch=++object->state->epoch;
            object->state->count=0;
        }
        const auto now=time::Clock::now();
        if (due<=now) expire(object,now);
        else if (due!=time::Deadline::max()) alarms.emplace(Alarm{due,timer.id},object);
        changed.notify_all();
        if (resume) call.error(50); // No privilege to wake the physical Mac.
        return 1;
    }

    Va duplicate(Call& call) {
        const auto token = call.arg(1), target = call.arg(2);
        const auto options = Word(call.arg(6));
        if (call.arg(0) != UINT64_MAX) throw Failure{invalid_handle};
        auto source = token == current_thread ? Entry{self()} : entry(token);
        // DUPLICATE_CLOSE_SOURCE also closes on a failed target write.
        if ((options & 1) && token != current_thread) close(token);
        if (options & ~3u) throw Failure{invalid_parameter};
        if (!target && (options & 1)) return 1;
        if (target != UINT64_MAX) throw Failure{invalid_handle};
        const auto rights = options & 2 ? source.access : Word(call.arg(4));
        if (rights & ~source.access) throw Failure{5};
        if (!call.arg(3)) throw Failure{invalid_parameter};
        const auto copy = insert(source.object,rights,Word(call.arg(5)) ? inherit : 0);
        try { call.memory.write(call.arg(3),copy); }
        catch (...) { handles.erase(copy); throw; }
        return 1;
    }

    bool exiting_thread() const {
        return drained && !is_worker();
    }

    void check_stop() const {
        if (!stopping || exiting_thread()) return;
        if (is_worker()) throw Stop{};
        if (failure) std::rethrow_exception(failure);
        throw Failure{995}; // ERROR_OPERATION_ABORTED
    }

    template<class Predicate>
    bool wait(Lock& lock, Word milliseconds, Predicate ready) {
        auto* task = self_raw();
        const bool worker = is_worker();
        const auto terminating = [&] {
            return worker && task->thread->terminate.has_value();
        };
        if (exiting_thread()) {
            // A timed wait can only time out; an infinite one would hang.
            if (ready()) return true;
            if (milliseconds != infinite) return false;
            throw Failure{995};
        }
        const auto done = [&] { return stopping || terminating() || ready(); };
        if (!done()) {
            if (!milliseconds) return false;
            // Inside the monitor the guest CPU cannot change, so a suspender
            // may inspect it without waiting for this service to return.
            struct Quiescent {
                Impl& monitor;
                Object* task;
                Quiescent(Impl& monitor, Object* t) : monitor(monitor), task(t) {
                    ++task->thread->blocked;
                    if (task->thread->suspend_count) monitor.changed.notify_all();
                }
                ~Quiescent() { --task->thread->blocked; }
            } quiescent{*this, task};
            if (milliseconds == infinite) changed.wait(lock, done);
            else if (!changed.wait_for(lock, std::chrono::milliseconds(milliseconds), done)) return false;
        }
        check_stop();
        if (terminating()) throw Terminated{*task->thread->terminate};
        return true;
    }

    // Targeted non-alertable Sleep(ms > 0) on this thread's own condvar so
    // unrelated SetEvent/ReleaseMutex signals never wake a sleeping thread.
    void sleep_timed(Lock& lock, Word milliseconds) {
        auto* task = self_raw();
        const bool worker = is_worker();
        if (exiting_thread()) {
            if (milliseconds != infinite) return;
            throw Failure{995};
        }
        auto& cv = thread_wait_cv();
        DirectWaiter dw{&cv};
        link_all_direct(dw);
        auto* prev_sleep = std::exchange(task->thread->sleep_cv, &cv);
        ++task->thread->blocked;
        if (task->thread->suspend_count) changed.notify_all();
        struct Guard {
            Impl& monitor;
            Object* task;
            DirectWaiter& dw;
            std::condition_variable* prev;
            ~Guard() {
                --task->thread->blocked;
                task->thread->sleep_cv = prev;
                monitor.unlink_all_direct(dw);
            }
        } guard{*this, task, dw, prev_sleep};
        const auto done = [&] { return stopping || (worker && task->thread->terminate.has_value()); };
        if (!done()) {
            if (milliseconds == infinite) cv.wait(lock, done);
            else cv.wait_for(lock, std::chrono::milliseconds(milliseconds), done);
        }
        check_stop();
        if (worker && task->thread->terminate.has_value()) throw Terminated{*task->thread->terminate};
    }

    // A waiting thread keeps a mutex alive after its last handle is closed,
    // so an ending owner abandons every live mutex, not only the open ones.
    void track_mutex(const Handle& object) {
        if (mutexes.size() >= mutex_sweep) {
            std::erase_if(mutexes, [](const auto& item) { return item.expired(); });
            mutex_sweep = std::max<std::size_t>(64, mutexes.size()*2);
        }
        mutexes.push_back(object);
        object->tracked = true;
    }

    void complete(const Handle& task, Word code) {
        const auto key = identity();
        live.erase(task->id.load(std::memory_order_relaxed));
        for (const auto& item : mutexes) {
            const auto obj = item.lock();
            if (obj && !obj->share && obj->owned_by(key)) {
                obj->state->owner = 0;
                obj->state->count = 0;
                obj->state->abandoned = 1;
                if (obj->direct_count) obj->wake_direct(1);
            }
        }
        if (shared_mutexes) arena->abandon(key.thread);
        task->thread->clock.finish();
        task->exit_code = code;
        task->thread->completed = true;
        if (task->direct_count) task->wake_direct();
        changed.notify_all();
    }

    void execute(const Handle& task) {
        const auto key = std::this_thread::get_id();
        Word code = 995;
        std::exception_ptr error;
        auto& sc = self_cache();
        const auto prev_cache = sc;
        struct ResetCache {
            ThreadSelfCache& slot;
            ThreadSelfCache prev;
            ~ResetCache() { slot = prev; }
        } reset_cache{sc, prev_cache};
        try {
            {
                Lock lock(mutex);
                active.emplace(key, task);
                sc = {instance_id, task.get(), true};
                // Guest workers park in ThreadApi::begin() once their stack
                // exists. A host-driven worker has nothing to park, so it
                // simply does not start until the last ResumeThread.
                // A guest worker starts its CPU clock in begin(), so a thread
                // created suspended reports no time until it is resumed.
                if (!contexts) {
                    changed.wait(lock, [&] { return stopping || !task->thread->suspend_count; });
                    task->thread->clock.start();
                }
                check_stop();
            }
            code = run(task->id.load(std::memory_order_relaxed), task->thread->entry, task->thread->arguments);
        } catch (Stop&) {
            // Process teardown interrupts workers blocked in a service.
        } catch (const Terminated& terminated) {
            code = terminated.code;
        } catch (...) {
            error = std::current_exception();
            code = 0xc0000001;
        }
        std::lock_guard lock(mutex);
        active.erase(key);
        complete(task, code);
        if (error && !failure) {
            failure = error;
            halt();
        }
    }

    void launch(const Handle& task) {
        if (drained) throw Failure{995};
        check_stop();
        try {
            workers.emplace_back([this, task] { execute(task); });
        } catch (const std::system_error&) {
            throw Failure{8};
        }
    }

    Va open_thread(Call& call) {
        const auto task = live.find(Word(call.arg(2)));
        if (task == live.end()) throw Failure{invalid_parameter};
        // Only live threads of this guest process can be opened by ID.
        // Query and set access include their corresponding limited rights.
        const auto requested = Word(call.arg(0));
        Word rights = requested & 0x1fffffu;
        if (requested & 0x12000000u) rights = 0x1fffffu; // GENERIC_ALL or MAXIMUM_ALLOWED
        if (requested & 0x80000000u) rights |= 0x20048u;
        if (requested & 0x40000000u) rights |= 0x203b2u;
        if (requested & 0x20000000u) rights |= 0x120000u;
        if (requested & ~0xf21fffffu) throw Failure{5};
        if (rights & 0x40) rights |= 0x800;
        if (rights & 0x20) rights |= 0x400;
        return insert(task->second,rights,call.arg(1) ? inherit : 0);
    }

    Va thread_description(Call& call, bool set) {
        // Unlike the older BOOL APIs these functions return HRESULT. The
        // caller owns a separate LocalFree-compatible copy on each query.
        try {
            auto task = get(call.arg(0),Kind::Thread,set ? 0x420 : 0x840);
            const auto arg = call.arg(1);
            if (!arg) return 0x80004003u;
            if (set) {
                task->thread->description = call.wide(arg);
            } else {
                if (!vm) return 0x80004001u;
                call.memory.check_write(arg,sizeof(Va));
                const auto bytes = (task->thread->description.size()+1)*sizeof(char16_t);
                const auto copy = vm->allocate(bytes);
                if (!copy) return 0x8007000eu;
                try {
                    call.memory.write(copy,task->thread->description.c_str(),bytes);
                    call.memory.write(arg,copy);
                } catch (...) {
                    vm->release(copy);
                    throw;
                }
            }
            return 0;
        } catch (Failure e) { return 0x80070000u | e.error; }
        catch (const MemoryFault&) { return 0x80004003u; }
        catch (const std::bad_alloc&) { return 0x8007000eu; }
        catch (const std::runtime_error&) { return 0x80070057u; }
    }

    Va processor_info(string_view name, Call& call) {
        const bool query = name.starts_with("Get");
        auto* task = get_raw(call.arg(0),Kind::Thread,query ? 0x840 : 0x20);
        const auto arg = call.arg(1);
        const auto cur_ideal = task->thread->ideal.load(std::memory_order_relaxed);
        const auto old = cur_ideal == 64 ? 0u : cur_ideal;
        if (name == "SetThreadIdealProcessor") {
            if (Word(arg) == 64) return old; // MAXIMUM_PROCESSORS means query
            if (Word(arg) >= 8) throw Failure{invalid_parameter};
            task->thread->ideal.store(Word(arg), std::memory_order_relaxed);
            return old;
        }
        // PROCESSOR_NUMBER and GROUP_AFFINITY use a single virtual group.
        // Write the previous value before committing so a bad output cannot
        // change scheduling state. Requested and previous buffers may alias.
        if (name.ends_with("IdealProcessorEx")) {
            if (query) call.memory.write<Word>(arg,old<<16);
            else {
                const auto value = call.memory.read<Word>(arg);
                if (value & ~0x70000u) throw Failure{invalid_parameter};
                if (call.arg(2)) call.memory.write<Word>(call.arg(2),old<<16);
                task->thread->ideal.store(value>>16, std::memory_order_relaxed);
            }
        } else {
            using Affinity = std::array<Va,2>;
            const Affinity previous{task->thread->affinity.load(std::memory_order_relaxed),0};
            if (query) call.memory.write(arg,previous);
            else {
                const auto group = call.memory.read<Affinity>(arg);
                if (!group[0] || group[0] > 0xff || group[1]) throw Failure{invalid_parameter};
                if (call.arg(2)) call.memory.write(call.arg(2),previous);
                task->thread->affinity.store(group[0], std::memory_order_relaxed);
            }
        }
        return 1;
    }

    static void refresh(Object& task) {
        auto& td = *task.thread;
        td.attention.store(td.suspend_count != 0 || td.staged != nullptr || td.terminate.has_value(),
                           std::memory_order_release);
    }

    // Only context state is replaced. Thread identity (TEB base, virtual
    // processor) stays with the running thread. The staged image began as
    // a snapshot of this stopped thread, so its upper vector halves are the
    // live ones unless a CONTEXT_XSTATE edit replaced them.
    static void install(Cpu& live, const Cpu& edited) {
        std::ranges::copy(edited.gpr, live.gpr);
        std::memcpy(live.xmm, edited.xmm, sizeof(live.xmm));
        std::memcpy(live.ymm_hi, edited.ymm_hi, sizeof(live.ymm_hi));
        live.rip = edited.rip;
        live.rflags = edited.rflags;
        live.mxcsr = edited.mxcsr;
        live.x87 = edited.x87;
    }

    // Executed by the guest thread itself between instructions. Another
    // thread observes `parked` under the monitor and cannot see it retire
    // anything until the matching ResumeThread.
    void hold(Lock& lock, Object& task) {
        auto& td = *task.thread;
        if (td.suspend_count && !td.terminate) {
            td.parked = true;
            changed.notify_all();
            changed.wait(lock, [&] { return stopping || !td.suspend_count || td.terminate; });
            td.parked = false;
        }
        if (td.terminate && is_worker()) throw Terminated{*td.terminate};
        if (stopping && is_worker()) throw Stop{};
    }

    // Context of a quiescent thread. One blocked in a service reports the
    // state in which that service returns to its caller.
    Cpu snapshot(const Object& task) const {
        const auto& td = *task.thread;
        if (td.staged) return *td.staged;
        if (td.start) return *td.start;
        Cpu cpu = td.guest->cpu;
        if (!td.parked) {
            cpu.rip = td.guest->memory.read<Va>(cpu.gpr[Rsp]);
            cpu.gpr[Rsp] += 8;
        }
        return cpu;
    }

    // Rendezvous with a suspended thread at its next instruction boundary or
    // service wait. A thread that arrives at neither for this long is in a
    // service that waits for the host, and its context does not change.
    static constexpr Word settle_time = 250;
    static bool settled(const Object& task) {
        const auto& td = *task.thread;
        return td.completed || !td.suspend_count || (td.guest && (td.parked || td.blocked));
    }

    Word remote(Lock& lock, Word id, ThreadApi::Remote operation, Word value, Cpu* cpu) {
        using Remote = ThreadApi::Remote;
        if (stopping) throw Failure{5};
        if (!id) { // every thread
            Word last{};
            for (const auto& [_,task] : live) {
                if (task->thread->completed) continue;
                last = task->thread->suspend_count;
                if (operation == Remote::Suspend) { if (last < maximum_suspend_count) ++task->thread->suspend_count; }
                else if (last) --task->thread->suspend_count;
                refresh(*task);
            }
            changed.notify_all();
            return last;
        }
        Handle task;
        if (const auto it = live.find(id); it != live.end()) task = it->second;
        else task = handles.find_thread(id);
        if (!task) throw Failure{invalid_parameter};
        if (operation == Remote::Status) return task->exit_code;
        auto& td = *task->thread;
        if (td.completed) throw Failure{5};
        const auto previous = td.suspend_count;
        switch (operation) {
        case Remote::Suspend:
            if (previous >= maximum_suspend_count) throw Failure{signal_refrained};
            ++td.suspend_count;
            refresh(*task);
            return previous;
        case Remote::Resume:
            if (previous) {
                --td.suspend_count;
                refresh(*task);
                changed.notify_all();
            }
            return previous;
        case Remote::Terminate:
            if (task == main) throw Failure{5};
            td.terminate = value;
            refresh(*task);
            changed.notify_all();
            if (td.sleep_cv) td.sleep_cv->notify_one();
            if (td.parker) td.parker->signal();
            return 0;
        case Remote::Get:
        case Remote::Set:
            if (!previous) throw Failure{invalid_parameter};
            changed.wait_for(lock,std::chrono::milliseconds(settle_time),[&] { return stopping || settled(*task); });
            if (td.completed || stopping) throw Failure{5};
            if (!td.suspend_count) throw Failure{invalid_parameter};
            if (!td.guest) throw Failure{50};
            if (operation == Remote::Get) *cpu = snapshot(*task);
            else {
                td.staged = std::make_unique<Cpu>(*cpu);
                refresh(*task);
            }
            return 0;
        case Remote::Status: break;
        }
        return 0;
    }

    Va thread_context(Lock& lock, string_view name, Call& call) {
        namespace flag = context_flag;
        const bool set = name.starts_with("Set");
        const auto task = get(call.arg(0), Kind::Thread, set ? 0x10 : 0x08);
        const auto address = call.arg(1);
        if (!address || (address & 15)) throw Failure{998}; // ERROR_NOACCESS
        std::array<std::uint8_t,context_size> image;
        call.memory.read(address, image.data(), image.size());
        unsigned flags;
        std::memcpy(&flags, image.data() + 0x30, sizeof(flags));
        if (!(flags & flag::amd64) || (flags & ~(flag::amd64 | flag::groups | flag::xstate | flag::ignored)))
            throw Failure{invalid_parameter};
        auto& td = *task->thread;
        if (td.completed) throw Failure{5};
        if (task.get() != self_raw()) {
            // A running thread has no consistent context.
            if (!td.suspend_count) throw Failure{invalid_parameter};
            wait(lock, settle_time, [&] { return settled(*task); });
            if (td.completed) throw Failure{5};
            if (!td.suspend_count) throw Failure{invalid_parameter};
        }
        if (!td.guest) throw Failure{50};
        auto cpu = snapshot(*task);
        if (!set) {
            capture_context(cpu, flags, image);
            call.memory.write(address, image.data(), image.size());
            if (flags & flag::xstate) capture_xstate(call.memory, address, cpu);
            return 1;
        }
        install_context(cpu, flags, image);
        if (flags & flag::xstate) install_xstate(call.memory, address, cpu);
        td.staged = std::make_unique<Cpu>(cpu);
        refresh(*task);
        return 1;
    }

    Va create_thread(Call& call) {
        check_stop();
        const auto flags = static_cast<Word>(call.arg(4));
        if (flags & ~0x10004u) throw Failure{invalid_parameter};
        const auto task = std::make_shared<Object>(Kind::Thread);
        const auto tid = new_id();
        task->id.store(tid, std::memory_order_relaxed);
        auto& td = *task->thread;
        td.entry = call.arg(2);
        td.arguments = {call.arg(3)};
        td.suspend_count = flags & 4 ? 1 : 0;
        td.attention.store(td.suspend_count != 0, std::memory_order_relaxed);
        const auto result = insert(task,UINT32_MAX,security_flags(call));
        try {
            if (const auto output = call.arg(5)) call.memory.write(output, tid);
            // The creator returns through this service into retranslated
            // TSO code before the new thread can run a guest instruction.
            call.memory.order_accesses();
            live.emplace(tid,task);
            // A suspended thread still gets its stack, TEB and native worker
            // now, then parks before the loader notifications and entry.
            launch(task);
        } catch (...) {
            live.erase(tid);
            handles.erase(result);
            throw;
        }
        return result;
    }

    static ObjectType type_of(Kind kind) {
        switch (kind) {
        case Kind::Thread: return ObjectType::Thread;
        case Kind::Event: return ObjectType::Event;
        case Kind::Mutex: return ObjectType::Mutant;
        case Kind::Semaphore: return ObjectType::Semaphore;
        case Kind::Timer: return ObjectType::Timer;
        default: return ObjectType::None;
        }
    }

    // The rendezvous partners of a keyed event.
    struct Partner { bool release{}, met{}; };
    std::map<std::pair<const void*,Va>, std::list<Partner*>> partners;

    bool meet(Lock& lock, const void* event, Va key, bool release, Word milliseconds) {
        const auto place = std::pair{event,key};
        auto& queue = partners[place];
        for (auto it = queue.begin(); it != queue.end(); ++it)
            if ((*it)->release != release) {
                (*it)->met = true;
                queue.erase(it);
                if (queue.empty()) partners.erase(place);
                changed.notify_all();
                return true;
            }
        Partner self{release};
        queue.push_back(&self);
        const auto leave = [&] {
            if (self.met) return;
            auto& list = partners[place];
            list.remove(&self);
            if (list.empty()) partners.erase(place);
        };
        try { wait(lock, milliseconds, [&] { return self.met; }); }
        catch (...) { leave(); throw; }
        leave();
        return self.met;
    }

    // Release the threads that wait now, one for an automatic event, and
    // leave the event nonsignaled.
    void pulse_raw(Object& object) {
        bool manual = false;
        {
            StateLock access(object);
            auto& state = *object.state;
            state.count = 0;
            if (!state.waiting) return;
            ++state.pulses;
            manual = state.manual != 0;
            state.pulse_tokens = manual ? UINT32_MAX : std::min(state.waiting,state.pulse_tokens+1);
            access.changed(object);
        }
        if (object.direct_count) object.wake_direct(manual ? UINT32_MAX : 1u);
        if (object.waiters > object.direct_count) changed.notify_all();
    }
    void pulse(const Handle& object) { pulse_raw(*object); }

    // Generic rights stand for the rights of the object's type. An unknown
    // bit stays set, so that opening the object can refuse it.
    static Word specific(Kind kind, Word access) {
        const Word query = 1, modify = kind == Kind::Mutex ? 0 : 2, read_control = 0x20000;
        Word rights = access & 0x0dffffffu;
        if (access & 0x80000000u) rights |= read_control | query;
        if (access & 0x40000000u) rights |= read_control | modify;
        if (access & 0x20000000u) rights |= read_control | synchronize;
        if (access & 0x12000000u) rights |= 0x1f0000u | query | modify; // GENERIC_ALL, MAXIMUM_ALLOWED
        return rights;
    }

    Va named(string_view name, Call& call) {
        const bool open = name.starts_with("Open");
        const bool extended = name.ends_with("ExW") || name.ends_with("ExA");
        const auto kind = name.find("WaitableTimer") != string_view::npos ? Kind::Timer :
                          name.find("Event") != string_view::npos ? Kind::Event :
                          name.find("Mutex") != string_view::npos ? Kind::Mutex : Kind::Semaphore;
        const auto index = open ? 2 : kind == Kind::Semaphore ? 3 : extended ? 1 :
                           kind == Kind::Mutex || kind == Kind::Timer ? 2 : 3;
        if (kind==Kind::Timer && extended && (Word(call.arg(2))&~3u)) throw Failure{invalid_parameter};
        const auto key = object_name(call, call.arg(index), name.ends_with('W'));
        const auto flags = open ? Word(call.arg(1) != 0) : security_flags(call);
        if (open && !call.arg(2)) throw Failure{invalid_parameter};
        const auto rights = open || extended ? specific(kind,Word(call.arg(open ? 0 : kind == Kind::Semaphore ? 5 : 3)))
                                             : UINT32_MAX;
        std::u16string path;
        if (!key.empty()) {
            const auto existing = names.find_win32(key);
            if (existing.status) throw Failure{ObjectNames::win32_error(existing.status)};
            if (existing.type != ObjectType::None) {
                if (existing.type != type_of(kind)) throw Failure{invalid_handle};
                // The object grants its own rights and the standard ones.
                if (open && (!rights || rights & (0x0de0ffffu & (kind == Kind::Mutex ? ~1u : ~3u)))) throw Failure{5};
                if (!open) call.error(183); // ERROR_ALREADY_EXISTS
                return insert(std::static_pointer_cast<Object>(existing.object),rights,flags);
            }
            path = existing.path;
        }
        if (open) throw Failure{2};
        auto object = std::make_shared<Object>(kind);
        object->type = type_of(kind);
        auto& state = object->own;
        if (kind==Kind::Timer) {
            object->timer=std::make_unique<Object::Timer>();
            object->timer->id=next_timer_id++;
            state.manual=extended ? call.arg(2)&1 : call.arg(1)!=0;
        } else if (kind == Kind::Event) {
            state.manual = extended ? call.arg(2) & 1 : call.arg(1) != 0;
            state.count = extended ? (call.arg(2) >> 1) & 1 : call.arg(2) != 0;
        } else if (kind == Kind::Mutex) {
            if (extended ? (call.arg(2) & 1) : call.arg(1))
                object->acquire(identity(), self_raw()->id.load(std::memory_order_relaxed));
        } else {
            state.count = call.arg(1);
            state.maximum = call.arg(2);
            if (!state.maximum || state.maximum > 0x7fffffffu || state.count > state.maximum)
                throw Failure{invalid_parameter};
        }
        if (!path.empty()) {
            object->path = path;
            if (auto existing = publish(object)) {
                // Another process or thread has just made it.
                if (existing->kind != kind) throw Failure{invalid_handle};
                call.error(183);
                return insert(existing,rights,flags);
            }
            call.error(0);
        }
        take(object);
        return insert(object,rights,flags);
    }

    // Gives a new object its name, here and in the arena. Returns the object
    // that has the name already.
    Handle publish(const Handle& object) {
        if (arena) {
            const auto made = arena->create(object->path,static_cast<std::uint8_t>(object->type),object->own);
            if (made.existed) {
                if (made.type != static_cast<std::uint8_t>(object->type)) throw Failure{invalid_handle};
                auto other = wrap(made);
                names.insert(object->path,other->type,other);
                return other;
            }
            if (made.share) attach_share(object,made.share);
        }
        if (!names.insert(object->path,object->type,object)) throw Failure{183};
        return nullptr;
    }

    void signal_raw(Object& object, Word amount = 1, Memory* memory = nullptr, Va previous = 0) {
        Word wake_count = 1;
        {
            StateLock access(object);
            auto& state = *object.state;
            switch (object.kind) {
            case Kind::Event:
                state.count = 1;
                if (state.manual) wake_count = UINT32_MAX;
                break;
            case Kind::Semaphore:
                if (!amount || amount > 0x7fffffffu) throw Failure{invalid_parameter};
                if (amount > state.maximum - state.count) throw Failure{298}; // ERROR_TOO_MANY_POSTS
                if (previous) memory->write(previous, state.count);
                state.count += amount;
                wake_count = amount;
                break;
            case Kind::Mutex:
                if (!object.owned_by(identity())) throw Failure{288}; // ERROR_NOT_OWNER
                if (--state.count) return;
                state.owner = 0;
                break;
            case Kind::Thread:
            case Kind::Timer:
            case Kind::External:
            case Kind::Opaque:
                throw Failure{invalid_handle};
            }
            access.changed(object);
        }
        if (object.direct_count) object.wake_direct(wake_count);
        if (object.waiters > object.direct_count) changed.notify_all();
    }

    void signal(const Handle& object, Word amount = 1, Memory* memory = nullptr, Va previous = 0) {
        signal_raw(*object, amount, memory, previous);
    }

    void reset_raw(Object& event) {
        if (!event.share) { event.own.count = 0; return; }
        StateLock access(event);
        event.state->count = 0;
    }

    void reset(const Handle& event) { reset_raw(*event); }

    void deliver(Lock& lock, Call& call, const Handle& task) {
        auto& td = *task->thread;
        while (!td.apcs.empty()) {
            const auto apc = td.apcs.front();
            td.apcs.pop_front();
            td.apc_count.store(static_cast<std::uint32_t>(td.apcs.size()), std::memory_order_release);
            lock.unlock();
            try { call.callback(apc.callback,std::span(apc.arguments).first(apc.count)); }
            catch (...) { lock.lock(); throw; }
            lock.lock();
            check_stop();
        }
    }

    // Fast path for single-object WaitForSingleObject on a process-local
    // object: skips arena locking, 64-slot scratch arrays, and wakes only
    // this waiter's thread-local condvar instead of broadcasting `changed`.
    Va wait_single(Lock& lock, const Handle& object, Word milliseconds, Call* alertable) {
        auto* task = self_raw();
        if (alertable && !task->thread->apcs.empty()) {
            deliver(lock, *alertable, self());
            return 192; // WAIT_IO_COMPLETION
        }
        const Owner key = object->kind == Kind::Mutex ? identity() : Owner{};
        const Word tid = task->id.load(std::memory_order_relaxed);
        if (object->ready(key)) {
            const auto abandoned = object->acquire(key, tid);
            if (object->kind == Kind::Mutex) take(object);
            return abandoned ? wait_abandoned : 0;
        }
        if (!milliseconds) return wait_timeout;
        if (exiting_thread()) {
            if (milliseconds != infinite) return wait_timeout;
            throw Failure{995};
        }
        const bool worker = is_worker();
        const Word initial_pulses = object->own.pulses;
        ++object->waiters;
        ++object->own.waiting;
        auto& cv = thread_wait_cv();
        DirectWaiter dw{&cv};
        object->link_direct(dw);
        link_all_direct(dw);
        auto* prev_sleep = std::exchange(task->thread->sleep_cv, &cv);
        ++task->thread->blocked;
        if (task->thread->suspend_count) changed.notify_all();
        bool consumed = false;
        struct Cleanup {
            Impl& monitor;
            const Handle& object;
            Object* task;
            DirectWaiter& dw;
            std::condition_variable* prev_sleep;
            bool& consumed;
            ~Cleanup() {
                --task->thread->blocked;
                task->thread->sleep_cv = prev_sleep;
                monitor.unlink_all_direct(dw);
                object->unlink_direct(dw);
                if (object->share) {
                    StateLock access(*object);
                    if (object->state->waiting) --object->state->waiting;
                } else if (object->own.waiting) {
                    --object->own.waiting;
                }
                leave(*object);
                // Pass baton if we woke up due to termination/stop/APC without consuming a signal.
                if (!consumed && !object->share && object->direct_head &&
                    (object->own.count || object->own.pulse_tokens ||
                     (object->kind == Kind::Mutex && !object->own.owner)))
                    object->direct_head->cv->notify_one();
            }
        } cleanup{*this, object, task, dw, prev_sleep, consumed};

        const auto deadline = milliseconds == infinite
            ? time::Deadline::max()
            : time::Clock::now() + std::chrono::milliseconds(milliseconds);
        Word result = wait_timeout;
        bool apc_woke = false;
        auto try_acquire = [&]() -> bool {
            if (object->share) {
                StateLock access(*object);
                const auto& st = *object->state;
                const bool sig = object->ready(key);
                const bool pulsed = !sig && st.pulses != initial_pulses && st.pulse_tokens;
                if (!sig && !pulsed) {
                    if (st.owner && st.owner_process != home) arena->watch(st.owner_process);
                    return false;
                }
                if (pulsed) {
                    if (!st.manual) --object->state->pulse_tokens;
                    result = 0;
                } else {
                    result = object->acquire(key, tid) ? wait_abandoned : 0;
                }
                consumed = true;
                return true;
            }
            const auto& st = object->own;
            const bool sig = object->ready(key);
            const bool pulsed = !sig && st.pulses != initial_pulses && st.pulse_tokens;
            if (!sig && !pulsed) return false;
            if (pulsed) {
                if (!st.manual) --object->own.pulse_tokens;
                result = 0;
            } else {
                result = object->acquire(key, tid) ? wait_abandoned : 0;
            }
            consumed = true;
            return true;
        };

        for (;;) {
            if (stopping && !exiting_thread()) break;
            if (worker && task->thread->terminate.has_value()) break;
            if (alertable && !task->thread->apcs.empty()) { apc_woke = true; break; }
            if (try_acquire()) break;
            auto& wait_cv = object->share ? changed : cv;
            if (milliseconds == infinite) {
                wait_cv.wait(lock);
            } else if (wait_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
                if (stopping && !exiting_thread()) break;
                if (worker && task->thread->terminate.has_value()) break;
                if (alertable && !task->thread->apcs.empty()) { apc_woke = true; break; }
                try_acquire();
                break;
            }
        }
        check_stop();
        if (worker && task->thread->terminate.has_value()) throw Terminated{*task->thread->terminate};
        if (apc_woke) {
            deliver(lock, *alertable, self());
            return 192; // WAIT_IO_COMPLETION
        }
        if (consumed && object->kind == Kind::Mutex) take(object);
        return result;
    }

    Va wait_objects(Lock& lock, std::span<const Handle> objects, bool all, Word milliseconds,
                    Call* alertable = nullptr) {
        if (objects.size() == 1 && !objects[0]->share && objects[0]->kind != Kind::External)
            return wait_single(lock, objects[0], milliseconds, alertable);
        auto* task_raw = self_raw();
        const auto key = identity();
        const auto thread = task_raw->id.load(std::memory_order_relaxed);
        bool any_shared = false;
        for (const auto& object : objects) {
            any_shared |= object->share != nullptr;
            enter(*object);
        }
        // A pulse during this wait counts even though the event is reset.
        std::array<Word, 64> pulses;
        {
            std::optional<StateLock> access;
            if (any_shared) access.emplace(objects);
            for (std::size_t i = 0; i < objects.size(); ++i) {
                pulses[i] = objects[i]->state->pulses;
                ++objects[i]->state->waiting;
            }
        }
        struct Leave {
            std::span<const Handle> objects;
            ~Leave() {
                {
                    StateLock access(objects);
                    for (const auto& object : objects)
                        if (object->state->waiting) --object->state->waiting;
                }
                for (const auto& object : objects) leave(*object);
            }
        } leaving{objects};
        // The test and the acquisition are one step for other processes too.
        Word result = 0;
        std::array<bool, 64> outside{};
        std::vector<unsigned> owners; // other processes that own a mutex
        const auto available = [&] {
            if (alertable && !task_raw->thread->apcs.empty()) return true;
            bool shared_now = any_shared;
            for (std::size_t i = 0; i < objects.size(); ++i) {
                if (objects[i]->kind == Kind::External) outside[i] = objects[i]->external();
                shared_now |= objects[i]->share != nullptr;
            }
            std::optional<StateLock> access;
            if (shared_now) access.emplace(objects);
            const auto signaled = [&](std::size_t i) {
                const auto& object = *objects[i];
                return object.kind == Kind::External ? outside[i] : object.ready(key);
            };
            const auto ready = [&](std::size_t i) {
                const auto& state = *objects[i]->state;
                return signaled(i) || (state.pulses != pulses[i] && state.pulse_tokens);
            };
            std::size_t count = 0;
            for (std::size_t i = 0; i < objects.size() && !(count && !all); ++i) count += ready(i);
            if (count < (all ? objects.size() : 1)) {
                if (shared_now) {
                    owners.clear();
                    for (const auto& object : objects)
                        if (object->share && object->state->owner && object->state->owner_process != home)
                            owners.push_back(object->state->owner_process);
                }
                return false;
            }
            for (Word i = 0; i < objects.size(); ++i) {
                if (!all && !ready(i)) continue;
                if (!signaled(i)) { // released by a pulse
                    if (!objects[i]->state->manual) --objects[i]->state->pulse_tokens;
                    if (!all) { result = i; break; }
                    continue;
                }
                const auto abandoned = objects[i]->acquire(key,thread);
                if (!all) { result = (abandoned ? wait_abandoned : 0) + i; break; }
                if (abandoned && !result) result = wait_abandoned + i;
            }
            return true;
        };
        const auto check = [&] {
            const bool done = available();
            // An owner in another process can end without notice.
            if (!done && !owners.empty()) for (const auto owner : owners) arena->watch(owner);
            return done;
        };
        if (!wait(lock, milliseconds, check)) return wait_timeout;
        if (alertable && !task_raw->thread->apcs.empty()) {
            deliver(lock, *alertable, self());
            return 192; // WAIT_IO_COMPLETION
        }
        for (const auto& object : objects) take(object);
        return result;
    }

    Handle wait_handle(Lock& lock, Va token) {
        if (owns(token) || !external_wait) return get(token,synchronize);
        // A pipe completion can signal a thread event. Never acquire the
        // process/pipe locks while holding the thread monitor.
        lock.unlock();
        auto source = external_wait(token);
        lock.lock();
        check_stop();
        if (!source.ready) throw Failure{source.error ? source.error : invalid_handle};
        auto object = std::make_shared<Object>(Kind::External);
        object->external = std::move(source.ready);
        return object;
    }

    Va multiple(Lock& lock, Call& call, bool alertable) {
        const auto count = static_cast<Word>(call.arg(0));
        if (!count || count > 64) throw Failure{invalid_parameter};
        std::array<Va, 64> values;
        call.memory.read(call.arg(1), values.data(), count * sizeof(Va));
        std::array<Handle, 64> objects;
        for (Word i = 0; i < count; ++i) {
            // Pseudo handles are allowed only in the single-object waits.
            if (values[i] >= pseudo_handles) throw Failure{invalid_handle};
            const auto obj = wait_handle(lock,values[i]);
            for (Word j = 0; j < i; ++j)
                if (values[i] == values[j] || obj == objects[j]) throw Failure{invalid_parameter};
            objects[i] = obj;
        }
        return wait_objects(lock, std::span(objects).first(count), call.arg(2), call.arg(3),
                            alertable ? &call : nullptr);
    }

    Va invoke_op(Lock& lock, ThreadOp op, string_view name, Call& call) {
        switch (op) {
        case ThreadOp::SetEvent:
            signal_raw(*get_raw(call.arg(0), Kind::Event, 2));
            return 1;
        case ThreadOp::ResetEvent:
            reset_raw(*get_raw(call.arg(0), Kind::Event, 2));
            return 1;
        case ThreadOp::PulseEvent:
            pulse_raw(*get_raw(call.arg(0), Kind::Event, 2));
            return 1;
        case ThreadOp::ReleaseMutex:
            signal_raw(*get_raw(call.arg(0), Kind::Mutex)); // any handle of the owner will do
            return 1;
        case ThreadOp::ReleaseSemaphore:
            signal_raw(*get_raw(call.arg(0), Kind::Semaphore, 2), call.arg(1), &call.memory, call.arg(2));
            return 1;
        case ThreadOp::WaitForSingleObject:
        case ThreadOp::WaitForSingleObjectEx:
        case ThreadOp::SignalObjectAndWait: {
            const auto index = op == ThreadOp::SignalObjectAndWait ? 1u : 0u;
            const auto target_handle = call.arg(index);
            const Word milliseconds = call.arg(index + 1);
            const bool alertable = (op != ThreadOp::WaitForSingleObject) && call.arg(index + 2);
            // Zero-refcount fast path for already-signaled or non-blocking
            // waits on local non-mutex handles (Go semasleep/event polls).
            if (!index && !alertable && owns(target_handle)) {
                auto* raw = get_raw(target_handle, synchronize);
                if (!raw->share && raw->kind != Kind::External && raw->kind != Kind::Mutex) {
                    if (raw->ready({})) {
                        raw->acquire({}, 0);
                        return 0;
                    }
                    if (!milliseconds) return wait_timeout;
                }
            }
            const auto object = wait_handle(lock, target_handle);
            if (index) {
                const auto token = call.arg(0);
                auto* sig = get_raw(token);
                signal_raw(*get_raw(token, sig->kind == Kind::Mutex ? 1 : 2));
            }
            if (!object->share && object->kind != Kind::External)
                return wait_single(lock, object, milliseconds, alertable ? &call : nullptr);
            return wait_objects(lock, std::span(&object, 1), false, milliseconds, alertable ? &call : nullptr);
        }
        case ThreadOp::WaitForMultipleObjects:
        case ThreadOp::WaitForMultipleObjectsEx:
            return multiple(lock, call, op == ThreadOp::WaitForMultipleObjectsEx && call.arg(4));
        case ThreadOp::CloseHandle:
            if (entry(call.arg(0)).flags & protect_from_close) return call.protected_close();
            close(call.arg(0));
            return 1;
        case ThreadOp::Sleep:
        case ThreadOp::SleepEx:
        case ThreadOp::SwitchToThread: {
            const auto ms = op == ThreadOp::SwitchToThread ? 0u : static_cast<Word>(call.arg(0));
            if (op == ThreadOp::SleepEx && call.arg(1)) {
                auto* task = self_raw();
                if (!wait(lock, ms, [&] { return !task->thread->apcs.empty(); })) return 0;
                deliver(lock, call, self());
                return 192;
            }
            if (ms) {
                sleep_timed(lock, ms);
            } else {
                lock.unlock();
                std::this_thread::yield();
            }
            return op == ThreadOp::SwitchToThread;
        }
        case ThreadOp::DuplicateHandle:
            return duplicate(call);
        case ThreadOp::GetHandleInformation:
            call.memory.write(call.arg(1), entry(call.arg(0)).flags);
            return 1;
        case ThreadOp::SetHandleInformation: {
            const auto mask = Word(call.arg(1));
            if (mask & ~(inherit | protect_from_close)) throw Failure{invalid_parameter};
            handles.set_flags(call.arg(0), mask, Word(call.arg(2)));
            return 1;
        }
        case ThreadOp::QueueUserAPC: {
            if (!call.arg(0)) throw Failure{invalid_parameter};
            const auto task = get(call.arg(1), Kind::Thread, 0x10);
            auto& td = *task->thread;
            if (td.completed) throw Failure{31};
            if (td.apcs.size()+td.reserved_apcs >= 16384) throw Failure{8};
            td.push({call.arg(0),{call.arg(2)},1});
            changed.notify_all();
            return 1;
        }
        case ThreadOp::CreateThread:
        case ThreadOp::BeginThreadEx:
            return create_thread(call);
        case ThreadOp::TerminateThread: {
            const auto task = get(call.arg(0), Kind::Thread, 1); // THREAD_TERMINATE
            auto& td = *task->thread;
            if (td.completed) return 1;
            // The primary thread owns process startup state; only workers
            // can be terminated asynchronously here.
            if (task == main) throw Failure{5};
            const auto code = Word(call.arg(1));
            if (task.get() == self_raw()) throw Terminated{code};
            td.terminate = code;
            refresh(*task);
            changed.notify_all();
            if (td.sleep_cv) td.sleep_cv->notify_one();
            if (td.parker) td.parker->signal();
            return 1;
        }
        case ThreadOp::SuspendThread:
        case ThreadOp::ResumeThread: {
            const auto task = get(call.arg(0), Kind::Thread, 2); // THREAD_SUSPEND_RESUME
            auto& td = *task->thread;
            const auto previous = td.suspend_count;
            if (op == ThreadOp::ResumeThread) {
                if (previous) {
                    --td.suspend_count;
                    refresh(*task);
                    changed.notify_all();
                }
                return previous;
            }
            if (td.completed) throw Failure{5};
            if (previous >= maximum_suspend_count) throw Failure{signal_refrained};
            ++td.suspend_count;
            refresh(*task);
            return previous;
        }
        case ThreadOp::GetThreadContext:
        case ThreadOp::SetThreadContext:
            return thread_context(lock, name, call);
        case ThreadOp::OpenThread:
            return open_thread(call);
        case ThreadOp::GetThreadId:
            return get_raw(call.arg(0), Kind::Thread, 0x840)->id.load(std::memory_order_relaxed);
        case ThreadOp::GetProcessIdOfThread:
            get_raw(call.arg(0), Kind::Thread, 0x840);
            return call.process_id();
        case ThreadOp::GetThreadDescription:
        case ThreadOp::SetThreadDescription:
            return thread_description(call, op == ThreadOp::SetThreadDescription);
        case ThreadOp::SetThreadIdealProcessor:
        case ThreadOp::GetThreadIdealProcessorEx:
        case ThreadOp::SetThreadIdealProcessorEx:
        case ThreadOp::GetThreadGroupAffinity:
        case ThreadOp::SetThreadGroupAffinity:
            return processor_info(name, call);
        case ThreadOp::GetThreadTimes: {
            const auto time = get_raw(call.arg(0),Kind::Thread,0x840)->thread->clock.sample();
            for (unsigned i=1;i<=4;++i) if (!call.arg(i)) throw Failure{998};
            call.memory.write(call.arg(1),time.created);
            call.memory.write(call.arg(2),time.exited);
            call.memory.write(call.arg(3),time.kernel);
            call.memory.write(call.arg(4),time.user);
            return 1;
        }
        case ThreadOp::GetThreadPriority:
            return static_cast<Word>(get_raw(call.arg(0),Kind::Thread,0x840)->thread->priority);
        case ThreadOp::SetThreadPriority: {
            auto* task=get_raw(call.arg(0),Kind::Thread,0x420);
            const auto priority=static_cast<int>(call.arg(1));
            if ((priority < -2 || priority > 2) && priority!=-15 && priority!=15)
                throw Failure{invalid_parameter};
            // Record the Win32 priority without modifying the host scheduler.
            task->thread->priority=priority;
            return 1;
        }
        case ThreadOp::GetExitCodeThread: {
            auto* object = get_raw(call.arg(0), Kind::Thread, 0x840);
            call.memory.write(call.arg(1), object->exit_code);
            return 1;
        }
        case ThreadOp::SetThreadAffinityMask: {
            // Maintain the guest mask without changing the Mac's scheduling
            // policy. Darwin is free to migrate the native worker.
            auto* task = get_raw(call.arg(0), Kind::Thread, 0x420);
            const auto mask = call.arg(1);
            if (!mask || (mask & ~Va{0xff})) throw Failure{invalid_parameter};
            return task->thread->affinity.exchange(mask, std::memory_order_relaxed);
        }
        case ThreadOp::SetWaitableTimer:
        case ThreadOp::SetWaitableTimerEx:
        case ThreadOp::CancelWaitableTimer:
            return set_timer(name, call);
        case ThreadOp::CreateWaitableTimerA:
        case ThreadOp::CreateWaitableTimerW:
        case ThreadOp::CreateWaitableTimerExA:
        case ThreadOp::CreateWaitableTimerExW:
        case ThreadOp::OpenWaitableTimerA:
        case ThreadOp::OpenWaitableTimerW:
        case ThreadOp::CreateEventA:
        case ThreadOp::CreateEventW:
        case ThreadOp::CreateEventExA:
        case ThreadOp::CreateEventExW:
        case ThreadOp::OpenEventA:
        case ThreadOp::OpenEventW:
        case ThreadOp::CreateSemaphoreA:
        case ThreadOp::CreateSemaphoreW:
        case ThreadOp::OpenSemaphoreA:
        case ThreadOp::OpenSemaphoreW:
        case ThreadOp::CreateSemaphoreExA:
        case ThreadOp::CreateSemaphoreExW:
        case ThreadOp::CreateMutexA:
        case ThreadOp::CreateMutexW:
        case ThreadOp::CreateMutexExA:
        case ThreadOp::CreateMutexExW:
        case ThreadOp::OpenMutexA:
        case ThreadOp::OpenMutexW:
            return named(name, call);
        case ThreadOp::None:
            break;
        }
        throw Failure{invalid_parameter};
    }
};

ThreadApi::ThreadApi(RunThread run, VirtualMemory* vm) : impl_(std::make_shared<Impl>(std::move(run),vm)) {}

std::vector<ThreadApi::ThreadInfo> ThreadApi::live_threads() const {
    Lock lock(impl_->mutex);
    std::vector<ThreadInfo> result;
    result.reserve(impl_->live.size());
    for (const auto& [id,task] : impl_->live) result.push_back({id,task->thread->priority});
    return result;
}

bool ThreadApi::has_live_thread(unsigned id) const {
    Lock lock(impl_->mutex);
    return impl_->live.contains(id);
}

unsigned ThreadApi::virtual_processor(unsigned current) {
    const auto compute = [current](const Object& task) noexcept -> unsigned {
        const auto& td = *task.thread;
        const auto ideal = td.ideal.load(std::memory_order_relaxed);
        const auto affinity = td.affinity.load(std::memory_order_relaxed);
        if (ideal < 8 && (affinity & (Va{1} << ideal))) return ideal;
        if (current < 8 && (affinity & (Va{1} << current))) return current;
        return static_cast<unsigned>(std::countr_zero(affinity));
    };
    const auto& sc = self_cache();
    if (sc.instance == impl_->instance_id && sc.task) return compute(*sc.task);
    Lock lock(impl_->mutex);
    return compute(*impl_->self_raw());
}

ObjectNames& ThreadApi::object_names() { return impl_->names; }

void ThreadApi::bind_shared(std::shared_ptr<darwin::Shared> arena) {
    Lock lock(impl_->mutex);
    impl_->home = static_cast<std::uint16_t>(arena->self());
    impl_->arena = std::move(arena);
    impl_->arena->on_bell([weak = std::weak_ptr(impl_)] {
        if (const auto monitor = weak.lock()) {
            Lock lock(monitor->mutex);
            monitor->changed.notify_all();
        }
    });
}

std::shared_ptr<void> ThreadApi::wrap(const darwin::Shared::Made& made) { return impl_->wrap(made); }

std::optional<Transfer> ThreadApi::export_handle(Va handle) {
    Lock lock(impl_->mutex);
    const auto* entry = impl_->handles.find_exact(handle);
    if (!entry) return std::nullopt;
    const auto& object = entry->object;
    Transfer out;
    out.access = entry->access;
    out.flags = entry->flags;
    if (object->kind == Kind::Thread) {
        out.kind = Transfer::Kind::thread;
        out.put(darwin::guest_process_id());
        out.put(object->id.load(std::memory_order_relaxed));
        return out;
    }
    if (!impl_->promote(object)) throw Failure{50};
    out.kind = Transfer::Kind::sync;
    out.put(static_cast<Word>(object->share->index()));
    out.put(object->share->generation());
    out.shared.emplace(object->share->index(),object->share->generation());
    return out;
}

Va ThreadApi::import_handle(const Transfer& from, unsigned access, unsigned flags, Va exact) {
    Transfer::Reader in(from);
    Lock lock(impl_->mutex);
    if (from.kind == Transfer::Kind::thread) {
        in.next<Word>(); // this process
        const auto task = impl_->live.find(in.next<Word>());
        if (task == impl_->live.end()) throw Failure{invalid_handle};
        return impl_->insert(task->second,access,flags,exact);
    }
    if (!impl_->arena) throw Failure{50};
    const auto index = in.next<Word>(), generation = in.next<Word>();
    const auto made = impl_->arena->adopt(index,generation);
    if (!made.share) throw Failure{invalid_handle};
    return impl_->insert(impl_->wrap(made),access,flags,exact);
}

unsigned ThreadApi::remote(unsigned thread, Remote operation, unsigned value, Cpu* cpu) {
    Lock lock(impl_->mutex);
    return impl_->remote(lock,thread,operation,value,cpu);
}

std::vector<Va> ThreadApi::inheritable() const {
    Lock lock(impl_->mutex);
    return impl_->handles.inheritable();
}

Va ThreadApi::create_object(const ObjectRequest& request) {
    Lock lock(impl_->mutex);
    impl_->check_stop();
    const auto kind = request.type == ObjectType::Event ? Kind::Event : request.type == ObjectType::Mutant ? Kind::Mutex :
                      request.type == ObjectType::Semaphore ? Kind::Semaphore : Kind::Timer;
    const auto object = std::make_shared<Object>(kind);
    object->type = request.type;
    object->own.manual = request.manual;
    object->own.maximum = request.maximum;
    if (kind == Kind::Timer) {
        object->timer = std::make_unique<Object::Timer>();
        object->timer->id = impl_->next_timer_id++;
    } else if (kind == Kind::Mutex) {
        if (request.count) object->acquire(impl_->identity(), impl_->self_raw()->id.load(std::memory_order_relaxed));
    } else object->own.count = request.count;
    if (!request.path.empty()) {
        object->path = request.path;
        if (impl_->publish(object)) throw Failure{183};
    }
    impl_->take(object);
    return impl_->insert(object,request.access,request.flags);
}

Va ThreadApi::open_object(ObjectType, std::shared_ptr<void> object, unsigned access, unsigned flags) {
    Lock lock(impl_->mutex);
    impl_->check_stop();
    return impl_->insert(std::static_pointer_cast<Object>(object),access,flags);
}

Va ThreadApi::insert_payload(const ObjectRequest& request, std::shared_ptr<void> payload) {
    Lock lock(impl_->mutex);
    impl_->check_stop();
    const auto object = std::make_shared<Object>(Kind::Opaque);
    object->type = request.type;
    object->payload = std::move(payload);
    object->path = request.path;
    if (!request.path.empty() && !impl_->names.insert(request.path,request.type,object,request.target)) throw Failure{183};
    return impl_->insert(object,request.access,request.flags);
}

std::optional<ThreadApi::ObjectInfo> ThreadApi::object_info(Va handle) {
    Lock lock(impl_->mutex);
    Entry entry;
    if (handle == current_thread) entry.object = impl_->self();
    else if (const auto* found = impl_->handles.find_exact(handle)) entry = *found;
    else return std::nullopt;
    const auto& object = *entry.object;
    const auto state = [&] {
        StateLock access(object);
        return *object.state;
    }();
    ObjectInfo info{object.kind == Kind::Thread ? ObjectType::Thread : object.type,object.path,entry.object,object.payload,
                    entry.access,entry.flags,object.handle_count,state.manual != 0,state.abandoned != 0,false,
                    int(state.count),state.maximum,object.id.load(std::memory_order_relaxed)};
    if (object.timer && object.timer->due != time::Deadline::max())
        info.remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
            object.timer->due-time::Deadline::clock::now()).count()/100;
    if (object.kind == Kind::Mutex) {
        info.count = 1-int(state.count);
        info.owned = state.count && object.owned_by(impl_->identity());
        if (state.count) info.thread = state.owner_thread;
    }
    return info;
}

bool ThreadApi::keyed_event(const std::shared_ptr<void>& event, Va key, bool release, unsigned milliseconds) {
    Lock lock(impl_->mutex);
    impl_->check_stop();
    return impl_->meet(lock,event.get(),key,release,milliseconds);
}

bool ThreadApi::known_thread(unsigned thread) {
    Lock lock(impl_->mutex);
    if (impl_->live.contains(thread)) return true;
    // A thread that has ended keeps its identifier while a handle is open.
    return impl_->handles.find_thread(thread) != nullptr;
}

bool ThreadApi::alert(unsigned thread) {
    Lock lock(impl_->mutex);
    if (const auto it = impl_->live.find(thread); it != impl_->live.end()) {
        it->second->thread->alerted = true;
        impl_->changed.notify_all();
        return true;
    }
    return impl_->handles.find_thread(thread) != nullptr;
}

bool ThreadApi::wait_alert(unsigned milliseconds) {
    Lock lock(impl_->mutex);
    impl_->check_stop();
    auto* task = impl_->self_raw();
    return impl_->wait(lock,milliseconds,[&] { return task->thread->alerted; }) &&
           std::exchange(task->thread->alerted,false);
}

bool ThreadApi::queue_apc(Va thread, Va callback, std::span<const Va> arguments) {
    Lock lock(impl_->mutex);
    const auto task = impl_->get(thread,Kind::Thread,0x10);
    auto& td = *task->thread;
    if (td.completed) return false;
    if (!callback) return true; // accepted, and delivers nothing
    if (td.apcs.size()+td.reserved_apcs >= 16384) throw Failure{8};
    ThreadData::Apc apc{callback,{},unsigned(std::min<std::size_t>(arguments.size(),3))};
    std::copy_n(arguments.begin(),apc.count,apc.arguments.begin());
    td.push(apc);
    impl_->changed.notify_all();
    return true;
}

bool ThreadApi::apc_pending() const {
    const auto& sc = self_cache();
    if (sc.instance == impl_->instance_id)
        return sc.task->thread->apc_count.load(std::memory_order_acquire) != 0;
    Lock lock(impl_->mutex);
    return !impl_->self_raw()->thread->apcs.empty();
}

void ThreadApi::interrupt_with(std::function<void()> wake) {
    Lock lock(impl_->mutex);
    impl_->self_raw()->thread->interrupt = std::move(wake);
}

bool ThreadApi::test_alert(Call& call) {
    Lock lock(impl_->mutex);
    const auto task = impl_->self();
    if (task->thread->apcs.empty()) return false;
    impl_->deliver(lock,call,task);
    return true;
}

unsigned ThreadApi::thread_id() {
    const auto& sc = self_cache();
    if (sc.instance == impl_->instance_id) return sc.task->id.load(std::memory_order_relaxed);
    Lock lock(impl_->mutex);
    return impl_->self_raw()->id.load(std::memory_order_relaxed);
}

ThreadApi::~ThreadApi() {
    request_stop();
    try {
        join_all();
    } catch (...) {
        // Explicit join_all is the reporting path for guest worker failures.
    }
}

void ThreadApi::bind_ids(unsigned primary, std::function<unsigned()> allocate) {
    std::lock_guard lock(impl_->mutex);
    impl_->live.erase(impl_->main->id.load(std::memory_order_relaxed));
    impl_->main->id.store(primary, std::memory_order_release);
    impl_->live.emplace(primary,impl_->main);
    impl_->allocate_id = std::move(allocate);
}

void ThreadApi::bind_waits(ExternalWait source) {
    impl_->external_wait = [source=std::move(source),weak=std::weak_ptr(impl_)](Va token) {
        return source(token,[weak] {
            if (auto monitor = weak.lock()) {
                Lock lock(monitor->mutex);
                monitor->changed.notify_all();
            }
        });
    };
}

std::function<void()> ThreadApi::io_event(Va handle, bool reset) {
    Lock lock(impl_->mutex);
    if (impl_->stopping) return {};
    try {
        const auto event = impl_->get(handle,Kind::Event,2);
        // Keep the object, not the handle number. The handle can be
        // closed and reused before the asynchronous operation completes.
        std::function<void()> signal = [weak = std::weak_ptr(impl_),event] {
            if (auto monitor = weak.lock()) {
                Lock lock(monitor->mutex);
                monitor->signal(event);
            }
        };
        if (reset) impl_->reset(event);
        return signal;
    } catch (Failure) { return {}; }
}

std::function<void(unsigned,unsigned)> ThreadApi::io_apc(Va callback, Va overlap) {
    return completion_apc(callback,overlap,[overlap](unsigned error, unsigned bytes) { return std::array<Va,3>{error,bytes,overlap}; });
}
std::function<void(unsigned,unsigned)> ThreadApi::native_apc(Va callback, Va context, Va block) {
    return completion_apc(callback,block,[context,block](unsigned,unsigned) { return std::array<Va,3>{context,block,0}; });
}

std::function<void(unsigned,unsigned)> ThreadApi::completion_apc(Va callback, Va overlap,
                                                                 std::function<std::array<Va,3>(unsigned,unsigned)> arguments) {
    // The host completing the operation can be unrelated to its issuer.
    // Reserve room now, releasing it even if the operation is never posted.
    struct Request {
        explicit Request(const Handle& task) : issuer(task) { ++task->thread->reserved_apcs; }
        ~Request() { if (auto task=issuer.lock()) --task->thread->reserved_apcs; }
        std::weak_ptr<Object> issuer;
    };
    Lock lock(impl_->mutex);
    if (!callback || !overlap || impl_->stopping) return {};
    auto task=impl_->self();
    if (task->thread->completed || task->thread->apcs.size()+task->thread->reserved_apcs>=16384) return {};
    return [weak=std::weak_ptr(impl_),request=std::make_shared<Request>(task),callback,arguments=std::move(arguments)]
        (unsigned error,unsigned bytes) {
        if (auto monitor=weak.lock()) {
            Lock lock(monitor->mutex);
            auto task=request->issuer.lock();
            if (!task) return;
            request->issuer.reset();
            --task->thread->reserved_apcs;
            if (task->thread->completed || monitor->stopping) return;
            const auto values = arguments(error,bytes);
            task->thread->push({callback,{values[0],values[1],values[2]},3});
            monitor->changed.notify_all();
        }
    };
}

bool ThreadApi::queue_io_apc(Va callback, Va first, Va second, Va third) {
    std::lock_guard lock(impl_->mutex);
    if (!callback || impl_->stopping) return false;
    auto* task = impl_->self_raw();
    auto& td = *task->thread;
    if (td.apcs.size()+td.reserved_apcs>=16384) return false;
    td.push({callback,{first,second,third},3});
    impl_->changed.notify_all();
    return true;
}

void ThreadApi::attach(GuestThread& thread) {
    Lock lock(impl_->mutex);
    auto* task = impl_->self_raw();
    impl_->contexts = true;
    task->thread->guest = &thread;
    thread.attention = &task->thread->attention;
    thread.attend = [this](GuestThread& caller) { attend(caller); };
}

void ThreadApi::detach(GuestThread& thread) {
    Lock lock(impl_->mutex);
    if (auto* task = impl_->self_raw(); task->thread->guest == &thread) task->thread->guest = nullptr;
    thread.attention = nullptr;
    thread.attend = nullptr;
    impl_->changed.notify_all();
}

Cpu ThreadApi::begin(const Cpu& entry) {
    Lock lock(impl_->mutex);
    auto* task = impl_->self_raw();
    auto& td = *task->thread;
    td.start = std::make_unique<Cpu>(entry);
    impl_->hold(lock, *task);
    td.clock.start();
    // Edits made while parked replace the entry state wholesale.
    auto start = td.staged ? *td.staged : entry;
    td.start.reset();
    td.staged.reset();
    impl_->refresh(*task);
    return start;
}

void ThreadApi::attend(GuestThread& thread) {
    Lock lock(impl_->mutex);
    auto* task = impl_->self_raw();
    auto& td = *task->thread;
    impl_->hold(lock, *task);
    if (td.staged) {
        impl_->install(thread.cpu, *td.staged);
        td.staged.reset();
    }
    impl_->refresh(*task);
}

void ThreadApi::deliver_apcs(GuestThread& thread) {
    Call call(thread);
    Lock lock(impl_->mutex);
    impl_->deliver(lock, call, impl_->self());
}

bool ThreadApi::begin_exit() {
    std::lock_guard lock(impl_->mutex);
    auto* task = impl_->self_raw();
    impl_->live.erase(task->id.load(std::memory_order_relaxed));
    return impl_->live.empty();
}

void ThreadApi::retire_primary(unsigned code) {
    std::lock_guard lock(impl_->mutex);
    impl_->complete(impl_->main,code);
}

void ThreadApi::wait_for_stop() {
    Lock lock(impl_->mutex);
    // A worker can create a successor even after the initial thread
    // exits. Wait on process termination, not a snapshot of join handles.
    impl_->changed.wait(lock,[&] { return impl_->stopping; });
}

void ThreadApi::request_stop() {
    std::lock_guard lock(impl_->mutex);
    impl_->halt();
}

void ThreadApi::join_all() {
    std::thread timer;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping) timer=std::move(impl_->timer_thread);
    }
    if (timer.joinable()) timer.join();
    impl_->pool.join_all();
    for (;;) {
        std::thread worker;
        {
            std::lock_guard lock(impl_->mutex);
            if (impl_->workers.empty()) {
                if (auto error = std::exchange(impl_->failure, {})) std::rethrow_exception(error);
                if (impl_->stopping) impl_->drained = true;
                return;
            }
            worker = std::move(impl_->workers.front());
            impl_->workers.pop_front();
        }
        worker.join();
    }
}

bool ThreadApi::supports(string_view name) {
    return find_thread_op(name) != ThreadOp::None || UserSync::find(name) || ThreadPool::supports(name);
}

Va ThreadApi::user_sync(UserSync::Op op, Call& call) { return impl_->user_sync(op,call); }

std::optional<Va> ThreadApi::dispatch(string_view name, Call& call) {
    const auto op = find_thread_op(name);
    if (op != ThreadOp::None) {
        // Lock-free fast path for SwitchToThread / Sleep(0) / non-alertable SleepEx(0, 0).
        if ((op == ThreadOp::SwitchToThread ||
             (op == ThreadOp::Sleep && Word(call.arg(0)) == 0) ||
             (op == ThreadOp::SleepEx && Word(call.arg(0)) == 0 && !call.arg(1))) &&
            !impl_->halted.load(std::memory_order_acquire)) {
            std::this_thread::yield();
            return op == ThreadOp::SwitchToThread ? Va{1} : Va{0};
        }
        if (op == ThreadOp::DuplicateHandle && !owns(call.arg(1))) return std::nullopt;
        if ((op == ThreadOp::CloseHandle || op == ThreadOp::GetHandleInformation ||
             op == ThreadOp::SetHandleInformation || op == ThreadOp::WaitForSingleObject ||
             op == ThreadOp::WaitForSingleObjectEx) && !owns(call.arg(0)) &&
            !(impl_->external_wait && (op == ThreadOp::WaitForSingleObject || op == ThreadOp::WaitForSingleObjectEx)))
            return std::nullopt;
        Lock lock(impl_->mutex);
        try {
            impl_->check_stop();
            return impl_->invoke_op(lock, op, name, call);
        } catch (Failure e) {
            call.error(e.error);
        } catch (const MemoryFault&) {
            call.error(998);
        }
        if (op == ThreadOp::GetThreadPriority) return 0x7fffffffu;
        if (op == ThreadOp::WaitForSingleObject || op == ThreadOp::WaitForSingleObjectEx ||
            op == ThreadOp::WaitForMultipleObjects || op == ThreadOp::WaitForMultipleObjectsEx ||
            op == ThreadOp::SignalObjectAndWait || op == ThreadOp::ResumeThread ||
            op == ThreadOp::SuspendThread || op == ThreadOp::SetThreadIdealProcessor)
            return wait_failed;
        return 0;
    }
    if (const auto uop = UserSync::find(name)) return impl_->user_sync(*uop,call);
    if (!ThreadPool::supports(name)) return std::nullopt;
    Lock lock(impl_->mutex);
    try {
        impl_->check_stop();
        ThreadPool::Ready source;
        const bool wait = name == "RegisterWaitForSingleObject" || name.starts_with("SetThreadpoolWait");
        // The pseudo handle of this process is never signaled.
        if (wait && call.arg(1) == ~Va{}) source = [] { return false; };
        else if (impl_->external_wait && wait &&
            call.arg(1) && !owns(call.arg(1))) source = impl_->wait_handle(lock,call.arg(1))->external;
        return impl_->pool.dispatch(lock,name,call,std::move(source));
    } catch (Failure e) {
        call.error(e.error);
    } catch (const MemoryFault&) {
        call.error(998);
    }
    return 0;
}

} // namespace transmute::win64
