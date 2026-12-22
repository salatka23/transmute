#include "win64/runtime/threads.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/runtime/thread_pool.hpp"
#include "win64/runtime/deadline.hpp"

#include "win64/abi/call.hpp"
#include "win64/abi/seh.hpp"
#include "win64/host/darwin/metrics.hpp"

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
#include <thread>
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
constexpr Word invalid_handle = 6, invalid_parameter = 87, error_timeout = 1460;
constexpr Word maximum_suspend_count = 127, signal_refrained = 156; // STATUS_SUSPEND_COUNT_EXCEEDED
constexpr Word synchronize = 0x100000, inherit = 1, protect_from_close = 2;
constexpr Va first_handle = 0x30000, end_handle = 0x40000, current_thread = ~Va{1};

using Failure = ThreadFailure;
struct Stop {};
using Terminated = ThreadTerminated;

// Opaque objects carry another service's data and are not waited on, but
// for keyed events.
enum class Kind { Thread, Event, Mutex, Semaphore, Timer, External, Opaque };

struct Object {
    explicit Object(Kind kind) : kind(kind) {
        if (kind==Kind::Thread) clock.emplace();
    }
    Kind kind;
    std::function<bool()> external;
    ObjectType type{};
    std::shared_ptr<void> payload;
    std::u16string path; // in the object namespace
    Word pulses{}, pulse_tokens{}, waiting{}; // PulseEvent and the threads it can release
    bool alerted{};
    Word count{}, maximum{};
    bool manual{}, abandoned{};
    Identity owner;
    struct Timer {
        Va id{}, callback{}, argument{};
        time::Deadline due=time::Deadline::max();
        std::chrono::milliseconds period{};
        std::weak_ptr<Object> issuer;
    };
    std::unique_ptr<Timer> timer;

    Word id{}, exit_code{still_active};
    std::optional<host::ThreadClock> clock;
    int priority{};
    Word ideal{64};
    std::u16string description;
    bool completed{};
    // SuspendThread state, all guarded by the monitor except `attention`.
    // The count includes the CREATE_SUSPENDED hold. A suspended thread stops
    // in its own guest loop (parked) or is inside a monitor wait (blocked),
    // so its CPU is stable in either state.
    unsigned suspend_count{}, blocked{};
    bool parked{};
    std::atomic_bool attention{}; // polled by the guest loop between instructions
    GuestThread* guest{};
    std::optional<Cpu> start;  // context of a thread that has not yet entered its procedure
    std::optional<Cpu> staged; // SetThreadContext image applied when the thread resumes
    std::optional<Word> terminate; // pending TerminateThread exit code
    Va entry{}, affinity{0xff};
    std::vector<Va> arguments;
    struct Apc {
        Va callback;
        std::array<Va,3> arguments;
        unsigned count;
        Va timer{};
    };
    std::deque<Apc> apcs;
    std::function<void()> interrupt; // wakes a wait outside the monitor
    void push(Apc apc) {
        apcs.push_back(std::move(apc));
        if (interrupt) interrupt();
    }
    std::atomic_size_t reserved_apcs{};

    bool ready(Identity self) const {
        if (kind == Kind::External) return external();
        if (kind == Kind::Mutex) return !count || owner == self;
        if (kind == Kind::Thread) return completed;
        if (kind == Kind::Opaque) return type == ObjectType::KeyedEvent; // always, on Windows too
        return count != 0;
    }

    bool acquire(Identity self) {
        switch (kind) {
        case Kind::Mutex:
            owner = self;
            ++count;
            return std::exchange(abandoned, false);
        case Kind::Event:
        case Kind::Timer:
            if (!manual) count = 0;
            break;
        case Kind::Semaphore:
            --count;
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

// Handle rights and flags belong to the token. All aliases reference the
// same object, including its event state, APC queue, and thread exit code.
struct Entry {
    Handle object;
    Word access{UINT32_MAX};
    Word flags{};
};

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


struct UserLock {
    bool critical{};
    Identity owner;
    Word depth{}, waiting_writers{};
    std::map<Identity, Word> readers;
};
using User = std::shared_ptr<UserLock>;

struct Waiter { bool signalled{}; };
using Queue = std::multimap<Va, Waiter*>;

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
struct ThreadApi::Impl {
    Impl(RunThread run, VirtualMemory* vm) : run(std::move(run)), vm(vm) {
        main->id = 1;
        main->clock->start();
        live.emplace(main->id,main);
    }

    RunThread run;
    VirtualMemory* vm;
    std::function<WaitSource(Va)> external_wait;
    std::mutex mutex;
    std::condition_variable changed;
    std::map<Va, Entry> handles;
    ObjectNames names;
    std::list<std::thread> workers;
    std::map<Identity, Handle> active;
    // Register before launch so ExitThread observes a just-created or
    // suspended child even after its last external handle was closed.
    std::map<Word, Handle> live;
    Handle main = std::make_shared<Object>(Kind::Thread);
    std::map<Va, User> locks;
    Queue conditions, addresses;
    Va next_handle = first_handle;
    Word next_id = 2;
    std::function<Word()> allocate_id;
    Word new_id() {
        const auto id = allocate_id ? allocate_id() : next_id++;
        if (!id) throw Failure{1816}; // ERROR_NOT_ENOUGH_QUOTA
        return id;
    }
    bool stopping{};
    // Every worker has been joined after a process exit. The exiting thread
    // still runs DLL detach code, which may use uncontended locks, events
    // and handles; nothing else can wake a blocked wait any more.
    bool drained{};
    bool contexts{}; // workers publish guest contexts through attach() and begin()
    std::exception_ptr failure;
    Va next_timer_id{1};
    using Alarm = std::pair<time::Deadline,Va>;
    std::map<Alarm,std::weak_ptr<Object>> alarms;
    std::thread timer_thread;

    ThreadPool pool{ThreadPool::Host{
        mutex, changed, stopping,
        [this] { check_stop(); },
        [this](Va handle) {
            const auto object = get(handle, synchronize);
            if (object->kind == Kind::Mutex) throw Failure{invalid_handle};
            return [object] {
                const auto key = std::this_thread::get_id();
                if (!object->ready(key)) return false;
                object->acquire(key);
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
                task->id = new_id();
                task->entry = entry;
                task->arguments.assign(arguments.begin(), arguments.end());
                live.emplace(task->id,task);
            }
            execute(task);
        },
        [this](std::exception_ptr error) {
            if (!failure) failure = error;
            stopping = true;
        }
    }};

    Handle self() const {
        const auto it = active.find(std::this_thread::get_id());
        return it == active.end() ? main : it->second;
    }

    Va insert(const Handle& object, Word access = UINT32_MAX, Word flags = 0) {
        for (Va i = first_handle; i < end_handle; i += 4) {
            const auto candidate = next_handle;
            next_handle += 4;
            if (next_handle == end_handle) next_handle = first_handle;
            if (handles.emplace(candidate, Entry{object,access,flags}).second) return candidate;
        }
        throw Failure{4}; // ERROR_TOO_MANY_OPEN_FILES
    }

    Entry& entry(Va handle) {
        const auto it = handles.find(handle);
        if (it == handles.end()) throw Failure{invalid_handle};
        return it->second;
    }

    Handle get(Va handle, Word any = 0) {
        if (handle == current_thread) return self();
        const auto& item = entry(handle);
        if (any && !(item.access & any)) throw Failure{5};
        return item.object;
    }

    Handle get(Va handle, Kind kind, Word any = 0) {
        const auto object = get(handle, any);
        if (object->kind != kind) throw Failure{invalid_handle};
        return object;
    }

    void cancel_timer(Object::Timer& timer) {
        alarms.erase({timer.due,timer.id});
        timer.due=time::Deadline::max();
        if (auto task=timer.issuer.lock()) {
            std::erase_if(task->apcs,[&](const Object::Apc& item) { return item.timer==timer.id; });
        }
        timer.issuer.reset();
        timer.callback=0;
        changed.notify_all();
    }

    void close(Va token) {
        auto& handle=entry(token);
        if (handle.flags & protect_from_close) throw Failure{invalid_handle};
        if (handle.object->timer && handle.object.use_count()==1) cancel_timer(*handle.object->timer);
        handles.erase(token);
    }

    // Only the monitor owns the deadline queue. Guest code runs on the
    // issuing thread when it enters an alertable wait, never on this clock
    // thread. Duplicate handles share one signal and one outstanding APC.
    void expire(const Handle& object,time::Deadline now) {
        auto& timer=*object->timer;
        if (timer.callback) {
            auto task=timer.issuer.lock();
            if (!task || task->completed) {
                cancel_timer(timer);
                return;
            }
            if (std::ranges::none_of(task->apcs,[&](const Object::Apc& item) { return item.timer==timer.id; })) {
                const auto utc=time::file_time();
                task->push({timer.callback,{timer.argument,Word(utc),Word(utc>>32)},3,timer.id});
            }
        }
        object->count=1;
        if (timer.period.count()) {
            const auto intervals=(now-timer.due)/timer.period+1;
            timer.due+=timer.period*intervals;
            alarms.emplace(Alarm{timer.due,timer.id},object);
        } else timer.due=time::Deadline::max();
        changed.notify_all();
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
            stopping=true;
            changed.notify_all();
        }
    }

    Va set_timer(string_view name,Call& call) {
        const auto object=get(call.arg(0),Kind::Timer,2); // TIMER_MODIFY_STATE
        auto& timer=*object->timer;
        if (name=="CancelWaitableTimer") {
            cancel_timer(timer);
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
        object->count=0;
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
        return drained && !active.contains(std::this_thread::get_id());
    }

    void check_stop() const {
        if (!stopping || exiting_thread()) return;
        if (active.contains(std::this_thread::get_id())) throw Stop{};
        if (failure) std::rethrow_exception(failure);
        throw Failure{995}; // ERROR_OPERATION_ABORTED
    }

    template<class Predicate>
    bool wait(Lock& lock, Word milliseconds, Predicate ready) {
        const auto terminating = [&] {
            const auto it = active.find(std::this_thread::get_id());
            return it != active.end() && it->second->terminate.has_value();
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
                Handle task;
                Quiescent(Impl& monitor) : monitor(monitor), task(monitor.self()) {
                    ++task->blocked;
                    monitor.changed.notify_all();
                }
                ~Quiescent() { --task->blocked; }
            } quiescent{*this};
            if (milliseconds == infinite) changed.wait(lock, done);
            else if (!changed.wait_for(lock, std::chrono::milliseconds(milliseconds), done)) return false;
        }
        check_stop();
        if (terminating()) throw Terminated{*active.at(std::this_thread::get_id())->terminate};
        return true;
    }

    void complete(const Handle& task, Word code) {
        const auto key = std::this_thread::get_id();
        live.erase(task->id);
        for (auto& [_, item] : handles) {
            auto& obj = item.object;
            if (obj->kind == Kind::Mutex && obj->owner == key) {
                obj->owner = {};
                obj->count = 0;
                obj->abandoned = true;
            }
        }
        task->clock->finish();
        task->exit_code = code;
        task->completed = true;
        changed.notify_all();
    }

    void execute(const Handle& task) {
        const auto key = std::this_thread::get_id();
        Word code = 995;
        std::exception_ptr error;
        try {
            {
                Lock lock(mutex);
                active.emplace(key, task);
                // Guest workers park in ThreadApi::begin() once their stack
                // exists. A host-driven worker has nothing to park, so it
                // simply does not start until the last ResumeThread.
                // A guest worker starts its CPU clock in begin(), so a thread
                // created suspended reports no time until it is resumed.
                if (!contexts) {
                    changed.wait(lock, [&] { return stopping || !task->suspend_count; });
                    task->clock->start();
                }
                check_stop();
            }
            code = run(task->id, task->entry, task->arguments);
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
            stopping = true;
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
                task->description = call.wide(arg);
            } else {
                if (!vm) return 0x80004001u;
                call.memory.check_write(arg,sizeof(Va));
                const auto bytes = (task->description.size()+1)*sizeof(char16_t);
                const auto copy = vm->allocate(bytes);
                if (!copy) return 0x8007000eu;
                try {
                    call.memory.write(copy,task->description.c_str(),bytes);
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
        const auto task = get(call.arg(0),Kind::Thread,query ? 0x840 : 0x20);
        const auto arg = call.arg(1);
        const auto old = task->ideal == 64 ? 0u : task->ideal;
        if (name == "SetThreadIdealProcessor") {
            if (Word(arg) == 64) return old; // MAXIMUM_PROCESSORS means query
            if (Word(arg) >= 8) throw Failure{invalid_parameter};
            task->ideal = Word(arg);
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
                task->ideal = value>>16;
            }
        } else {
            using Affinity = std::array<Va,2>;
            const Affinity previous{task->affinity,0};
            if (query) call.memory.write(arg,previous);
            else {
                const auto group = call.memory.read<Affinity>(arg);
                if (!group[0] || group[0] > 0xff || group[1]) throw Failure{invalid_parameter};
                if (call.arg(2)) call.memory.write(call.arg(2),previous);
                task->affinity = group[0];
            }
        }
        return 1;
    }

    static void refresh(Object& task) {
        task.attention.store(task.suspend_count != 0 || task.staged.has_value() || task.terminate.has_value(),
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
        if (task.suspend_count && !task.terminate) {
            task.parked = true;
            changed.notify_all();
            changed.wait(lock, [&] { return stopping || !task.suspend_count || task.terminate; });
            task.parked = false;
        }
        if (task.terminate && active.contains(std::this_thread::get_id())) throw Terminated{*task.terminate};
        if (stopping && active.contains(std::this_thread::get_id())) throw Stop{};
    }

    // Context of a quiescent thread. One blocked in a service reports the
    // state in which that service returns to its caller.
    Cpu snapshot(const Object& task) const {
        if (task.staged) return *task.staged;
        if (task.start) return *task.start;
        Cpu cpu = task.guest->cpu;
        if (!task.parked) {
            cpu.rip = task.guest->memory.read<Va>(cpu.gpr[Rsp]);
            cpu.gpr[Rsp] += 8;
        }
        return cpu;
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
        if (task->completed) throw Failure{5};
        if (task != self()) {
            // A running thread has no consistent context. Rendezvous with a
            // suspended one at its next instruction boundary or service wait.
            if (!task->suspend_count) throw Failure{invalid_parameter};
            wait(lock, infinite, [&] {
                return task->completed || !task->suspend_count ||
                       (task->guest && (task->parked || task->blocked));
            });
            if (task->completed) throw Failure{5};
            if (!task->suspend_count) throw Failure{invalid_parameter};
        }
        if (!task->guest) throw Failure{50};
        auto cpu = snapshot(*task);
        if (!set) {
            capture_context(cpu, flags, image);
            call.memory.write(address, image.data(), image.size());
            if (flags & flag::xstate) capture_xstate(call.memory, address, cpu);
            return 1;
        }
        install_context(cpu, flags, image);
        if (flags & flag::xstate) install_xstate(call.memory, address, cpu);
        task->staged = cpu;
        refresh(*task);
        return 1;
    }

    Va create_thread(Call& call) {
        check_stop();
        const auto flags = static_cast<Word>(call.arg(4));
        if (flags & ~0x10004u) throw Failure{invalid_parameter};
        const auto task = std::make_shared<Object>(Kind::Thread);
        task->id = new_id();
        task->entry = call.arg(2);
        task->arguments = {call.arg(3)};
        task->suspend_count = flags & 4 ? 1 : 0;
        task->attention = task->suspend_count != 0;
        const auto result = insert(task,UINT32_MAX,security_flags(call));
        try {
            if (const auto output = call.arg(5)) call.memory.write(output, task->id);
            // The creator returns through this service into retranslated
            // TSO code before the new thread can run a guest instruction.
            call.memory.order_accesses();
            live.emplace(task->id,task);
            // A suspended thread still gets its stack, TEB and native worker
            // now, then parks before the loader notifications and entry.
            launch(task);
        } catch (...) {
            live.erase(task->id);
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
    void pulse(const Handle& object) {
        object->count = 0;
        if (!object->waiting) return;
        ++object->pulses;
        object->pulse_tokens = object->manual ? UINT32_MAX : std::min(object->waiting,object->pulse_tokens+1);
        changed.notify_all();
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
        const auto rights = open ? Word(call.arg(0)) : extended ? Word(call.arg(kind == Kind::Semaphore ? 5 : 3))
                                                                : UINT32_MAX;
        std::u16string path;
        if (!key.empty()) {
            const auto existing = names.find_win32(key);
            if (existing.status) throw Failure{ObjectNames::win32_error(existing.status)};
            if (existing.type != ObjectType::None) {
                if (existing.type != type_of(kind)) throw Failure{invalid_handle};
                if (!open) call.error(183); // ERROR_ALREADY_EXISTS
                return insert(std::static_pointer_cast<Object>(existing.object),rights,flags);
            }
            path = existing.path;
        }
        if (open) throw Failure{2};
        const auto object = std::make_shared<Object>(kind);
        object->type = type_of(kind);
        if (kind==Kind::Timer) {
            object->timer=std::make_unique<Object::Timer>();
            object->timer->id=next_timer_id++;
            object->manual=extended ? call.arg(2)&1 : call.arg(1)!=0;
        } else if (kind == Kind::Event) {
            object->manual = extended ? call.arg(2) & 1 : call.arg(1) != 0;
            object->count = extended ? (call.arg(2) >> 1) & 1 : call.arg(2) != 0;
        } else if (kind == Kind::Mutex) {
            if (extended ? (call.arg(2) & 1) : call.arg(1)) object->acquire(std::this_thread::get_id());
        } else {
            object->count = call.arg(1);
            object->maximum = call.arg(2);
            if (!object->maximum || object->maximum > 0x7fffffffu || object->count > object->maximum)
                throw Failure{invalid_parameter};
        }
        if (!path.empty()) {
            names.insert(path, object->type, object);
            object->path = std::move(path);
            call.error(0);
        }
        return insert(object,rights,flags);
    }

    void signal(const Handle& object, Word amount = 1, Memory* memory = nullptr, Va previous = 0) {
        switch (object->kind) {
        case Kind::Event:
            object->count = 1;
            break;
        case Kind::Semaphore:
            if (!amount || amount > 0x7fffffffu) throw Failure{invalid_parameter};
            if (amount > object->maximum - object->count) throw Failure{298}; // ERROR_TOO_MANY_POSTS
            if (previous) memory->write(previous, object->count);
            object->count += amount;
            break;
        case Kind::Mutex:
            if (object->owner != std::this_thread::get_id()) throw Failure{288}; // ERROR_NOT_OWNER
            if (--object->count) return;
            object->owner = {};
            break;
        case Kind::Thread:
        case Kind::Timer:
        case Kind::External:
        case Kind::Opaque:
            throw Failure{invalid_handle};
        }
        changed.notify_all();
    }

    void deliver(Lock& lock, Call& call, const Handle& task) {
        while (!task->apcs.empty()) {
            const auto apc = task->apcs.front();
            task->apcs.pop_front();
            lock.unlock();
            try { call.callback(apc.callback,std::span(apc.arguments).first(apc.count)); }
            catch (...) { lock.lock(); throw; }
            lock.lock();
            check_stop();
        }
    }

    Va wait_objects(Lock& lock, std::span<const Handle> objects, bool all, Word milliseconds,
                    Call* alertable = nullptr) {
        const auto task = alertable ? self() : Handle{};
        const auto key = std::this_thread::get_id();
        // A pulse during this wait counts even though the event is reset.
        std::array<Word, 64> pulses;
        for (std::size_t i = 0; i < objects.size(); ++i) {
            pulses[i] = objects[i]->pulses;
            ++objects[i]->waiting;
        }
        struct Leave {
            std::span<const Handle> objects;
            ~Leave() { for (const auto& object : objects) --object->waiting; }
        } leave{objects};
        const auto pulsed = [&](const Handle& obj) {
            return obj->pulses != pulses[std::size_t(&obj-objects.data())] && obj->pulse_tokens;
        };
        auto ready = [&](const Handle& obj) { return obj->ready(key) || pulsed(obj); };
        const auto available = [&] {
            if (task && !task->apcs.empty()) return true;
            return all ? std::all_of(objects.begin(), objects.end(), ready)
                       : std::any_of(objects.begin(), objects.end(), ready);
        };
        if (!wait(lock, milliseconds, available)) return wait_timeout;
        if (task && !task->apcs.empty()) {
            deliver(lock, *alertable, task);
            return 192; // WAIT_IO_COMPLETION
        }
        Word result = 0;
        for (Word i = 0; i < objects.size(); ++i) {
            if (!all && !ready(objects[i])) continue;
            if (!objects[i]->ready(key)) { // released by a pulse
                if (!objects[i]->manual) --objects[i]->pulse_tokens;
                if (!all) return i;
                continue;
            }
            const auto abandoned = objects[i]->acquire(key);
            if (!all) return (abandoned ? wait_abandoned : 0) + i;
            if (abandoned && !result) result = wait_abandoned + i;
        }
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
            const auto obj = wait_handle(lock,values[i]);
            for (Word j = 0; j < i; ++j)
                if (values[i] == values[j] || obj == objects[j]) throw Failure{invalid_parameter};
            objects[i] = obj;
        }
        return wait_objects(lock, std::span(objects).first(count), call.arg(2), call.arg(3),
                            alertable ? &call : nullptr);
    }

    void wake(Queue& queue, Va key, bool all) {
        const auto [first, end] = queue.equal_range(key);
        for (auto it = first; it != end; ++it) {
            if (it->second->signalled) continue;
            it->second->signalled = true;
            if (!all) break;
        }
        changed.notify_all();
    }

    bool park(Lock& lock, Queue& queue, Va key, Word milliseconds) {
        Waiter token;
        const auto registration = queue.emplace(key, &token);
        bool result;
        try {
            result = wait(lock, milliseconds, [&] { return token.signalled; });
        } catch (...) {
            queue.erase(registration);
            throw;
        }
        queue.erase(registration);
        return result;
    }

    User user_lock(Call& call, Va key, bool critical) {
        auto it = locks.find(key);
        if (it == locks.end()) {
            if (critical || call.memory.read<Va>(key)) throw Failure{invalid_parameter};
            it = locks.emplace(key, std::make_shared<UserLock>()).first; // static SRWLOCK_INIT
        }
        if (it->second->critical != critical) throw Failure{invalid_parameter};
        return it->second;
    }

    void publish(Call& call, Va key, const User& user) {
        if (user->critical) {
            // LockCount, RecursionCount, OwningThread. No host identities or
            // pointers are stored in the guest CRITICAL_SECTION.
            const Va count = (Va{user->depth} << 32) | (user->depth - 1);
            call.memory.write(key + 8, std::array<Va, 2>{count, user->depth ? self()->id : 0});
        }
    }

    bool acquire(Lock& lock, Call& call, Va key, const User& user, bool shared, bool attempt) {
        const auto who = std::this_thread::get_id();
        const auto ready = [&] {
            if (shared) return !user->depth && !user->waiting_writers;
            if (user->critical && user->owner == who) return true;
            return !user->depth && user->readers.empty();
        };
        if (!ready()) {
            if (attempt) return false;
            if (!shared) ++user->waiting_writers;
            try {
                wait(lock, infinite, ready);
            } catch (...) {
                if (!shared) --user->waiting_writers;
                throw;
            }
            if (!shared) --user->waiting_writers;
        }
        if (shared) {
            ++user->readers[who];
        } else {
            user->owner = who;
            ++user->depth;
        }
        publish(call, key, user);
        return true;
    }

    void unlock(Call& call, Va key, const User& user, bool shared) {
        const auto who = std::this_thread::get_id();
        if (shared) {
            const auto it = user->readers.find(who);
            if (it == user->readers.end()) throw Failure{288};
            if (!--it->second) user->readers.erase(it);
        } else {
            if (user->owner != who) throw Failure{288};
            if (!--user->depth) user->owner = {};
        }
        publish(call, key, user);
        if (!user->depth && user->readers.empty()) changed.notify_all();
    }

    Va sync_lock(Lock& lock, string_view name, Call& call) {
        const auto key = call.arg(0);
        const bool critical = name.find("CriticalSection") != string_view::npos;
        if (name.starts_with("Initialize")) {
            const auto user = std::make_shared<UserLock>();
            user->critical = critical;
            if (critical) {
                const Word spin = name == "InitializeCriticalSection" ? 0 : call.arg(1);
                call.memory.write(key, std::array<Va, 5>{0, 0xffffffff, 0, 0, spin});
            } else {
                call.memory.write(key, Va{0});
            }
            locks.insert_or_assign(key, user);
            return 1;
        }
        const auto user = user_lock(call, key, critical);
        if (name == "DeleteCriticalSection") {
            if (user->depth || user->waiting_writers) throw Failure{invalid_parameter};
            locks.erase(key);
            return 0;
        }
        if (name == "SetCriticalSectionSpinCount") {
            const auto old = call.memory.read<Word>(key + 32);
            call.memory.write(key + 32, static_cast<Va>(static_cast<Word>(call.arg(1))));
            return old;
        }
        const bool shared = name.ends_with("Shared");
        if (name.starts_with("Release") || name == "LeaveCriticalSection") {
            unlock(call, key, user, shared);
            return 0;
        }
        return acquire(lock, call, key, user, shared, name.starts_with("Try"));
    }

    Va condition(Lock& lock, string_view name, Call& call) {
        const auto cv = call.arg(0);
        if (name == "InitializeConditionVariable") {
            call.memory.write(cv, Va{0});
            return 0;
        }
        if (name.starts_with("Wake")) {
            wake(conditions, cv, name == "WakeAllConditionVariable");
            return 0;
        }
        const auto key = call.arg(1);
        const auto milliseconds = static_cast<Word>(call.arg(2));
        const auto flags = name.ends_with("CS") ? 0 : call.arg(3);
        if (flags > 1) throw Failure{invalid_parameter};
        const auto user = user_lock(call, key, name.ends_with("CS"));
        if (user->critical && user->depth != 1) throw Failure{invalid_parameter};
        // Monitor remains held between release and waiter registration, so
        // a racing WakeConditionVariable cannot be lost.
        unlock(call, key, user, flags);
        const auto signalled = park(lock, conditions, cv, milliseconds);
        acquire(lock, call, key, user, flags, false);
        if (!signalled) throw Failure{error_timeout};
        return 1;
    }

    Va invoke(Lock& lock, string_view name, Call& call) {
        if (name == "DuplicateHandle") return duplicate(call);
        if (name == "GetHandleInformation") {
            call.memory.write(call.arg(1), entry(call.arg(0)).flags);
            return 1;
        }
        if (name == "SetHandleInformation") {
            auto& flags = entry(call.arg(0)).flags;
            const auto mask = Word(call.arg(1));
            if (mask & ~(inherit | protect_from_close)) throw Failure{invalid_parameter};
            flags = (flags & ~mask) | (Word(call.arg(2)) & mask);
            return 1;
        }
        if (name == "QueueUserAPC") {
            if (!call.arg(0)) throw Failure{invalid_parameter};
            const auto task = get(call.arg(1), Kind::Thread, 0x10);
            if (task->completed) throw Failure{31};
            if (task->apcs.size()+task->reserved_apcs >= 16384) throw Failure{8};
            task->push({call.arg(0),{call.arg(2)},1});
            changed.notify_all();
            return 1;
        }
        if (name == "CreateThread" || name == "_beginthreadex") return create_thread(call);
        if (name == "TerminateThread") {
            const auto task = get(call.arg(0), Kind::Thread, 1); // THREAD_TERMINATE
            if (task->completed) return 1;
            // The primary thread owns process startup state; only workers
            // can be terminated asynchronously here.
            if (task == main) throw Failure{5};
            const auto code = Word(call.arg(1));
            if (task == self()) throw Terminated{code};
            task->terminate = code;
            refresh(*task);
            changed.notify_all();
            return 1;
        }
        if (name == "SuspendThread" || name == "ResumeThread") {
            const auto task = get(call.arg(0), Kind::Thread, 2); // THREAD_SUSPEND_RESUME
            const auto previous = task->suspend_count;
            if (name == "ResumeThread") {
                if (previous) {
                    --task->suspend_count;
                    refresh(*task);
                    changed.notify_all();
                }
                return previous;
            }
            if (task->completed) throw Failure{5};
            if (previous >= maximum_suspend_count) throw Failure{signal_refrained};
            ++task->suspend_count;
            refresh(*task);
            return previous;
        }
        if (name == "GetThreadContext" || name == "SetThreadContext") return thread_context(lock,name,call);
        if (name == "OpenThread") return open_thread(call);
        if (name == "GetThreadId") return get(call.arg(0), Kind::Thread, 0x840)->id;
        if (name == "GetProcessIdOfThread") {
            get(call.arg(0), Kind::Thread, 0x840);
            return call.process_id();
        }
        if (name == "GetThreadDescription" || name == "SetThreadDescription")
            return thread_description(call, name.starts_with("Set"));
        if (name == "SetThreadIdealProcessor" || name.ends_with("ThreadIdealProcessorEx") ||
            name.ends_with("ThreadGroupAffinity")) return processor_info(name,call);
        if (name == "GetThreadTimes") {
            const auto time=get(call.arg(0),Kind::Thread,0x840)->clock->sample();
            for (unsigned i=1;i<=4;++i) if (!call.arg(i)) throw Failure{998};
            call.memory.write(call.arg(1),time.created);
            call.memory.write(call.arg(2),time.exited);
            call.memory.write(call.arg(3),time.kernel);
            call.memory.write(call.arg(4),time.user);
            return 1;
        }
        if (name == "GetThreadPriority")
            return static_cast<Word>(get(call.arg(0),Kind::Thread,0x840)->priority);
        if (name == "SetThreadPriority") {
            const auto task=get(call.arg(0),Kind::Thread,0x420);
            const auto priority=static_cast<int>(call.arg(1));
            if ((priority < -2 || priority > 2) && priority!=-15 && priority!=15)
                throw Failure{invalid_parameter};
            // Record the Win32 priority without modifying the host scheduler.
            task->priority=priority;
            return 1;
        }
        if (name == "GetExitCodeThread") {
            const auto object = get(call.arg(0), Kind::Thread, 0x840);
            call.memory.write(call.arg(1), object->exit_code);
            return 1;
        }
        if (name == "SetThreadAffinityMask") {
            // Maintain the guest mask without changing the Mac's scheduling
            // policy. Darwin is free to migrate the native worker.
            const auto task = get(call.arg(0), Kind::Thread, 0x420);
            const auto mask = call.arg(1);
            if (!mask || (mask & ~Va{0xff})) throw Failure{invalid_parameter};
            return std::exchange(task->affinity, mask);
        }
        if (name == "CloseHandle") {
            if (entry(call.arg(0)).flags & protect_from_close) return call.protected_close();
            close(call.arg(0));
            return 1;
        }
        if (name == "Sleep" || name == "SleepEx" || name == "SwitchToThread") {
            const auto ms = name == "SwitchToThread" ? 0u : static_cast<Word>(call.arg(0));
            if (name == "SleepEx" && call.arg(1)) {
                const auto task = self();
                if (!wait(lock, ms, [&] { return !task->apcs.empty(); })) return 0;
                deliver(lock, call, task);
                return 192;
            }
            if (ms) {
                wait(lock, ms, [] { return false; });
            } else {
                lock.unlock();
                std::this_thread::yield();
            }
            return name == "SwitchToThread";
        }
        if (name=="SetWaitableTimer" || name=="SetWaitableTimerEx" || name=="CancelWaitableTimer")
            return set_timer(name,call);
        if (name.starts_with("Create") || name.starts_with("Open")) return named(name, call);
        if (name == "SetEvent" || name == "ResetEvent" || name == "PulseEvent") {
            const auto obj = get(call.arg(0), Kind::Event, 2);
            if (name == "PulseEvent") pulse(obj);
            else if (name == "SetEvent") signal(obj);
            else obj->count = 0;
            return 1;
        }
        if (name == "ReleaseMutex") {
            signal(get(call.arg(0), Kind::Mutex, 1));
            return 1;
        }
        if (name == "ReleaseSemaphore") {
            signal(get(call.arg(0), Kind::Semaphore, 2), call.arg(1), &call.memory, call.arg(2));
            return 1;
        }
        if (name.starts_with("WaitForSingleObject") || name == "SignalObjectAndWait") {
            const auto index = name == "SignalObjectAndWait" ? 1u : 0u;
            const auto object = wait_handle(lock,call.arg(index));
            const Word milliseconds = call.arg(index + 1);
            if (index) {
                const auto token = call.arg(0);
                signal(get(token, get(token)->kind == Kind::Mutex ? 1 : 2));
            }
            const bool alertable = (index || name.ends_with("Ex")) && call.arg(index+2);
            return wait_objects(lock, std::span(&object, 1), false, milliseconds, alertable ? &call : nullptr);
        }
        if (name.starts_with("WaitForMultipleObjects"))
            return multiple(lock, call, name.ends_with("Ex") && call.arg(4));
        if (name == "WaitOnAddress") {
            const auto key = call.arg(0), size = call.arg(2);
            if (size != 1 && size != 2 && size != 4 && size != 8) throw Failure{invalid_parameter};
            Va actual{}, expected{};
            call.memory.read(call.arg(1), &expected, size);
            call.memory.read(key, &actual, size);
            if (actual != expected || park(lock, addresses, key, call.arg(3))) return 1;
            throw Failure{error_timeout};
        }
        if (name.starts_with("WakeByAddress")) {
            wake(addresses, call.arg(0), name == "WakeByAddressAll");
            return 0;
        }
        if (name.find("ConditionVariable") != string_view::npos) return condition(lock, name, call);
        return sync_lock(lock, name, call);
    }
};

ThreadApi::ThreadApi(RunThread run, VirtualMemory* vm) : impl_(std::make_shared<Impl>(std::move(run),vm)) {}

std::vector<ThreadApi::ThreadInfo> ThreadApi::live_threads() const {
    Lock lock(impl_->mutex);
    std::vector<ThreadInfo> result;
    result.reserve(impl_->live.size());
    for (const auto& [id,task] : impl_->live) result.push_back({id,task->priority});
    return result;
}

unsigned ThreadApi::virtual_processor(unsigned current) {
    Lock lock(impl_->mutex);
    const auto task = impl_->self();
    if (task->ideal < 8 && (task->affinity & (Va{1} << task->ideal))) return task->ideal;
    if (current < 8 && (task->affinity & (Va{1} << current))) return current;
    return std::countr_zero(task->affinity);
}

ObjectNames& ThreadApi::object_names() { return impl_->names; }

Va ThreadApi::create_object(const ObjectRequest& request) {
    Lock lock(impl_->mutex);
    impl_->check_stop();
    const auto kind = request.type == ObjectType::Event ? Kind::Event : request.type == ObjectType::Mutant ? Kind::Mutex :
                      request.type == ObjectType::Semaphore ? Kind::Semaphore : Kind::Timer;
    const auto object = std::make_shared<Object>(kind);
    object->type = request.type;
    object->manual = request.manual;
    object->maximum = request.maximum;
    if (kind == Kind::Timer) {
        object->timer = std::make_unique<Object::Timer>();
        object->timer->id = impl_->next_timer_id++;
    } else if (kind == Kind::Mutex) {
        if (request.count) object->acquire(std::this_thread::get_id());
    } else object->count = request.count;
    if (!request.path.empty()) {
        if (!impl_->names.insert(request.path,request.type,object)) throw Failure{183};
        object->path = request.path;
    }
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
    else if (const auto it = impl_->handles.find(handle); it != impl_->handles.end()) entry = it->second;
    else return std::nullopt;
    const auto& object = *entry.object;
    ObjectInfo info{object.kind == Kind::Thread ? ObjectType::Thread : object.type,object.path,entry.object,object.payload,
                    entry.access,entry.flags,0,object.manual,object.abandoned,false,int(object.count),object.maximum,object.id};
    for (const auto& [token,other] : impl_->handles) info.handles += other.object == entry.object;
    if (object.timer && object.timer->due != time::Deadline::max())
        info.remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
            object.timer->due-time::Deadline::clock::now()).count()/100;
    if (object.kind == Kind::Mutex) {
        info.count = 1-int(object.count);
        info.owned = object.count && object.owner == std::this_thread::get_id();
        const auto it = impl_->active.find(object.owner);
        if (object.count) info.thread = it == impl_->active.end() ? impl_->main->id : it->second->id;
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
    return std::ranges::any_of(impl_->handles,[&](const auto& item) {
        return item.second.object->kind == Kind::Thread && item.second.object->id == thread;
    });
}

bool ThreadApi::alert(unsigned thread) {
    Lock lock(impl_->mutex);
    if (const auto it = impl_->live.find(thread); it != impl_->live.end()) {
        it->second->alerted = true;
        impl_->changed.notify_all();
        return true;
    }
    lock.unlock();
    return known_thread(thread);
}

bool ThreadApi::wait_alert(unsigned milliseconds) {
    Lock lock(impl_->mutex);
    impl_->check_stop();
    const auto task = impl_->self();
    return impl_->wait(lock,milliseconds,[&] { return task->alerted; }) && std::exchange(task->alerted,false);
}

bool ThreadApi::queue_apc(Va thread, Va callback, std::span<const Va> arguments) {
    Lock lock(impl_->mutex);
    const auto task = impl_->get(thread,Kind::Thread,0x10);
    if (task->completed) return false;
    if (task->apcs.size()+task->reserved_apcs >= 16384) throw Failure{8};
    Object::Apc apc{callback,{},unsigned(std::min<std::size_t>(arguments.size(),3))};
    std::copy_n(arguments.begin(),apc.count,apc.arguments.begin());
    task->push(apc);
    impl_->changed.notify_all();
    return true;
}

bool ThreadApi::apc_pending() const {
    Lock lock(impl_->mutex);
    return !impl_->self()->apcs.empty();
}

void ThreadApi::interrupt_with(std::function<void()> wake) {
    Lock lock(impl_->mutex);
    impl_->self()->interrupt = std::move(wake);
}

bool ThreadApi::test_alert(Call& call) {
    Lock lock(impl_->mutex);
    const auto task = impl_->self();
    if (task->apcs.empty()) return false;
    impl_->deliver(lock,call,task);
    return true;
}

unsigned ThreadApi::thread_id() {
    Lock lock(impl_->mutex);
    return impl_->self()->id;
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
    impl_->live.erase(impl_->main->id);
    impl_->main->id = primary;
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
        if (reset) event->count = 0;
        return signal;
    } catch (Failure) { return {}; }
}

std::function<void(unsigned,unsigned)> ThreadApi::io_apc(Va callback, Va overlap) {
    // The host completing the operation can be unrelated to its issuer.
    // Reserve room now, releasing it even if the operation is never posted.
    struct Request {
        explicit Request(const Handle& task) : issuer(task) { ++task->reserved_apcs; }
        ~Request() { if (auto task=issuer.lock()) --task->reserved_apcs; }
        std::weak_ptr<Object> issuer;
    };
    Lock lock(impl_->mutex);
    if (!callback || !overlap || impl_->stopping) return {};
    auto task=impl_->self();
    if (task->completed || task->apcs.size()+task->reserved_apcs>=16384) return {};
    return [weak=std::weak_ptr(impl_),request=std::make_shared<Request>(task),callback,overlap]
        (unsigned error,unsigned bytes) {
        if (auto monitor=weak.lock()) {
            Lock lock(monitor->mutex);
            auto task=request->issuer.lock();
            if (!task) return;
            request->issuer.reset();
            --task->reserved_apcs;
            if (task->completed || monitor->stopping) return;
            task->push({callback,{error,bytes,overlap},3});
            monitor->changed.notify_all();
        }
    };
}

bool ThreadApi::queue_io_apc(Va callback, Va first, Va second, Va third) {
    std::lock_guard lock(impl_->mutex);
    if (!callback || impl_->stopping) return false;
    auto task=impl_->self();
    if (task->apcs.size()+task->reserved_apcs>=16384) return false;
    task->push({callback,{first,second,third},3});
    impl_->changed.notify_all();
    return true;
}

void ThreadApi::attach(GuestThread& thread) {
    Lock lock(impl_->mutex);
    const auto task = impl_->self();
    impl_->contexts = true;
    task->guest = &thread;
    thread.attention = &task->attention;
    thread.attend = [this](GuestThread& caller) { attend(caller); };
}

void ThreadApi::detach(GuestThread& thread) {
    Lock lock(impl_->mutex);
    if (const auto task = impl_->self(); task->guest == &thread) task->guest = nullptr;
    thread.attention = nullptr;
    thread.attend = nullptr;
    impl_->changed.notify_all();
}

Cpu ThreadApi::begin(const Cpu& entry) {
    Lock lock(impl_->mutex);
    const auto task = impl_->self();
    task->start = entry;
    impl_->hold(lock, *task);
    task->clock->start();
    // Edits made while parked replace the entry state wholesale.
    auto start = task->staged ? *task->staged : entry;
    task->start.reset();
    task->staged.reset();
    impl_->refresh(*task);
    return start;
}

void ThreadApi::attend(GuestThread& thread) {
    Lock lock(impl_->mutex);
    const auto task = impl_->self();
    impl_->hold(lock, *task);
    if (task->staged) {
        impl_->install(thread.cpu, *task->staged);
        task->staged.reset();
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
    const auto task = impl_->self();
    impl_->live.erase(task->id);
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
    impl_->stopping = true;
    impl_->changed.notify_all();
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
    static constexpr string_view names[] = {
        "DuplicateHandle", "GetHandleInformation", "SetHandleInformation",
        "CreateThread", "_beginthreadex", "ResumeThread", "SuspendThread", "TerminateThread",
        "GetThreadContext", "SetThreadContext", "GetThreadId", "GetExitCodeThread",
        "OpenThread", "GetProcessIdOfThread", "GetThreadDescription", "SetThreadDescription",
        "GetThreadGroupAffinity", "SetThreadGroupAffinity", "GetThreadIdealProcessorEx",
        "SetThreadIdealProcessor", "SetThreadIdealProcessorEx",
        "GetThreadTimes", "GetThreadPriority", "SetThreadPriority",
        "SetThreadAffinityMask", "QueueUserAPC", "CloseHandle", "Sleep", "SleepEx", "SwitchToThread",
        "CreateWaitableTimerA", "CreateWaitableTimerW", "CreateWaitableTimerExA", "CreateWaitableTimerExW",
        "OpenWaitableTimerA", "OpenWaitableTimerW", "SetWaitableTimer", "SetWaitableTimerEx", "CancelWaitableTimer",
        "CreateEventA", "CreateEventW", "CreateEventExA", "CreateEventExW", "OpenEventA", "OpenEventW",
        "SetEvent", "ResetEvent", "PulseEvent", "CreateSemaphoreA", "CreateSemaphoreW", "OpenSemaphoreA",
        "OpenSemaphoreW", "CreateSemaphoreExA", "CreateSemaphoreExW", "ReleaseSemaphore",
        "CreateMutexA", "CreateMutexW", "CreateMutexExA", "CreateMutexExW", "OpenMutexA", "OpenMutexW",
        "ReleaseMutex", "WaitForSingleObject", "WaitForSingleObjectEx", "WaitForMultipleObjects",
        "WaitForMultipleObjectsEx", "SignalObjectAndWait", "WaitOnAddress", "WakeByAddressSingle",
        "WakeByAddressAll", "InitializeCriticalSection", "InitializeCriticalSectionEx",
        "InitializeCriticalSectionAndSpinCount", "SetCriticalSectionSpinCount", "DeleteCriticalSection",
        "EnterCriticalSection", "TryEnterCriticalSection", "LeaveCriticalSection", "InitializeSRWLock",
        "AcquireSRWLockShared", "AcquireSRWLockExclusive", "TryAcquireSRWLockShared",
        "TryAcquireSRWLockExclusive", "ReleaseSRWLockShared", "ReleaseSRWLockExclusive",
        "InitializeConditionVariable", "SleepConditionVariableCS", "SleepConditionVariableSRW",
        "WakeConditionVariable", "WakeAllConditionVariable"
    };
    return std::find(std::begin(names), std::end(names), name) != std::end(names) ||
           ThreadPool::supports(name);
}

std::optional<Va> ThreadApi::dispatch(string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    if (name == "DuplicateHandle" && !owns(call.arg(1))) return std::nullopt;
    if ((name == "CloseHandle" || name == "GetHandleInformation" || name == "SetHandleInformation" ||
         name.starts_with("WaitForSingleObject")) && !owns(call.arg(0)) &&
        !(impl_->external_wait && name.starts_with("WaitForSingleObject")))
        return std::nullopt;
    Lock lock(impl_->mutex);
    try {
        impl_->check_stop();
        if (ThreadPool::supports(name)) {
            ThreadPool::Ready source;
            const bool wait = name == "RegisterWaitForSingleObject" || name.starts_with("SetThreadpoolWait");
            // The pseudo handle of this process is never signaled.
            if (wait && call.arg(1) == ~Va{}) source = [] { return false; };
            else if (impl_->external_wait && wait &&
                call.arg(1) && !owns(call.arg(1))) source = impl_->wait_handle(lock,call.arg(1))->external;
            return impl_->pool.dispatch(lock,name,call,std::move(source));
        }
        return impl_->invoke(lock, name, call);
    } catch (Failure e) {
        call.error(e.error);
    } catch (const MemoryFault&) {
        call.error(998);
    }
    if (name == "GetThreadPriority") return 0x7fffffffu;
    if (name.starts_with("WaitFor") || name == "SignalObjectAndWait" || name == "ResumeThread" ||
        name == "SuspendThread" || name == "SetThreadIdealProcessor")
        return wait_failed;
    return 0;
}

} // namespace transmute::win64
