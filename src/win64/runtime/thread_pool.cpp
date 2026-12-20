#include "win64/runtime/thread_pool.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <set>
#include <thread>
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
constexpr std::size_t max_objects = 4096, max_pending = 16384, max_threads = 4;

Deadline relative(std::uint32_t ms) {
    return ms == infinite ? never : Clock::now() + Milliseconds(ms);
}

Deadline filetime(const Call& call, Va pointer) {
    if (!pointer) return never;
    using Ticks = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;
    const auto value = call.memory.read<Va>(pointer);
    const auto now = Clock::now();
    Va ticks;
    if (value >> 63) ticks = -value; // relative, including INT64_MIN
    else {
        const auto unix_time = std::chrono::system_clock::now().time_since_epoch();
        const Va current = std::chrono::duration_cast<Ticks>(unix_time).count() + 116444736000000000ull;
        ticks = value > current ? value - current : 0;
    }
    const auto available = std::chrono::duration_cast<Ticks>(never - now);
    if (ticks >= static_cast<Va>(available.count())) return never;
    return now + std::chrono::duration_cast<Clock::duration>(Ticks(ticks));
}

enum class Kind { Work, Simple, Item, Timer, Wait, QueueTimer, Registered };

struct Completion {
    ThreadPool::Notify signal;
    unsigned remaining{};
};

struct Target {
    Kind kind;
    Va id{}, entry{}, context{}, queue{};
    unsigned pending{}, running{};
    bool armed{}, once{};
    Deadline due = never;
    std::uint32_t period{};
    ThreadPool::Ready ready;
    std::shared_ptr<Completion> completion;

    Target(Kind kind, Va entry, Va context) : kind(kind), entry(entry), context(context) {}
    bool idle() const { return !(pending || running); }
};
using Object = std::shared_ptr<Target>;

struct Job {
    Object target;
    std::array<Va, 4> args{};
    unsigned count{};
};

} // namespace

struct ThreadPool::Impl {
    Host host;
    std::vector<std::thread> workers;
    std::deque<Object> pending;
    std::map<Va, Object> objects;
    std::set<Va> queues;
    std::map<std::thread::id, Object> active;
    Va next_object = 0x52000000, next_instance = 0x53000000;

    explicit Impl(Host api) : host(std::move(api)) {}

    void ensure_workers() {
        if (!workers.empty()) return;
        workers.reserve(max_threads);
        try {
            for (std::size_t n = 0; n < max_threads; ++n)
                workers.emplace_back([this] { worker(); });
        } catch (const std::system_error&) {
            if (workers.empty()) throw ThreadFailure{8};
        }
    }

    Object get(Va id, Kind kind) const {
        auto it = objects.find(id);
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
        pending.push_back(obj);
        ++obj->pending;
        host.changed.notify_all();
    }

    Job take(Deadline& wake) {
        const auto now = Clock::now();
        for (auto& [id, obj] : objects) {
            if (!obj->armed) continue;
            const bool waiting = obj->kind == Kind::Wait || obj->kind == Kind::Registered;
            // Do not repeatedly consume one continuously signaled wait
            // object before the previous registered callback can reset it.
            if (waiting && obj->running) continue;
            const bool signaled = waiting && obj->ready();
            if (!signaled && now < obj->due) {
                wake = std::min(wake, obj->due);
                continue;
            }
            if (obj->kind == Kind::Registered && !obj->once) obj->due = relative(obj->period);
            else if (!waiting && obj->period && !obj->once) obj->due = now + Milliseconds(obj->period);
            else obj->armed = false;
            if (obj->kind == Kind::Registered) return {obj, {obj->context, !signaled}, 2};
            if (obj->kind == Kind::QueueTimer) return {obj, {obj->context, 1}, 2};
            return {obj, {next_instance++, obj->context, id, signaled ? 0u : timeout}, waiting ? 4u : 3u};
        }
        if (pending.empty()) return {};
        auto obj = std::move(pending.front());
        pending.pop_front();
        --obj->pending;
        if (obj->kind == Kind::Item) return {obj, {obj->context}, 1};
        return {obj, {next_instance++, obj->context, obj->id}, obj->kind == Kind::Simple ? 2u : 3u};
    }

    void worker() {
        Lock lock(host.mutex);
        try {
            while (!host.stopping) {
                auto wake = never;
                const auto job = take(wake);
                if (!job.target) {
                    if (wake == never) host.changed.wait(lock);
                    else host.changed.wait_until(lock, wake);
                    continue;
                }
                const auto& obj = job.target;
                ++obj->running;
                active.emplace(std::this_thread::get_id(), obj);
                lock.unlock();
                host.execute(obj->entry, std::span(job.args).first(job.count));
                lock.lock();
                active.erase(std::this_thread::get_id());
                --obj->running;
                if (obj->completion && obj->idle() && !--obj->completion->remaining)
                    obj->completion->signal();
                host.changed.notify_all();
            }
        } catch (...) {
            if (!lock.owns_lock()) lock.lock();
            host.failure(std::current_exception());
            host.changed.notify_all();
        }
    }

    void wait_idle(Lock& lock, const Object& obj, bool cancel) {
        if (auto me = active.find(std::this_thread::get_id()); me != active.end() && me->second == obj)
            throw ThreadFailure{1131}; // ERROR_POSSIBLE_DEADLOCK
        if (cancel && obj->pending) {
            std::erase(pending, obj);
            obj->pending = 0;
            host.changed.notify_all();
        }
        host.changed.wait(lock, [&] { return host.stopping || obj->idle(); });
        host.check_stop();
    }

    Va retire(Lock& lock, const std::vector<Object>& list, Va completion, Va queue = 0) {
        std::shared_ptr<Completion> notify;
        if (completion && completion != blocking_delete) {
            notify = std::make_shared<Completion>();
            notify->signal = host.completion_event(completion);
        }
        if (completion == blocking_delete) {
            const auto me = active.find(std::this_thread::get_id());
            if (me != active.end() && std::find(list.begin(), list.end(), me->second) != list.end())
                throw ThreadFailure{1131};
        }
        if (queue) queues.erase(queue);
        bool in_flight = false;
        for (const auto& obj : list) {
            objects.erase(obj->id);
            obj->armed = false;
            if (obj->idle()) continue;
            in_flight = true;
            if (notify) {
                ++notify->remaining;
                obj->completion = notify;
            }
        }
        host.changed.notify_all();
        if (completion == blocking_delete) {
            for (const auto& obj : list) wait_idle(lock, obj, false);
        } else if (notify) {
            if (!notify->remaining) notify->signal();
        } else if (in_flight && !queue) throw ThreadFailure{io_pending};
        return 1;
    }

    Va dispatch(Lock& lock, string_view name, Call& c, Ready source) {
        if (name == "QueueUserWorkItem" || name == "TrySubmitThreadpoolCallback") {
            const bool simple = name == "TrySubmitThreadpoolCallback";
            if (simple && c.arg(2)) throw ThreadFailure{50}; // custom callback environment
            submit(std::make_shared<Target>(simple ? Kind::Simple : Kind::Item, c.arg(0), c.arg(1)));
            return 1;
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
            obj->armed = true;
            host.changed.notify_all();
            return 1;
        }
        if (name == "UnregisterWait" || name == "UnregisterWaitEx") {
            return retire(lock, {get(c.arg(0), Kind::Registered)}, name == "UnregisterWait" ? 0 : c.arg(1));
        }
        if (name == "DeleteTimerQueueTimer" || name == "ChangeTimerQueueTimer") {
            auto obj = get(c.arg(1), Kind::QueueTimer);
            if (obj->queue != c.arg(0)) throw ThreadFailure{invalid_handle};
            if (name == "DeleteTimerQueueTimer") return retire(lock, {obj}, c.arg(2));
            obj->due = relative(static_cast<std::uint32_t>(c.arg(2)));
            obj->period = static_cast<std::uint32_t>(c.arg(3));
            obj->armed = true;
            host.changed.notify_all();
            return 1;
        }
        const auto kind = name.find("ThreadpoolWork") != name.npos ? Kind::Work :
                          name.find("ThreadpoolTimer") != name.npos ? Kind::Timer : Kind::Wait;
        if (name.starts_with("Create")) {
            if (c.arg(2)) throw ThreadFailure{50};
            return create(kind, c.arg(0), c.arg(1))->id;
        }
        auto obj = get(c.arg(0), kind);
        if (name == "SubmitThreadpoolWork") submit(obj);
        else if (name == "IsThreadpoolTimerSet") return obj->armed;
        else if (name.starts_with("Set")) {
            if (c.arg(1)) {
                const auto when = filetime(c, c.arg(kind == Kind::Timer ? 1 : 2));
                if (kind == Kind::Wait && !source) source = host.wait_source(c.arg(1));
                ensure_workers();
                obj->due = when;
                obj->ready = std::move(source);
                obj->period = kind == Kind::Timer ? static_cast<std::uint32_t>(c.arg(2)) : 0;
                obj->armed = true;
            } else {
                obj->armed = false;
                obj->ready = {};
            }
            host.changed.notify_all();
        } else if (name.starts_with("WaitFor")) wait_idle(lock, obj, c.arg(1));
        else if (name.starts_with("Close")) {
            obj->armed = false;
            objects.erase(obj->id);
            host.changed.notify_all();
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
        "RegisterWaitForSingleObject", "UnregisterWait", "UnregisterWaitEx"};
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

Va ThreadPool::dispatch(Lock& lock, string_view name, Call& call, Ready source) {
    return impl_->dispatch(lock,name,call,std::move(source));
}

void ThreadPool::join_all() {
    Lock lock(impl_->host.mutex);
    impl_->host.changed.wait(lock, [&] {
        return impl_->host.stopping || (impl_->active.empty() && impl_->pending.empty());
    });
    if (!impl_->host.stopping) return;
    auto workers = std::move(impl_->workers);
    lock.unlock();
    for (auto& worker : workers) worker.join();
}

} // namespace transmute::win64
