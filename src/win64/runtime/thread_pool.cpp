#include "win64/runtime/thread_pool.hpp"
#include "win64/runtime/deadline.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
using Milliseconds = std::chrono::milliseconds;
using Lock = std::unique_lock<std::mutex>;
using std::string_view;
constexpr unsigned invalid_handle = 6, invalid_parameter = 87, io_pending = 997;
constexpr unsigned execute_once = 8, timeout = 258;
constexpr std::uint32_t infinite = 0xffffffffu;
constexpr Va blocking_delete = UINT64_MAX;
constexpr auto never = Deadline::max();
constexpr std::size_t max_objects = 4096, max_pending = 16384, max_threads = 64;

Deadline relative(std::uint32_t ms) {
    return ms == infinite ? never : Clock::now() + Milliseconds(ms);
}

Deadline filetime(const Call& call, Va pointer) {
    return pointer ? time::deadline(call.memory.read<Va>(pointer)) : never;
}

enum class Kind : std::uint8_t { Work, Simple, Item, Timer, Wait, QueueTimer, Registered };

// TP_POOL: a limit on concurrent callbacks. Every pool shares the workers.
struct Pool {
    unsigned maximum = 500, running{};
};

struct Completion {
    ThreadPool::Notify signal;
    unsigned remaining{};
};

struct Target {
    Kind kind;
    Va id{}, entry{}, context{}, queue{};
    unsigned pending{}, running{};
    bool armed{}, in_armed{}, once{};
    Deadline due = never;
    std::uint32_t period{};
    ThreadPool::Ready ready;
    std::shared_ptr<Completion> completion;
    // From the callback environment.
    std::shared_ptr<Pool> pool;
    Va group{}, cancel{}, finalize{};
    bool closed{}, was_set{};
    unsigned executing{}; // running, including callbacks that left the object
    unsigned waiters{};   // threads blocked in wait_idle / release_group on this target

    Target(Kind kind, Va entry, Va context) : kind(kind), entry(entry), context(context) {}
    bool idle() const noexcept { return !(pending || running); }
};
using Object = std::shared_ptr<Target>;

// The parts of TP_CALLBACK_ENVIRON that change how callbacks run.
struct Environment {
    std::shared_ptr<Pool> pool;
    Va group{}, cancel{}, finalize{};
};

struct Running {
    Object target;
    Va instance{};
    bool detached{}; // DisassociateCurrentThreadFromCallback
};

struct Job {
    Object target;
    std::array<Va, 4> args{};
    unsigned count{};
};

// Pre-allocated per-worker slot avoiding heap allocations and map lookups on
// every callback start/finish, and providing targeted single-worker wakeups.
struct WorkerNode {
    std::condition_variable cv;
    Running running{};
    bool has_running{};
    bool watching{};
    bool sleeping{};
    bool woken{};
    WorkerNode* next_idle{};
};

struct ActiveTls {
    const void* owner{};
    WorkerNode* node{};
};
ActiveTls& active_tls() noexcept {
    thread_local ActiveTls tls;
    return tls;
}

} // namespace

struct ThreadPool::Impl {
    Host host;
    std::vector<std::unique_ptr<WorkerNode>> nodes;
    std::vector<std::thread> workers;
    WorkerNode* idle_head{};
    WorkerNode* watcher{};
    std::deque<Object> pending;
    std::vector<Object> armed; // only currently-armed timers and waits
    std::unordered_map<Va, Object> objects;
    std::unordered_set<Va> queues;
    std::unordered_map<Va, std::shared_ptr<Pool>> pools;
    std::unordered_map<Va, std::vector<Object>> groups; // cleanup groups and their members
    std::size_t active_count{};
    std::size_t idle{};
    std::size_t join_waiters{};
    Va next_object = 0x52000000, next_instance = 0x53000000;

    explicit Impl(Host api) : host(std::move(api)) {}

    Running* current_running() const noexcept {
        const auto& tls = active_tls();
        return tls.owner == this && tls.node && tls.node->has_running ? &tls.node->running : nullptr;
    }

    // Wake one idle worker without broadcasting host.changed when a dedicated
    // worker is parked on idle_head.
    void wake_one_worker() noexcept {
        if (idle_head) {
            auto* w = idle_head;
            idle_head = w->next_idle;
            w->next_idle = nullptr;
            w->sleeping = false;
            w->woken = true;
            w->cv.notify_one();
            return;
        }
        if (watcher) host.changed.notify_all();
    }

    void wake_watcher() noexcept {
        if (watcher) {
            host.changed.notify_all();
            return;
        }
        if (idle_head) wake_one_worker();
    }

    void wake_all_idle() noexcept {
        while (idle_head) {
            auto* w = idle_head;
            idle_head = w->next_idle;
            w->next_idle = nullptr;
            w->sleeping = false;
            w->woken = true;
            w->cv.notify_one();
        }
        host.changed.notify_all();
    }

    void set_armed(const Object& obj, bool on) {
        obj->armed = on;
        if (on) {
            if (!obj->in_armed) {
                obj->in_armed = true;
                armed.push_back(obj);
            }
        } else if (obj->in_armed) {
            obj->in_armed = false;
            std::erase(armed, obj);
        }
    }

    // One worker always stays free to watch timers and waits and to start
    // the next callback, so a callback that blocks never holds up another.
    void ensure_workers() {
        if (idle || host.stopping || workers.size() >= max_threads) return;
        auto node = std::make_unique<WorkerNode>();
        auto* ptr = node.get();
        nodes.push_back(std::move(node));
        try {
            workers.emplace_back([this, ptr] { worker(ptr); });
            ++idle;
        } catch (const std::system_error&) {
            nodes.pop_back();
            if (workers.empty()) throw ThreadFailure{8};
        }
    }

    Environment environment(const Call& c, Va address) const {
        Environment e;
        if (!address) return e;
        const auto version = c.memory.read<std::uint32_t>(address);
        if (version != 1 && version != 3) throw ThreadFailure{invalid_parameter};
        if (version == 3 && c.memory.read<std::uint32_t>(address + 60) > 2) throw ThreadFailure{invalid_parameter};
        if (const auto pool = c.memory.read<Va>(address + 8)) {
            const auto it = pools.find(pool);
            if (it == pools.end()) throw ThreadFailure{invalid_parameter};
            e.pool = it->second;
        }
        e.group = c.memory.read<Va>(address + 16);
        if (e.group && !groups.contains(e.group)) throw ThreadFailure{invalid_parameter};
        e.cancel = c.memory.read<Va>(address + 24);
        e.finalize = c.memory.read<Va>(address + 48);
        return e;
    }

    void apply(const Object& obj, Environment e) {
        obj->pool = std::move(e.pool);
        obj->group = e.group;
        obj->cancel = e.cancel;
        obj->finalize = e.finalize;
        if (e.group) groups.at(e.group).push_back(obj);
    }

    void leave_group(const Object& obj) {
        if (!obj->group) return;
        if (const auto it = groups.find(obj->group); it != groups.end()) std::erase(it->second, obj);
        obj->group = 0;
    }

    bool blocked(const Object& obj) const noexcept { return obj->pool && obj->pool->running >= obj->pool->maximum; }

    Object get(Va id, Kind kind) const {
        const auto it = objects.find(id);
        if (it == objects.end() || it->second->kind != kind) throw ThreadFailure{invalid_handle};
        return it->second;
    }

    Va token() {
        if (objects.size() + queues.size() >= max_objects) throw ThreadFailure{8};
        const auto result = next_object;
        next_object += 4;
        return result;
    }

    Object create(Kind kind, Va entry, Va context) {
        if (!entry) throw ThreadFailure{invalid_parameter};
        auto obj = std::make_shared<Target>(kind, entry, context);
        obj->id = token();
        objects.emplace(obj->id, obj);
        return obj;
    }

    void submit(const Object& obj) {
        if (!obj->entry) throw ThreadFailure{invalid_parameter};
        if (pending.size() >= max_pending) throw ThreadFailure{8};
        ensure_workers();
        // Each object is queued once with a count, so objects take turns.
        if (!obj->pending++) pending.push_back(obj);
        wake_one_worker();
    }

    Job take(Deadline& wake) {
        if (!armed.empty()) {
            const auto now = Clock::now();
            for (std::size_t i = 0; i < armed.size();) {
                auto obj = armed[i];
                if (!obj->armed) {
                    obj->in_armed = false;
                    armed[i] = std::move(armed.back());
                    armed.pop_back();
                    continue;
                }
                if (blocked(obj)) { ++i; continue; }
                const bool waiting = obj->kind == Kind::Wait || obj->kind == Kind::Registered;
                // Do not repeatedly consume one continuously signaled wait
                // object before the previous registered callback can reset it.
                if (waiting && obj->running) { ++i; continue; }
                const bool signaled = waiting && obj->ready();
                if (!signaled && now < obj->due) {
                    wake = std::min(wake, obj->due);
                    ++i;
                    continue;
                }
                if (obj->kind == Kind::Registered && !obj->once) obj->due = relative(obj->period);
                else if (!waiting && obj->period && !obj->once) obj->due = now + Milliseconds(obj->period);
                else {
                    obj->armed = false;
                    obj->in_armed = false;
                    armed[i] = std::move(armed.back());
                    armed.pop_back();
                }
                const auto id = obj->id;
                const auto ctx = obj->context;
                const auto kind = obj->kind;
                if (kind == Kind::Registered) return {std::move(obj), {ctx, !signaled}, 2};
                if (kind == Kind::QueueTimer) return {std::move(obj), {ctx, 1}, 2};
                return {std::move(obj), {next_instance++, ctx, id, signaled ? 0u : timeout}, waiting ? 4u : 3u};
            }
        }
        if (pending.empty()) return {};
        Object obj;
        if (!blocked(pending.front())) {
            obj = std::move(pending.front());
            pending.pop_front();
        } else {
            const auto next = std::ranges::find_if(pending, [&](const Object& item) { return !blocked(item); });
            if (next == pending.end()) return {};
            obj = std::move(*next);
            pending.erase(next);
        }
        if (--obj->pending) pending.push_back(obj);
        const auto kind = obj->kind;
        const auto ctx = obj->context;
        const auto id = obj->id;
        if (kind == Kind::Item) return {std::move(obj), {ctx}, 1};
        return {std::move(obj), {next_instance++, ctx, id}, kind == Kind::Simple ? 2u : 3u};
    }

    // One callback no longer counts as outstanding.
    void finish(const Object& obj) {
        --obj->running;
        if (obj->completion && obj->idle() && !--obj->completion->remaining) obj->completion->signal();
        if (obj->waiters && obj->idle()) host.changed.notify_all();
    }

    void worker(WorkerNode* self) {
        auto& tls = active_tls();
        const auto prev_tls = tls;
        tls = {this, self};
        struct ResetTls {
            ActiveTls& slot;
            ActiveTls prev;
            ~ResetTls() { slot = prev; }
        } reset_tls{tls, prev_tls};

        Lock lock(host.mutex);
        try {
            while (!host.stopping) {
                auto wake = never;
                const auto job = take(wake);
                if (!job.target) {
                    if (!watcher) {
                        watcher = self;
                        self->watching = true;
                        if (wake == never) host.changed.wait(lock);
                        else host.changed.wait_until(lock, wake);
                        self->watching = false;
                        if (watcher == self) watcher = nullptr;
                    } else {
                        self->sleeping = true;
                        self->woken = false;
                        self->next_idle = idle_head;
                        idle_head = self;
                        self->cv.wait(lock, [&] { return host.stopping || self->woken; });
                        if (self->sleeping) {
                            // Unlink if woken by host.stopping without being popped.
                            for (WorkerNode** cur = &idle_head; *cur; cur = &(*cur)->next_idle) {
                                if (*cur == self) { *cur = self->next_idle; break; }
                            }
                            self->next_idle = nullptr;
                            self->sleeping = false;
                        }
                        self->woken = false;
                    }
                    continue;
                }
                const auto& obj = job.target;
                --idle;
                ensure_workers();
                // If armed timers/waits exist and no worker is currently watching
                // host.changed, promote one idle worker to become the watcher.
                if (!armed.empty() && !watcher && idle_head) wake_one_worker();
                ++obj->running;
                ++obj->executing;
                if (obj->pool) ++obj->pool->running;
                const bool item = obj->kind == Kind::Item || obj->kind == Kind::QueueTimer || obj->kind == Kind::Registered;
                self->running = Running{obj, item ? 0 : job.args[0], false};
                self->has_running = true;
                ++active_count;
                lock.unlock();
                host.execute(obj->entry, std::span(job.args).first(job.count));
                if (obj->finalize) host.execute(obj->finalize, std::span(job.args).first(2));
                lock.lock();
                const bool detached = self->running.detached;
                self->running = {};
                self->has_running = false;
                --active_count;
                --obj->executing;
                if (!detached) finish(obj);
                if (obj->kind == Kind::Simple && obj->idle()) leave_group(obj);
                const bool freed_pool = obj->pool != nullptr;
                if (obj->pool) --obj->pool->running;
                ++idle;
                if ((obj->waiters && !obj->executing) || (join_waiters && !active_count && pending.empty()))
                    host.changed.notify_all();
                // If freeing a pool slot unblocked more than one queued item (this
                // worker will immediately take one itself), wake one helper too.
                if (freed_pool && pending.size() > 1) wake_one_worker();
            }
            wake_all_idle();
        } catch (...) {
            if (!lock.owns_lock()) lock.lock();
            if (self->has_running) {
                self->running = {};
                self->has_running = false;
                --active_count;
            }
            host.failure(std::current_exception());
            wake_all_idle();
        }
    }

    void wait_idle(Lock& lock, const Object& obj, bool cancel) {
        if (const auto* me = current_running(); me && me->target == obj && !me->detached)
            throw ThreadFailure{1131}; // ERROR_POSSIBLE_DEADLOCK
        if (cancel && obj->pending) {
            std::erase(pending, obj);
            obj->pending = 0;
            if (obj->waiters && obj->idle()) host.changed.notify_all();
        }
        if (!host.stopping && !obj->idle()) {
            ++obj->waiters;
            struct Guard {
                Target& t;
                ~Guard() { --t.waiters; }
            } guard{*obj};
            host.changed.wait(lock, [&] { return host.stopping || obj->idle(); });
        }
        host.check_stop();
    }

    Va retire(Lock& lock, const std::vector<Object>& list, Va completion, Va queue = 0) {
        std::shared_ptr<Completion> notify;
        if (completion && completion != blocking_delete) {
            notify = std::make_shared<Completion>();
            notify->signal = host.completion_event(completion);
        }
        if (completion == blocking_delete) {
            if (const auto* me = current_running();
                me && std::find(list.begin(), list.end(), me->target) != list.end())
                throw ThreadFailure{1131};
        }
        if (queue) queues.erase(queue);
        bool in_flight = false;
        for (const auto& obj : list) {
            objects.erase(obj->id);
            set_armed(obj, false);
            if (obj->idle()) continue;
            in_flight = true;
            if (notify) {
                ++notify->remaining;
                obj->completion = notify;
            }
        }
        if (completion == blocking_delete) {
            for (const auto& obj : list) wait_idle(lock, obj, false);
        } else if (notify) {
            if (!notify->remaining) notify->signal();
            // The event reports the end of a callback that is still running.
            else if (list.front()->kind == Kind::QueueTimer && !queue) throw ThreadFailure{io_pending};
        } else if (in_flight && !queue) throw ThreadFailure{io_pending};
        return 1;
    }

    // CloseThreadpoolCleanupGroupMembers(group, cancel pending, context):
    // release every member after its callbacks finish. A canceling caller
    // then runs the cancel callback once for each object it released.
    Va release_group(Lock& lock, Call& c) {
        const auto group = groups.find(c.arg(0));
        if (group == groups.end()) throw ThreadFailure{invalid_parameter};
        const auto members = std::exchange(group->second, {});
        std::vector<Object> canceled;
        for (const auto& obj : members) {
            const bool open = !obj->closed;
            set_armed(obj, false);
            const bool dropped = c.arg(1) && obj->pending;
            if (dropped) {
                std::erase(pending, obj);
                obj->pending = 0;
            }
            if (c.arg(1) && obj->cancel && open && (obj->kind != Kind::Simple || dropped)) canceled.push_back(obj);
        }
        for (const auto& obj : members) {
            wait_idle(lock, obj, false);
            if (!host.stopping && obj->executing) {
                ++obj->waiters;
                struct Guard {
                    Target& t;
                    ~Guard() { --t.waiters; }
                } guard{*obj};
                host.changed.wait(lock, [&] { return host.stopping || !obj->executing; });
            }
            host.check_stop();
            // A callback may close its own object meanwhile.
            if (obj->closed) std::erase(canceled, obj);
            objects.erase(obj->id);
            obj->closed = true;
            obj->group = 0;
        }
        lock.unlock();
        for (const auto& obj : canceled) c.callback(obj->cancel, std::array<Va, 2>{obj->context, c.arg(2)});
        lock.lock();
        return 0;
    }

    Va dispatch(Lock& lock, string_view name, Call& c, Ready source) {
        if (name == "SubmitThreadpoolWork") {
            submit(get(c.arg(0), Kind::Work));
            return 0;
        }
        if (name == "QueueUserWorkItem" || name == "TrySubmitThreadpoolCallback") {
            const bool simple = name == "TrySubmitThreadpoolCallback";
            if (!c.arg(0)) throw ThreadFailure{invalid_parameter};
            const auto obj = std::make_shared<Target>(simple ? Kind::Simple : Kind::Item, c.arg(0), c.arg(1));
            if (simple) apply(obj, environment(c, c.arg(2)));
            submit(obj);
            return 1;
        }
        if (name == "CreateThreadpool") {
            if (c.arg(0)) throw ThreadFailure{invalid_parameter};
            const auto id = token();
            pools.emplace(id, std::make_shared<Pool>());
            return id;
        }
        if (name == "CloseThreadpool") { // objects that use the pool keep it alive
            pools.erase(c.arg(0));
            return 0;
        }
        if (name == "SetThreadpoolThreadMaximum" || name == "SetThreadpoolThreadMinimum") {
            const auto it = pools.find(c.arg(0));
            if (it == pools.end()) throw ThreadFailure{invalid_parameter};
            const auto count = static_cast<unsigned>(c.arg(1));
            // Workers start on demand; a minimum only has to be plausible.
            if (name.ends_with("Maximum")) {
                it->second->maximum = std::max(1u, count);
                if (!pending.empty()) wake_one_worker();
                if (!armed.empty()) wake_watcher();
            }
            return 1;
        }
        if (name == "CreateThreadpoolCleanupGroup") {
            const auto id = token();
            groups.emplace(id, std::vector<Object>{});
            return id;
        }
        if (name == "CloseThreadpoolCleanupGroup") {
            groups.erase(c.arg(0));
            return 0;
        }
        if (name == "CloseThreadpoolCleanupGroupMembers") return release_group(lock, c);
        if (name == "CallbackMayRunLong" || name == "DisassociateCurrentThreadFromCallback") {
            auto* me = current_running();
            if (!me || !c.arg(0) || me->instance != c.arg(0)) throw ThreadFailure{invalid_parameter};
            if (name == "CallbackMayRunLong") {
                const auto& pool = me->target->pool;
                return pool ? pool->running < pool->maximum : workers.size() < max_threads;
            }
            if (!me->detached) {
                me->detached = true;
                finish(me->target);
            }
            return 0;
        }
        if (name == "CreateTimerQueue") {
            const auto id = token();
            queues.insert(id);
            return id;
        }
        if (name == "DeleteTimerQueueEx" || name == "DeleteTimerQueue") {
            const auto queue = c.arg(0);
            if (!queues.contains(queue)) throw ThreadFailure{invalid_handle};
            std::vector<Object> list;
            for (const auto& [id, obj] : objects) if (obj->queue == queue) list.push_back(obj);
            return retire(lock, list, name == "DeleteTimerQueueEx" ? c.arg(1) : 0, queue);
        }
        if (name == "CreateTimerQueueTimer" || name == "RegisterWaitForSingleObject") {
            const bool timer = name == "CreateTimerQueueTimer";
            const auto flags = static_cast<unsigned>(c.arg(timer ? 6 : 5));
            if (!c.arg(0)) throw ThreadFailure{invalid_parameter};
            if (timer && c.arg(1) && !queues.contains(c.arg(1))) throw ThreadFailure{invalid_handle};
            if (!timer && !source) source = host.wait_source(c.arg(1));
            const auto due = static_cast<std::uint32_t>(c.arg(4));
            const auto period = timer ? static_cast<std::uint32_t>(c.arg(5)) : due;
            ensure_workers();
            auto obj = create(timer ? Kind::QueueTimer : Kind::Registered, c.arg(2), c.arg(3));
            obj->queue = timer ? c.arg(1) : 0;
            obj->ready = std::move(source);
            obj->period = period;
            obj->once = flags & execute_once;
            obj->due = relative(due);
            try { c.memory.write(c.arg(0), obj->id); }
            catch (...) { objects.erase(obj->id); throw; }
            set_armed(obj, true);
            wake_watcher();
            return 1;
        }
        if (name == "UnregisterWait" || name == "UnregisterWaitEx") {
            return retire(lock, {get(c.arg(0), Kind::Registered)}, name == "UnregisterWait" ? 0 : c.arg(1));
        }
        if (name == "DeleteTimerQueueTimer" || name == "ChangeTimerQueueTimer") {
            auto obj = get(c.arg(1), Kind::QueueTimer);
            // The timer handle decides; a timer of another queue, or of the
            // default one, is accepted as well.
            if (c.arg(0) && !queues.contains(c.arg(0))) throw ThreadFailure{invalid_handle};
            if (name == "DeleteTimerQueueTimer") return retire(lock, {obj}, c.arg(2));
            // A one-shot timer that has expired is not updated.
            if (!obj->armed) return 1;
            obj->due = relative(static_cast<std::uint32_t>(c.arg(2)));
            obj->period = static_cast<std::uint32_t>(c.arg(3));
            set_armed(obj, true);
            wake_watcher();
            return 1;
        }
        const auto kind = name.find("ThreadpoolWork") != name.npos ? Kind::Work :
                          name.find("ThreadpoolTimer") != name.npos ? Kind::Timer : Kind::Wait;
        if (name.starts_with("Create")) {
            auto settings = environment(c, c.arg(2));
            const auto obj = create(kind, c.arg(0), c.arg(1));
            apply(obj, std::move(settings));
            return obj->id;
        }
        auto obj = get(c.arg(0), kind);
        if (name == "IsThreadpoolTimerSet") return obj->was_set; // stays true after a one-shot timer expires
        else if (name.starts_with("Set")) {
            const bool pending_set = obj->armed;
            obj->was_set = c.arg(1) != 0;
            if (c.arg(1)) {
                const auto when = filetime(c, c.arg(kind == Kind::Timer ? 1 : 2));
                if (kind == Kind::Wait && !source) source = host.wait_source(c.arg(1));
                ensure_workers();
                obj->due = when;
                obj->ready = std::move(source);
                obj->period = kind == Kind::Timer ? static_cast<std::uint32_t>(c.arg(2)) : 0;
                set_armed(obj, true);
                wake_watcher();
            } else {
                set_armed(obj, false);
                obj->ready = {};
            }
            if (name.ends_with("Ex")) return pending_set;
        } else if (name.starts_with("WaitFor")) wait_idle(lock, obj, c.arg(1));
        else if (name.starts_with("Close")) {
            set_armed(obj, false);
            obj->closed = true;
            objects.erase(obj->id);
            // Outstanding callbacks still run, and the group waits for them.
            if (obj->idle()) leave_group(obj);
        }
        return 0;
    }
};

ThreadPool::ThreadPool(Host host) : impl_(std::make_unique<Impl>(std::move(host))) {}
ThreadPool::~ThreadPool() = default;

bool ThreadPool::supports(string_view name) {
    static constexpr string_view names[]{
        "CreateThreadpoolWork", "SubmitThreadpoolWork", "WaitForThreadpoolWorkCallbacks",
        "CloseThreadpoolWork", "TrySubmitThreadpoolCallback", "CreateThreadpoolTimer",
        "SetThreadpoolTimer", "IsThreadpoolTimerSet", "WaitForThreadpoolTimerCallbacks",
        "CloseThreadpoolTimer", "CreateThreadpoolWait", "SetThreadpoolWait",
        "WaitForThreadpoolWaitCallbacks", "CloseThreadpoolWait", "CreateTimerQueue",
        "CreateTimerQueueTimer", "ChangeTimerQueueTimer", "DeleteTimerQueueTimer",
        "DeleteTimerQueue", "DeleteTimerQueueEx", "QueueUserWorkItem",
        "RegisterWaitForSingleObject", "UnregisterWait", "UnregisterWaitEx",
        "SetThreadpoolTimerEx", "SetThreadpoolWaitEx", "CreateThreadpool", "CloseThreadpool",
        "SetThreadpoolThreadMaximum", "SetThreadpoolThreadMinimum", "CreateThreadpoolCleanupGroup",
        "CloseThreadpoolCleanupGroup", "CloseThreadpoolCleanupGroupMembers", "CallbackMayRunLong",
        "DisassociateCurrentThreadFromCallback"};
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

Va ThreadPool::dispatch(Lock& lock, string_view name, Call& call, Ready source) {
    // Pool callbacks run guest code on other host threads. Switch direct
    // memory accesses to TSO order before any of them can start.
    call.memory.order_accesses();
    return impl_->dispatch(lock, name, call, std::move(source));
}

void ThreadPool::join_all() {
    Lock lock(impl_->host.mutex);
    if (!impl_->host.stopping && (impl_->active_count || !impl_->pending.empty())) {
        ++impl_->join_waiters;
        struct Guard {
            std::size_t& count;
            ~Guard() { --count; }
        } guard{impl_->join_waiters};
        impl_->host.changed.wait(lock, [&] {
            return impl_->host.stopping || (!impl_->active_count && impl_->pending.empty());
        });
    }
    if (!impl_->host.stopping) return;
    impl_->wake_all_idle();
    auto workers = std::move(impl_->workers);
    lock.unlock();
    for (auto& worker : workers) worker.join();
}

} // namespace transmute::win64
