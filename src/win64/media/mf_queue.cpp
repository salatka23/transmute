#include "win64/media/mf.hpp"

#include <algorithm>

// Work queues, timers, asynchronous results and event queues. rtworkq is the
// same code under its own names.
namespace transmute::win64::media::mf {
namespace {

using Job = std::function<void(Context&)>;

constexpr Dword private_queues = 0xffff0000;
constexpr Dword cancelled = 0x800704c7; // RTWQ_E_OPERATION_CANCELLED
constexpr unsigned most_workers = 32;
constexpr Dword period = 10; // ms between periodic callbacks

struct Item {
    Va key;
    Long priority;
    Job run;
};
struct Queue {
    Dword references{1}, target{};
    bool serial{}, busy{}, removed{};
    std::deque<Item> items;
};
struct Timer {
    Va key;
    Dword due;         // on the clock of now_ms
    Va handle;         // waited for instead, if any; our own duplicate
    Dword queue;
    Job run;
    Job cancel;
    bool periodic;
    bool ready{};
};

struct Platform : State {
    int startups{}, locks{}, results{}, pooled{};
    std::map<Dword, Queue> queues; // system queues and private ones
    Dword next_queue{0x10000};
    Va next_key{1};
    Va work{};          // semaphore: items may be runnable
    unsigned workers{}, idle{};
    std::vector<Timer> timers;
    std::vector<Timer> abandoned; // scheduled when the platform shut down
    Va timer_changed{};
    bool timing{};
    Va com{};           // keeps the MTA while started

    bool running() const { return startups > 0 && locks + pooled + 1 > 0; }
};
Platform& platform(Context& x) { return x.core.state<Platform>(); }

// System queues exist on demand; numbers below 0x10000 that name none mean
// the standard one.
Queue* find_queue(Platform& p, Dword id) {
    if (!(id & private_queues)) {
        const bool known = id >= standard_queue && id <= 7;
        auto& q = p.queues[known ? id : standard_queue];
        q.serial = id != multithreaded_queue && id != 7 && id != 3;
        return &q;
    }
    const auto it = p.queues.find(id);
    return it == p.queues.end() || it->second.removed ? nullptr : &it->second;
}

bool runnable(Platform& p, const Queue& q) {
    if (q.items.empty() || (q.serial && q.busy)) return false;
    if (!q.target) return true;
    const auto it = p.queues.find(q.target);
    return it == p.queues.end() || !it->second.serial || !it->second.busy;
}

std::optional<std::pair<Dword, Item>> take(Platform& p) {
    Dword best{};
    const Item* first{};
    for (auto& [id, q] : p.queues)
        if (runnable(p, q) && (!first || q.items.front().key < first->key)) {
            first = &q.items.front();
            best = id;
        }
    if (!first) return {};
    auto& q = p.queues[best];
    auto item = std::move(q.items.front());
    q.items.pop_front();
    q.busy = true;
    if (q.target) p.queues[q.target].busy = true;
    return std::pair{best, std::move(item)};
}

void work_loop(Context& x) {
    auto& p = platform(x);
    x.system("ole32.dll", "CoInitializeEx", 0, 0);
    for (;;) {
        while (auto next = take(p)) {
            next->second.run(x);
            next->second.run = {};
            x.settle();
            const auto it = p.queues.find(next->first);
            if (it == p.queues.end()) continue;
            it->second.busy = false;
            if (const auto target = p.queues.find(it->second.target); target != p.queues.end()) target->second.busy = false;
            if (it->second.removed && it->second.items.empty()) p.queues.erase(it);
        }
        ++p.idle;
        const bool woken = x.wait(p.work, 5000);
        --p.idle;
        if (!woken && !p.idle) continue; // keep one
        if (!woken) break;
    }
    --p.workers;
    x.system("ole32.dll", "CoUninitialize");
}

void enqueue(Context& x, Queue& q, Long priority, Job job) {
    auto& p = platform(x);
    auto at = q.items.end();
    while (at != q.items.begin() && std::prev(at)->priority < priority) --at;
    q.items.insert(at, Item{p.next_key++, priority, std::move(job)});
    if (!p.work) p.work = x.kernel("CreateSemaphoreW", 0, 0, 0x7fffffff, 0);
    std::size_t ready = 0;
    for (const auto& [id, other] : p.queues) ready += runnable(p, other);
    if (p.idle < ready && p.workers < most_workers) {
        ++p.workers;
        x.close(x.spawn(work_loop));
    }
    x.kernel("ReleaseSemaphore", p.work, 1, 0);
}

// The callback of a result that the guest may have made itself.
Va callback_of(Context& x, Va result) { return x.memory.read<Va>(result + AsyncResult::callback_at); }

void invoke(Context& x, Va result) {
    if (const auto callback = callback_of(x, result)) x.invoke(callback, 4, result);
}

// ---- Timers ------------------------------------------------------------

void timer_loop(Context& x) {
    auto& p = platform(x);
    while (!p.timers.empty()) {
        std::vector<Va> handles{p.timer_changed}, keys{0};
        Dword wait = infinite;
        const auto now = now_ms();
        for (auto& t : p.timers) {
            if (t.handle && handles.size() < 64) {
                handles.push_back(t.handle);
                keys.push_back(t.key);
            } else if (!t.handle && t.due != infinite) wait = std::min(wait, Long(t.due - now) > 0 ? t.due - now : 0);
        }
        Scratch list(x, 8 * handles.size());
        x.memory.write(list, handles.data(), 8 * handles.size());
        const auto signaled = Dword(x.kernel("WaitForMultipleObjects", handles.size(), list, 0, wait));
        const Va hit = signaled && signaled < keys.size() ? keys[signaled] : 0;
        const auto later = now_ms();
        std::vector<Va> due;
        for (const auto& t : p.timers)
            if (t.handle ? t.key == hit : t.due != infinite && Long(t.due - later) <= 0) due.push_back(t.key);
        for (const auto key : due) {
            const auto it = std::ranges::find(p.timers, key, &Timer::key);
            if (it == p.timers.end()) continue;
            if (it->periodic) {
                it->due = later + period;
                const auto job = it->run;
                job(x);
                x.settle();
                continue;
            }
            auto timer = std::move(*it);
            p.timers.erase(it);
            x.close(timer.handle);
            if (auto* q = find_queue(p, timer.queue)) enqueue(x, *q, 0, std::move(timer.run));
        }
    }
    p.timing = false;
}

Va add_timer(Context& x, Timer timer) {
    auto& p = platform(x);
    const auto key = timer.key = p.next_key++;
    p.timers.push_back(std::move(timer));
    if (!p.timer_changed) p.timer_changed = x.make_event(false);
    if (!std::exchange(p.timing, true)) x.close(x.spawn(timer_loop));
    else x.set_event(p.timer_changed);
    return key;
}

// A job that holds a reference on the result until it ran.
Job invocation(Context& x, Va result) {
    const auto held = std::make_shared<Ptr>(Ptr::add(x, result));
    return [held](Context& y) {
        invoke(y, held->get());
        held->reset();
    };
}

// ---- Platform ----------------------------------------------------------

Dword start(Context& x) {
    if (!platform(x).startups++) {
        Scratch cell(x, 8);
        x.system("ole32.dll", "CoIncrementMTAUsage", cell);
        platform(x).com = x.memory.read<Va>(cell);
    }
    return s_ok;
}
Dword stop(Context& x) {
    auto& p = platform(x);
    if (p.startups <= 0 || --p.startups) return s_ok;
    p.pooled = p.results;
    for (auto& t : p.timers) p.abandoned.push_back(std::move(t));
    p.timers.clear();
    if (p.timer_changed) x.set_event(p.timer_changed);
    x.system("ole32.dll", "CoDecrementMTAUsage", std::exchange(p.com, 0));
    return s_ok;
}

Va startup(Context& x) {
    const auto version = x.u32(0); // the SDK's version over that of the interface
    if ((version & 0xffff) != 0x70 || (version >> 16 != 1 && version >> 16 != 2)) return e_startup_version;
    return start(x);
}
Va rtwq_startup(Context& x) { return start(x); }
Va shutdown(Context& x) { return stop(x); }
Va lock_platform(Context& x) { return ++platform(x).locks, s_ok; }
Va unlock_platform(Context& x) { return --platform(x).locks, s_ok; }

// ---- Queue exports -----------------------------------------------------

Dword add_queue(Context& x, bool serial, Dword target, Va out) {
    auto& p = platform(x);
    if (!p.running()) return e_shutdown;
    if (!out) return e_pointer;
    while (p.queues.contains(p.next_queue) || !(p.next_queue & private_queues)) ++p.next_queue;
    auto& q = p.queues[p.next_queue];
    q.serial = serial;
    q.target = target;
    x.memory.write(out, p.next_queue++);
    return s_ok;
}
Va new_queue(Context& x) { return add_queue(x, true, 0, x.arg(0)); }
Va new_typed_queue(Context& x) { // standard, window or multithreaded
    if (x.u32(0) > 2) return e_invalid_arg;
    return add_queue(x, x.u32(0) != 2, 0, x.arg(1));
}
Va new_serial_queue(Context& x) {
    auto& p = platform(x);
    if (!p.running()) return e_shutdown;
    if (!find_queue(p, x.u32(0))) return e_work_queue;
    return add_queue(x, true, x.u32(0), x.arg(1));
}
Va lock_queue(Context& x) {
    auto& p = platform(x);
    if (!p.running()) return e_shutdown;
    if (!(x.u32(0) & private_queues)) return s_ok;
    auto* q = find_queue(p, x.u32(0));
    return q ? (++q->references, s_ok) : e_work_queue;
}
Va unlock_queue(Context& x) {
    auto& p = platform(x);
    if (!p.running()) return e_shutdown;
    if (!(x.u32(0) & private_queues)) return s_ok;
    if (!find_queue(p, x.u32(0))) return e_work_queue;
    free_queue(x, x.u32(0));
    return s_ok;
}
// One multithreaded queue serves every MMCSS class.
Va shared_queue(Context& x) {
    auto& p = platform(x);
    if (!p.running()) return e_shutdown;
    if (!x.arg(0) || !x.arg(3)) return e_pointer;
    // Only queues of an MMCSS class have a task.
    if (x.text(x.arg(0), true).empty()) {
        if (x.arg(2)) return e_invalid_arg;
    } else if (!x.arg(2)) return e_pointer;
    else if (!x.memory.read<Dword>(x.arg(2))) x.put(2, Dword(1));
    struct Shared : State { std::map<std::u16string, Dword> ids; };
    auto& ids = x.core.state<Shared>().ids;
    auto& id = ids[x.text(x.arg(0), true)];
    if (auto* q = id ? find_queue(p, id) : nullptr) ++q->references;
    else {
        Scratch cell(x, 8);
        if (const auto hr = add_queue(x, false, 0, cell)) return hr;
        id = x.memory.read<Dword>(cell);
    }
    x.put(3, id);
    return s_ok;
}

Va put_callback(Context& x, Dword queue, Long priority, Va callback, Va state) {
    if (!callback) return e_pointer;
    const auto result = make_result(x, 0, callback, state);
    const auto hr = put_item(x, queue, pointer(*result), priority);
    x.core.release(x, *result);
    return hr;
}
Va put_work_item(Context& x) { return put_callback(x, x.u32(0), 0, x.arg(1), x.arg(2)); }
Va put_work_item2(Context& x) { return put_callback(x, x.u32(0), x.i32(1), x.arg(2), x.arg(3)); }
Va put_work_item_ex(Context& x) { return put_item(x, x.u32(0), x.arg(1)); }
Va put_work_item_ex2(Context& x) { return put_item(x, x.u32(0), x.arg(2), x.i32(1)); }

// The queue that the callback asks for.
Dword wanted_queue(Context& x, Va callback) {
    if (!callback) return standard_queue;
    Scratch cell(x, 16);
    if (failed(Dword(x.invoke(callback, 3, cell, cell + 8)))) return standard_queue;
    const auto queue = x.memory.read<Dword>(cell + 8);
    return queue ? queue : standard_queue;
}
Va invoke_callback(Context& x) {
    if (!x.arg(0)) return e_pointer;
    return put_item(x, wanted_queue(x, callback_of(x, x.arg(0))), x.arg(0));
}

Va schedule(Context& x, Va result, Va timeout, Va key) {
    if (!platform(x).running()) return e_shutdown;
    const auto delay = std::int64_t(timeout) < 0 ? Va{} - timeout : Va{};
    const auto id = add_timer(x, {0, now_ms() + Dword(std::min<Va>(delay, 0x7fffffff)), 0, timer_queue, invocation(x, result), {}, false});
    if (key) x.memory.write(key, id);
    return s_ok;
}
Va schedule_item(Context& x) {
    if (!x.arg(0)) return e_pointer;
    const auto result = make_result(x, 0, x.arg(0), x.arg(1));
    const auto hr = schedule(x, pointer(*result), x.arg(2), x.arg(3));
    x.core.release(x, *result);
    return hr;
}
Va schedule_item_ex(Context& x) { return schedule(x, x.arg(0), x.arg(1), x.arg(2)); }

Va put_waiting_item(Context& x) {
    if (!platform(x).running()) return e_shutdown;
    const auto result = x.arg(2);
    const auto held = std::make_shared<Ptr>(Ptr::add(x, result));
    // A cancelled item is still invoked, with a status that says so.
    const auto cancel = [held](Context& y) {
        y.invoke(held->get(), 5, cancelled);
        invoke(y, held->get());
        held->reset();
    };
    // The program may close its handle while the item waits.
    Va handle{};
    if (x.arg(0)) {
        Scratch cell(x, 8);
        const auto process = x.kernel("GetCurrentProcess");
        if (!Dword(x.kernel("DuplicateHandle", process, x.arg(0), process, cell, 0, 0, 2))) return hresult(Dword(x.kernel("GetLastError")));
        handle = x.memory.read<Va>(cell);
    }
    const auto id = add_timer(x, {0, infinite, handle, standard_queue, invocation(x, result), cancel, false});
    x.put(3, id);
    return s_ok;
}
Va cancel_item(Context& x) {
    if (!platform(x).running()) return e_shutdown;
    return cancel_job(x, x.arg(0)) ? s_ok : e_not_found;
}

Va timer_period(Context& x) { return x.put(0, period) ? s_ok : e_pointer; }
Va add_periodic(Context& x) {
    if (!platform(x).running()) return e_shutdown;
    const auto callback = x.arg(0);
    const auto context = std::make_shared<Ptr>(Ptr::add(x, x.arg(1)));
    const auto id = add_timer(x, {0, now_ms() + period, 0, 0, [=](Context& y) { y.guest(callback, {context->get()}); }, {}, true});
    x.put(2, Dword(id));
    return s_ok;
}

// ---- MMCSS registration, which has no effect here ----------------------

Va begin_register(Context& x, Va callback, Va state, Dword task) {
    const auto result = make_result(x, 0, callback, state);
    result->value = task;
    complete(x, result, s_ok);
    x.core.release(x, *result);
    return s_ok;
}
Va begin_register_queue(Context& x) { return begin_register(x, x.arg(3), x.arg(4), x.u32(2)); }
Va begin_register_queue_ex(Context& x) { return begin_register(x, x.arg(4), x.arg(5), x.u32(2)); }
Va begin_unregister_queue(Context& x) { return begin_register(x, x.arg(1), x.arg(2), 0); }
Va end_register(Context& x) {
    const auto result = x.core.as<AsyncResult>(x.arg(0));
    if (!result) return e_invalid_arg;
    x.put(1, Dword(result->value.raw[0]));
    return result->status(x);
}
Va end_unregister(Context& x) { return Dword(x.invoke(x.arg(0), 4)); }
Va queue_class(Context& x) {
    if (!x.arg(2)) return e_pointer;
    const bool room = x.arg(1) && x.memory.read<Dword>(x.arg(2));
    x.put(2, Dword(1));
    if (!room) return x.arg(1) ? insufficient_buffer : s_ok;
    x.put(1, char16_t{});
    return s_ok;
}
Va zero_dword(Context& x) { return x.put(1, Dword(0)) ? s_ok : e_pointer; }
Va nothing(Context&) { return s_ok; }

Va create_result(Context& x) {
    if (!x.arg(3)) return e_invalid_arg;
    const auto result = make_result(x, x.arg(0), x.arg(1), x.arg(2));
    x.put(3, pointer(*result));
    return s_ok;
}

} // namespace

void count_result(Context& x, int change) {
    auto& p = platform(x);
    p.results += change;
    if (p.running()) p.pooled = std::max(p.pooled, p.results);
    else p.pooled = p.results;
}

bool platform_running(Context& x) { return platform(x).running(); }

Dword put_item(Context& x, Dword queue, Va result, Long priority) {
    auto& p = platform(x);
    if (!p.running()) return e_shutdown;
    auto* q = find_queue(p, queue);
    if (!q) return e_work_queue;
    enqueue(x, *q, priority, invocation(x, result));
    return s_ok;
}

void complete(Context& x, const std::shared_ptr<AsyncResult>& result, Dword status) {
    // Whoever holds it may let go while the callback is asked for its queue.
    const auto held = Ptr::add(x, pointer(*result));
    result->status(x, status);
    const auto queue = wanted_queue(x, callback_of(x, pointer(*result)));
    auto* q = find_queue(platform(x), queue);
    enqueue(x, q ? *q : *find_queue(platform(x), standard_queue), 0, invocation(x, pointer(*result)));
}

void run_later(Context& x, Dword queue, Job job) {
    auto* q = find_queue(platform(x), queue);
    enqueue(x, q ? *q : *find_queue(platform(x), standard_queue), 0, std::move(job));
}
Va run_after(Context& x, Dword milliseconds, Job job) {
    return add_timer(x, {0, now_ms() + milliseconds, 0, timer_queue, std::move(job), {}, false});
}
bool cancel_job(Context& x, Va key) {
    auto& p = platform(x);
    const auto it = std::ranges::find(p.timers, key, &Timer::key);
    if (it == p.timers.end()) return false;
    auto timer = std::move(*it);
    p.timers.erase(it);
    x.set_event(p.timer_changed);
    x.close(timer.handle);
    if (timer.cancel) run_later(x, standard_queue, std::move(timer.cancel));
    timer.run = {}; // with the references it holds
    return true;
}

Dword allocate_queue(Context& x, Dword& id) {
    Scratch cell(x, 8);
    const auto hr = add_queue(x, true, 0, cell);
    id = x.memory.read<Dword>(cell);
    return hr;
}
void free_queue(Context& x, Dword id) {
    auto& p = platform(x);
    const auto it = p.queues.find(id);
    if (it == p.queues.end() || !(id & private_queues) || --it->second.references) return;
    // What was queued still runs.
    if (it->second.items.empty() && !it->second.busy) p.queues.erase(it);
    else it->second.removed = true;
}

// ---- IMFAsyncResult ----------------------------------------------------

std::shared_ptr<AsyncResult> make_result(Context& x, Va object, Va callback, Va state) {
    auto result = x.core.make<AsyncResult>();
    result->object = Ptr::add(x, object);
    result->state = Ptr::add(x, state);
    if (callback) x.add_ref(callback);
    x.memory.write(pointer(*result) + AsyncResult::callback_at, callback);
    count_result(x, 1);
    return result;
}

Dword AsyncResult::status(Context& x) const { return x.memory.read<Dword>(pointer(async_result_type) + status_at); }
void AsyncResult::status(Context& x, Dword hr) { x.memory.write(pointer(async_result_type) + status_at, hr); }

void AsyncResult::closing(Context& x) {
    const auto self = pointer(async_result_type);
    x.close(x.memory.read<Va>(self + event_at));
    if (const auto callback = x.memory.read<Va>(self + callback_at)) x.release(callback);
    x.memory.write(self + callback_at, Va{});
    object.reset();
    state.reset();
    payload.reset();
    value = {};
    count_result(x, -1);
}
Va AsyncResult::GetState(Context& x) {
    if (!state) return e_pointer;
    x.add_ref(state.get());
    return x.put(1, state.get()) ? s_ok : e_pointer;
}
Va AsyncResult::GetStatus(Context& x) { return status(x); }
Va AsyncResult::SetStatus(Context& x) {
    status(x, x.u32(1));
    return s_ok;
}
Va AsyncResult::GetObject(Context& x) {
    if (!object) return e_pointer;
    x.add_ref(object.get());
    return x.put(1, object.get()) ? s_ok : e_pointer;
}
Va AsyncResult::GetStateNoAddRef(Context&) { return state.get(); }

constexpr Method result_methods[] = {MEDIA_METHOD(AsyncResult, GetState), MEDIA_METHOD(AsyncResult, GetStatus), MEDIA_METHOD(AsyncResult, SetStatus),
                                     MEDIA_METHOD(AsyncResult, GetObject), MEDIA_METHOD(AsyncResult, GetStateNoAddRef)};
constexpr Interface async_result_type{"IMFAsyncResult", iid_async_result, nullptr, result_methods};

// ---- Events ------------------------------------------------------------

Dword Events::queue(Context& x, Ptr event) {
    if (down_) return down_error();
    waiting_.push_back(std::move(event));
    if (subscriber_) tell(x);
    else if (signal_) x.set_event(signal_);
    return s_ok;
}
void Events::shut_down(Context& x, bool told) {
    if (std::exchange(down_, true)) return;
    waiting_.clear();
    if (signal_) x.set_event(signal_);
    if (const auto result = std::exchange(subscriber_, nullptr)) {
        if (told && !told_) complete(x, result, e_shutdown);
        x.core.release(x, *result);
    }
}
void Events::dispose(Context& x) {
    waiting_.clear();
    if (const auto result = std::exchange(subscriber_, nullptr)) x.core.release(x, *result);
    x.close(std::exchange(signal_, 0));
}

Va Events::GetEvent(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (down_) return down_error();
    if (subscriber_) return e_multiple_subscribers;
    while (waiting_.empty()) {
        if (x.u32(1) & 1) return e_no_events; // MF_EVENT_FLAG_NO_WAIT
        if (!signal_) signal_ = x.make_event(false);
        x.wait(signal_, infinite);
        if (down_) {
            x.set_event(signal_); // for the next waiter
            return down_error();
        }
    }
    x.put(2, waiting_.front().detach());
    waiting_.pop_front();
    return s_ok;
}
Va Events::BeginGetEvent(Context& x) {
    if (!x.arg(1)) return e_invalid_arg;
    if (down_) return down_error();
    if (subscriber_) {
        if (callback_of(x, pointer(*subscriber_)) != x.arg(1)) return e_multiple_subscribers;
        return subscriber_->state.get() == x.arg(2) ? s_multiple_begin : e_multiple_begin;
    }
    subscriber_ = make_result(x, 0, x.arg(1), x.arg(2));
    told_ = false;
    tell(x);
    return s_ok;
}
// A subscriber stays one until it has fetched its event.
void Events::tell(Context& x) {
    if (subscriber_ && !waiting_.empty() && !std::exchange(told_, true)) complete(x, std::shared_ptr(subscriber_), s_ok);
}
Va Events::EndGetEvent(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (down_) return down_error();
    const auto result = x.core.as<AsyncResult>(x.arg(1));
    if (!result || result != subscriber_ || !told_ || waiting_.empty()) return e_fail;
    const auto hr = result->status(x);
    x.put(2, waiting_.front().detach());
    waiting_.pop_front();
    subscriber_.reset();
    x.core.release(x, *result);
    return hr;
}
Va Events::QueueEvent(Context& x) {
    return queue(x, make_event(x, {x.u32(1), x.arg(2) ? x.id(2) : null_guid, x.u32(3), read_variant(x, x.arg(4))}));
}

constexpr Method generator_methods[] = {MEDIA_METHOD(Events, GetEvent), MEDIA_METHOD(Events, BeginGetEvent), MEDIA_METHOD(Events, EndGetEvent),
                                        MEDIA_METHOD(Events, QueueEvent)};
constexpr Interface event_generator_type{"IMFMediaEventGenerator", iid_event_generator, nullptr, generator_methods};

namespace {

struct EventQueue : Object, Events {
    std::vector<const Interface*> interfaces() const override;
    void closing(Context& x) override { dispose(x); }

    Va PutEvent(Context& x) { return x.arg(1) ? queue(x, Ptr::add(x, x.arg(1))) : e_pointer; }
    Va QueueEventParamUnk(Context& x) {
        return queue(x, make_event(x, {x.u32(1), x.arg(2) ? x.id(2) : null_guid, x.u32(3), Value::object(Ptr::add(x, x.arg(4)))}));
    }
    Va Shutdown(Context& x) {
        shut_down(x);
        return s_ok;
    }
};
constexpr Method event_queue_methods[] = {
    MEDIA_METHOD(Events, GetEvent), MEDIA_METHOD(Events, BeginGetEvent), MEDIA_METHOD(Events, EndGetEvent),
    {"QueueEvent", &bound<EventQueue, &EventQueue::PutEvent>}, {"QueueEventParamVar", &bound<Events, &Events::QueueEvent>},
    MEDIA_METHOD(EventQueue, QueueEventParamUnk), MEDIA_METHOD(EventQueue, Shutdown)};
constexpr Interface event_queue_type{"IMFMediaEventQueue", iid_event_queue, nullptr, event_queue_methods};
std::vector<const Interface*> EventQueue::interfaces() const { return {&event_queue_type}; }

Va create_event_queue(Context& x) {
    if (!x.arg(0)) return e_pointer;
    return x.give(x.arg(0), x.core.make<EventQueue>(), event_queue_type);
}

constexpr Name plat = "mfplat.dll", rtwq = "rtworkq.dll";
constexpr Export exports[] = {
    {plat, "MFStartup", startup}, {plat, "MFShutdown", shutdown}, {plat, "MFLockPlatform", lock_platform},
    {plat, "MFUnlockPlatform", unlock_platform}, {plat, "MFAllocateWorkQueue", new_queue}, {plat, "MFAllocateWorkQueueEx", new_typed_queue},
    {plat, "MFAllocateSerialWorkQueue", new_serial_queue}, {plat, "MFLockWorkQueue", lock_queue}, {plat, "MFUnlockWorkQueue", unlock_queue},
    {plat, "MFLockSharedWorkQueue", shared_queue}, {plat, "MFPutWorkItem", put_work_item}, {plat, "MFPutWorkItem2", put_work_item2},
    {plat, "MFPutWorkItemEx", put_work_item_ex}, {plat, "MFPutWorkItemEx2", put_work_item_ex2}, {plat, "MFInvokeCallback", invoke_callback},
    {plat, "MFScheduleWorkItem", schedule_item}, {plat, "MFScheduleWorkItemEx", schedule_item_ex},
    {plat, "MFPutWaitingWorkItem", put_waiting_item}, {plat, "MFCancelWorkItem", cancel_item}, {plat, "MFGetTimerPeriodicity", timer_period},
    {plat, "MFAddPeriodicCallback", add_periodic}, {plat, "MFRemovePeriodicCallback", cancel_item},
    {plat, "MFBeginRegisterWorkQueueWithMMCSS", begin_register_queue}, {plat, "MFBeginRegisterWorkQueueWithMMCSSEx", begin_register_queue_ex},
    {plat, "MFEndRegisterWorkQueueWithMMCSS", end_register}, {plat, "MFBeginUnregisterWorkQueueWithMMCSS", begin_unregister_queue},
    {plat, "MFEndUnregisterWorkQueueWithMMCSS", end_unregister}, {plat, "MFGetWorkQueueMMCSSClass", queue_class},
    {plat, "MFGetWorkQueueMMCSSTaskId", zero_dword}, {plat, "MFGetWorkQueueMMCSSPriority", zero_dword},
    {plat, "MFRegisterPlatformWithMMCSS", nothing}, {plat, "MFUnregisterPlatformFromMMCSS", nothing},
    {plat, "MFCreateAsyncResult", create_result}, {plat, "MFCreateEventQueue", create_event_queue},

    {rtwq, "RtwqStartup", rtwq_startup}, {rtwq, "RtwqShutdown", shutdown}, {rtwq, "RtwqLockPlatform", lock_platform},
    {rtwq, "RtwqUnlockPlatform", unlock_platform}, {rtwq, "RtwqAllocateWorkQueue", new_typed_queue},
    {rtwq, "RtwqAllocateSerialWorkQueue", new_serial_queue}, {rtwq, "RtwqLockWorkQueue", lock_queue},
    {rtwq, "RtwqUnlockWorkQueue", unlock_queue}, {rtwq, "RtwqLockSharedWorkQueue", shared_queue},
    {rtwq, "RtwqPutWorkItem", put_work_item_ex2}, {rtwq, "RtwqInvokeCallback", invoke_callback},
    {rtwq, "RtwqScheduleWorkItem", schedule_item_ex}, {rtwq, "RtwqPutWaitingWorkItem", put_waiting_item},
    {rtwq, "RtwqCancelWorkItem", cancel_item}, {rtwq, "RtwqAddPeriodicCallback", add_periodic},
    {rtwq, "RtwqRemovePeriodicCallback", cancel_item}, {rtwq, "RtwqCreateAsyncResult", create_result},
    {rtwq, "RtwqBeginRegisterWorkQueueWithMMCSS", begin_register_queue_ex}, {rtwq, "RtwqEndRegisterWorkQueueWithMMCSS", end_register},
    {rtwq, "RtwqBeginUnregisterWorkQueueWithMMCSS", begin_unregister_queue}, {rtwq, "RtwqEndUnregisterWorkQueueWithMMCSS", end_unregister},
    {rtwq, "RtwqGetWorkQueueMMCSSClass", queue_class}, {rtwq, "RtwqGetWorkQueueMMCSSTaskId", zero_dword},
    {rtwq, "RtwqGetWorkQueueMMCSSPriority", zero_dword}, {rtwq, "RtwqRegisterPlatformWithMMCSS", nothing},
    {rtwq, "RtwqUnregisterPlatformFromMMCSS", nothing}, {rtwq, "RtwqSetLongRunning", nothing},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_queue_exports() { return mf::exports; }
} // namespace transmute::win64::media
